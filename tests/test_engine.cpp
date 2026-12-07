// Tests for the matching engine

#include "../engine.hpp"
#include "../sequential/array-book.hpp"

#include <cstdio>
#include <map>
#include <vector>
#include <random>

using namespace ob;
using Fills = std::map<uint64_t, uint32_t>; // resting order id -> shares filled

static int passed = 0, failed = 0;
static const char* label = "";
static void check(const char* name, bool ok) {
    if (ok) ++passed;
    else {
        ++failed;
        std::printf("FAIL [%s] %s\n", label, name);
    }
}

static Price P(double dollars) {
    return Price(dollars * 10000 + 0.5);
}

// Submit a limit order and return its trades
template <class Book>
static std::vector<Trade> sub(Book& b, uint64_t id, Side side, double px, uint32_t qty, uint64_t ts = 0) {
    std::vector<Trade> trades;
    b.submit({ts ? ts : id, id, P(px), qty, 0, EventType::ADD, side}, trades);
    return trades;
}

static Fills fills(const std::vector<Trade>& trades) {
    Fills f;
    for (const Trade& t : trades) {
        f[t.aggressor == Side::BUY ? t.sell_id : t.buy_id] += t.qty;
    }

    return f;
}

template <class Book>
static Book sell_level(MatchRule rule, std::vector<uint32_t> sizes, std::vector<uint64_t> ts) {
    Book b(rule);
    for (size_t i = 0; i < sizes.size(); ++i) {
        sub(b, i+1, Side::SELL, 100, sizes[i], ts[i]);
    }

    return b;
}

template <class Book>
static void run_all (const char* name) {
    label = name;
    const MatchRule PR = MatchRule::PRO_RATA, PT = MatchRule::PRICE_TIME;

    { Book b(PR); sub(b, 1, Side::BUY, 100, 10); sub(b, 2, Side::BUY, 102, 20); sub(b, 3, Side::BUY, 101, 30); sub(b, 4, Side::BUY, 101, 5), sub(b, 5, Side::SELL, 105, 10); sub(b, 6, Side::SELL, 103, 10);
      check("prices best first", b.prices(Side::BUY) == std::vector<Price>{P(102), P(101), P(100)} && b.prices(Side::SELL) == std::vector<Price>{P(103), P(105)});
      check("level totals", b.total_at(Side::BUY, P(101)) == 35 && b.total_at(Side::SELL, P(104)) == 0 && b.total_at(Side::SELL, P(101)) == 0); 
    }

    { Book b(PR); sub(b, 1, Side::SELL, 105, 50);
      check("non-crossing order rests", sub(b, 2, Side::BUY, 100, 50).empty() && b.total_at(Side::BUY, P(100)) == 50); 
    }

    { Book b(PR); sub(b, 1, Side::SELL, 100, 50); auto t = sub(b, 2, Side::BUY, 100, 50);
      check("simple full match", t.size() == 1 && t[0].buy_id == 2 && t[0].sell_id == 1 && t[0].qty == 50 && b.prices(Side::SELL).empty() && b.prices(Side::BUY).empty());
    }

    { Book b(PR); sub(b, 1, Side::SELL, 99, 10);
      check("trades at the resting price", sub(b, 2, Side::BUY, 101, 10)[0].price == P(99)); 
    }

    { Book b(PR); sub(b, 1, Side::SELL, 100, 30); sub(b, 2, Side::BUY, 100, 100);
      check("partial fill rests the remainder", b.total_at(Side::BUY, P(100)) == 70 && b.prices(Side::SELL).empty());
    }

    { auto b = sell_level<Book>(PR, {30, 20}, {1, 2});
      check("taking the whole level clears it", fills(sub(b, 3, Side::BUY, 100, 50)) == Fills{{1, 30}, {2, 20}} && b.prices(Side::SELL).empty()); 
    }

    { auto b = sell_level<Book>(PR, {60, 30, 10}, {1, 2, 3});
      check("pro rata, no remainder", fills(sub(b, 9, Side::BUY, 100, 50)) == Fills{{1, 30}, {2, 15}, {3, 5}} && b.total_at(Side::SELL, P(100)) == 50);
    }

    { auto b = sell_level<Book>(PR, {33, 33, 34}, {1, 2, 3});
      check("remainder to the largest", fills(sub(b, 9, Side::BUY, 100, 95)) == Fills{{1, 31}, {2, 31}, {3, 33}});
    }

    { auto b = sell_level<Book>(PR, {30, 30, 30}, {3, 1, 2});
      check("remainder tie goes to the earliest timestamp", fills(sub(b, 9, Side::BUY, 100, 85)) == Fills{{1, 28}, {2, 29}, {3, 28}});
    }

    { auto b = sell_level<Book>(PR, {58, 142}, {1, 2});
      check("exact integer floor (58/200 of 100 = 29)", fills(sub(b, 9, Side::BUY, 100, 100)) == Fills{{1, 29}, {2, 71}});
    }

    { auto b = sell_level<Book>(PR, {1, 1, 98}, {1, 2, 3}); auto t = sub(b, 9, Side::BUY, 100, 2);
      check("small orders can get zero, no 0-share trades", fills(t) == Fills{{3, 2}} && t.size() == 1);
    }

    { Book b(PR); sub(b, 1, Side::SELL, 98, 30); sub(b, 2, Side::SELL, 99, 40); sub(b, 3, Side::SELL, 100, 30);
      sub(b, 4, Side::SELL, 100, 20);
      check("sweep levels, then pro rata the last", fills(sub(b, 9, Side::BUY, 100, 100)) == Fills{{1, 30}, {2, 40}, {3, 18}, {4, 12}} && b.total_at(Side::SELL, P(100)) == 20 && b.prices(Side::BUY).empty());
    }

    { Book b(PR); sub(b, 1, Side::BUY, 100, 40); sub(b, 2, Side::BUY, 100, 60);
      check("sell aggressor hits bids", fills(sub(b, 9, Side::SELL, 99, 25)) == Fills{{1, 10}, {2, 15}} && b.total_at(Side::BUY, P(100)) == 75);
    }

    { const uint32_t big = 2147483647u; auto b = sell_level<Book>(PR, {big, big}, {1, 2});
      uint64_t traded = 0;
      for (const Trade& t : sub(b, 9, Side::BUY, 100, big)) traded += t.qty;
      check("large quantities do not overflow", traded == big && b.total_at(Side::SELL, P(100)) == big);
    }

    { auto b = sell_level<Book>(PT, {30, 20}, {1, 2});
      check("price-time fills oldest first", fills(sub(b, 9, Side::BUY, 100, 40)) == Fills{{1, 30}, {2, 10}});
    }

    { auto b = sell_level<Book>(PT, {30, 20}, {1, 2});
      b.reduce(1, 10); b.reduce(2, UINT32_MAX); b.reduce(777, 5);
      check("cancel, delete, unknown id ignored", b.total_at(Side::SELL, P(100)) == 20);
      b.reduce(1, UINT32_MAX);
      check("removing the last order clears the level", b.prices(Side::SELL).empty());
    }
}

