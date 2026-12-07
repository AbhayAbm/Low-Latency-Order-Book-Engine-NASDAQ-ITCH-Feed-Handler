#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "engine/order.hpp"

namespace engine {

// Open-addressed hash map from OrderId to a pool slot index.
//
// Why not std::unordered_map: it is node-based, so every lookup follows a
// pointer to a separate heap allocation, and every insert allocates. This
// table stores entries inline in one flat array, so a probe run of up to
// eight entries lands in a single 128-byte cache line.
//
// The table never grows. Capacity is a power of two at least twice
// max_orders, so the load factor can never exceed 0.5 and linear probing
// stays short (~1.5 probes on average).
class OrderIndex {
public:
    static constexpr std::uint32_t kEmpty = UINT32_MAX;

    explicit OrderIndex(std::size_t max_orders)
        : mask_(capacity_for(max_orders) - 1), table_(mask_ + 1) {}

    // Returns kEmpty if the id is not present.
    std::uint32_t find(OrderId id) const {
        for (std::size_t i = home(id);; i = (i + 1) & mask_) {
            if (table_[i].slot == kEmpty) return kEmpty;
            if (table_[i].id == id) return table_[i].slot;
        }
    }

    bool contains(OrderId id) const { return find(id) != kEmpty; }

    // Caller must have checked the id is absent.
    void insert(OrderId id, std::uint32_t slot) {
        std::size_t i = home(id);
        while (table_[i].slot != kEmpty) i = (i + 1) & mask_;
        table_[i] = Entry{id, slot};
    }

    // No-op if the id is absent.
    void erase(OrderId id) {
        std::size_t hole = home(id);
        while (table_[hole].slot != kEmpty && table_[hole].id != id) {
            hole = (hole + 1) & mask_;
        }
        if (table_[hole].slot == kEmpty) return;
        table_[hole].slot = kEmpty;

        // Backward-shift deletion, not a tombstone. Walk the rest of this
        // probe run; move an entry into the hole when the hole sits on that
        // entry's own probe path, otherwise the entry would become
        // unreachable. The hole then moves to the vacated slot.
        for (std::size_t j = (hole + 1) & mask_; table_[j].slot != kEmpty;
             j = (j + 1) & mask_) {
            const std::size_t h = home(table_[j].id);
            if (((j - h) & mask_) >= ((j - hole) & mask_)) {
                table_[hole] = table_[j];
                table_[j].slot = kEmpty;
                hole = j;
            }
        }
    }

private:
    struct Entry {
        OrderId id{};
        std::uint32_t slot{kEmpty};
    };

    static std::size_t capacity_for(std::size_t max_orders) {
        std::size_t cap = 16;
        while (cap < max_orders * 2) cap *= 2;
        return cap;
    }

    // Order ids arrive in near-sequential runs, which would collide badly
    // under a plain mask. Multiply by a large odd constant first so the high
    // bits mix down into the ones the mask keeps.
    std::size_t home(OrderId id) const {
        return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> 32) & mask_;
    }

    std::size_t mask_;
    std::vector<Entry> table_;
};

}  // namespace engine
