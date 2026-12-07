#pragma once

// Adapters that wrap each engine implementation in the MatchingEngine interface, plus the
// registry the checker looks names up in.
//
// To add a new engine:
//   1. #include its header below
//   2. write an adapter class (see SequentialAdapter)
//   3. add one line to registry()

#include "engine_api.hpp"
#include "parallel/across-stock-engine.hpp"
#include "parallel/within-stock-engine.hpp"
#include "sequential/array-book.hpp"
#include "parallel/windowed-engine.hpp"

#include <cstdlib>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace ob::check {
    // Reference: the single-threaded engine in sequential/sequential-engine.hpp
    class SequentialAdapter : public MatchingEngine {
        public:
            explicit SequentialAdapter(MatchRule rule) : engine_(rule) {}

            std::string name() const override { return "seq"; }
            bool parallel() const override { return false; }

            void run(const std::vector<Event>& events, int, std::vector<Trade>& out) override {
                for (const Event& e : events) engine_.apply(e, out);
            }

            BookState book_state(uint16_t stock) override { return snapshot(engine_.book(stock)); }

        private:
            Engine engine_;
    };

    // Sequential engine on the array-based book (sequential/array-book.hpp)
    class ArrayAdapter : public MatchingEngine {
        public:
            explicit ArrayAdapter(MatchRule rule) : engine_(rule) {}

            std::string name() const override { return "seq-array"; }
            bool parallel() const override { return false; }

            void run(const std::vector<Event>& events, int, std::vector<Trade>& out) override {
                for (const Event& e : events) engine_.apply(e, out);
            }

            BookState book_state(uint16_t stock) override { return snapshot(engine_.book(stock)); }
 
        private:
            ArrayEngine engine_;
    };

    class WindowedAdapter : public MatchingEngine {
        public:
            WindowedAdapter(MatchRule rule, WindowMode mode, bool pin, std::string name, size_t big_events = size_t(1) << 17, size_t min_parallel = 64)
                : engine_(rule, mode, pin, env_or("OB_BIG_EVENTS", big_events), env_or("OB_MIN_PARALLEL", min_parallel)), name_(std::move(name)) {}

            std::string name() const override { return name_; }

            void run(const std::vector<Event>& events, int threads, std::vector<Trade>& out) override {
                engine_.run(events, threads, out);
            }

            BookState book_state(uint16_t stock) override {
                if (const WindowBook* b = engine_.book(stock)) return snapshot(*b);
                if (const ArrayOrderBook* b = engine_.fallback_book(stock)) return snapshot(*b);
                return {};
            }

            std::vector<std::pair<std::string, double>> phases() const override {
                const auto& p = engine_.profile();
                const double par = p.windows ? 100.0 * double(p.parallel_windows) / double(p.windows) : 0;
                return {{"partition_s", p.partition_s}, {"big_s", p.big_s}, {"build_s", p.build_s},
                        {"inline_s", p.inline_s}, {"parallel_s", p.parallel_s}, {"barrier_s", p.barrier_s},
                        {"small_s", p.small_s}, {"merge_s", p.merge_s}, {"big_stocks", double(p.big_stocks)},
                        {"windows", double(p.windows)}, {"parallel_windows_pct", par},
                        {"barriers", double(p.barriers)}, {"fallback_stocks", double(p.fallback_stocks)}};
            }

        private:
            static size_t env_or(const char* name, size_t fallback) {
                const char* v = std::getenv(name);
                return v && *v ? size_t(std::strtoull(v, nullptr, 10)) : fallback;
            }

            WindowedEngine engine_;
            std::string name_;
    };

    // Week 2: across-stock parallel engine (parallel/across-stock-engine.hpp)
    class AcrossStockAdapter : public MatchingEngine {
        public:
            AcrossStockAdapter(MatchRule rule, Schedule schedule, std::string name)
                : engine_(rule, schedule), name_(std::move(name)) {}

            std::string name() const override { return name_; }

            void run(const std::vector<Event>& events, int threads, std::vector<Trade>& out) override {
                engine_.run(events, threads, out);
            }

            BookState book_state(uint16_t stock) override { return snapshot(engine_.book(stock)); }

        private:
            AcrossStockEngine engine_;
            std::string name_;
    };

    // Within-stock parallel engine (parallel/within-stock-engine.hpp)
    class WithinStockAdapter : public MatchingEngine {
        public:
            explicit WithinStockAdapter(MatchRule rule) : engine_(rule) {}

            std::string name() const override { return "within-stock"; }

            void run(const std::vector<Event>& events, int threads, std::vector<Trade>& out) override {
                engine_.run(events, threads, out);
            }

            BookState book_state(uint16_t stock) override {
                const OrderBook* b = engine_.book(stock);
                return b ? snapshot(*b) : BookState{};
            }

            std::vector<std::pair<std::string, double>> phases() const override {
                const auto& p = engine_.profile();
                return {{"partition_s", p.partition_s}, {"filter_s", p.filter_s}, {"match_s", p.match_s},
                        {"merge_s", p.merge_s}, {"critical_stock_s", p.critical_stock_s},
                        {"kept_pct", p.kept_pct}, {"revived", double(p.revived)}};
            }

        private:
            WithinStockEngine engine_;
    };

    using EngineFactory = std::function<std::unique_ptr<MatchingEngine>(MatchRule)>;

    struct EngineEntry {
        std::string name;
        EngineFactory make;
    };

    inline const std::vector<EngineEntry>& registry() {
        static const std::vector<EngineEntry> engines = {
            {"seq", [](MatchRule r) { return std::make_unique<SequentialAdapter>(r); }},
            {"stock-static", [](MatchRule r) { return std::make_unique<AcrossStockAdapter>(r, Schedule::STATIC, "stock-static"); }},
            {"stock-dynamic", [](MatchRule r) { return std::make_unique<AcrossStockAdapter>(r, Schedule::DYNAMIC, "stock-dynamic"); }},
            {"stock-semi", [](MatchRule r) { return std::make_unique<AcrossStockAdapter>(r, Schedule::SEMI_STATIC, "stock-semi"); }},
            {"within-stock", [](MatchRule r) { return std::make_unique<WithinStockAdapter>(r); }},
            {"seq-array", [](MatchRule r) { return std::make_unique<ArrayAdapter>(r); }},
            {"window-owner", [](MatchRule r) { return std::make_unique<WindowedAdapter>(r, WindowMode::OWNER, false, "window-owner"); }},
            {"window-split", [](MatchRule r) { return std::make_unique<WindowedAdapter>(r, WindowMode::SPLIT, false, "window-split"); }},
            {"window-split-pin", [](MatchRule r) { return std::make_unique<WindowedAdapter>(r, WindowMode::SPLIT, true, "window-split-pin"); }},
            {"stock-window", [](MatchRule r) { return std::make_unique<WindowedAdapter>(r, WindowMode::SPLIT, false, "stock-window", SIZE_MAX); }},
            {"stock-window-pin", [](MatchRule r) { return std::make_unique<WindowedAdapter>(r, WindowMode::SPLIT, true, "stock-window-pin", SIZE_MAX); }}
        };
        return engines;
    }

    inline std::unique_ptr<MatchingEngine> make_engine(const std::string& name, MatchRule rule) {
        for (const EngineEntry& e : registry()) {
            if (e.name == name) return e.make(rule);
        }
        throw std::runtime_error("unknown engine '" + name + "'");
    }
}
