#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Lock-free open-addressing SRV → SRVBinding map
// ═══════════════════════════════════════════════════════════════════
//
//  Hot-path design (*SetShaderResources):
//    • Lookup() is completely wait-free: hash → bounded linear probe.
//    • Zero mutexes, zero CAS, zero heap allocations on read path.
//
//  Cold-path (CreateShaderResourceView / Sentinel Release / Compact):
//    • Serialized with `writer_mutex_` so concurrent resource-loading
//      threads calling CreateShaderResourceView never race with each
//      other on tombstone reuse or value publication.
//    • Stores `value` BEFORE publishing `key` (release/acquire pair),
//      guaranteeing wait-free readers never observe a half-written slot.
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <d3d11.h>

#include "core/vstc_config.h"

namespace vstc {

struct SRVBinding;
class  VSTCCore;

// ── COM destruction sentinel attached via SetPrivateDataInterface ─
//  When D3D11 destroys an srv_low whose game refcount hits 0, D3D11
//  synchronously calls Release() on this sentinel, which removes the
//  SRV from SRVMap and decrements ManagedTexture::ref_count.
class SRVLifetimeSentinel final : public IUnknown {
public:
    SRVLifetimeSentinel(SRVBinding* binding, VSTCCore* core)
        : binding_(binding), core_(core) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            AddRef();
            *ppv = static_cast<IUnknown*>(this);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) {
            OnDestroyed();
            delete this;
        }
        return c;
    }

private:
    void OnDestroyed();  // Out-of-line in manager implementation

    SRVBinding*        binding_;
    VSTCCore*          core_;
    std::atomic<ULONG> ref_count_{1};
};

// {4A1D92B0-8C3E-4F12-9A7B-12E4D6C8B0F3}
static const GUID IID_VSTCSRV_Sentinel = {
    0x4a1d92b0, 0x8c3e, 0x4f12,
    { 0x9a, 0x7b, 0x12, 0xe4, 0xd6, 0xc8, 0xb0, 0xf3 }
};

class SRVMap {
public:
    static constexpr std::size_t kCapacity    = config::kSRVMapCapacity;
    static constexpr std::size_t kMaxProbeLen = config::kSRVMapMaxProbeLen;

    SRVMap() : slots_(std::make_unique<Slot[]>(kCapacity)) { Clear(); }

    // ── Hot path: wait-free lookup ────────────────────────────────
    [[nodiscard]]
    SRVBinding* Lookup(ID3D11ShaderResourceView* srv) const noexcept {
        if (!srv) return nullptr;
        std::size_t idx = Hash(srv);
        for (std::size_t probe = 0; probe < kMaxProbeLen; ++probe) {
            const auto k = slots_[idx].key.load(std::memory_order_acquire);
            if (k == srv)
                return slots_[idx].value.load(std::memory_order_acquire);
            if (k == nullptr)
                return nullptr;
            idx = (idx + 1) & kMask;
        }
        return nullptr;
    }

