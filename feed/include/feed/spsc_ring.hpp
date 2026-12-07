#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

namespace feed {

// Bytes to keep between two variables so they never share a cache line.
//
// Measured on this machine: `sysctl hw.cachelinesize` reports 128 on Apple
// Silicon, where x86 reports 64. A test checks this constant against the
// machine rather than trusting the number here.
//
// std::hardware_destructive_interference_size would be the standard way to ask,
// but libc++ does not provide it, so the value is stated and verified instead.
inline constexpr std::size_t kCacheLine = 128;

// Lock-free queue for exactly one producer thread and one consumer thread.
//
// That restriction is the whole design. Each index has exactly one writer, so
// no thread ever competes for one: there is no compare-and-swap, no retry
// loop, and no lock. A multi-producer queue cannot do this, because two
// threads might try to claim the same slot.
//
// Correctness rests on one release/acquire pair. The producer fills a slot and
// then stores the write index with release; the consumer loads that index with
// acquire and then reads the slot. The pairing guarantees the slot's contents
// are visible to the consumer before the index that advertises them, which is
// the minimum synchronisation that is actually correct here.
//
// Capacity must be a power of two so that masking replaces a modulo. The
// counters themselves are never wrapped, only the index derived from them, so
// "empty" (read == write) and "full" (write - read == Capacity) cannot be
// confused and no slot is wasted to tell them apart.
template <typename T, std::size_t Capacity>
class SpscRing {
    static_assert(Capacity >= 2, "a ring of one slot is a variable");
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>,
                  "slots are overwritten in place, so T must not own anything");

public:
    static constexpr std::size_t capacity() { return Capacity; }

    // --- producer side, in place ---
    //
    // reserve() hands back the next free slot so it can be filled directly --
    // by recv() writing into it, for instance -- and commit() publishes it.
    // That is one copy rather than two for a large T, which is why these
    // exist alongside push(): the receive path fills a slot from a syscall,
    // and copying a 2 KB packet twice to get it there is pure waste.
    //
    // Only the producer thread may call these, commit() must follow the
    // reserve() it belongs to, and reserving twice without committing hands
    // back the same slot.
    T* reserve() {
        const std::size_t w = write_.index.load(std::memory_order_relaxed);

        // The cached read index is a stale lower bound: the consumer only ever
        // moves it forward, so if the ring looked non-full it still is. Only
        // when it looks full is the real value worth the cross-core read.
        if (w - write_.cached_other == Capacity) {
            write_.cached_other = read_.index.load(std::memory_order_acquire);
            if (w - write_.cached_other == Capacity) {
                return nullptr;
            }
        }
        return &slots_[w & (Capacity - 1)];
    }

    void commit() {
        const std::size_t w = write_.index.load(std::memory_order_relaxed);
        // Release: everything written into the slot above is visible before
        // the index that advertises it.
        write_.index.store(w + 1, std::memory_order_release);
    }

    // --- consumer side, in place ---
    //
    // peek() returns the next item without copying it out, and consume()
    // releases the slot. The pointer is valid only until consume(), after
    // which the producer may overwrite it.
    const T* peek() {
        const std::size_t r = read_.index.load(std::memory_order_relaxed);

        if (r == read_.cached_other) {
            // Acquire: pairs with the producer's release store, so the slot
            // contents are guaranteed visible.
            read_.cached_other = write_.index.load(std::memory_order_acquire);
            if (r == read_.cached_other) {
                return nullptr;
            }
        }
        return &slots_[r & (Capacity - 1)];
    }

    void consume() {
        const std::size_t r = read_.index.load(std::memory_order_relaxed);
        read_.index.store(r + 1, std::memory_order_release);
    }

    // --- by value, for small T where a copy costs nothing ---

    // Producer side only. Returns false if the ring is full; the caller
    // decides whether to drop, block, or back off.
    bool push(const T& value) {
        T* slot = reserve();
        if (slot == nullptr) return false;
        *slot = value;
        commit();
        return true;
    }

    // Consumer side only. Returns false if the ring is empty.
    bool pop(T& out) {
        const T* slot = peek();
        if (slot == nullptr) return false;
        out = *slot;
        consume();
        return true;
    }

    // Approximate: either side may have moved by the time this returns, so it
    // is for diagnostics, never for deciding whether a push or pop will work.
    std::size_t size_approx() const {
        const std::size_t w = write_.index.load(std::memory_order_acquire);
        const std::size_t r = read_.index.load(std::memory_order_acquire);
        return w - r;
    }

    bool empty_approx() const { return size_approx() == 0; }

private:
    // Each side's index and its cached view of the other side live together on
    // one cache line, and nothing else shares it. Without this padding the two
    // cores bounce a single line between them on every operation -- false
    // sharing, which costs more than the synchronisation itself.
    struct alignas(kCacheLine) Side {
        std::atomic<std::size_t> index{0};
        // This side's stale view of the opposite index. Only this side's
        // thread touches it, so it needs no atomicity -- just its own line.
        std::size_t cached_other{0};
    };

    Side write_;
    Side read_;
    // Slots are embedded rather than heap allocated, so the ring is one
    // contiguous object with no pointer to chase. A large ring therefore
    // belongs on the heap, not the stack -- sizeof is Capacity * sizeof(T).
    alignas(kCacheLine) T slots_[Capacity];
};

}  // namespace feed
