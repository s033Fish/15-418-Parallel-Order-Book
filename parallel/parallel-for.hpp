#pragma once

#include <cstddef>
#include <thread>
#include <utility>
#include <vector>

namespace ob {
    // Run f(tid) on `threads` threads. The calling thread is tid 0
    template <class F>
    void parallel_for(size_t threads, F&& f) {
        std::vector<std::thread> pool;
        for (size_t t = 1; t < threads; ++t) pool.emplace_back(f, t);
        f(size_t(0));
        for (std::thread& th : pool) th.join();
    }

    // [begin, end) of thread t's share of n items
    inline std::pair<size_t, size_t> chunk(size_t n, size_t threads, size_t t) {
        return {n * t / threads, n * (t + 1) / threads};
    }
}
