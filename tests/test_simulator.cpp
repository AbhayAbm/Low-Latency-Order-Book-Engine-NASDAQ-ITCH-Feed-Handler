#include <gtest/gtest.h>

#include <cmath>
#include <set>
#include <vector>

#include "engine/order_book.hpp"
#include "matching/simulator.hpp"

namespace matching {
namespace {

// Centre fair value inside a wide window so clamping does not skew the
// distribution tests.
SimConfig test_config() {
    SimConfig cfg;
    cfg.seed = 12345;
    cfg.base_tick = 9000;
    cfg.tick_count = 2000;          // 9000..10999
    cfg.initial_fair_value = 10000.0;
    cfg.fair_value_sigma = 0.1;     // small, so a short run stays centred
    cfg.mean_price_offset = 2.0;
    cfg.limit_rate = 10.0;
    cfg.market_rate = 1.0;
    cfg.cancel_rate = 5.0;
    cfg.min_qty = 1;
    cfg.max_qty = 500;
    return cfg;
}

std::vector<Request> run(const SimConfig& cfg, int n) {
    Simulator sim(cfg);
    std::vector<Request> out;
    out.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) out.push_back(sim.next());
    return out;
}

// ------------------------------------------------------------- determinism

// The whole point of seeding: a benchmark number or a crash must be replayable.
TEST(Simulator, SameSeedGivesAnIdenticalStream) {
    const SimConfig cfg = test_config();
    const std::vector<Request> a = run(cfg, 2000);
    const std::vector<Request> b = run(cfg, 2000);

    ASSERT_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        EXPECT_EQ(a[i].type, b[i].type) << "at " << i;
        EXPECT_EQ(a[i].id, b[i].id) << "at " << i;
        EXPECT_EQ(a[i].side, b[i].side) << "at " << i;
        EXPECT_EQ(a[i].price, b[i].price) << "at " << i;
        EXPECT_EQ(a[i].qty, b[i].qty) << "at " << i;
    }
}

TEST(Simulator, DifferentSeedGivesADifferentStream) {
    SimConfig cfg = test_config();
    const std::vector<Request> a = run(cfg, 500);
    cfg.seed = 999;
    const std::vector<Request> b = run(cfg, 500);

    bool any_difference = false;
    for (std::size_t i = 0; i < a.size() && !any_difference; ++i) {
        any_difference = (a[i].price != b[i].price) || (a[i].qty != b[i].qty) ||
                         (a[i].type != b[i].type);
    }
    EXPECT_TRUE(any_difference);
}

// ------------------------------------------------------------- bounds

TEST(Simulator, LimitPricesAlwaysLandInsideTheBookRange) {
    SimConfig cfg = test_config();
    cfg.fair_value_sigma = 5.0;   // large, so the walk tries to escape the window
    const Tick lo = cfg.base_tick;
    const Tick hi = cfg.base_tick + static_cast<Tick>(cfg.tick_count) - 1;

    for (const Request& r : run(cfg, 20000)) {
        if (r.type != RequestType::Limit) continue;
        EXPECT_GE(r.price, lo);
        EXPECT_LE(r.price, hi);
    }
}

TEST(Simulator, QuantitiesStayWithinTheConfiguredBounds) {
    const SimConfig cfg = test_config();
    for (const Request& r : run(cfg, 5000)) {
        if (r.type == RequestType::Cancel) continue;
        EXPECT_GE(r.qty, cfg.min_qty);
        EXPECT_LE(r.qty, cfg.max_qty);
        EXPECT_GT(r.qty, 0U) << "a zero-quantity order would be rejected outright";
    }
}

// ------------------------------------------------------------- distributions

TEST(Simulator, EventMixMatchesTheConfiguredRates) {
    const SimConfig cfg = test_config();
    const int n = 100000;
    int limits = 0, markets = 0, cancels = 0;
    for (const Request& r : run(cfg, n)) {
        switch (r.type) {
            case RequestType::Limit:  ++limits;  break;
            case RequestType::Market: ++markets; break;
            case RequestType::Cancel: ++cancels; break;
        }
    }

    // For independent Poisson processes the next event is type i with
    // probability lambda_i / sum(lambda). Rates 10:1:5 -> 62.5% : 6.25% : 31.25%.
    const double total = cfg.limit_rate + cfg.market_rate + cfg.cancel_rate;
    EXPECT_NEAR(static_cast<double>(limits) / n,  cfg.limit_rate / total,  0.01);
    EXPECT_NEAR(static_cast<double>(markets) / n, cfg.market_rate / total, 0.01);
    EXPECT_NEAR(static_cast<double>(cancels) / n, cfg.cancel_rate / total, 0.01);
}

