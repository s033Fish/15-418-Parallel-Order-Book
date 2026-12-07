// analyze_parallelism was used to analyze how much exact within-stock parallelism the order flow allows
//
//   analyze_parallelism EVENTS.bin [price-time|pro-rata] [--top K] [--limit N]
//                       [--sync-us C] [--csv FILE] [--verify]
//
// Within one stock, a "crossing" event is an order whose price reaches the opposite best at the start of the window,
// or any opposite add earlier in the window. 
// 
// A crossing events is a barrier since they run alone. The events between two barriers form
// a window. They never trade, so they only touch their own price level, and the window can run
// in parallel with one thread per level as long as events on the same level keep their order.

#include "../event.hpp"
#include "../event_file.hpp"
#include "../sequential/sequential-engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace ob;

namespace {

constexpr int kThreadCounts[] = {2, 4, 8, 16, 32, 64, 128};

struct StockResult {
    uint16_t stock = 0;
    uint64_t events = 0, barriers = 0, level_sum = 0;
    double ns_per_event = 0;
    std::vector<uint32_t> sizes; // events per window
    std::vector<uint32_t> longest[3]; // longest same-level chain per window, per model
    uint64_t spans[3] = {0, 0, 0};
    bool verified = true;

    double t1() const { return double(events) * ns_per_event; }
    double work_over_span(int m) const { return double(events) / double(spans[m]); }
    // Predicted time on p threads under model m, in ns
    double tp(int p, double sync_ns, int m = 0) const {
        double t = double(barriers) * ns_per_event;
        for (size_t k = 0; k < sizes.size(); ++k) {
            const double steps = std::max<double>((sizes[k] + p - 1) / p, longest[m][k]);
            t += steps * ns_per_event + sync_ns;
        }
        return t;
    }
    double mean_window() const { return sizes.empty() ? 0 : double(events - barriers) / double(sizes.size()); }
    double mean_levels() const { return sizes.empty() ? 0 : double(level_sum) / double(sizes.size()); }
    uint32_t window_pct(double q) const {
        if (sizes.empty()) return 0;
        std::vector<uint32_t> s = sizes;
        const size_t k = std::min(s.size() - 1, size_t(q * double(s.size())));
        std::nth_element(s.begin(), s.begin() + k, s.end());
        return s[k];
    }
};

bool creates(const Event& e) { return e.type == EventType::ADD || e.type == EventType::INCOMING; }

void apply(OrderBook& book, const Event& e, std::vector<Trade>& out) {
    switch (e.type) {
        case EventType::ADD:
        case EventType::INCOMING: book.submit(e, out); break;
        case EventType::CANCEL: book.reduce(e.order_id, e.qty); break;
        case EventType::DELETE: book.reduce(e.order_id, UINT32_MAX); break;
    }
}

uint64_t level_key(const Event& e) { return uint64_t(e.side) << 32 | e.price; }

// Level, then adds (0) before cancels/deletes (1)
uint64_t level_kind_key(const Event& e) { return level_key(e) << 1 | uint64_t(!creates(e)); }

bool same_trades(const std::vector<Trade>& a, const std::vector<Trade>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].buy_id != b[i].buy_id || a[i].sell_id != b[i].sell_id || a[i].price != b[i].price ||
            a[i].qty != b[i].qty || a[i].aggressor != b[i].aggressor) return false;
    }
    return true;
}

bool same_book(const OrderBook& a, const OrderBook& b) {
    for (Side s : {Side::BUY, Side::SELL}) {
        const auto pa = a.prices(s), pb = b.prices(s);
        if (pa != pb) return false;
        for (Price p : pa) if (a.total_at(s, p) != b.total_at(s, p)) return false;
    }
    return true;
}