// Verify that the array book matches the list book trade for trade and level for level
static void differential(MatchRule rule, const char* name) {
  label = name;
  std::mt19937_64 rng(rule == MatchRule::PRO_RATA ? 11 : 7);
  OrderBook a(rule);
  ArrayOrderBook b(rule);
  std::vector<Trade> ta, tb;
  std::vector<uint64_t> ids;
  bool same = true;

  for (uint64_t i = 1; i <= 300000 && same; ++i) {
        const unsigned r = unsigned(rng() % 100);
        if (r < 55 || ids.empty()) {
            const Side side = rng() % 2 ? Side::BUY : Side::SELL;
            const Price mid = 1000000, off = Price(100 * (rng() % 6));
            const bool cross = rng() % 10 == 0;
            const Price px = (side == Side::BUY) == cross ? mid + off : mid - off;
            const Event e{i, i, px, uint32_t(1 + rng() % (cross ? 3000 : 500)), 0, EventType::ADD, side};
            a.submit(e, ta);
            b.submit(e, tb);
            ids.push_back(i);
        } else {  // cancel part of or delete a random earlier order
            const size_t k = rng() % ids.size();
            const uint64_t id = ids[k];
            const uint32_t q = r < 80 ? uint32_t(1 + rng() % 200) : UINT32_MAX;
            a.reduce(id, q);
            b.reduce(id, q);
            if (q == UINT32_MAX) { ids[k] = ids.back(); ids.pop_back(); }
        }
        if (ta.size() != tb.size()) same = false;
    }
    for (size_t k = 0; same && k < ta.size(); ++k) {
        same = ta[k].buy_id == tb[k].buy_id && ta[k].sell_id == tb[k].sell_id && ta[k].price == tb[k].price &&
               ta[k].qty == tb[k].qty && ta[k].aggressor == tb[k].aggressor;
    }
    for (Side s : {Side::BUY, Side::SELL}) {
        if (a.prices(s) != b.prices(s)) same = false;
        for (Price p : a.prices(s)) if (a.total_at(s, p) != b.total_at(s, p)) same = false;
    }
    check("array book matches list book on 300k random operations", same && !ta.empty());
}

int main() {
  run_all<OrderBook>("list");
  run_all<ArrayOrderBook>("array");
  differential(MatchRule::PRICE_TIME, "price-time differential");
  differential(MatchRule::PRO_RATA, "pro-rata differential");
  std::printf("%d passed, %d failed\n", passed, failed);
  return failed ? 1 : 0;
}