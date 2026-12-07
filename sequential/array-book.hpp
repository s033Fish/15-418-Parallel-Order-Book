#pragma once

// This is an array-based order book. It has the same interface and results as the OrderBook in sequential-engine.hpp.
// Each price level keeps its orders in a contiguous array as opposed to a linked list.

#include "sequential-engine.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

namespace ob {
    class ArrayOrderBook {
        public:
            explicit ArrayOrderBook(MatchRule rule = MatchRule::PRICE_TIME) : rule_(rule) {}

            // Limit order
            void submit(const Event& e, std::vector<Trade>& trades) {
                uint32_t qty = e.qty;
                if (e.side == Side::BUY) match(asks_, e, qty, trades, [&](Price p) { return p <= e.price; });
                else match(bids_, e, qty, trades, [&](Price p) { return p >= e.price; });
                if (qty > 0) rest(e, qty);
            }

            // Remove up to qty shares from an order
            void reduce(uint64_t id, uint32_t qty) {
                auto found = index_.find(id);
                if (found == index_.end()) return;
                const Loc loc = found->second;
                if (loc.side == Side::BUY) reduce_at(bids_, loc, qty);
                else reduce_at(asks_, loc, qty);
            }

            uint64_t total_at(Side side, Price price) const {
                if (side == Side::BUY) {
                    auto it = bids_.find(price);
                    return it == bids_.end() ? 0 : it->second.total;
                }
                auto it = asks_.find(price);
                return it == asks_.end() ? 0 : it->second.total;
            }

            // Get the best price on one side
            bool best(Side side, Price& price) const {
                if (side == Side::BUY) {
                    if (bids_.empty()) return false;
                    price = bids_.begin()->first;
                    return true;
                }
                if (asks_.empty()) return false;
                price = asks_.begin()->first;
                return true;
            }

            // Price levels on one side
            std::vector<Price> prices(Side side) const {
                std::vector<Price> out;
                if (side == Side::BUY) for (const auto& [p, lvl] : bids_) out.push_back(p);
                else for (const auto& [p, lvl] : asks_) out.push_back(p);
                return out;
            }

        private:
            struct Slot {
                uint64_t id;
                uint64_t ts;
                uint64_t seq;
                uint32_t qty; // 0 for tombstone
            };

            struct Level {
                std::vector<Slot> slots;
                size_t head = 0; // every slot before head is a tombstone
                size_t live = 0; // slots with qty > 0
                uint64_t total = 0; // shares in live slots
            };

            // This is where the resting orders live
            struct Loc {
                Level* level;
                Side side;
                Price price;
                uint32_t slot;
            };

            static bool pro_rata_first(const Slot& a, const Slot& b) {
                if (a.qty != b.qty) return a.qty > b.qty;
                return a.ts != b.ts ? a.ts < b.ts : a.seq < b.seq;
            }

            template <class Book, class Crosses>
            void match(Book& book, const Event& in, uint32_t& qty, std::vector<Trade>& trades, Crosses crosses) {
                while (qty > 0 && !book.empty() && crosses(book.begin()->first)) {
                    auto it = book.begin();
                    Level& level = it->second;
                    if (rule_ == MatchRule::PRICE_TIME) fill_oldest_first(level, it->first, in, qty, trades);
                    else if (qty < level.total) fill_pro_rata(level, it->first, in, qty, trades);
                    else fill_whole_level(level, it->first, in, qty, trades);
                    if (level.live == 0) book.erase(it);
                    else compact_if_sparse(level);
                }
            }

            // Price-time walks the slots in arrival order
            void fill_oldest_first(Level& level, Price price, const Event& in, uint32_t& qty, std::vector<Trade>& trades) {
                for (size_t i = level.head; qty > 0 && i < level.slots.size(); ++i) {
                    Slot& s = level.slots[i];
                    if (s.qty == 0) continue;
                    const uint32_t f = std::min(qty, s.qty);
                    trade(in, s.id, price, f, trades);
                    qty -= f;
                    s.qty -= f;
                    level.total -= f;
                    if (s.qty == 0) retire(level, i);
                }
            }

            // Live slot indices in pro-rata priority order
            const std::vector<uint32_t>& by_priority(const Level& level) {
                order_.clear();
                for (size_t i = level.head; i < level.slots.size(); ++i) {
                    if (level.slots[i].qty) order_.push_back(uint32_t(i));
                }
                std::sort(order_.begin(), order_.end(), [&](uint32_t a, uint32_t b) {
                    return pro_rata_first(level.slots[a], level.slots[b]);
                });
                return order_;
            }