StockResult analyze(const std::vector<Event>& ev, const std::vector<uint32_t>& idx, size_t lo, size_t hi,
                    MatchRule rule, bool verify) {
    StockResult r;
    r.stock = ev[idx[lo]].stock;
    r.events = hi - lo;

    // 1. Sequential cost per event for this stock
    {
        OrderBook book(rule);
        std::vector<Trade> trades;
        const auto t0 = std::chrono::steady_clock::now();
        for (size_t i = lo; i < hi; ++i) apply(book, ev[idx[i]], trades);
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        r.ns_per_event = ns / double(r.events);
    }

    // 2. Cut windows. Reachable bests = book bests at window start, widened by the window's adds.
    OrderBook book(rule);
    std::vector<Trade> trades;
    std::vector<uint64_t> levels;
    std::vector<uint32_t> window;
    OrderBook vbook(rule), vbook2(rule);
    std::vector<Trade> vtrades, vtrades2;
    bool have_bid = false, have_ask = false;
    Price bid = 0, ask = 0;

    auto reset = [&] {
        have_bid = book.best(Side::BUY, bid);
        have_ask = book.best(Side::SELL, ask);
    };
    auto close = [&] {
        if (levels.empty()) return;
        std::sort(levels.begin(), levels.end());
        uint32_t best[3] = {0, 0, 0}, distinct = 0;
        for (size_t k = 0; k < levels.size();) {
            const uint64_t lvl = levels[k] >> 1;
            uint32_t adds = 0, cancels = 0;
            for (; k < levels.size() && levels[k] >> 1 == lvl; ++k) (levels[k] & 1 ? cancels : adds)++;
            ++distinct;
            best[0] = std::max(best[0], adds + cancels);
            best[1] = std::max(best[1], adds + (cancels ? 1u : 0u));
            best[2] = std::max(best[2], (adds ? 1u : 0u) + (cancels ? 1u : 0u));
        }
        r.sizes.push_back(uint32_t(levels.size()));
        for (int m = 0; m < 3; ++m) { r.longest[m].push_back(best[m]); r.spans[m] += best[m]; }
        r.level_sum += distinct;
        levels.clear();
        if (verify) {
            std::vector<uint32_t> w2 = window;
            std::stable_sort(window.begin(), window.end(),
                             [&](uint32_t a, uint32_t b) { return level_key(ev[a]) < level_key(ev[b]); });
            std::stable_sort(w2.begin(), w2.end(),
                             [&](uint32_t a, uint32_t b) { return level_kind_key(ev[a]) < level_kind_key(ev[b]); });
            const size_t before = vtrades.size(), before2 = vtrades2.size();
            for (uint32_t i : window) apply(vbook, ev[i], vtrades);
            for (uint32_t i : w2) apply(vbook2, ev[i], vtrades2);
            if (vtrades.size() != before || vtrades2.size() != before2) r.verified = false;  // a window event traded
            window.clear();
        }
    };

    reset();
    for (size_t i = lo; i < hi; ++i) {
        const Event& e = ev[idx[i]];
        const bool crossing = creates(e) && (e.side == Side::BUY ? have_ask && e.price >= ask
                                                                 : have_bid && e.price <= bid);
        if (crossing) {
            close();
            ++r.barriers;
            for (uint64_t& sp : r.spans) ++sp;
            apply(book, e, trades);
            if (verify) { apply(vbook, e, vtrades); apply(vbook2, e, vtrades2); }
            reset();
            continue;
        }
        levels.push_back(level_kind_key(e));
        if (verify) window.push_back(idx[i]);
        if (creates(e)) {
            if (e.side == Side::BUY) { bid = have_bid ? std::max(bid, e.price) : e.price; have_bid = true; }
            else { ask = have_ask ? std::min(ask, e.price) : e.price; have_ask = true; }
        }
        apply(book, e, trades);
    }
    close();
    if (verify && (!same_trades(trades, vtrades) || !same_book(book, vbook) ||
                   !same_trades(trades, vtrades2) || !same_book(book, vbook2))) r.verified = false;
    return r;
}

[[noreturn]] void usage() {
    std::fprintf(stderr, "usage: analyze_parallelism EVENTS.bin [price-time|pro-rata] [--top K] [--limit N]\n"
                         "                           [--sync-us C] [--csv FILE] [--verify]\n");
    std::exit(2);
}

}

