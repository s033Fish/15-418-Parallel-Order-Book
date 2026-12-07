// barrier_bench is used to figure out what one synchronization round costs
//
//   barrier_bench [--threads 2,4,8] [--rounds N] [--pin]

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sched.h>

namespace {

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

void pin_to(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu % int(std::thread::hardware_concurrency()), &set);
    pthread_setaffinity_np(pthread_self(), sizeof set, &set);
}

using Clock = std::chrono::steady_clock;

// Runs body on T threads and returns thread 0's elapsed ns
template <class Body>
double run(int threads, bool pin, Body body) {
    std::vector<std::thread> pool;
    std::atomic<int> ready{0};
    for (int t = 1; t < threads; ++t) {
        pool.emplace_back([&, t] {
            if (pin) pin_to(t);
            ready.fetch_add(1);
            body(t);
        });
    }
    if (pin) pin_to(0);
    while (ready.load() != threads - 1) cpu_relax();
    const auto t0 = Clock::now();
    body(0);
    const double ns = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
    for (auto& th : pool) th.join();
    return ns;
}

struct alignas(64) Counter { std::atomic<uint64_t> v{0}; };

double fork_join(int threads, uint64_t rounds, bool pin) {
    Counter epoch, done;
    return run(threads, pin, [&](int tid) {
        if (tid == 0) {
            for (uint64_t r = 1; r <= rounds; ++r) {
                epoch.v.store(r, std::memory_order_release);
                const uint64_t want = r * uint64_t(threads - 1);
                while (done.v.load(std::memory_order_acquire) != want) cpu_relax();
            }
        } else {
            for (uint64_t r = 1; r <= rounds; ++r) {
                while (epoch.v.load(std::memory_order_acquire) < r) cpu_relax();
                done.v.fetch_add(1, std::memory_order_acq_rel);
            }
        }
    }) / double(rounds);
}

struct SpinBarrier {
    alignas(64) std::atomic<int> count{0};
    alignas(64) std::atomic<bool> sense{false};
    int n;
    explicit SpinBarrier(int n_) : n(n_) {}
    void wait(bool& local) {
        local = !local;
        if (count.fetch_add(1, std::memory_order_acq_rel) == n - 1) {
            count.store(0, std::memory_order_relaxed);
            sense.store(local, std::memory_order_release);
        } else {
            while (sense.load(std::memory_order_acquire) != local) cpu_relax();
        }
    }
};

double spin_barrier(int threads, uint64_t rounds, bool pin) {
    SpinBarrier b(threads);
    return run(threads, pin, [&](int) {
        bool local = false;
        for (uint64_t r = 0; r < rounds; ++r) b.wait(local);
    }) / double(rounds);
}

double std_barrier(int threads, uint64_t rounds, bool pin) {
    std::barrier<> b(threads);
    return run(threads, pin, [&](int) {
        for (uint64_t r = 0; r < rounds; ++r) b.arrive_and_wait();
    }) / double(rounds);
}

double pthread_barrier(int threads, uint64_t rounds, bool pin) {
    pthread_barrier_t b;
    pthread_barrier_init(&b, nullptr, unsigned(threads));
    const double ns = run(threads, pin, [&](int) {
        for (uint64_t r = 0; r < rounds; ++r) pthread_barrier_wait(&b);
    }) / double(rounds);
    pthread_barrier_destroy(&b);
    return ns;
}

template <class F>
double median_of(int reps, F f) {
    std::vector<double> v;
    for (int i = 0; i < reps; ++i) v.push_back(f());
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

}

int main(int argc, char** argv) {
    const int hw = int(std::max(1u, std::thread::hardware_concurrency()));
    std::vector<int> threads;
    uint64_t rounds = 200000;
    bool pin = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--threads" && i + 1 < argc) {
            std::stringstream ss(argv[++i]);
            for (std::string t; std::getline(ss, t, ',');) threads.push_back(std::stoi(t));
        } else if (a == "--rounds" && i + 1 < argc) rounds = std::stoull(argv[++i]);
        else if (a == "--pin") pin = true;
        else { std::fprintf(stderr, "usage: barrier_bench [--threads 2,4,8] [--rounds N] [--pin]\n"); return 2; }
    }
    if (threads.empty()) for (int t = 2; t <= hw; t *= 2) threads.push_back(t);

    std::printf("hardware threads: %d, rounds: %llu, pinned: %s\n", hw, (unsigned long long)rounds, pin ? "yes" : "no");
    std::printf("ns per round (median of 5):\n");
    std::printf("  %7s %11s %9s %9s %9s\n", "threads", "fork-join", "spin", "std", "pthread");
    for (int t : threads) {
        if (t > hw) { std::printf("  %7d  skipped: more threads than hardware threads would make spinning meaningless\n", t); continue; }
        const double fj = median_of(5, [&] { return fork_join(t, rounds, pin); });
        const double sp = median_of(5, [&] { return spin_barrier(t, rounds, pin); });
        const double sb = median_of(5, [&] { return std_barrier(t, rounds / 10, pin); });
        const double pb = median_of(5, [&] { return pthread_barrier(t, rounds / 10, pin); });
        std::printf("  %7d %11.0f %9.0f %9.0f %9.0f\n", t, fj, sp, sb, pb);
    }
    std::printf("\nA scan-insertion window needs two rounds (adds, then cancels): use 2 x fork-join as --sync-us.\n");
    return 0;
}