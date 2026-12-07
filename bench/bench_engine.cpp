// Throughput benchmarks. Release build only -- the debug preset's sanitizers
// make every number meaningless.
//
// Two rules shape all of this:
//
//   1. The order stream is generated BEFORE the timer starts. The simulator
//      does real work per call (a normal draw, an exponential draw, two
//      uniforms), so generating inside the timed region would measure the
//      simulator as much as the engine.
//
//   2. Operations are measured separately as well as blended. A cancel that
//      misses is one failed hash lookup; a cancel that hits is a lookup plus
//      an unlink plus a level update plus possibly a best-price rescan. Those
//      differ by a lot, and a single averaged figure hides which is which.

#include <benchmark/benchmark.h>

#include <cstdint>
#include <vector>

#include "engine/order_book.hpp"
#include "matching/simulator.hpp"

namespace {

using engine::OrderBook;
using engine::Side;
using engine::Tick;
using engine::Trade;
using matching::Request;
using matching::RequestType;
using matching::SimConfig;
using matching::Simulator;

// Sized by the rule in SimConfig: tick_count > 6 * sigma * sqrt(n). With
// sigma 0.5 and a few million events this keeps the random walk inside the
// window, so prices do not clamp to the edges and collapse the book.
SimConfig bench_config() {
    SimConfig cfg;
    cfg.seed = 20240601;
    cfg.base_tick = 5000;
    cfg.tick_count = 10000;          // 5000..14999, fair value centred at 10000
    cfg.initial_fair_value = 10000.0;
    cfg.fair_value_sigma = 0.5;
    return cfg;
}

std::vector<Request> generate(const SimConfig& cfg, std::size_t n) {
    Simulator sim(cfg);
    std::vector<Request> stream;
    stream.reserve(n);
    for (std::size_t i = 0; i < n; ++i) stream.push_back(sim.next());
    return stream;
}

// Runs a stream into a book without measuring anything -- used to bring the
// book to a realistic depth before the timer starts. A benchmark against an
// empty book would measure a case that never occurs in practice.
void warm(OrderBook& book, const std::vector<Request>& stream, std::vector<Trade>& trades) {
    for (const Request& r : stream) {
        switch (r.type) {
            case RequestType::Limit:
                book.submit_limit(r.id, r.side, r.price, r.qty, trades);
                break;
            case RequestType::Market:
                book.submit_market(r.id, r.side, r.qty, trades);
                break;
            case RequestType::Cancel:
                book.remove_order(r.id);
                break;
        }
    }
    trades.clear();
}

// ----------------------------------------------------------- blended stream

// The headline throughput figure. Report it WITH its operation mix: the mix
// determines the number as much as the engine does.
void BM_MixedStream(benchmark::State& state) {
    const SimConfig cfg = bench_config();
    const auto all = generate(cfg, 400'000);
    // First half warms the book to a realistic depth, second half is measured.
    const std::vector<Request> warmup(all.begin(), all.begin() + 200'000);
    const std::vector<Request> stream(all.begin() + 200'000, all.end());

    std::vector<Trade> trades;
    trades.reserve(1 << 20);

    for (auto _ : state) {
        state.PauseTiming();
        OrderBook book(cfg.base_tick, cfg.tick_count, 2'000'000);
        warm(book, warmup, trades);
        state.ResumeTiming();

        for (const Request& r : stream) {
            switch (r.type) {
                case RequestType::Limit:
                    book.submit_limit(r.id, r.side, r.price, r.qty, trades);
                    break;
                case RequestType::Market:
                    book.submit_market(r.id, r.side, r.qty, trades);
                    break;
                case RequestType::Cancel:
                    book.remove_order(r.id);
                    break;
            }
            benchmark::DoNotOptimize(book.best_bid());
        }
        state.PauseTiming();
        trades.clear();
        state.ResumeTiming();
    }

    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(stream.size()));
}
BENCHMARK(BM_MixedStream)->Unit(benchmark::kMillisecond);

// ------------------------------------------------------- single operations

// Pure appends: no matching, no index growth beyond the adds themselves.
void BM_AddResting(benchmark::State& state) {
    const SimConfig cfg = bench_config();
    const auto stream = generate(cfg, 200'000);

    // Only the limit requests, so the loop does one kind of work.
    std::vector<Request> adds;
    for (const Request& r : stream) {
        if (r.type == RequestType::Limit) adds.push_back(r);
    }

    for (auto _ : state) {
        state.PauseTiming();
        OrderBook book(cfg.base_tick, cfg.tick_count, 2'000'000);
        state.ResumeTiming();

        for (const Request& r : adds) {
            benchmark::DoNotOptimize(book.add_resting(r.id, r.side, r.price, r.qty));
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(adds.size()));
}
BENCHMARK(BM_AddResting)->Unit(benchmark::kMillisecond);

// Cancels that find their order: lookup + unlink + level update + erase.
void BM_CancelHit(benchmark::State& state) {
    const SimConfig cfg = bench_config();
    const auto stream = generate(cfg, 200'000);

    std::vector<Request> adds;
    for (const Request& r : stream) {
        if (r.type == RequestType::Limit) adds.push_back(r);
    }

    for (auto _ : state) {
        state.PauseTiming();
        OrderBook book(cfg.base_tick, cfg.tick_count, 2'000'000);
        for (const Request& r : adds) book.add_resting(r.id, r.side, r.price, r.qty);
        state.ResumeTiming();

        for (const Request& r : adds) {
            benchmark::DoNotOptimize(book.remove_order(r.id));
        }
    }
    state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(adds.size()));
}
BENCHMARK(BM_CancelHit)->Unit(benchmark::kMillisecond);

// Cancels for ids that are not in the book: one failed hash lookup. Measured
// separately because it is far cheaper and would otherwise inflate any
// blended figure.
void BM_CancelMiss(benchmark::State& state) {
    const SimConfig cfg = bench_config();
    const auto stream = generate(cfg, 200'000);

    std::vector<Request> adds;
    for (const Request& r : stream) {
        if (r.type == RequestType::Limit) adds.push_back(r);
    }

    OrderBook book(cfg.base_tick, cfg.tick_count, 2'000'000);
    for (const Request& r : adds) book.add_resting(r.id, r.side, r.price, r.qty);

    // Ids far outside anything issued, so every lookup fails.
    std::uint64_t id = 1'000'000'000;
    for (auto _ : state) {
        benchmark::DoNotOptimize(book.remove_order(id++));
    }
    state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_CancelMiss);

}  // namespace

BENCHMARK_MAIN();
