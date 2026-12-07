#pragma once

// Windowed within-stock engine
//
// A crossing order is a barrier that must be matched alone. However, the events in between the two barriers form a dinwo that can be processed
// in parallel.
//
// We test two different models. Firsly, where every price level belongs to one thread (owner). And secondly, a model where adds are by level owner 
// and cancels/deletes are in order. Each level total is atomic.

#include "event.hpp"
#include "sequential/array-book.hpp"
#include "sequential/sequential-engine.hpp"
 
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <map>
#include <memory>
#include <thread>
#include <vector>
 
#include <pthread.h>
#include <sched.h>

namespace ob {
    enum class WindowMode : uint8_t { OWNER, SPLIT };

    namespace detail {

        void cpu_relax() {
            #if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
            #endif
        }
        // Spin-wait helper
        struct Backoff {
            unsigned spins = 0;
            void pause() {
                if (++spins < 4096) cpu_relax();
                else std::this_thread::yield();
            }
        };

        inline bool creates(const Event& e) {
            return e.type == EventType::ADD || e.type == EventType::INCOMING;
        }

        // Fork-join pool where workers spin between their jobs
        class SpinPool {
            public:
                SpinPool(int threads, bool pin) : n_(std::max(1, threads)), pin_(pin) {
                    if (pin_) {
                        pthread_getaffinity_np(pthread_self(), sizeof saved_, &saved_);
                        pin_to(0);
                    }
                    for (int t = 1; t < n_; ++t) {
                        workers_.emplace_back([this, t] {
                            if (pin_) pin_to(t);
                            loop(t);
                        });
                    }
                }

                ~SpinPool() {
                    stop_.store(true, std::memory_order_release);
                    epoch_.fetch_add(1, std::memory_order_acq_rel);
                    for (std::thread& w : workers_) w.join();
                    if (pin_) pthread_setaffinity_np(pthread_self(), sizeof saved_, &saved_);
                }

                SpinPool(const SpinPool&) = delete;
                SpinPool& operator=(const SpinPool&) = delete;

                int size() const { return n_; }

                template <class F>
                void run(F&& f) {
                    if (n_ == 1) { f(0); return; }
                    ctx_ = &f;
                    call_ = [](void* c, int t) { (*static_cast<std::remove_reference_t<F>*>(c))(t); };
                    const uint64_t e = epoch_.load(std::memory_order_relaxed) + 1;
                    epoch_.store(e, std::memory_order_release);
                    f(0);
                    const uint64_t want = e * uint64_t(n_ - 1);
                    Backoff b;
                    while (done_.load(std::memory_order_acquire) != want) b.pause();
                }

            private:
                static void pin_to(int cpu) {
                    const int hw = int(std::max(1u, std::thread::hardware_concurrency()));
                    cpu_set_t set;
                    CPU_ZERO(&set);
                    CPU_SET(cpu % hw, &set);
                    pthread_setaffinity_np(pthread_self(), sizeof set, &set);
                }

                void loop(int t) {
                    uint64_t seen = 0;
                    for (;;) {
                        uint64_t e;
                        Backoff b;
                        while ((e = epoch_.load(std::memory_order_acquire)) == seen) b.pause();
                        if (stop_.load(std::memory_order_acquire)) return;
                        seen = e;
                        call_(ctx_, t);
                        done_.fetch_add(1, std::memory_order_release);
                    }
                }

                int n_;
                bool pin_;
                cpu_set_t saved_{};
                std::vector<std::thread> workers_;
                void* ctx_ = nullptr;
                void (*call_)(void*, int) = nullptr;
                alignas(64) std::atomic<uint64_t> epoch_{0};
                alignas(64) std::atomic<uint64_t> done_{0};
                alignas(64) std::atomic<bool> stop_{false};
        };

        // Frees mem from std::malloc
        struct FreeDeleter {
            void operator()(void* p) const { std::free(p); }
        };

        inline std::pair<size_t, size_t> share(size_t n, size_t threads, size_t t) {
            return {n * t / threads, n * (t + 1) / threads};
        }
    }

    // One stock's book, with price levels split into owners paritions
    class WindowBook {
        public:
            struct Slot {
                uint64_t id;
                uint64_t ts;
                uint32_t pos;  // arrival order
                uint32_t qty;  // 0 = tombstone
            };

