#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Lock-free Single-Producer Single-Consumer ring
// ═══════════════════════════════════════════════════════════════════
//
//  Used for:
//    • UpgradeRequest   (render thread → worker thread)
//    • UpgradeResult    (worker thread → render thread)
//
//  Guarantees:
//    • Wait-free try_push / try_pop (bounded, no CAS loop)
//    • No allocations, no locks
//    • Cache-line–separated head/tail to avoid false sharing
//
// ═══════════════════════════════════════════════════════════════════
#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>

namespace vstc {

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line padding on head_/tail_
#endif

template <typename T, std::size_t Capacity>
class SPSCRing {
    static_assert(Capacity > 0 && (Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of 2");
    static_assert(std::is_trivially_copyable_v<T>,
                  "Element type must be trivially copyable");

public:
    // ── Producer (single writer thread) ───────────────────────────
    [[nodiscard]] bool try_push(const T& item) noexcept {
        const std::size_t h    = head_.load(std::memory_order_relaxed);
        const std::size_t next = (h + 1) & kMask;
        // If next == tail, the buffer is full.
        if (next == tail_.load(std::memory_order_acquire))
            return false;
        buffer_[h] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    // ── Consumer (single reader thread) ───────────────────────────
    [[nodiscard]] bool try_pop(T& item) noexcept {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        // If tail == head, the buffer is empty.
        if (t == head_.load(std::memory_order_acquire))
            return false;
        item = buffer_[t];
        tail_.store((t + 1) & kMask, std::memory_order_release);
        return true;
    }

    // ── Observers (approximate – may race with producer/consumer) ─
    [[nodiscard]] bool empty() const noexcept {
        return tail_.load(std::memory_order_acquire)
            == head_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::size_t size_approx() const noexcept {
        const auto h = head_.load(std::memory_order_acquire);
        const auto t = tail_.load(std::memory_order_acquire);
        return (h - t) & kMask;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return Capacity - 1;  // One slot reserved as sentinel
    }

private:
    static constexpr std::size_t kMask = Capacity - 1;

    // Separate cache lines to prevent false sharing between producer and consumer.
    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};

    std::array<T, Capacity> buffer_{};
};

#ifdef _MSC_VER
#pragma warning(pop)
#endif

} // namespace vstc
