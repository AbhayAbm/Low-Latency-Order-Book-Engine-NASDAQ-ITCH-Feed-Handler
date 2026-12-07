// Per-operation latency harness: times each engine call individually with a
// cycle counter and reports the distribution.
//
// Separate from Google Benchmark on purpose. Google Benchmark reports the mean
// over a batch, which cannot show a tail. A trading engine is judged on its
// tail, so each operation is timed on its own and the samples are sorted.
//
// The timer's resolution is printed with the results. On this machine the
// counter steps in ~42 ns, so every percentile carries roughly that much
// uncertainty -- quoting "p99 = 287 ns" would be false precision.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "bench/timer.hpp"
#include "engine/order_book.hpp"
#include "matching/simulator.hpp"

namespace {

using engine::OrderBook;
using engine::Trade;
using matching::Request;
using matching::RequestType;
using matching::SimConfig;
using matching::Simulator;

struct Samples {
    const char* name;
    std::vector<std::uint32_t> ticks;
};

void report(const Samples& s, double ns_per_tick) {
    if (s.ticks.empty()) {
        std::printf("  %-18s  (no samples)\n", s.name);
        return;
    }
    std::vector<std::uint32_t> v = s.ticks;
    std::sort(v.begin(), v.end());

    const auto at = [&v](double q) {
        const auto i = static_cast<std::size_t>(q * static_cast<double>(v.size() - 1));
        return static_cast<double>(v[i]);
    };

    double sum = 0.0;
    for (const std::uint32_t t : v) sum += static_cast<double>(t);

    std::printf("  %-18s %9zu %8.0f %8.0f %8.0f %8.0f %9.0f %10.0f\n",
                s.name, v.size(),
                sum / static_cast<double>(v.size()) * ns_per_tick,
                at(0.50) * ns_per_tick,
                at(0.90) * ns_per_tick,
                at(0.99) * ns_per_tick,
                at(0.999) * ns_per_tick,
                static_cast<double>(v.back()) * ns_per_tick);
}

// An empty function the compiler cannot elide, for the baseline measurement.
__attribute__((noinline)) void benchmark_nothing() { asm volatile("" ::: "memory"); }

SimConfig bench_config() {
    SimConfig cfg;
    cfg.seed = 20240601;
    cfg.base_tick = 5000;
    cfg.tick_count = 10000;
    cfg.initial_fair_value = 10000.0;
    cfg.fair_value_sigma = 0.5;
    return cfg;
}

}  // namespace