            struct Level {
                std::vector<Slot> slots;
                size_t head = 0;
                std::atomic<uint64_t> total{0};
                std::atomic<uint32_t> live{0};
                Price price = 0;
                Side side = Side::BUY;
                bool in_map = false;
            };

            WindowBook(MatchRule rule, uint32_t owners) : rule_(rule), parts_(std::max(1u, owners)) {}

            uint32_t owners() const { return uint32_t(parts_.size()); }

            uint32_t owner(Price p, Side s) const {
                const uint64_t x = (uint64_t(p) << 1 | uint64_t(s)) * 0x9E3779B97F4A7C15ull;
                return uint32_t((x >> 32) % parts_.size());
            }

            void begin_stock(size_t events) { loc_.assign(events, Loc{}); }
            void end_stock() { loc_.clear(); loc_.shrink_to_fit(); }


            // Rest an order that does not cross
            void rest(const Event& e, uint32_t pos, uint32_t qty) {
                Level* L = level_for(e.side, e.price);
                L->slots.push_back({e.order_id, e.ts_ns, pos, qty});
                L->total.fetch_add(qty, std::memory_order_relaxed);
                L->live.fetch_add(1, std::memory_order_relaxed);
                loc_[pos] = {L, uint32_t(L->slots.size() - 1)};
            }

            // Remove up to qty shares
            Level* reduce(uint32_t target, uint32_t qty) {
                Loc& l = loc_[target];
                if (!l.level) return nullptr;
                Level* L = l.level;
                Slot& s = L->slots[l.slot];
                const uint32_t q = std::min(qty, s.qty);
                s.qty -= q;
                L->total.fetch_sub(q, std::memory_order_relaxed);
                if (s.qty != 0) return nullptr;
                l.level = nullptr;
                L->live.fetch_sub(1, std::memory_order_relaxed);
                return L;
            }

            // Skip leading tombstones and erase the level if empty
            void tidy(Level* L) {
                if (!L->in_map) return;
                while (L->head < L->slots.size() && L->slots[L->head].qty == 0) ++L->head;
                if (L->live.load(std::memory_order_relaxed) == 0) {
                    Part& part = parts_[owner(L->price, L->side)];
                    if (L->side == Side::BUY) part.bids.erase(L->price);
                    else part.asks.erase(L->price);
                    L->slots.clear();
                    L->head = 0;
                    L->in_map = false;
                    part.free.push_back(L);
                    return;
                }
                const size_t n = L->slots.size();
                if (n < 64 || (n - L->live.load(std::memory_order_relaxed)) * 2 < n) return;
                size_t w = 0;
                for (size_t r = L->head; r < n; ++r) {
                    if (L->slots[r].qty == 0) continue;
                    L->slots[w] = L->slots[r];
                    loc_[L->slots[w].pos].slot = uint32_t(w);
                    ++w;
                }
                L->slots.resize(w);
                L->head = 0;
            }

            // Limit order
            void submit(const Event& e, uint32_t pos, std::vector<Trade>& trades) {
                uint32_t qty = e.qty;
                while (qty > 0) {
                    Level* L = best_level(opposite(e.side));
                    if (!L) break;
                    if (e.side == Side::BUY ? L->price > e.price : L->price < e.price) break;
                    fill(*L, e, qty, trades);
                    tidy(L);
                }
                if (qty > 0) rest(e, pos, qty);
            }

            bool best(Side side, Price& price) const {
                const Level* L = best_level(side);
                if (!L) return false;
                price = L->price;
                return true;
            }

            uint64_t total_at(Side side, Price price) const {
                const Part& part = parts_[owner(price, side)];
                if (side == Side::BUY) {
                    auto it = part.bids.find(price);
                    return it == part.bids.end() ? 0 : it->second->total.load(std::memory_order_relaxed);
                }
                auto it = part.asks.find(price);
                return it == part.asks.end() ? 0 : it->second->total.load(std::memory_order_relaxed);
            }

            // Price levels
            std::vector<Price> prices(Side side) const {
                std::vector<Price> out;
                for (const Part& part : parts_) {
                    if (side == Side::BUY) {
                        for (const auto& [p, L] : part.bids) if (L->live.load(std::memory_order_relaxed)) out.push_back(p);
                    } else {
                        for (const auto& [p, L] : part.asks) if (L->live.load(std::memory_order_relaxed)) out.push_back(p);
                    }
                }
                if (side == Side::BUY) std::sort(out.begin(), out.end(), std::greater<Price>());
                else std::sort(out.begin(), out.end());
                return out;
            }

