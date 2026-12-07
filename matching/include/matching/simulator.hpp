#pragma once

#include <cstdint>
#include <random>
#include <vector>

#include "engine/order.hpp"

namespace matching {

using engine::OrderId;
using engine::Qty;
using engine::Side;
using engine::Tick;

enum class RequestType : std::uint8_t { Limit, Market, Cancel };

// One order request, as a client would send it to an exchange.
struct Request {
    RequestType type{};
    OrderId     id{};     // for Cancel, the id being cancelled
    Side        side{};
    Tick        price{};  // Limit only
    Qty         qty{};    // Limit and Market
};

struct SimConfig {
    std::uint64_t seed = 42;

    // Must match the book being fed, or every order is rejected as out of range.
    Tick        base_tick = 9000;
    std::size_t tick_count = 2000;      // 9000..10999, fair value centred at 10000

    // Fair value: a Gaussian random walk, in ticks.
    double initial_fair_value = 10000.0;
    double fair_value_sigma = 0.5;      // std dev of each step

    // SIZING THE WINDOW. A random walk has no mean reversion, so its drift
    // after n steps has standard deviation sigma * sqrt(n). Once fair value
    // leaves [base_tick, base_tick + tick_count), every price clamps to an
    // edge and the book degenerates into two giant levels -- which would make
    // a benchmark measure a pathological case instead of a realistic one.
    //
    // Keep roughly three standard deviations inside the half-window:
    //
    //     tick_count > 6 * fair_value_sigma * sqrt(n)
    //
    // Measured: sigma 0.5 over 10M events drifts ~2900 ticks and clamps 67%
    // of orders in a 1000-tick window. The same run needs ~10,000 ticks
    // (480 KB of price levels), or sigma reduced to ~0.05.

    // Limit prices sit an exponentially distributed offset from fair value:
    // dense at the touch, thin in the tail, like a real book.
    //
    // 50 ticks, not a handful. A small mean makes buys and sells round onto
    // the same ticks around fair value, so limit orders cross on arrival and
    // behave like market orders. Measured over 300k events:
    //
    //   offset   limits crossing   cancel:execution   populated levels
    //      2            37%              0.3 : 1             342
    //     20            4.5%             4.5 : 1             291
    //     50            0.9%             6.4 : 1             633
    //
    // Real US equity markets cancel far more orders than they execute, so the
    // bottom row is the realistic one. It also matters for Milestone 5: a book
    // spread over hundreds of levels is what gives the best-price scan real
    // work to do, and therefore what makes the bitmap worth measuring.
    double mean_price_offset = 50.0;    // ticks

    // Rates of three independent Poisson processes. Two things follow from
    // the superposition property of Poisson processes:
    //
    //   1. The merged stream is itself Poisson with rate sum(lambda), so one
    //      exponential draw at that rate gives the inter-arrival time.
    //   2. Each event independently has type i with probability
    //      lambda_i / sum(lambda), with no reference to when it arrived --
    //      which is why the type can be chosen by a single weighted draw.
    //
    // cancel_rate MUST stay below limit_rate. At or above it, cancels outpace
    // adds, the book drains to empty, and nothing ever trades -- measured:
    // cancel_rate 15 against limit_rate 10 gives 0% crossing and no bid at all.
    double limit_rate = 10.0;
    double market_rate = 1.0;
    double cancel_rate = 8.0;

    Qty min_qty = 1;
    Qty max_qty = 500;
};

// Generates a stream of order requests. Deterministic for a given seed, and
// entirely independent of the engine -- it never sees fills, so some of the
// cancels it emits will refer to orders the engine has already filled. That is
// deliberate: real clients race the same way, and Milestone 4 needs the stream
// pre-generated so only the engine is timed.
class Simulator {
public:
    explicit Simulator(const SimConfig& cfg);

    // The next request in the stream.
    Request next();

    // Fair value right now, for tests and for sizing a book's price window.
    double fair_value() const { return fair_value_; }

private:
    Request make_limit();
    Request make_market();
    Tick clamp_to_range(double price) const;

    SimConfig cfg_;
    std::mt19937_64 rng_;
    double fair_value_;
    OrderId next_id_ = 1;

    // Ids emitted as limit orders and not yet chosen for cancellation. The
    // simulator cannot know which are still live, because it never sees fills.
    std::vector<OrderId> outstanding_;

    std::normal_distribution<double> walk_step_;
    std::exponential_distribution<double> price_offset_;
    std::uniform_int_distribution<std::uint32_t> qty_pick_;
    std::uniform_real_distribution<double> event_pick_;
    std::bernoulli_distribution side_pick_{0.5};
};

}  // namespace matching
