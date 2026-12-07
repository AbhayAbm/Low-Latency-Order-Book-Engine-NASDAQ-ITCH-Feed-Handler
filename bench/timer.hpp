#pragma once

#include <chrono>
#include <cstdint>

// A low-overhead cycle counter for per-operation latency measurement.
//
// std::chrono::steady_clock is not usable here: measured on this machine it
// costs 18 ns per call with 41 ns granularity, which would be a tenth of the
// operation being measured. The hardware counters cost less than one tick.
//
//   arm64   cntvct_el0, with an isb barrier    (rdtsc is x86-only)
//   x86-64  rdtsc, with an lfence barrier
//
// The barrier matters. Without it the CPU is free to reorder the counter read
// around the work being timed, and short measurements come out as zero.
namespace bench {

#if defined(__aarch64__)

inline std::uint64_t now_ticks() {
    std::uint64_t v;
    asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v)::"memory");
    return v;
}

inline double ns_per_tick() {
    std::uint64_t hz;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return 1e9 / static_cast<double>(hz);
}

inline const char* timer_name() { return "cntvct_el0 (isb)"; }

#elif defined(__x86_64__)

inline std::uint64_t now_ticks() {
    std::uint32_t lo = 0, hi = 0;
    asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi)::"memory");
    return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

// The TSC frequency is not readable portably, so calibrate against a clock we
// do trust. 50 ms is long enough to be accurate and short enough not to annoy.
inline double ns_per_tick() {
    using clock = std::chrono::steady_clock;
    const auto wall0 = clock::now();
    const std::uint64_t t0 = now_ticks();
    while (std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - wall0)
               .count() < 50) {
    }
    const std::uint64_t t1 = now_ticks();
    const auto wall1 = clock::now();
    const double ns = std::chrono::duration<double, std::nano>(wall1 - wall0).count();
    return ns / static_cast<double>(t1 - t0);
}

inline const char* timer_name() { return "rdtsc (lfence)"; }

#else
#error "No cycle counter for this architecture"
#endif

// The counter's smallest observed increment -- its real resolution, which is
// usually coarser than 1/frequency suggests. Every percentile this harness
// reports carries an uncertainty of about this size, so it gets printed
// alongside the results rather than left implicit.
inline double measured_resolution_ticks() {
    // The MEAN step, not the smallest. On Apple Silicon cntfrq_el0 advertises
    // 1 GHz but the counter only updates every ~42 ticks, and a handful of
    // smaller steps show up as rare outliers -- reporting the minimum would
    // claim four times the resolution the counter actually has.
    std::uint64_t total = 0;
    long changes = 0;
    std::uint64_t previous = now_ticks();
    for (int i = 0; i < 2'000'000; ++i) {
        const std::uint64_t current = now_ticks();
        if (current != previous) {
            total += current - previous;
            ++changes;
            previous = current;
        }
    }
    return changes > 0 ? static_cast<double>(total) / static_cast<double>(changes) : 0.0;
}

}  // namespace bench