            // the incoming order takes the whole level
            void fill_whole_level(Level& level, Price price, const Event& in, uint32_t& qty, std::vector<Trade>& trades) {
                for (uint32_t i : by_priority(level)) {
                    Slot& s = level.slots[i];
                    trade(in, s.id, price, s.qty, trades);
                    qty -= s.qty;
                    level.total -= s.qty;
                    s.qty = 0;
                    retire(level, i);
                }
            }

            // each order gets floor(qty * size / total) and leftover shares go one each in priority order
            void fill_pro_rata(Level& level, Price price, const Event& in, uint32_t& qty, std::vector<Trade>& trades) {
                const std::vector<uint32_t>& order = by_priority(level);
                fill_.clear();
                uint64_t allocated = 0;
                for (uint32_t i : order) {
                    fill_.push_back(uint32_t(uint64_t(qty) * level.slots[i].qty / level.total));
                    allocated += fill_.back();
                }
                for (uint64_t k = 0; k < qty - allocated; ++k) ++fill_[k];
                for (size_t k = 0; k < order.size(); ++k) {
                    if (fill_[k] == 0) continue;
                    Slot& s = level.slots[order[k]];
                    trade(in, s.id, price, fill_[k], trades);
                    s.qty -= fill_[k];
                    if (s.qty == 0) retire(level, order[k]);
                }
                level.total -= qty;
                qty = 0;
            }

            void rest(const Event& e, uint32_t qty) {
                Level& level = e.side == Side::BUY ? bids_[e.price] : asks_[e.price];
                level.slots.push_back({e.order_id, e.ts_ns, seq_++, qty});
                ++level.live;
                level.total += qty;
                index_[e.order_id] = {&level, e.side, e.price, uint32_t(level.slots.size() - 1)};
            }

            template <class Book>
            void reduce_at(Book& book, const Loc& loc, uint32_t qty) {
                Level& level = *loc.level;
                Slot& s = level.slots[loc.slot];
                const uint32_t q = std::min(qty, s.qty);
                s.qty -= q;
                level.total -= q;
                if (s.qty != 0) return;
                retire(level, loc.slot);
                if (level.live == 0) book.erase(loc.price);
                else compact_if_sparse(level);
            }
 
            // Slot i just reached 0 shares so it becomes a tombstone
            void retire(Level& level, size_t i) {
                index_.erase(level.slots[i].id);
                --level.live;
                while (level.head < level.slots.size() && level.slots[level.head].qty == 0) ++level.head;
            }
 
            // Squeeze out tombstones once they are over half of a level
            void compact_if_sparse(Level& level) {
                const size_t n = level.slots.size();
                if (n < 64 || (n - level.live) * 2 < n) return;
                size_t w = 0;
                for (size_t r = level.head; r < n; ++r) {
                    if (level.slots[r].qty == 0) continue;
                    level.slots[w] = level.slots[r];
                    index_.find(level.slots[w].id)->second.slot = uint32_t(w);
                    ++w;
                }
                level.slots.resize(w);
                level.head = 0;
            }
 
            static void trade(const Event& in, uint64_t resting, Price price, uint32_t q, std::vector<Trade>& out) {
                if (in.side == Side::BUY) out.push_back({in.order_id, resting, price, q, in.stock, Side::BUY});
                else out.push_back({resting, in.order_id, price, q, in.stock, Side::SELL});
            }
 
            MatchRule rule_;
            std::map<Price, Level, std::greater<Price>> bids_;
            std::map<Price, Level> asks_;
            std::unordered_map<uint64_t, Loc> index_; // order id -> where it rests
            uint64_t seq_ = 0;
            std::vector<uint32_t> order_;
            std::vector<uint32_t> fill_;
    };
 
    // One array-based book per stock locate code
    class ArrayEngine {
        public:
            explicit ArrayEngine(MatchRule rule) : books_(65536, ArrayOrderBook(rule)) {}
 
            void apply(const Event& e, std::vector<Trade>& trades) {
                ArrayOrderBook& book = books_[e.stock];
                switch (e.type) {
                    case EventType::ADD:
                    case EventType::INCOMING: book.submit(e, trades); break;
                    case EventType::CANCEL: book.reduce(e.order_id, e.qty); break;
                    case EventType::DELETE: book.reduce(e.order_id, UINT32_MAX); break;
                }
            }
 
            ArrayOrderBook& book(uint16_t stock) { return books_[stock]; }
 
        private:
            std::vector<ArrayOrderBook> books_;
    };
}