int main(int argc, char** argv) {
    const SimConfig cfg = bench_config();
    // Pool slots. Peak resting depth over this stream is 121,147 orders, so
    // this is ~2.2x headroom. Sizing matters more than it looks: it also sets
    // the index capacity (2x, rounded to a power of two), and both oversizing
    // and undersizing cost ~3 ns/op. Measured on this machine:
    //   2,000,000 slots -> 67 MB index, load 0.03 -> 22.7 ns/op (spills L2)
    //     262,144 slots ->  8 MB index, load 0.23 -> 19.7 ns/op (best)
    //     131,072 slots ->  4 MB index, load 0.46 -> 22.6 ns/op (long probe
    //                       runs; 42% of ops are cancels, and backward-shift
    //                       deletion walks the run)
    // Overridable from argv[1] to re-measure that curve.
    std::size_t kPoolSlots = 262'144;
    if (argc > 1) kPoolSlots = std::strtoull(argv[1], nullptr, 10);
    const std::size_t kWarm = 500'000;
    const std::size_t kMeasure = 2'000'000;

    // Generate everything up front: the simulator must not run inside a
    // measured region.
    Simulator sim(cfg);
    std::vector<Request> stream;
    stream.reserve(kWarm + kMeasure);
    for (std::size_t i = 0; i < kWarm + kMeasure; ++i) stream.push_back(sim.next());

    const double ns = bench::ns_per_tick();
    const double resolution = bench::measured_resolution_ticks();

    OrderBook book(cfg.base_tick, cfg.tick_count, kPoolSlots);
    std::vector<Trade> trades;
    trades.reserve(1 << 20);

    // Bring the book to a realistic depth before measuring anything.
    for (std::size_t i = 0; i < kWarm; ++i) {
        const Request& r = stream[i];
        switch (r.type) {
            case RequestType::Limit:
                book.submit_limit(r.id, r.side, r.price, r.qty, trades); break;
            case RequestType::Market:
                book.submit_market(r.id, r.side, r.qty, trades); break;
            case RequestType::Cancel:
                book.remove_order(r.id); break;
        }
    }
    trades.clear();

    // Times NOTHING between two counter reads, interleaved into the same loop
    // so it sees the same cache and branch-prediction conditions. Everything
    // below includes this cost; subtract it before quoting a figure.
    long rejected = 0;
    Samples baseline{"baseline (empty)", {}};
    Samples limit_rest{"limit (rested)", {}};
    Samples limit_cross{"limit (crossed)", {}};
    Samples market{"market", {}};
    Samples cancel_hit{"cancel (hit)", {}};
    Samples cancel_miss{"cancel (miss)", {}};
    for (Samples* s : {&baseline, &limit_rest, &limit_cross, &market, &cancel_hit, &cancel_miss}) {
        s->ticks.reserve(kMeasure);
    }

    for (std::size_t i = kWarm; i < stream.size(); ++i) {
        const Request& r = stream[i];

        // One in sixteen iterations measures the harness itself.
        if ((i & 15) == 0) {
            const std::uint64_t b0 = bench::now_ticks();
            benchmark_nothing();
            const std::uint64_t b1 = bench::now_ticks();
            baseline.ticks.push_back(static_cast<std::uint32_t>(b1 - b0));
        }

        if (r.type == RequestType::Cancel) {
            const std::uint64_t t0 = bench::now_ticks();
            const bool hit = book.remove_order(r.id);
            const std::uint64_t t1 = bench::now_ticks();
            (hit ? cancel_hit : cancel_miss).ticks.push_back(
                static_cast<std::uint32_t>(t1 - t0));
            continue;
        }

        if (r.type == RequestType::Market) {
            const std::uint64_t t0 = bench::now_ticks();
            const auto result = book.submit_market(r.id, r.side, r.qty, trades);
            const std::uint64_t t1 = bench::now_ticks();
            market.ticks.push_back(static_cast<std::uint32_t>(t1 - t0));
            (void)result;
            continue;
        }

        const std::uint64_t t0 = bench::now_ticks();
        const auto result = book.submit_limit(r.id, r.side, r.price, r.qty, trades);
        const std::uint64_t t1 = bench::now_ticks();
        if (!result.accepted) ++rejected;
        // Split by what actually happened: a limit that crossed walked the
        // matching loop, one that rested did not.
        (result.filled > 0 ? limit_cross : limit_rest)
            .ticks.push_back(static_cast<std::uint32_t>(t1 - t0));

        if (trades.size() > (1u << 19)) trades.clear();
    }

    // ---- amortised: one timer pair around everything, so no quantization ----
    // This is the number to use for before/after comparisons. The percentiles
    // below cannot resolve a change of less than one tick (~42 ns), but this
    // can: it divides a single large interval by the operation count.
    {
        OrderBook amortised_book(cfg.base_tick, cfg.tick_count, kPoolSlots);
        std::vector<Trade> amortised_trades;
        amortised_trades.reserve(1 << 20);
        for (std::size_t i = 0; i < kWarm; ++i) {
            const Request& r = stream[i];
            switch (r.type) {
                case RequestType::Limit:
                    amortised_book.submit_limit(r.id, r.side, r.price, r.qty, amortised_trades); break;
                case RequestType::Market:
                    amortised_book.submit_market(r.id, r.side, r.qty, amortised_trades); break;
                case RequestType::Cancel:
                    amortised_book.remove_order(r.id); break;
            }
        }
        amortised_trades.clear();

        const std::uint64_t a0 = bench::now_ticks();
        for (std::size_t i = kWarm; i < stream.size(); ++i) {
            const Request& r = stream[i];
            switch (r.type) {
                case RequestType::Limit:
                    amortised_book.submit_limit(r.id, r.side, r.price, r.qty, amortised_trades); break;
                case RequestType::Market:
                    amortised_book.submit_market(r.id, r.side, r.qty, amortised_trades); break;
                case RequestType::Cancel:
                    amortised_book.remove_order(r.id); break;
            }
            if (amortised_trades.size() > (1u << 19)) amortised_trades.clear();
        }
        const std::uint64_t a1 = bench::now_ticks();
        const double per_op = static_cast<double>(a1 - a0) * ns / static_cast<double>(kMeasure);
        std::printf("AMORTISED (use this for before/after -- no quantization)\n");
        std::printf("  %zu operations in one timed block: %.1f ns per operation, "
                    "%.2f M ops/s\n\n", kMeasure, per_op, 1000.0 / per_op);
    }

    std::printf("PER-OPERATION (use this for the tail only)\n");
    std::printf("latency, release build, %s\n", bench::timer_name());
    std::printf("  timer: %.2f ns/tick, counter updates every ~%.0f ticks (~%.0f ns)\n"
                "  -> percentiles are quantised to +/- 1 tick; a value of N ticks\n"
                "     means the true duration is between (N-1) and (N+1) ticks\n",
                ns, resolution, resolution * ns);
    std::printf("  core pinning: NOT AVAILABLE on macOS (no sched_setaffinity "
                "equivalent)\n");
    std::printf("  warmed with %zu requests, measured %zu\n\n", kWarm, kMeasure);

    std::printf("  %-18s %9s %8s %8s %8s %8s %9s %10s\n",
                "operation", "samples", "mean", "p50", "p90", "p99", "p99.9", "max");
    std::printf("  %-18s %9s %8s %8s %8s %8s %9s %10s\n",
                "------------------", "--------", "-------", "-------", "-------",
                "-------", "--------", "---------");
    for (const Samples* s : {&baseline, &limit_rest, &limit_cross, &market, &cancel_hit, &cancel_miss}) {
        report(*s, ns);
    }
    std::printf("\n  (all times in nanoseconds)\n");
    std::printf("  rejected submissions: %ld %s\n", rejected,
                rejected == 0 ? "" : "<-- POOL EXHAUSTED, numbers are not valid");
    return 0;
}
