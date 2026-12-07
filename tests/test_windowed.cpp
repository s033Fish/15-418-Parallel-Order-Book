// Stress test the windowed engine

#include "parallel/windowed-engine.hpp"
#include "sequential/sequential-engine.hpp"
#include "tests/checker/event_gen.hpp"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace ob;

static int passed = 0, failed = 0;
static void expect(const std::string& name, bool ok) {
    if (ok) ++passed;
    else { ++failed; std::printf("FAIL %s\n", name.c_str()); }
}

static bool same(const Trade& a, const Trade& b) {
    return a.buy_id == b.buy_id && a.sell_id == b.sell_id && a.price == b.price && a.qty == b.qty &&
           a.stock == b.stock && a.aggressor == b.aggressor;
}

static std::map<uint16_t, std::vector<Trade>> by_stock(const std::vector<Trade>& v) {
    std::map<uint16_t, std::vector<Trade>> m;
    for (const Trade& t : v) m[t.stock].push_back(t);
    return m;
}

template <class A, class B>
static bool same_book(const A& a, const B& b) {
    for (Side s : {Side::BUY, Side::SELL}) {
        if (a.prices(s) != b.prices(s)) return false;
        for (Price p : a.prices(s)) if (a.total_at(s, p) != b.total_at(s, p)) return false;
    }
    return true;
}

static void run_case(const std::vector<Event>& events, MatchRule rule, WindowMode mode, int threads,
                     size_t big_events, size_t min_parallel, const std::string& label) {
    Engine ref(rule);
    std::vector<Trade> want;
    for (const Event& e : events) ref.apply(e, want);

    WindowedEngine eng(rule, mode, false, big_events, min_parallel);
    std::vector<Trade> got;
    eng.run(events, threads, got);

    bool ok = want.size() == got.size();
    const auto a = by_stock(want), b = by_stock(got);
    ok = ok && a.size() == b.size();
    for (const auto& [s, v] : a) {
        auto it = b.find(s);
        if (it == b.end() || it->second.size() != v.size()) { ok = false; break; }
        for (size_t i = 0; ok && i < v.size(); ++i) ok = same(v[i], it->second[i]);
    }
    std::vector<bool> seen(65536, false);
    for (const Event& e : events) {
        if (seen[e.stock]) continue;
        seen[e.stock] = true;
        const WindowBook* wb = eng.book(e.stock);
        const ArrayOrderBook* fb = eng.fallback_book(e.stock);
        if (wb) ok = ok && same_book(ref.book(e.stock), *wb);
        else if (fb) ok = ok && same_book(ref.book(e.stock), *fb);
        else ok = false;
    }
    expect(label, ok && !want.empty());
}

int main() {
    ob::check::GenConfig cfg;
    cfg.events = 150000;
    cfg.stocks = 8;
    cfg.seed = 5;
    const std::vector<Event> events = ob::check::generate_events(cfg);

    // Same stream without refs: every stock must take the exact fallback path
    std::vector<Event> no_refs = events;
    for (Event& e : no_refs) e.ref = 0;

    for (MatchRule rule : {MatchRule::PRICE_TIME, MatchRule::PRO_RATA}) {
        const std::string r = rule == MatchRule::PRICE_TIME ? "price-time" : "pro-rata";
        for (WindowMode mode : {WindowMode::OWNER, WindowMode::SPLIT}) {
            const std::string m = mode == WindowMode::OWNER ? "owner" : "split";
            for (int t : {1, 2, 3, 4}) {
                const std::string base = r + " " + m + " " + std::to_string(t) + "thr";
                run_case(events, rule, mode, t, 0, 1, base + " all-team, every window parallel");
                run_case(events, rule, mode, t, 0, 64, base + " all-team, small windows inline");
                run_case(events, rule, mode, t, size_t(1) << 40, 64, base + " every stock on one thread");
            }
            run_case(no_refs, rule, mode, 4, 0, 1, r + " " + m + " no refs -> fallback");
        }
    }
    std::printf("%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