        private:
            struct Loc {
                Level* level = nullptr;
                uint32_t slot = 0;
            };

            struct Part {
                std::map<Price, Level*, std::greater<Price>> bids;
                std::map<Price, Level*> asks;
                std::vector<std::unique_ptr<Level>> pool;
                std::vector<Level*> free;
            };

            Level* level_for(Side side, Price price) {
                Part& part = parts_[owner(price, side)];
                Level*& slot = side == Side::BUY ? part.bids[price] : part.asks[price];
                if (slot) return slot;
                Level* L;
                if (!part.free.empty()) {
                    L = part.free.back();
                    part.free.pop_back();
                } else {
                    part.pool.push_back(std::make_unique<Level>());
                    L = part.pool.back().get();
                }
                L->price = price;
                L->side = side;
                L->head = 0;
                L->total.store(0, std::memory_order_relaxed);
                L->live.store(0, std::memory_order_relaxed);
                L->in_map = true;
                slot = L;
                return L;
            }

            // Best level
            Level* best_level(Side side) const {
                Level* best = nullptr;
                for (const Part& part : parts_) {
                    Level* cand = nullptr;
                    if (side == Side::BUY) {
                        for (const auto& [p, L] : part.bids) if (L->live.load(std::memory_order_relaxed)) { cand = L; break; }
                    } else {
                        for (const auto& [p, L] : part.asks) if (L->live.load(std::memory_order_relaxed)) { cand = L; break; }
                    }
                    if (cand && (!best || (side == Side::BUY ? cand->price > best->price : cand->price < best->price))) best = cand;
                }
                return best;
            }

            static bool pro_rata_first(const Slot& a, const Slot& b) {
                if (a.qty != b.qty) return a.qty > b.qty;
                return a.ts != b.ts ? a.ts < b.ts : a.pos < b.pos;
            }

            void kill(Level& L, Slot& s) {
                loc_[s.pos].level = nullptr;
                L.live.fetch_sub(1, std::memory_order_relaxed);
            }

            void fill(Level& L, const Event& in, uint32_t& qty, std::vector<Trade>& trades) {
                const uint64_t total = L.total.load(std::memory_order_relaxed);
                if (rule_ == MatchRule::PRICE_TIME) {
                    for (size_t i = L.head; qty > 0 && i < L.slots.size(); ++i) {
                        Slot& s = L.slots[i];
                        if (s.qty == 0) continue;
                        const uint32_t f = std::min(qty, s.qty);
                        trade(in, s.id, L.price, f, trades);
                        qty -= f;
                        s.qty -= f;
                        L.total.fetch_sub(f, std::memory_order_relaxed);
                        if (s.qty == 0) kill(L, s);
                    }
                    return;
                }
                order_.clear();
                for (size_t i = L.head; i < L.slots.size(); ++i) if (L.slots[i].qty) order_.push_back(uint32_t(i));
                std::sort(order_.begin(), order_.end(),
                          [&](uint32_t a, uint32_t b) { return pro_rata_first(L.slots[a], L.slots[b]); });
                if (qty >= total) {
                    for (uint32_t i : order_) {
                        Slot& s = L.slots[i];
                        trade(in, s.id, L.price, s.qty, trades);
                        qty -= s.qty;
                        L.total.fetch_sub(s.qty, std::memory_order_relaxed);
                        s.qty = 0;
                        kill(L, s);
                    }
                    return;
                }
                fill_.clear();
                uint64_t allocated = 0;
                for (uint32_t i : order_) {
                    fill_.push_back(uint32_t(uint64_t(qty) * L.slots[i].qty / total));
                    allocated += fill_.back();
                }
                for (uint64_t k = 0; k < qty - allocated; ++k) ++fill_[k];
                for (size_t k = 0; k < order_.size(); ++k) {
                    if (fill_[k] == 0) continue;
                    Slot& s = L.slots[order_[k]];
                    trade(in, s.id, L.price, fill_[k], trades);
                    s.qty -= fill_[k];
                    if (s.qty == 0) kill(L, s);
                }
                L.total.fetch_sub(qty, std::memory_order_relaxed);
                qty = 0;
            }

