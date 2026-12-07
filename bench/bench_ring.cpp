// What the ring buffer actually costs.
//
// Two numbers matter. Throughput is how many handoffs a second the structure
// sustains with both threads running flat out. Ping-pong latency is the cost
// of one handoff: a value crossing from one core to the other and back,
// halved. The second is the honest answer to "does threading make it faster"
// -- it is the time added to every message's journey.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "bench/timer.hpp"
#include "feed/spsc_ring.hpp"

namespace {

using feed::SpscRing;

double throughput_mps(std::size_t count) {
    auto ring = std::make_unique<SpscRing<std::uint64_t, 1024>>();
    std::atomic<bool> go{false};

    std::thread producer([&] {
        while (!go.load(std::memory_order_acquire)) {}
        for (std::uint64_t i = 0; i < count; ++i) {
            while (!ring->push(i)) {}      // spin: we are measuring the ring
        }
    });

    while (!go.load(std::memory_order_relaxed)) go.store(true, std::memory_order_release);
    const std::uint64_t t0 = bench::now_ticks();
    for (std::size_t i = 0; i < count; ++i) {
        std::uint64_t out = 0;
        while (!ring->pop(out)) {}
    }
    const std::uint64_t t1 = bench::now_ticks();
    producer.join();

    const double ns = static_cast<double>(t1 - t0) * bench::ns_per_tick();
    return static_cast<double>(count) / ns * 1000.0;   // million per second
}

// One value crosses to the other thread and comes back. Half of that is one
// handoff, which is what the ring adds to a message's latency.
//
// Timed twice. The per-round median is quantised to the counter's ~42 ns
// step, so it cannot resolve this at all; the amortised figure puts one timer
// pair around every round and divides, which can. Milestone 4 learned this
// the hard way and the same rule applies here.
struct PingPong {
    double amortised_ns;   // trustworthy
    double median_ns;      // quantised, kept only to show the quantisation
};

PingPong pingpong_one_way_ns(std::size_t rounds) {
    auto there = std::make_unique<SpscRing<std::uint64_t, 2>>();
    auto back  = std::make_unique<SpscRing<std::uint64_t, 2>>();
    std::atomic<bool> stop{false};

    std::thread echo([&] {
        std::uint64_t v = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            if (there->pop(v)) {
                while (!back->push(v)) {}
            }
        }
    });

    // Warm both threads onto their cores before timing.
    for (std::size_t i = 0; i < 10000; ++i) {
        while (!there->push(i)) {}
        std::uint64_t v = 0;
        while (!back->pop(v)) {}
    }

    // Amortised: one timer pair around the whole run, so no quantisation.
    const std::uint64_t a0 = bench::now_ticks();
    for (std::size_t i = 0; i < rounds; ++i) {
        while (!there->push(i)) {}
        std::uint64_t v = 0;
        while (!back->pop(v)) {}
    }
    const std::uint64_t a1 = bench::now_ticks();
    const double amortised = static_cast<double>(a1 - a0) * bench::ns_per_tick() /
                             static_cast<double>(rounds) / 2.0;

    // Per-round, for comparison only.
    std::vector<std::uint32_t> samples;
    samples.reserve(rounds);
    for (std::size_t i = 0; i < rounds; ++i) {
        const std::uint64_t t0 = bench::now_ticks();
        while (!there->push(i)) {}
        std::uint64_t v = 0;
        while (!back->pop(v)) {}
        const std::uint64_t t1 = bench::now_ticks();
        samples.push_back(static_cast<std::uint32_t>(t1 - t0));
    }

    stop.store(true, std::memory_order_relaxed);
    echo.join();

    std::sort(samples.begin(), samples.end());
    const double median = static_cast<double>(samples[samples.size() / 2]) *
                          bench::ns_per_tick() / 2.0;
    return PingPong{amortised, median};
}

}  // namespace

int main() {
    std::printf("SPSC ring, release build, %s\n", bench::timer_name());
    std::printf("  timer: %.2f ns/tick, steps every ~%.0f ticks\n\n",
                bench::ns_per_tick(), bench::measured_resolution_ticks());

    std::printf("throughput (both threads flat out, capacity 1024)\n");
    for (int run = 0; run < 3; ++run) {
        std::printf("  run %d: %.1f M handoffs/s\n", run + 1, throughput_mps(5'000'000));
    }

    std::printf("\none-way handoff latency (ping-pong, halved)\n");
    std::printf("  %-7s %14s %14s\n", "", "amortised", "per-round p50");
    for (int run = 0; run < 3; ++run) {
        const PingPong p = pingpong_one_way_ns(200'000);
        std::printf("  run %d: %12.1f ns %11.1f ns\n", run + 1,
                    p.amortised_ns, p.median_ns);
    }
    std::printf("  the per-round column is quantised to half the counter step\n"
                "  (~%.0f ns), so it cannot resolve this. Use the amortised one.\n",
                bench::measured_resolution_ticks() * bench::ns_per_tick() / 2.0);
    std::printf("\n  core pinning: NOT AVAILABLE on macOS, so both numbers\n"
                "  depend on where the scheduler put the two threads.\n");
    return 0;
}
