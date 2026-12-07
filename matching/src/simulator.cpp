#include "matching/simulator.hpp"

#include <algorithm>
#include <cmath>

namespace matching {

Simulator::Simulator(const SimConfig& cfg)
    : cfg_(cfg),
      rng_(cfg.seed),
      fair_value_(cfg.initial_fair_value),
      walk_step_(0.0, cfg.fair_value_sigma),
      // std::exponential_distribution takes a rate; its mean is 1/rate.
      price_offset_(1.0 / cfg.mean_price_offset),
      qty_pick_(cfg.min_qty, cfg.max_qty),
      event_pick_(0.0, cfg.limit_rate + cfg.market_rate + cfg.cancel_rate) {}

Tick Simulator::clamp_to_range(double price) const {
    const Tick lo = cfg_.base_tick;
    const Tick hi = cfg_.base_tick + static_cast<Tick>(cfg_.tick_count) - 1;
    const Tick rounded = static_cast<Tick>(std::llround(price));
    return std::clamp(rounded, lo, hi);
}

Request Simulator::make_limit() {
    const Side side = side_pick_(rng_) ? Side::Buy : Side::Sell;
    const double offset = price_offset_(rng_);

    // Buyers bid below fair value, sellers ask above it. The exponential
    // offset puts most orders near the touch and a few far out.
    const double raw = (side == Side::Buy) ? fair_value_ - offset
                                           : fair_value_ + offset;

    const Request r{.type = RequestType::Limit,
                    .id = next_id_++,
                    .side = side,
                    .price = clamp_to_range(raw),
                    .qty = static_cast<Qty>(qty_pick_(rng_))};

    outstanding_.push_back(r.id);
    return r;
}

Request Simulator::make_market() {
    return Request{.type = RequestType::Market,
                   .id = next_id_++,
                   .side = side_pick_(rng_) ? Side::Buy : Side::Sell,
                   .price = 0,  // unused: a market order has no price
                   .qty = static_cast<Qty>(qty_pick_(rng_))};
}

Request Simulator::next() {
    // One Gaussian step of the fair-value random walk per event.
    fair_value_ += walk_step_(rng_);

    const double pick = event_pick_(rng_);

    if (pick < cfg_.limit_rate) {
        return make_limit();
    }
    if (pick < cfg_.limit_rate + cfg_.market_rate) {
        return make_market();
    }

    // Cancel. With nothing outstanding there is nothing to cancel, so emit a
    // limit order instead -- which is also what keeps the book from starving
    // at the very start of a run.
    if (outstanding_.empty()) {
        return make_limit();
    }

    // Pick one uniformly, then swap-and-pop so it is not chosen twice. O(1),
    // and it does not preserve order, which does not matter here.
    std::uniform_int_distribution<std::size_t> idx(0, outstanding_.size() - 1);
    const std::size_t i = idx(rng_);
    const OrderId victim = outstanding_[i];
    outstanding_[i] = outstanding_.back();
    outstanding_.pop_back();

    return Request{.type = RequestType::Cancel, .id = victim};
}

}  // namespace matching