TEST(Simulator, PriceOffsetsAreExponentialAroundFairValue) {
    const SimConfig cfg = test_config();
    Simulator sim(cfg);

    double sum_offset = 0.0;
    int n = 0;
    int within_one_mean = 0;

    for (int i = 0; i < 100000; ++i) {
        const Request r = sim.next();
        if (r.type != RequestType::Limit) continue;

        // next() advances the walk and then prices off the new value, so
        // reading fair_value() now gives exactly the value this order used.
        const double fv = sim.fair_value();
        const double offset = (r.side == Side::Buy)
                                  ? fv - static_cast<double>(r.price)
                                  : static_cast<double>(r.price) - fv;
        sum_offset += offset;
        ++n;
        if (offset < cfg.mean_price_offset) ++within_one_mean;
    }

    ASSERT_GT(n, 1000);
    EXPECT_NEAR(sum_offset / n, cfg.mean_price_offset, 0.15)
        << "mean offset should match the configured mean";

    // An exponential distribution puts 1 - 1/e = 63.2% of its mass below its
    // mean. A uniform distribution would put 50% there, so this distinguishes
    // the two shapes.
    EXPECT_NEAR(static_cast<double>(within_one_mean) / n, 1.0 - std::exp(-1.0), 0.05);
}

TEST(Simulator, BuysSitBelowFairValueAndSellsAbove) {
    const SimConfig cfg = test_config();
    Simulator sim(cfg);

    for (int i = 0; i < 20000; ++i) {
        const Request r = sim.next();
        if (r.type != RequestType::Limit) continue;
        const double fv = sim.fair_value();
        // Rounding to a tick can cross fair value by at most half a tick.
        if (r.side == Side::Buy) {
            EXPECT_LE(static_cast<double>(r.price), fv + 0.5);
        } else {
            EXPECT_GE(static_cast<double>(r.price), fv - 0.5);
        }
    }
}

// ------------------------------------------------------------- ids

TEST(Simulator, NewOrderIdsAreUniqueAndIncreasing) {
    OrderId previous = 0;
    std::set<OrderId> seen;
    for (const Request& r : run(test_config(), 5000)) {
        if (r.type == RequestType::Cancel) continue;
        EXPECT_GT(r.id, previous) << "ids must strictly increase";
        EXPECT_TRUE(seen.insert(r.id).second) << "id " << r.id << " reused";
        previous = r.id;
    }
}

TEST(Simulator, CancelsOnlyReferToIdsAlreadyEmittedAsLimits) {
    std::set<OrderId> limit_ids;
    std::set<OrderId> cancelled;

    for (const Request& r : run(test_config(), 20000)) {
        if (r.type == RequestType::Limit) {
            limit_ids.insert(r.id);
        } else if (r.type == RequestType::Cancel) {
            EXPECT_TRUE(limit_ids.count(r.id) > 0)
                << "cancel for id " << r.id << " which was never submitted as a limit";
            EXPECT_TRUE(cancelled.insert(r.id).second)
                << "id " << r.id << " was chosen for cancellation twice";
        }
    }
    EXPECT_FALSE(cancelled.empty());
}

TEST(Simulator, MarketOrdersAreNeverCancelled) {
    std::set<OrderId> market_ids;
    for (const Request& r : run(test_config(), 20000)) {
        if (r.type == RequestType::Market) {
            market_ids.insert(r.id);
        } else if (r.type == RequestType::Cancel) {
            EXPECT_EQ(market_ids.count(r.id), 0U)
                << "a market order never rests, so it must never be cancelled";
        }
    }
}

// ------------------------------------------------------------- integration