    // ── Cold path: insert (thread-safe across loading threads) ────
    bool Insert(ID3D11ShaderResourceView* srv, SRVBinding* binding) {
        if (!srv || !binding) return false;
        std::lock_guard lock(writer_mutex_);

        std::size_t idx = Hash(srv);
        std::size_t first_tombstone = kInvalidIndex;

        for (std::size_t probe = 0; probe < kCapacity; ++probe) {
            const auto k = slots_[idx].key.load(std::memory_order_relaxed);
            if (k == srv) {
                slots_[idx].value.store(binding, std::memory_order_release);
                return true;
            }
            if (k == kTombstone && first_tombstone == kInvalidIndex) {
                first_tombstone = idx;
            }
            if (k == nullptr) {
                const std::size_t target = (first_tombstone != kInvalidIndex) ? first_tombstone : idx;
                if (first_tombstone != kInvalidIndex)
                    tombstones_.fetch_sub(1, std::memory_order_relaxed);
                // Publish value BEFORE key so wait-free Lookup never sees null value.
                slots_[target].value.store(binding, std::memory_order_relaxed);
                slots_[target].key.store(srv, std::memory_order_release);
                count_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            idx = (idx + 1) & kMask;
        }

        if (first_tombstone != kInvalidIndex) {
            tombstones_.fetch_sub(1, std::memory_order_relaxed);
            slots_[first_tombstone].value.store(binding, std::memory_order_relaxed);
            slots_[first_tombstone].key.store(srv, std::memory_order_release);
            count_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    // ── Cold path: tombstone removal ──────────────────────────────
    void Remove(ID3D11ShaderResourceView* srv) {
        if (!srv) return;
        std::lock_guard lock(writer_mutex_);

        std::size_t idx = Hash(srv);
        for (std::size_t probe = 0; probe < kCapacity; ++probe) {
            const auto k = slots_[idx].key.load(std::memory_order_relaxed);
            if (k == srv) {
                slots_[idx].key.store(kTombstone, std::memory_order_release);
                slots_[idx].value.store(nullptr, std::memory_order_release);
                count_.fetch_sub(1, std::memory_order_relaxed);
                tombstones_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (k == nullptr) return;
            idx = (idx + 1) & kMask;
        }
    }

    // ── Maintenance: reclaim tombstones (Present between frames) ──
    void CompactIfNeeded() {
        if (tombstones_.load(std::memory_order_relaxed) < (kCapacity / 8))
            return;

        std::lock_guard lock(writer_mutex_);
        struct Entry { ID3D11ShaderResourceView* k; SRVBinding* v; };
        std::vector<Entry> live;
        live.reserve(count_.load(std::memory_order_relaxed));

        for (std::size_t i = 0; i < kCapacity; ++i) {
            auto k = slots_[i].key.load(std::memory_order_relaxed);
            auto v = slots_[i].value.load(std::memory_order_relaxed);
            if (k != nullptr && k != kTombstone && v != nullptr)
                live.push_back({k, v});
            slots_[i].key.store(nullptr, std::memory_order_relaxed);
            slots_[i].value.store(nullptr, std::memory_order_relaxed);
        }
        count_.store(0, std::memory_order_relaxed);
        tombstones_.store(0, std::memory_order_relaxed);

        for (const auto& e : live) {
            std::size_t idx = Hash(e.k);
            while (slots_[idx].key.load(std::memory_order_relaxed) != nullptr)
                idx = (idx + 1) & kMask;
            slots_[idx].value.store(e.v, std::memory_order_relaxed);
            slots_[idx].key.store(e.k, std::memory_order_release);
            count_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void Clear() {
        std::lock_guard lock(writer_mutex_);
        for (std::size_t i = 0; i < kCapacity; ++i) {
            slots_[i].key.store(nullptr, std::memory_order_relaxed);
            slots_[i].value.store(nullptr, std::memory_order_relaxed);
        }
        count_.store(0, std::memory_order_relaxed);
        tombstones_.store(0, std::memory_order_relaxed);
    }

    [[nodiscard]] uint32_t Count() const noexcept {
        return count_.load(std::memory_order_relaxed);
    }

private:
    static constexpr std::size_t kMask         = kCapacity - 1;
    static constexpr std::size_t kInvalidIndex = static_cast<std::size_t>(-1);

    static inline ID3D11ShaderResourceView* const kTombstone =
        reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<uintptr_t>(1));

    [[nodiscard]]
    static std::size_t Hash(const void* ptr) noexcept {
        auto v = reinterpret_cast<uintptr_t>(ptr);
        v ^= (v >> 20);
        return (v >> 4) & kMask;
    }

    struct alignas(16) Slot {
        std::atomic<ID3D11ShaderResourceView*> key{nullptr};
        std::atomic<SRVBinding*>               value{nullptr};
    };

    std::unique_ptr<Slot[]> slots_;
    std::mutex              writer_mutex_;
    std::atomic<uint32_t>   count_{0};
    std::atomic<uint32_t>   tombstones_{0};
};

} // namespace vstc
