#pragma once

#include <cstdint>

namespace engine {

// Prices are integer ticks, never floating point: a price is used as an array
// index, and an index has to be exact. 0.1 + 0.2 != 0.3 in floating point.
using Tick    = std::int64_t;
using OrderId = std::uint64_t;
using Qty     = std::uint32_t;

enum class Side : std::uint8_t { Buy, Sell };

// One resting order. Orders are the nodes of a doubly linked list -- one list
// per price level, kept in arrival order. The prev/next pointers live inside
// the Order itself ("intrusive"), so there is no separate node to allocate and
// the pointers share a cache line with the data.
//
// Fields are declared largest-first to minimise padding: this layout is 40
// bytes, while shuffling the same six fields can reach 48.
//
// The lists are null-terminated, not sentinel-terminated. Sentinels would make
// unlinking branch-free, but they cost two nodes per price level across an
// array that is mostly empty, and add an indirection to every traversal.
struct Order {
    OrderId id{};
    Tick    price{};
    Qty     qty{};   // quantity still open, not the original size
    Side    side{};
    Order*  prev{};  // older order at this price
    Order*  next{};  // newer order at this price
};

// All orders resting at one price, oldest first.
//   head fills first (earliest arrival), tail is where new orders join.
struct PriceLevel {
    Order* head{};
    Order* tail{};
    Qty    total_qty{};  // cached sum, so depth needs no list walk

    bool empty() const { return head == nullptr; }
};

}  // namespace engine