            static void trade(const Event& in, uint64_t resting, Price price, uint32_t q, std::vector<Trade>& out) {
                if (in.side == Side::BUY) out.push_back({in.order_id, resting, price, q, in.stock, Side::BUY});
                else out.push_back({resting, in.order_id, price, q, in.stock, Side::SELL});
            }

            MatchRule rule_;
            std::vector<Part> parts_;
            std::vector<Loc> loc_;
            std::vector<uint32_t> order_;
            std::vector<uint32_t> fill_;
    };

    class WindowedEngine {
        public:
            struct Profile {
                double partition_s = 0, big_s = 0, small_s = 0, merge_s = 0;
                double build_s = 0, inline_s = 0, parallel_s = 0, barrier_s = 0;
                uint64_t windows = 0, parallel_windows = 0, parallel_events = 0, barriers = 0;
                uint64_t big_stocks = 0, fallback_stocks = 0;
            };

            WindowedEngine(MatchRule rule, WindowMode mode, bool pin = false, size_t big_events = size_t(1) << 17,
                           size_t min_parallel = 64)
                : rule_(rule), mode_(mode), pin_(pin), big_events_(big_events), min_parallel_(min_parallel),
                  index_of_(kStocks, -1) {}

            void run(const std::vector<Event>& events, int threads, std::vector<Trade>& trades) {
                using Clock = std::chrono::steady_clock;
                auto secs = [](Clock::time_point a) { return std::chrono::duration<double>(Clock::now() - a).count(); };
                profile_ = {};
                detail::SpinPool pool(threads, pin_);
                const size_t T = size_t(pool.size());

                auto t0 = Clock::now();
                partition(events, pool);
                profile_.partition_s = secs(t0);

                // Books and trade buffers
                std::vector<size_t> order(active_.size());
                for (size_t k = 0; k < order.size(); ++k) order[k] = k;
                std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return count(a) > count(b); });
                books_.clear();
                fallback_.clear();
                books_.resize(active_.size());
                fallback_.resize(active_.size());
                trades_.assign(active_.size(), {});
                std::fill(index_of_.begin(), index_of_.end(), -1);
                for (size_t k = 0; k < active_.size(); ++k) index_of_[active_[k]] = int32_t(k);

                // Busy stocks
                t0 = Clock::now();
                size_t next = 0;
                if (T > 1) {
                    for (; next < order.size() && count(order[next]) >= big_events_; ++next) {
                        process_team(order[next], pool);
                        ++profile_.big_stocks;
                    }
                }
                profile_.big_s = secs(t0);

                // Remaining stocks
                t0 = Clock::now();
                std::atomic<size_t> cursor{next};
                std::vector<Profile> local(T);
                pool.run([&](int tid) {
                    for (size_t i; (i = cursor.fetch_add(1, std::memory_order_relaxed)) < order.size();) {
                        process_alone(order[i], local[size_t(tid)]);
                    }
                });
                for (const Profile& p : local) {
                    profile_.windows += p.windows;
                    profile_.barriers += p.barriers;
                    profile_.fallback_stocks += p.fallback_stocks;
                }
                profile_.small_s = secs(t0);