int main(int argc, char** argv) {
    if (argc < 2) usage();
    const std::string path = argv[1];
    MatchRule rule = MatchRule::PRICE_TIME;
    size_t top = 10, limit = SIZE_MAX;
    double sync_us = 1.0;
    std::string csv;
    bool verify = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> std::string { if (i + 1 >= argc) usage(); return argv[++i]; };
        if (a == "price-time") rule = MatchRule::PRICE_TIME;
        else if (a == "pro-rata") rule = MatchRule::PRO_RATA;
        else if (a == "--top") top = std::stoul(val());
        else if (a == "--limit") limit = std::stoul(val());
        else if (a == "--sync-us") sync_us = std::stod(val());
        else if (a == "--csv") csv = val();
        else if (a == "--verify") verify = true;
        else usage();
    }

    const std::vector<Event> ev = load_events(path);
    if (ev.empty()) { std::fprintf(stderr, "no events\n"); return 1; }

    // Group event indices by stock, keeping arrival order
    std::vector<uint64_t> offset(65537, 0);
    for (const Event& e : ev) ++offset[e.stock + 1];
    for (size_t s = 1; s < offset.size(); ++s) offset[s] += offset[s - 1];
    std::vector<uint32_t> idx(ev.size());
    {
        std::vector<uint64_t> cur(offset.begin(), offset.end() - 1);
        for (size_t i = 0; i < ev.size(); ++i) idx[cur[ev[i].stock]++] = uint32_t(i);
    }
    std::vector<uint16_t> stocks;
    for (size_t s = 0; s < 65536; ++s) if (offset[s + 1] > offset[s]) stocks.push_back(uint16_t(s));
    std::sort(stocks.begin(), stocks.end(), [&](uint16_t a, uint16_t b) {
        return offset[a + 1] - offset[a] > offset[b + 1] - offset[b];
    });
    if (stocks.size() > limit) stocks.resize(limit);

    std::vector<StockResult> res;
    for (size_t k = 0; k < stocks.size(); ++k) {
        const uint16_t s = stocks[k];
        res.push_back(analyze(ev, idx, offset[s], offset[s + 1], rule, verify));
        if ((k + 1) % 500 == 0) std::fprintf(stderr, "  %zu / %zu stocks\n", k + 1, stocks.size());
    }

    // aggregate over analyzed stocks
    const double sync_ns = sync_us * 1000;
    uint64_t work = 0, barriers = 0, bad = 0, span[3] = {0, 0, 0};
    const uint32_t edges[] = {1, 2, 4, 8, 16, 64, 256};
    std::vector<uint64_t> hist(8, 0);
    for (const StockResult& r : res) {
        work += r.events;
        for (int m = 0; m < 3; ++m) span[m] += r.spans[m];
        barriers += r.barriers;
        bad += !r.verified;
        hist[0] += r.barriers;
        for (uint32_t w : r.sizes) {
            size_t b = 0;
            while (b < 7 && w >= edges[b]) ++b;
            hist[b] += w;
        }
    }

    std::printf("input:      %s (%s)\n", path.c_str(), rule == MatchRule::PRO_RATA ? "pro-rata" : "price-time");
    std::printf("analyzed:   %zu stocks, %llu of %zu events\n", res.size(), (unsigned long long)work, ev.size());
    std::printf("crossing:   %.2f%% of events are barriers\n", 100.0 * double(barriers) / double(work));
    std::printf("work/span:  strict %.1f | cancels commute %.1f | scan insertion %.1f  (upper bound on exact within-stock speedup)\n",
                double(work) / double(span[0]), double(work) / double(span[1]), double(work) / double(span[2]));
    if (verify) std::printf("verify:     %s (%llu stocks mismatched)\n", bad ? "FAILED" : "OK, windows are exact", (unsigned long long)bad);

    std::printf("\nshare of events by the size of the window they run in (barriers count as size 1):\n");
    const char* labels[] = {"1", "2-3", "4-7", "8-15", "16-63", "64-255", "256+"};
    for (size_t b = 0; b < 7; ++b) {
        const uint64_t h = b == 0 ? hist[0] + hist[1] : hist[b + 1];
        std::printf("  %-7s %6.2f%%\n", labels[b], 100.0 * double(h) / double(work));
    }

    std::printf("\npredicted speedup if every stock ran within-stock parallel (sync %.2f us per window):\n", sync_us);
    double t1 = 0;
    for (const StockResult& r : res) t1 += r.t1();
    std::printf("            ----- strict -----   ---- cancels ----   ----- scan -------\n");
    std::printf("  threads   ideal   with sync    ideal   with sync    ideal   with sync\n");
    for (int p : kThreadCounts) {
        std::printf("  %7d", p);
        for (int m = 0; m < 3; ++m) {
            double ideal = 0, real = 0;
            for (const StockResult& r : res) { ideal += r.tp(p, 0, m); real += r.tp(p, sync_ns, m); }
            std::printf("  %6.2fx  %6.2fx  ", t1 / ideal, t1 / real);
        }
        std::printf("\n");
    }

    std::printf("\nbusiest %zu stocks (w/s = work/span: strict, cancels commute, scan insertion; 8-c / 8-sc = 8 threads with sync):\n",
                std::min(top, res.size()));
    std::printf("  %6s %10s %6s %7s %7s %6s %6s %7s %7s %7s %7s %7s %7s %7s\n", "stock", "events", "share", "cross%",
                "meanwin", "p50", "p90", "levels", "w/s", "w/s-c", "w/s-sc", "ns/ev", "8-c", "8-sc");
    for (size_t k = 0; k < std::min(top, res.size()); ++k) {
        const StockResult& r = res[k];
        std::printf("  %6u %10llu %5.1f%% %6.2f%% %7.1f %6u %6u %7.1f %7.1f %7.1f %7.1f %7.0f %6.2fx %6.2fx%s\n",
                    unsigned(r.stock), (unsigned long long)r.events, 100.0 * double(r.events) / double(ev.size()),
                    100.0 * double(r.barriers) / double(r.events), r.mean_window(), r.window_pct(0.5),
                    r.window_pct(0.9), r.mean_levels(), r.work_over_span(0), r.work_over_span(1),
                    r.work_over_span(2), r.ns_per_event, r.t1() / r.tp(8, sync_ns, 1), r.t1() / r.tp(8, sync_ns, 2),
                    r.verified ? "" : "  VERIFY FAILED");
    }

    if (!csv.empty()) {
        FILE* f = std::fopen(csv.c_str(), "w");
        if (!f) { std::fprintf(stderr, "cannot create %s\n", csv.c_str()); return 1; }
        std::fprintf(f, "stock,events,barriers,windows,mean_window,p50_window,p90_window,mean_levels,"
                        "ws_strict,ws_cancels,ws_scan,ns_per_event");
        const char* model[] = {"strict", "cancels", "scan"};
        for (int m = 0; m < 3; ++m)
            for (int p : kThreadCounts) std::fprintf(f, ",%s_ideal_%d,%s_sync_%d", model[m], p, model[m], p);
        std::fprintf(f, ",verified\n");
        for (const StockResult& r : res) {
            std::fprintf(f, "%u,%llu,%llu,%zu,%.3f,%u,%u,%.3f,%.3f,%.3f,%.3f,%.1f", unsigned(r.stock),
                         (unsigned long long)r.events, (unsigned long long)r.barriers, r.sizes.size(), r.mean_window(),
                         r.window_pct(0.5), r.window_pct(0.9), r.mean_levels(), r.work_over_span(0),
                         r.work_over_span(1), r.work_over_span(2), r.ns_per_event);
            for (int m = 0; m < 3; ++m)
                for (int p : kThreadCounts) std::fprintf(f, ",%.4f,%.4f", r.t1() / r.tp(p, 0, m), r.t1() / r.tp(p, sync_ns, m));
            std::fprintf(f, ",%d\n", int(r.verified));
        }
        std::fclose(f);
        std::printf("\nwrote %s\n", csv.c_str());
    }
    return bad ? 1 : 0;
}