#pragma once

#include "event.hpp"
#include "parallel/parallel-for.hpp"
#include "sequential/sequential-engine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <unordered_set>
#include <vector>

namespace ob {
    class WithinStockEngine {
        public:
            struct Profile {
                double partition_s = 0, filter_s = 0, match_s = 0, merge_s = 0;
                double critical_stock_s = 0; // longest single-stock match
                double kept_pct = 100; // events left on the sequential path
                int revived = 0; // skipped orders that crossed on arrival and were matched after all
            };

            explicit WithinStockEngine(MatchRule rule) : rule_(rule), index_of_(kStocks, -1) {}

            void run(const std::vector<Event>& events, int threads, std::vector<Trade>& trades) {
                const size_t t = size_t(std::max(1, threads));
                profile_ = {};
                time(profile_.partition_s, [&] { partition(events, t); });
                time(profile_.filter_s, [&] { filter(t); });
                time(profile_.match_s, [&] { match(t); });
                time(profile_.merge_s, [&] { merge(t, trades); });
            }

            const OrderBook* book(uint16_t stock) const {
                return index_of_[stock] < 0 ? nullptr : &books_[index_of_[stock]];
            }

            const Profile& profile() const { return profile_; }

        private:
            static constexpr size_t kStocks = 65536;
            static constexpr size_t kNone = SIZE_MAX;
            static constexpr size_t kBlock = 64;
            static constexpr size_t kScanCap = 1 << 16;

            template <class F>
            static void time(double& out, F f) {
                const auto t0 = std::chrono::steady_clock::now();
                f();
                out = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            }

            static bool creates(const Event& e) {
                return e.type == EventType::ADD || e.type == EventType::INCOMING;
            }

            // Parallel counting sort by stock, keeping arrival order within each stock
            void partition(const std::vector<Event>& events, size_t threads) {
                const size_t n = events.size();
                std::vector<uint32_t> hist(threads * kStocks, 0);
                parallel_for(threads, [&](size_t t) {
                    auto [lo, hi] = chunk(n, threads, t);
                    for (size_t i = lo; i < hi; ++i) ++hist[t * kStocks + events[i].stock];
                });

                offset_.assign(kStocks + 1, 0);
                active_.clear();
                size_t cur = 0;
                for (size_t s = 0; s < kStocks; ++s) {
                    offset_[s] = cur;
                    for (size_t t = 0; t < threads; ++t) {
                        const uint32_t c = hist[t * kStocks + s];
                        hist[t * kStocks + s] = uint32_t(cur);
                        cur += c;
                    }
                    if (cur > offset_[s]) active_.push_back(uint16_t(s));
                }
                offset_[kStocks] = cur;

                sorted_.resize(n);
                pos_of_.resize(n);
                parallel_for(threads, [&](size_t t) {
                    auto [lo, hi] = chunk(n, threads, t);
                    for (size_t i = lo; i < hi; ++i) {
                        const uint32_t p = hist[t * kStocks + events[i].stock]++;
                        sorted_[p] = events[i];
                        pos_of_[i] = p;
                    }
                });
            }

            // Position of the order a cancel/delete refers to, or kNone if the ref is missing or
            // doesn't point at an earlier create of the same order. Bad refs only cost filtering
            size_t target(size_t p) const {
                const Event& e = sorted_[p];
                if (e.ref == 0 || e.ref > pos_of_.size()) return kNone;
                const size_t a = pos_of_[e.ref - 1];
                const Event& o = sorted_[a];
                if (!creates(o) || o.order_id != e.order_id || o.stock != e.stock || a >= p) return kNone;
                return a;
            }

            // Could any opposite create in (a, d) trade against the order at a?
            bool reaches(size_t a, size_t d) const {
                const Event& o = sorted_[a];
                const bool buy = o.side == Side::BUY;
                auto hit = [&](const Event& e) {
                    return creates(e) && e.side != o.side && (buy ? e.price <= o.price : e.price >= o.price);
                };
                auto scan = [&](size_t lo, size_t hi) {
                    for (size_t i = lo; i < hi; ++i) if (hit(sorted_[i])) return true;
                    return false;
                };

                size_t i = a + 1;
                const size_t first_block = std::min(d, (i + kBlock - 1) / kBlock * kBlock);
                if (scan(i, first_block)) return true;
                for (i = first_block; i + kBlock <= d; i += kBlock) {
                    const size_t b = i / kBlock;
                    if ((buy ? min_sell_[b] <= o.price : max_buy_[b] >= o.price) && scan(i, i + kBlock)) return true;
                }
                return scan(i, d);
            }