                // Merge per-stock trades
                t0 = Clock::now();
                std::vector<size_t> at(trades_.size());
                size_t total = trades.size();
                for (size_t k = 0; k < trades_.size(); ++k) { at[k] = total; total += trades_[k].size(); }
                trades.resize(total);
                std::atomic<size_t> mk{0};
                pool.run([&](int) {
                    for (size_t k; (k = mk.fetch_add(1, std::memory_order_relaxed)) < trades_.size();) {
                        std::copy(trades_[k].begin(), trades_[k].end(), trades.begin() + long(at[k]));
                    }
                });
                profile_.merge_s = secs(t0);
            }

            // Final book of one stock
            const WindowBook* book(uint16_t stock) const {
                const int32_t k = index_of_[stock];
                return k < 0 ? nullptr : books_[size_t(k)].get();
            }
            const ArrayOrderBook* fallback_book(uint16_t stock) const {
                const int32_t k = index_of_[stock];
                return k < 0 ? nullptr : fallback_[size_t(k)].get();
            }

            const Profile& profile() const { return profile_; }

        private:
            static constexpr size_t kStocks = 65536;

            size_t count(size_t k) const { return offset_[active_[k] + 1] - offset_[active_[k]]; }

            // Parallel counting sort by stock, keeping arrival order
            void partition(const std::vector<Event>& events, detail::SpinPool& pool) {
                const size_t n = events.size(), T = size_t(pool.size());
                std::vector<uint32_t> hist(T * kStocks, 0);
                pool.run([&](int t) {
                    auto [lo, hi] = detail::share(n, T, size_t(t));
                    uint32_t* h = hist.data() + size_t(t) * kStocks;
                    for (size_t i = lo; i < hi; ++i) ++h[events[i].stock];
                });
                offset_.assign(kStocks + 1, 0);
                active_.clear();
                size_t cur = 0;
                for (size_t s = 0; s < kStocks; ++s) {
                    offset_[s] = cur;
                    for (size_t t = 0; t < T; ++t) {
                        const uint32_t c = hist[t * kStocks + s];
                        hist[t * kStocks + s] = uint32_t(cur);
                        cur += c;
                    }
                    if (cur > offset_[s]) active_.push_back(uint16_t(s));
                }
                offset_[kStocks] = cur;
                n_events_ = n;
                sorted_.reset(static_cast<Event*>(std::malloc(std::max<size_t>(n, 1) * sizeof(Event))));

                if (!sorted_) throw std::bad_alloc();

                pos_of_ = std::make_unique_for_overwrite<uint32_t[]>(std::max<size_t>(n, 1));
                pool.run([&](int t) {
                    auto [lo, hi] = detail::share(n, T, size_t(t));
                    uint32_t* h = hist.data() + size_t(t) * kStocks;
                    for (size_t i = lo; i < hi; ++i) {
                        const uint32_t p = h[events[i].stock]++;
                        sorted_[p] = events[i];
                        pos_of_[i] = p;
                    }
                });
            }

            // Stock-local target position for every cancel/delete
            bool resolve_targets(size_t o, size_t n, std::vector<uint32_t>& tgt) const {
                tgt.assign(n, 0);
                for (size_t p = 0; p < n; ++p) {
                    const Event& e = sorted_[o + p];
                    if (detail::creates(e)) continue;
                    if (e.ref == 0 || e.ref > n_events_) return false;
                    const size_t g = pos_of_[e.ref - 1];
                    if (g < o || g >= o + p) return false;
                    const Event& c = sorted_[g];
                    if (!detail::creates(c) || c.order_id != e.order_id || c.side != e.side || c.price != e.price) return false;
                    tgt[p] = uint32_t(g - o);
                }
                return true;
            }

            void run_fallback(size_t k) {
                const size_t o = offset_[active_[k]], n = count(k);
                fallback_[k] = std::make_unique<ArrayOrderBook>(rule_);
                ArrayOrderBook& b = *fallback_[k];
                for (size_t p = 0; p < n; ++p) {
                    const Event& e = sorted_[o + p];
                    switch (e.type) {
                        case EventType::ADD:
                        case EventType::INCOMING: b.submit(e, trades_[k]); break;
                        case EventType::CANCEL: b.reduce(e.order_id, e.qty); break;
                        case EventType::DELETE: b.reduce(e.order_id, UINT32_MAX); break;
                    }
                }
            }

            // One event in arrival order, single thread
            static void apply_one(WindowBook& b, const Event& e, uint32_t p, uint32_t target, std::vector<Trade>& out) {
                if (detail::creates(e)) {
                    b.submit(e, p, out);
                } else if (WindowBook::Level* L = b.reduce(target, e.type == EventType::DELETE ? UINT32_MAX : e.qty)) {
                    b.tidy(L);
                }
            }

            // A small stock, whole on one thread
            void process_alone(size_t k, Profile& prof) {
                const size_t o = offset_[active_[k]], n = count(k);
                std::vector<uint32_t> tgt;
                if (!resolve_targets(o, n, tgt)) { run_fallback(k); ++prof.fallback_stocks; return; }
                books_[k] = std::make_unique<WindowBook>(rule_, 1);
                WindowBook& b = *books_[k];
                b.begin_stock(n);
                for (size_t p = 0; p < n; ++p) apply_one(b, sorted_[o + p], uint32_t(p), tgt[p], trades_[k]);
                b.end_stock();
            }

            // A busy stock with the whole team, window by window
            void process_team(size_t k, detail::SpinPool& pool) {
                using Clock = std::chrono::steady_clock;
                const size_t o = offset_[active_[k]], n = count(k), T = size_t(pool.size());
                std::vector<uint32_t> tgt;
                if (!resolve_targets(o, n, tgt)) { run_fallback(k); ++profile_.fallback_stocks; return; }
                books_[k] = std::make_unique<WindowBook>(rule_, uint32_t(T));
                WindowBook& b = *books_[k];
                b.begin_stock(n);
                std::vector<Trade>& out = trades_[k];
                const Event* ev = sorted_.get() + o;
                const auto qty_of = [](const Event& e) { return e.type == EventType::DELETE ? UINT32_MAX : e.qty; };

                std::vector<std::vector<uint32_t>> first(T), second(T);
                std::vector<std::vector<WindowBook::Level*>> dirty(T);

                size_t p = 0;
                while (p < n) {
                    // Build the window
                    const auto tb = Clock::now();
                    Price bid = 0, ask = 0;
                    bool has_bid = b.best(Side::BUY, bid), has_ask = b.best(Side::SELL, ask);
                    for (auto& v : first) v.clear();
                    for (auto& v : second) v.clear();
                    size_t q = p;
                    bool any_cancel = false;
                    for (; q < n; ++q) {
                        const Event& e = ev[q];
                        if (detail::creates(e)) {
                            if (e.side == Side::BUY ? has_ask && e.price >= ask : has_bid && e.price <= bid) break;
                            first[b.owner(e.price, e.side)].push_back(uint32_t(q));
                            if (e.side == Side::BUY) { bid = has_bid ? std::max(bid, e.price) : e.price; has_bid = true; }
                            else { ask = has_ask ? std::min(ask, e.price) : e.price; has_ask = true; }
                        } else if (mode_ == WindowMode::OWNER) {
                            first[b.owner(e.price, e.side)].push_back(uint32_t(q));
                        } else {
                            second[tgt[q] % T].push_back(uint32_t(q));
                            any_cancel = true;
                        }
                    }
                    profile_.build_s += std::chrono::duration<double>(Clock::now() - tb).count();

                    const size_t w = q - p;
                    const auto tw = Clock::now();
                    const bool parallel = w >= min_parallel_;
                    if (w > 0) {
                        ++profile_.windows;
                        if (! parallel) {
                            for (size_t i = p; i < q; ++i) apply_one(b, ev[i], uint32_t(i), tgt[i], out);
                        } else {
                            ++profile_.parallel_windows;
                            profile_.parallel_events += w;
                            // Phase A - every event in first[t] lives at a level owned by thread t
                            pool.run([&](int t) {
                                for (uint32_t i : first[size_t(t)]) {
                                    const Event& e = ev[i];
                                    if (detail::creates(e)) b.rest(e, i, e.qty);
                                    else if (WindowBook::Level* L = b.reduce(tgt[i], qty_of(e))) b.tidy(L);
                                }
                            });
                            // Phase B - cancels by order where emptied levels are tidied afterwards on this thread
                            if (any_cancel) {
                                pool.run([&](int t) {
                                    for (uint32_t i : second[size_t(t)]) {
                                        if (WindowBook::Level* L = b.reduce(tgt[i], qty_of(ev[i]))) dirty[size_t(t)].push_back(L);
                                    }
                                });
                                for (auto& d : dirty) {
                                    for (WindowBook::Level* L : d) b.tidy(L);
                                    d.clear();
                                }
                            }
                        }
                    }
                    const auto tx = Clock::now();
                    (parallel ? profile_.parallel_s : profile_.inline_s) += std::chrono::duration<double>(tx - tw).count();
                    if (q < n) {  // the crossing event
                        b.submit(ev[q], uint32_t(q), out);
                        ++profile_.barriers;
                        ++q;
                        profile_.barrier_s += std::chrono::duration<double>(Clock::now() - tx).count();
                    }
                    p = q;
                }
                b.end_stock();
            }

            MatchRule rule_;
            WindowMode mode_;
            bool pin_;
            size_t big_events_, min_parallel_;
            Profile profile_;
            std::unique_ptr<Event[], detail::FreeDeleter> sorted_;
            std::unique_ptr<uint32_t[]> pos_of_;
            size_t n_events_ = 0;
            std::vector<size_t> offset_;
            std::vector<uint16_t> active_;
            std::vector<int32_t> index_of_;
            std::vector<std::unique_ptr<WindowBook>> books_;
            std::vector<std::unique_ptr<ArrayOrderBook>> fallback_;
            std::vector<std::vector<Trade>> trades_;
    };
}