// The real payoff: push a generated stream through the engine and check that
// the invariants from Milestone 2 still hold under volume.
TEST(Simulator, GeneratedStreamKeepsTheEngineInvariants) {
    const SimConfig cfg = test_config();
    engine::OrderBook book(cfg.base_tick, cfg.tick_count);
    Simulator sim(cfg);
    std::vector<engine::Trade> trades;

    long accepted = 0, rejected_cancels = 0, trade_count = 0;
    engine::Qty submitted = 0, filled = 0, cancelled_qty = 0;

    for (int i = 0; i < 50000; ++i) {
        const Request r = sim.next();

        if (r.type == RequestType::Cancel) {
            // Some of these refer to orders the engine already filled. The
            // simulator never sees fills, so that is expected, not a bug.
            if (!book.remove_order(r.id)) ++rejected_cancels;
            continue;
        }

        const std::size_t before = trades.size();
        const engine::MatchResult m =
            (r.type == RequestType::Limit)
                ? book.submit_limit(r.id, r.side, r.price, r.qty, trades)
                : book.submit_market(r.id, r.side, r.qty, trades);

        ASSERT_TRUE(m.accepted) << "request " << i << " rejected unexpectedly";
        ++accepted;
        submitted = static_cast<engine::Qty>(submitted + r.qty);
        filled = static_cast<engine::Qty>(filled + m.filled);
        cancelled_qty = static_cast<engine::Qty>(cancelled_qty + m.cancelled);
        trade_count += static_cast<long>(trades.size() - before);

        // Per-submission conservation.
        ASSERT_EQ(static_cast<engine::Qty>(m.filled + m.resting + m.cancelled), r.qty)
            << "request " << i;

        // The book must never be crossed, after every single submission.
        ASSERT_LT(book.best_bid(), book.best_ask())
            << "crossed after request " << i << ": bid " << book.best_bid()
            << " ask " << book.best_ask();
    }

    EXPECT_GT(accepted, 20000) << "the stream should mostly be accepted";
    EXPECT_GT(trade_count, 100) << "the stream should actually produce trades";
    EXPECT_GT(filled, 0U);
    EXPECT_GT(rejected_cancels, 0)
        << "with no feedback loop, some cancels must miss -- otherwise the test "
           "is not exercising that path";
}

// ------------------------------------------------------- window sizing

// Documents the failure mode found while sizing the benchmark stream: a random
// walk has no mean reversion, so given enough steps it leaves any fixed window
// and every price clamps to an edge.
TEST(Simulator, AnUndersizedWindowClampsPricesToTheEdges) {
    SimConfig cfg = test_config();
    cfg.fair_value_sigma = 5.0;
    cfg.base_tick = 9900;
    cfg.tick_count = 200;            // half-window 100, drift std dev ~1118
    const Tick lo = cfg.base_tick;
    const Tick hi = cfg.base_tick + static_cast<Tick>(cfg.tick_count) - 1;

    long limits = 0, clamped = 0;
    for (const Request& r : run(cfg, 50000)) {
        if (r.type != RequestType::Limit) continue;
        ++limits;
        if (r.price == lo || r.price == hi) ++clamped;
    }

    ASSERT_GT(limits, 1000);
    EXPECT_GT(static_cast<double>(clamped) / static_cast<double>(limits), 0.5)
        << "an undersized window should clamp heavily -- if this stops being "
           "true, the sizing rule in SimConfig needs revisiting";
}

// And the rule in SimConfig's comment: tick_count > 6 * sigma * sqrt(n).
TEST(Simulator, AWindowSizedByTheRuleDoesNotClamp) {
    const int n = 50000;
    const double sigma = 5.0;
    const auto needed = static_cast<std::size_t>(
        6.0 * sigma * std::sqrt(static_cast<double>(n)));

    SimConfig cfg = test_config();
    cfg.fair_value_sigma = sigma;
    cfg.tick_count = needed;
    cfg.base_tick = static_cast<Tick>(cfg.initial_fair_value) -
                    static_cast<Tick>(needed) / 2;
    const Tick lo = cfg.base_tick;
    const Tick hi = cfg.base_tick + static_cast<Tick>(cfg.tick_count) - 1;

    long limits = 0, clamped = 0;
    for (const Request& r : run(cfg, n)) {
        if (r.type != RequestType::Limit) continue;
        ++limits;
        if (r.price == lo || r.price == hi) ++clamped;
    }

    ASSERT_GT(limits, 1000);
    EXPECT_EQ(clamped, 0) << "window of " << needed << " ticks should contain the walk";
}

}  // namespace
}  // namespace matching