            // Mark orders that can never trade (and their cancels/deletes) so matching skips them.
            // Exact if the order is deleted at d and no opposite create in (a, d) reaches its
            // price. Whether it crosses on arrival depends on the book, so that part is checked in match()
            void filter(size_t threads) {
                const size_t n = sorted_.size();
                const size_t blocks = (n + kBlock - 1) / kBlock;
                min_sell_.assign(blocks, UINT32_MAX);
                max_buy_.assign(blocks, 0);
                inert_.reset(new std::atomic<uint8_t>[n]);

                parallel_for(threads, [&](size_t t) {
                    auto [lo, hi] = chunk(blocks, threads, t);
                    for (size_t b = lo; b < hi; ++b) {
                        for (size_t i = b * kBlock; i < std::min(n, (b + 1) * kBlock); ++i) {
                            const Event& e = sorted_[i];
                            inert_[i].store(0, std::memory_order_relaxed);
                            if (!creates(e)) continue;
                            if (e.side == Side::SELL) min_sell_[b] = std::min(min_sell_[b], e.price);
                            else max_buy_[b] = std::max(max_buy_[b], e.price);
                        }
                    }
                });

                parallel_for(threads, [&](size_t t) {
                    auto [lo, hi] = chunk(n, threads, t);
                    for (size_t d = lo; d < hi; ++d) {
                        if (sorted_[d].type != EventType::DELETE) continue;
                        const size_t a = target(d);
                        if (a == kNone || sorted_[a].type != EventType::ADD || d - a > kScanCap || reaches(a, d)) continue;
                        inert_[a].store(1, std::memory_order_relaxed);
                        inert_[d].store(1, std::memory_order_relaxed);
                    }
                });

                std::vector<size_t> skipped(threads, 0);
                parallel_for(threads, [&](size_t t) {
                    auto [lo, hi] = chunk(n, threads, t);
                    for (size_t c = lo; c < hi; ++c) {
                        if (sorted_[c].type == EventType::CANCEL) {
                            const size_t a = target(c);
                            if (a != kNone && inert_[a].load(std::memory_order_relaxed)) inert_[c].store(1, std::memory_order_relaxed);
                        }
                        skipped[t] += inert_[c].load(std::memory_order_relaxed);
                    }
                });

                size_t total = 0;
                for (size_t s : skipped) total += s;
                profile_.kept_pct = n ? 100.0 * double(n - total) / double(n) : 100;
            }

            static void apply(OrderBook& book, const Event& e, std::vector<Trade>& out) {
                switch (e.type) {
                    case EventType::ADD:
                    case EventType::INCOMING: book.submit(e, out); break;
                    case EventType::CANCEL: book.reduce(e.order_id, e.qty); break;
                    case EventType::DELETE: book.reduce(e.order_id, UINT32_MAX); break;
                }
            }

            static bool crosses(const OrderBook& book, const Event& e) {
                Price p;
                if (e.side == Side::BUY) return book.best(Side::SELL, p) && p <= e.price;
                return book.best(Side::BUY, p) && p >= e.price;
            }

            // Sequential per stock, stocks in parallel (largest first)
            void match(size_t threads) {
                std::fill(index_of_.begin(), index_of_.end(), -1);
                books_.assign(active_.size(), OrderBook(rule_));
                trades_.assign(active_.size(), {});
                for (size_t k = 0; k < active_.size(); ++k) index_of_[active_[k]] = int32_t(k);

                std::vector<size_t> order(active_.size());
                for (size_t k = 0; k < order.size(); ++k) order[k] = k;
                std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return events_in(a) > events_in(b); });

                std::atomic<size_t> next{0};
                std::atomic<int> revived{0};
                std::vector<double> longest(threads, 0);
                parallel_for(threads, [&](size_t t) {
                    for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < order.size();) {
                        double secs;
                        time(secs, [&] { revived += match_stock(order[i]); });
                        longest[t] = std::max(longest[t], secs);
                    }
                });
                profile_.revived = revived.load();
                profile_.critical_stock_s = *std::max_element(longest.begin(), longest.end());
            }

            size_t events_in(size_t k) const {
                return offset_[active_[k] + 1] - offset_[active_[k]];
            }

            // Returns how many skipped orders had to be revived
            int match_stock(size_t k) {
                OrderBook& book = books_[k];
                std::vector<Trade>& out = trades_[k];
                std::unordered_set<size_t> revived;
                const uint16_t s = active_[k];
                for (size_t p = offset_[s]; p < offset_[s + 1]; ++p) {
                    const Event& e = sorted_[p];
                    if (!inert_[p].load(std::memory_order_relaxed)) {
                        apply(book, e, out);
                    } else if (creates(e)) {
                        // Speculation check: a skipped add that crosses the book was guessed wrong. The book
                        // is exact up to here and no other skipped order can interact with it, so just match it now
                        if (crosses(book, e)) {
                            apply(book, e, out);
                            revived.insert(p);
                        }
                    } else if (!revived.empty() && revived.count(target(p))) {
                        apply(book, e, out);
                    }
                }
                return int(revived.size());
            }

            void merge(size_t threads, std::vector<Trade>& out) {
                std::vector<size_t> at(trades_.size());
                size_t total = out.size();
                for (size_t k = 0; k < trades_.size(); ++k) {
                    at[k] = total;
                    total += trades_[k].size();
                }
                out.resize(total);

                std::atomic<size_t> next{0};
                parallel_for(threads, [&](size_t) {
                    for (size_t k; (k = next.fetch_add(1, std::memory_order_relaxed)) < trades_.size();) {
                        std::copy(trades_[k].begin(), trades_[k].end(), out.begin() + at[k]);
                    }
                });
            }

            MatchRule rule_;
            Profile profile_;

            std::vector<Event> sorted_;
            std::vector<uint32_t> pos_of_; // input index -> position in sorted_
            std::vector<size_t> offset_; // stock s is sorted_[offset_[s], offset_[s+1])
            std::vector<uint16_t> active_;

            std::vector<Price> min_sell_, max_buy_; // per block of kBlock positions
            std::unique_ptr<std::atomic<uint8_t>[]> inert_;

            std::vector<OrderBook> books_;
            std::vector<std::vector<Trade>> trades_;
            std::vector<int32_t> index_of_; // stock -> index into books_
    };
}
