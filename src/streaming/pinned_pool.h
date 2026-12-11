#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Pre-allocated Pinned System RAM Decode Pool
// ═══════════════════════════════════════════════════════════════════
//
//  Pre-allocates a fixed 64 MB region via VirtualAlloc + VirtualLock
//  subdivided into 4 × 16 MB slots (each fits up to 4K BC7 Mip 0).
//
//  Why Pinned RAM?
//    • Worker thread CANNOT Map(D3D11_MAP_WRITE) on a STAGING
//      texture via a Deferred Context (D3D11 returns E_INVALIDARG)
//      and CANNOT touch Immediate Context.
//    • Worker decompresses LZ4 into a lock-free acquired PinnedSlot
//      without runtime heap allocation or OS page-fault stalls.
//    • Render thread (Present) uploads from PinnedSlot → StagingPool
//      (Map + memcpy + CopySubresourceRegion), then releases the slot.
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <cstdint>
#include <memory>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include "core/vstc_config.h"
#include "core/vstc_log.h"

namespace vstc {

struct PinnedSlot {
    uint8_t*               data     = nullptr;
    uint32_t               capacity = 0;
    uint32_t               index    = 0;
    std::atomic<PinnedSlot*> next   {nullptr};
};

class PinnedPool {
public:
    bool Init(uint32_t slot_count = config::kPinnedSlotCount,
              uint32_t slot_bytes = config::kPinnedSlotBytes)
    {
        const SIZE_T total_bytes = static_cast<SIZE_T>(slot_count) * slot_bytes;
        base_ptr_ = static_cast<uint8_t*>(
            ::VirtualAlloc(nullptr, total_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!base_ptr_) {
            VSTC_ERROR("PinnedPool", "VirtualAlloc(%zu MB) failed (err=%lu)",
                       total_bytes / (1024 * 1024), ::GetLastError());
            return false;
        }

        // Best-effort page lock; if quota rejects VirtualLock, touch every 4KB page
        // so physical memory is committed upfront without runtime page-fault spikes.
        locked_ = (::VirtualLock(base_ptr_, total_bytes) != FALSE);
        if (!locked_) {
            for (SIZE_T off = 0; off < total_bytes; off += 4096) {
                volatile uint8_t* p = base_ptr_ + off;
                *p = 0;
            }
        }

        total_bytes_ = total_bytes;
        slots_ = std::make_unique<PinnedSlot[]>(slot_count);
        for (uint32_t i = 0; i < slot_count; ++i) {
            slots_[i].data     = base_ptr_ + static_cast<SIZE_T>(i) * slot_bytes;
            slots_[i].capacity = slot_bytes;
            slots_[i].index    = i;
            Release(&slots_[i]);
        }

        VSTC_LOG("PinnedPool", "Allocated %u slots × %u MB (%zu MB, locked=%s)",
                 slot_count, slot_bytes / (1024 * 1024),
                 total_bytes / (1024 * 1024), locked_ ? "yes" : "no");
        return true;
    }

    // ── Acquire a slot (lock-free; returns nullptr if exhausted) ──
    [[nodiscard]] PinnedSlot* Acquire() noexcept {
        PinnedSlot* head = free_head_.load(std::memory_order_acquire);
        while (head) {
            PinnedSlot* next = head->next.load(std::memory_order_relaxed);
            if (free_head_.compare_exchange_weak(head, next,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                head->next.store(nullptr, std::memory_order_relaxed);
                return head;
            }
        }
        return nullptr;
    }

    // ── Return slot to free list (lock-free) ──────────────────────
    void Release(PinnedSlot* slot) noexcept {
        if (!slot) return;
        PinnedSlot* head = free_head_.load(std::memory_order_relaxed);
        do {
            slot->next.store(head, std::memory_order_relaxed);
        } while (!free_head_.compare_exchange_weak(head, slot,
                     std::memory_order_release, std::memory_order_relaxed));
    }

    void Shutdown() {
        if (base_ptr_) {
            if (locked_) {
                ::VirtualUnlock(base_ptr_, total_bytes_);
                locked_ = false;
            }
            ::VirtualFree(base_ptr_, 0, MEM_RELEASE);
            base_ptr_    = nullptr;
            total_bytes_ = 0;
        }
        slots_.reset();
        free_head_.store(nullptr, std::memory_order_relaxed);
    }

    ~PinnedPool() { Shutdown(); }

private:
    uint8_t*                      base_ptr_    = nullptr;
    SIZE_T                        total_bytes_ = 0;
    bool                          locked_      = false;
    std::unique_ptr<PinnedSlot[]> slots_;
    std::atomic<PinnedSlot*>      free_head_{nullptr};
};

} // namespace vstc
