// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Core Scheduler & Lock-Free Structures Unit Tests
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <d3d11.h>
#include <dxgi1_4.h>

#include "codec/bcn_cpu_codec.h"
#include "codec/neural_latent_codec.h"
#include "core/bcn_utils.h"
#include "core/managed_texture.h"
#include "core/vstc_settings.h"
#include "dump/dds_io.h"
#include "dump/texture_dumper.h"
#include "entry/process_filter.h"
#include "gpu/dx12_compute_backend.h"
#include "hash/texture_fingerprint.h"
#include "manager/deferred_release.h"
#include "manager/lru_scheduler.h"
#include "manager/srv_map.h"
#include "manager/texture_registry.h"
#include "pak/ntcpak_archive.h"
#include "pak/ntcpak_builder.h"
#include "pak/zip_reader.h"
#include "streaming/spsc_ring.h"

namespace {

#define TEST_CHECK(cond, msg)                                              \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "[UNIT FAIL] %s (line %d)\n", (msg), __LINE__); \
            return 1;                                                      \
        }                                                                  \
    } while (0)

// Minimal mock COM objects for testing DeferredReleaseQueue & LRUScheduler
class MockCOMObject final : public IUnknown {
public:
    explicit MockCOMObject(std::atomic<int>& alive_counter)
        : alive_(alive_counter)
    {
        alive_.fetch_add(1, std::memory_order_relaxed);
    }
    ~MockCOMObject() {
        alive_.fetch_sub(1, std::memory_order_relaxed);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (c == 0) delete this;
        return c;
    }
private:
    std::atomic<int>&  alive_;
    std::atomic<ULONG> refs_{1};
};

int TestLRUHysteresisAndDeferredRelease() {
    using namespace vstc;
    TextureRegistry      registry;
    DeferredReleaseQueue deferred;
    LRUScheduler         lru;

    std::atomic<int> live_com_objects{0};

    // Budget = 1000 MB; High = 820 MB, Low = 720 MB.
    // Create 30 Hot 4096x4096 BC7 textures (~21.33 MB full mip chain each).
    constexpr uint64_t kBudget = 1000ull * 1024 * 1024;
    constexpr uint32_t kCount  = 30;

    std::vector<ManagedTexture*> tex_ptrs;
    for (uint32_t i = 0; i < kCount; ++i) {
        auto t = std::make_unique<ManagedTexture>();
        t->id = i + 1;
        t->fingerprint = 0x1000ULL + i;
        t->original_desc.Width     = 4096;
        t->original_desc.Height    = 4096;
        t->original_desc.MipLevels = 13;
        t->original_desc.Format    = DXGI_FORMAT_BC7_UNORM;
        t->last_used_frame.store(i + 1, std::memory_order_relaxed);  // LRU: id 1 is oldest
        t->state.store(TextureState::Hot_FullMip, std::memory_order_relaxed);

        auto* mock_tex = reinterpret_cast<ID3D11Texture2D*>(new MockCOMObject(live_com_objects));
        auto* mock_srv_low  = reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<uintptr_t>(0x10000 + i * 0x20));
        auto* mock_srv_full = reinterpret_cast<ID3D11ShaderResourceView*>(new MockCOMObject(live_com_objects));

        auto binding = std::make_unique<SRVBinding>();
        binding->owner   = t.get();
        binding->srv_low = mock_srv_low;
        binding->srv_full.store(mock_srv_full, std::memory_order_relaxed);
        binding->active_srv.store(mock_srv_full, std::memory_order_relaxed);
        t->srv_bindings.push_back(std::move(binding));
        t->tex_full.store(mock_tex, std::memory_order_relaxed);

        auto* wrap = reinterpret_cast<ID3D11Texture2D*>(static_cast<uintptr_t>(0x20000 + i * 0x20));
        auto* low  = reinterpret_cast<ID3D11Texture2D*>(static_cast<uintptr_t>(0x30000 + i * 0x20));
        tex_ptrs.push_back(registry.Register(std::move(t), wrap, low));
    }
    TEST_CHECK(live_com_objects.load() == 60, "Initial mock objects should be 60");

    // Frame 100: VRAM hits 850 MB (85% >= 82% high watermark).
    // Expected: evict ONLY enough LRU textures (~130 MB = ~7 textures) to reach <= 720 MB, NOT all 30!
    VRAMInfo info{};
    info.budget_bytes   = kBudget;
    info.usage_bytes    = 850ull * 1024 * 1024;
    info.usage_fraction = 0.85f;
    info.above_high     = true;
    info.below_low      = false;

    const uint32_t evicted_f100 = lru.RunEvictionWithBudget(info, registry, deferred, 100, 5000);
    TEST_CHECK(evicted_f100 > 0 && evicted_f100 < 10, "Should evict ~7 textures to hit 72%, not all 30");
    TEST_CHECK(lru.IsPressureLocked(), "Pressure lock must engage when eviction / >=82% occurs");
    TEST_CHECK(!lru.CanPromoteAfterCooldown(tex_ptrs[0], 500, 100000, 0.50),
               "Locked scheduler must reject ALL upgrades regardless of frame/VRAM");

    // Verify LRU ordering: oldest textures (id 1..evicted_f100) evicted, newer ones stayed Hot!
    for (uint32_t i = 0; i < kCount; ++i) {
        const auto st = tex_ptrs[i]->state.load();
        if (i < evicted_f100) {
            TEST_CHECK(st == TextureState::Cold_LowMip, "Oldest textures must be evicted first");
            TEST_CHECK(tex_ptrs[i]->srv_bindings[0]->active_srv.load() ==
                       tex_ptrs[i]->srv_bindings[0]->srv_low, "Evicted SRV must revert to srv_low");
        } else {
            TEST_CHECK(st == TextureState::Hot_FullMip, "Newer textures must stay Hot_FullMip");
        }
    }

    // COM objects must NOT be released before 8 frames have passed
    TEST_CHECK(live_com_objects.load() == 60, "Deferred objects must remain alive on frame 100");
    TEST_CHECK(deferred.UnreleasedVramBytes() > 0 && deferred.PendingBytes() > 0,
               "Unreleased and pending VRAM must be non-zero after eviction");

    // Frames 101..107: < 8 frames elapsed + global 20-frame/500ms cooldown active -> zero cascades!
    for (uint64_t f = 101; f <= 107; ++f) {
        deferred.Tick(f, 100);
        TEST_CHECK(lru.RunEvictionWithBudget(info, registry, deferred, f, 5000u + (f - 100u) * 16u) == 0,
                   "Must not over-evict during 8-frame deferred window");
        TEST_CHECK(live_com_objects.load() == 60, "Deferred objects must remain alive before frame 108");
        TEST_CHECK(deferred.UnreleasedVramBytes() > 0, "UnreleasedVramBytes must stay non-zero before frame 108");
    }

    // Frame 108 with GPU still at frame 99: GPU fence must hold evicted resources!
    deferred.Tick(108, 99);
    TEST_CHECK(live_com_objects.load() == 60,
               "GPU fence lag (< retire_frame) must block premature COM release");

    // Frame 108 with GPU at frame 100: >= 8 frames elapsed + GPU completed -> frees evicted tex_full + srv_full!
    // CRITICAL: PendingBytes() MUST STILL remain non-zero for 5 extra post-Release DXGI grace frames (108..112)!
    deferred.Tick(108, 100);
    TEST_CHECK(live_com_objects.load() == static_cast<int>(60 - evicted_f100 * 2),
               "Frame 108 must release evicted tex_full and srv_full");
    TEST_CHECK(deferred.UnreleasedVramBytes() == 0, "UnreleasedVramBytes must drop to 0 on frame 108");
    TEST_CHECK(deferred.PendingBytes() > 0, "PendingBytes must stay held across 5-frame post-Release DXGI grace window");

    for (uint64_t f = 109; f <= 112; ++f) {
        deferred.Tick(f, 100);
        TEST_CHECK(deferred.PendingBytes() > 0, "PendingBytes grace window must cover frames 108..112");
        TEST_CHECK(lru.RunEvictionWithBudget(info, registry, deferred, f, 5000u + (f - 100u) * 16u) == 0,
                   "Must not fire cascading eviction during grace + cooldown window");
    }

    // Frame 113 (108 + 5): post-Release DXGI grace expires -> PendingBytes drops to 0!
    deferred.Tick(113, 110);
    TEST_CHECK(deferred.PendingBytes() == 0, "PendingBytes must drop to 0 after 8+5 frames");

    // Global eviction cooldown check (20 frames / 500ms from frame 100 / 5000ms):
    // Even with PendingBytes == 0 and VRAM >= 82%, frames 113..119 AND now_ms < 5500 must NOT trigger a 2nd wave!
    TEST_CHECK(lru.RunEvictionWithBudget(info, registry, deferred, 119, 6000) == 0,
               "Global eviction cooldown must block eviction before 20 frames elapsed");
    TEST_CHECK(lru.RunEvictionWithBudget(info, registry, deferred, 125, 5400) == 0,
               "Global eviction cooldown must block eviction before 500ms elapsed");
    const uint32_t evicted_f125 = lru.RunEvictionWithBudget(info, registry, deferred, 125, 5600);
    TEST_CHECK(evicted_f125 > 0, "Global eviction may resume only after >=20 frames AND >=500ms");
    deferred.Tick(133, 125);
    deferred.Tick(138, 133);
    TEST_CHECK(deferred.PendingBytes() == 0, "Second eviction batch must drain cleanly");

    // Physical VRAM < LowWatermark (72%) must hold for 10 consecutive frames before pressure lock releases!
    VRAMInfo low_info = info;
    low_info.usage_bytes    = 700ULL * 1024ULL * 1024ULL;
    low_info.usage_fraction = 0.70f;
    low_info.above_high     = false;
    low_info.below_low      = true;
    for (uint32_t k = 0; k < config::kVRAMPressureUnlockFrames - 1u; ++k) {
        lru.RunEvictionWithBudget(low_info, registry, deferred, 139u + k, 5700u + k * 16u);
        TEST_CHECK(lru.IsPressureLocked(), "Pressure lock must stay engaged before 10 consecutive <72% frames");
    }
    lru.RunEvictionWithBudget(low_info, registry, deferred, 139u + config::kVRAMPressureUnlockFrames - 1u, 5900u);
    TEST_CHECK(!lru.IsPressureLocked(), "Pressure lock must release after 10 consecutive <72% frames");

    // Per-texture cooldown checks on evicted texture (evicted at frame=100, ms=5000)
    ManagedTexture* ev_tex = tex_ptrs[0];
    TEST_CHECK(!lru.CanPromoteAfterCooldown(ev_tex, 200u, 9000u, 0.65),
               "Cooldown must block re-promotion before 180 frames at >=60% VRAM");
    TEST_CHECK(!lru.CanPromoteAfterCooldown(ev_tex, 290u, 6500u, 0.65),
               "Cooldown must block re-promotion before 3.0s elapsed at >=60% VRAM");
    TEST_CHECK(lru.CanPromoteAfterCooldown(ev_tex, 290u, 8500u, 0.65),
               "Texture must become promotable after >=180 frames AND >=3.0s");
    TEST_CHECK(lru.CanPromoteAfterCooldown(ev_tex, 120u, 5200u, 0.55),
               "Cooldown must bypass when physical VRAM < 60%");

    // Clean up remaining live mock objects
    for (auto* t : tex_ptrs) {
        if (auto* sf = t->srv_bindings[0]->srv_full.exchange(nullptr))
            reinterpret_cast<IUnknown*>(sf)->Release();
        if (auto* tf = t->tex_full.exchange(nullptr))
            reinterpret_cast<IUnknown*>(tf)->Release();
    }
    registry.Clear();
    TEST_CHECK(live_com_objects.load() == 0, "All mock objects must be released");
    std::printf("[Unit] LRU 82%%->72%% hysteresis + 8f release + 5f grace + 20f cooldown PASSED (ev1=%u, ev2=%u)\n",
                evicted_f100, evicted_f125);
    return 0;
}

int TestSPSCRingMultiThread() {
    using namespace vstc;
    SPSCRing<uint64_t, 256> ring;
    constexpr uint64_t kTotal = 200000;
    std::atomic<bool> ok{true};

    std::thread producer([&]() {
        for (uint64_t i = 1; i <= kTotal; ++i) {
            while (!ring.try_push(i)) {
                std::this_thread::yield();
            }
        }
    });
    std::thread consumer([&]() {
        uint64_t expected = 1;
        while (expected <= kTotal) {
            uint64_t val = 0;
            if (ring.try_pop(val)) {
                if (val != expected) ok.store(false);
                ++expected;
            } else {
                std::this_thread::yield();
            }
        }
    });
    producer.join();
    consumer.join();

    TEST_CHECK(ok.load() && ring.empty(), "SPSC FIFO order failed");
    std::printf("[Unit] SPSCRing 200k multi-thread FIFO test PASSED\n");
    return 0;
}

int TestSRVMapTombstonesAndCompaction() {
    using namespace vstc;
    SRVMap map;
    constexpr std::size_t N = 12000;

    std::vector<SRVBinding> bindings(N);
    std::vector<ID3D11ShaderResourceView*> keys(N);
    for (std::size_t i = 0; i < N; ++i) {
        keys[i] = reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<uintptr_t>(0x100000 + i * 0x20));
        bindings[i].srv_low = keys[i];
        TEST_CHECK(map.Insert(keys[i], &bindings[i]), "SRVMap Insert failed");
    }
    TEST_CHECK(map.Count() == N, "SRVMap count mismatch after inserts");

    // Remove 9,000 entries to exceed tombstone threshold (65536 / 8 = 8192)
    for (std::size_t i = 0; i < 9000; ++i) {
        map.Remove(keys[i]);
    }
    map.CompactIfNeeded();
    TEST_CHECK(map.Count() == N - 9000, "SRVMap count mismatch after compact");

    for (std::size_t i = 0; i < N; ++i) {
        auto* got = map.Lookup(keys[i]);
        if (i < 9000) {
            TEST_CHECK(got == nullptr, "Removed key still found");
        } else {
            TEST_CHECK(got == &bindings[i], "Live key lost after compaction");
        }
    }
    std::printf("[Unit] SRVMap 12k insert/remove/compact wait-free lookup test PASSED\n");
    return 0;
}

int TestDeferredReleaseConcurrentEnqueue() {
    using namespace vstc;
    DeferredReleaseQueue deferred;
    std::atomic<int> live_objects{0};

    constexpr int kProducers     = 4;
    constexpr int kPerProducer   = 200;
    constexpr uint64_t kBytes    = 1024ull * 1024ull;
    std::atomic<uint64_t> cur_frame{1};
    std::atomic<int> done_producers{0};

    std::vector<std::thread> producers;
    for (int t = 0; t < kProducers; ++t) {
        producers.emplace_back([&]() {
            for (int i = 0; i < kPerProducer; ++i) {
                auto* obj = new MockCOMObject(live_objects);
                deferred.Enqueue(obj, cur_frame.load(std::memory_order_acquire), kBytes);
                std::this_thread::yield();
            }
            done_producers.fetch_add(1, std::memory_order_release);
        });
    }

    while (done_producers.load(std::memory_order_acquire) < kProducers ||
           deferred.PendingCount() > 0 ||
           deferred.PendingBytes() > 0)
    {
        const uint64_t f = cur_frame.fetch_add(1, std::memory_order_acq_rel) + 1;
        deferred.Tick(f);
        std::this_thread::yield();
    }

    for (auto& th : producers) th.join();

    TEST_CHECK(deferred.PendingCount() == 0, "Deferred queue should drain cleanly");
    TEST_CHECK(deferred.UnreleasedVramBytes() == 0, "UnreleasedVramBytes should be 0 after drain");
    TEST_CHECK(deferred.PendingBytes() == 0, "PendingBytes should be 0 after drain");
    TEST_CHECK(live_objects.load() == 0, "All MockCOMObjects must be released exactly once");
    std::printf("[Unit] DeferredReleaseQueue concurrent enqueue/tick test PASSED\n");
    return 0;
}

int TestFingerprintDeterminismAndTwoMipFallback() {
    using namespace vstc;
    D3D11_TEXTURE2D_DESC d1{};
    d1.Width     = 2048;
    d1.Height    = 2048;
    d1.ArraySize = 1;
    d1.MipLevels = 12;
    d1.Format    = DXGI_FORMAT_BC7_UNORM;

    std::vector<uint8_t> mip1(1024u * 1024u, 0x3Au);
    std::vector<uint8_t> mip2(512u * 512u, 0x5Cu);
    const uint64_t fp_a = ComputeTextureFingerprint(
        d1, mip1.data(), static_cast<uint32_t>(mip1.size()),
        mip2.data(), static_cast<uint32_t>(mip2.size()));
    const uint64_t fp_b = ComputeTextureFingerprint(
        d1, mip1.data(), static_cast<uint32_t>(mip1.size()),
        mip2.data(), static_cast<uint32_t>(mip2.size()));
    TEST_CHECK(fp_a != 0 && fp_a == fp_b, "Fingerprint must be deterministic");

    d1.ArraySize = 2;
    const uint64_t fp_arr = ComputeTextureFingerprint(
        d1, mip1.data(), static_cast<uint32_t>(mip1.size()),
        mip2.data(), static_cast<uint32_t>(mip2.size()));
    TEST_CHECK(fp_arr != fp_a, "Fingerprint must include ArraySize");

    D3D11_TEXTURE2D_DESC d2{};
    d2.Width     = 1024;
    d2.Height    = 1024;
    d2.ArraySize = 1;
    d2.MipLevels = 2;
    d2.Format    = DXGI_FORMAT_BC1_UNORM;
    const uint64_t fp_2mip = ComputeTextureFingerprint(
        d2, mip1.data(), static_cast<uint32_t>(mip1.size()), nullptr, 0);
    TEST_CHECK(fp_2mip != 0, "2-mip fallback fingerprint must be non-zero");

    // Verify Format Family Normalization (TYPELESS / UNORM / UNORM_SRGB) + RowPitch padding invariance
    {
        D3D11_TEXTURE2D_DESC dt = {};
        dt.Width     = 1024;
        dt.Height    = 1024;
        dt.ArraySize = 1;
        dt.MipLevels = 11;
        dt.Format    = DXGI_FORMAT_BC1_UNORM;

        const uint32_t w1 = 512, h1 = 512;
        const uint32_t w2 = 256, h2 = 256;
        const uint32_t rp1 = bcn::RowPitch(DXGI_FORMAT_BC1_UNORM, w1);
        const uint32_t rp2 = bcn::RowPitch(DXGI_FORMAT_BC1_UNORM, w2);
        const uint32_t by1 = bcn::BlockCountY(h1);
        const uint32_t by2 = bcn::BlockCountY(h2);

        std::vector<uint8_t> compact1(static_cast<std::size_t>(rp1) * by1, 0x3Au);
        std::vector<uint8_t> compact2(static_cast<std::size_t>(rp2) * by2, 0x5Cu);
        for (std::size_t i = 0; i < compact1.size(); i += 7) compact1[i] = static_cast<uint8_t>(i & 0xFFu);

        const uint64_t fp_compact = ComputeTextureFingerprint(
            dt, compact1.data(), static_cast<uint32_t>(compact1.size()),
            compact2.data(), static_cast<uint32_t>(compact2.size()));

        const uint32_t pad_rp1 = rp1 + 128u;
        const uint32_t pad_rp2 = rp2 + 64u;
        std::vector<uint8_t> padded1(static_cast<std::size_t>(pad_rp1) * by1, 0xAAu);
        std::vector<uint8_t> padded2(static_cast<std::size_t>(pad_rp2) * by2, 0x55u);
        for (uint32_t r = 0; r < by1; ++r) {
            std::memcpy(padded1.data() + static_cast<std::size_t>(r) * pad_rp1,
                        compact1.data() + static_cast<std::size_t>(r) * rp1, rp1);
        }
        for (uint32_t r = 0; r < by2; ++r) {
            std::memcpy(padded2.data() + static_cast<std::size_t>(r) * pad_rp2,
                        compact2.data() + static_cast<std::size_t>(r) * rp2, rp2);
        }

        dt.Format = DXGI_FORMAT_BC1_TYPELESS;
        const uint64_t fp_typeless_padded = ComputeTextureFingerprintWithPitch(
            dt, padded1.data(), pad_rp1, padded2.data(), pad_rp2);
        dt.Format = DXGI_FORMAT_BC1_UNORM_SRGB;
        const uint64_t fp_srgb_padded = ComputeTextureFingerprintWithPitch(
            dt, padded1.data(), pad_rp1, padded2.data(), pad_rp2);

        TEST_CHECK(fp_typeless_padded == fp_compact && fp_srgb_padded == fp_compact,
                   "Format family + RowPitch padding must produce identical fingerprint");
    }

    std::printf("[Unit] Fingerprint ArraySize, FormatFamily, RowPitch & 2-mip fallback test PASSED (fp=%016llx)\n",
                static_cast<unsigned long long>(fp_a));
    return 0;
}

int TestDDSRoundtripAndAsyncDumper() {
    using namespace vstc;
    namespace fs = std::filesystem;

    const fs::path tmp_dir = fs::temp_directory_path() / L"vstc_unit_dump_test";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width     = 64;
    desc.Height    = 64;
    desc.MipLevels = 3;
    desc.ArraySize = 1;
    desc.Format    = DXGI_FORMAT_BC7_UNORM;

    const uint64_t chain_sz = bcn::TotalMipChainSize(desc.Format, desc.Width, desc.Height, desc.MipLevels);
    std::vector<uint8_t> mips(static_cast<std::size_t>(chain_sz), 0x42u);

    const fs::path dds_path = tmp_dir / L"roundtrip.dds";
    TEST_CHECK(WriteDDSFile(dds_path.c_str(), desc, mips.data(), static_cast<uint32_t>(mips.size())),
               "WriteDDSFile failed");

    D3D11_TEXTURE2D_DESC read_desc{};
    std::vector<uint8_t> read_mips;
    TEST_CHECK(ReadDDSFile(dds_path.c_str(), read_desc, read_mips), "ReadDDSFile failed");
    TEST_CHECK(read_desc.Width == 64 && read_desc.Height == 64 && read_desc.MipLevels == 3 &&
               read_desc.Format == DXGI_FORMAT_BC7_UNORM && read_mips == mips,
               "DDS roundtrip payload/header mismatch");

    // Legacy DX9 FourCC DDS read test (DXT1 + BC5S) + ReadDDSTopMips(first=1, count=2)
    {
        struct LegacyDDSHdr {
            uint32_t magic;
            uint32_t size, flags, height, width, pitch_or_lin, depth, mips;
            uint32_t r1[11];
            uint32_t pf_sz, pf_flags, pf_fcc, pf_rgb, pf_rm, pf_gm, pf_bm, pf_am;
            uint32_t caps, caps2, caps3, caps4, r2;
        } lhdr{};
        lhdr.magic = 0x20534444u;
        lhdr.size = 124u;
        lhdr.flags = 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u;
        lhdr.width = 64u;
        lhdr.height = 64u;
        lhdr.mips = 3u;
        lhdr.pf_sz = 32u;
        lhdr.pf_flags = 0x4u; // DDPF_FOURCC
        lhdr.pf_fcc = 0x31545844u; // 'DXT1'
        lhdr.caps = 0x1000u | 0x8u | 0x400000u;

        const uint64_t dxt1_chain = bcn::TotalMipChainSize64(DXGI_FORMAT_BC1_UNORM, 64, 64, 3);
        std::vector<uint8_t> dxt1_data(static_cast<std::size_t>(dxt1_chain), 0x77u);
        const fs::path dx9_path = tmp_dir / L"legacy_dx9_dxt1.dds";
        {
            std::ofstream out(dx9_path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(&lhdr), sizeof(lhdr));
            out.write(reinterpret_cast<const char*>(dxt1_data.data()), static_cast<std::streamsize>(dxt1_data.size()));
        }
        D3D11_TEXTURE2D_DESC dx9_desc{};
        std::vector<uint8_t> top12;
        TEST_CHECK(ReadDDSTopMips(dx9_path.c_str(), 1u, 2u, dx9_desc, top12), "ReadDDSTopMips DX9 DXT1 failed");
        const uint32_t m0_skip = bcn::SliceSize(DXGI_FORMAT_BC1_UNORM, 64, 64);
        TEST_CHECK(dx9_desc.Format == DXGI_FORMAT_BC1_UNORM &&
                   top12.size() == dxt1_data.size() - m0_skip,
                   "Legacy DX9 DXT1 partial mip read mismatch");
    }

    TextureDumper dumper;
    const uint64_t small_quota = chain_sz + 256u; // Allows 1 DDS file, blocks 2nd via quota
    TEST_CHECK(dumper.Init(tmp_dir.wstring(), small_quota, true), "Dumper Init failed");

    DumpJob j1{};
    j1.fingerprint    = 0x1111222233334444ULL;
    j1.desc           = desc;
    j1.hit_count      = 42;
    j1.full_mip_chain = mips;
    TEST_CHECK(dumper.TryEnqueue(std::move(j1)), "Enqueue job 1 failed");

    // Duplicate hash must be rejected cleanly
    DumpJob j_dup{};
    j_dup.fingerprint    = 0x1111222233334444ULL;
    j_dup.desc           = desc;
    j_dup.full_mip_chain = mips;
    TEST_CHECK(!dumper.TryEnqueue(std::move(j_dup)), "Duplicate fingerprint must be deduplicated");

    dumper.Shutdown(); // Wait for job 1 write + manifest flush

    TEST_CHECK(dumper.FilesDumped() == 1, "Expected 1 DDS dumped");
    TEST_CHECK(fs::exists(tmp_dir / L"dump_manifest.json"), "dump_manifest.json missing");
    {
        std::ifstream mf(tmp_dir / L"dump_manifest.json");
        std::string content((std::istreambuf_iterator<char>(mf)), std::istreambuf_iterator<char>());
        TEST_CHECK(content.find("1111222233334444") != std::string::npos, "Manifest missing fp");
        TEST_CHECK(content.find("\"hit_count\": 42") != std::string::npos, "Manifest missing hit_count");
    }
    fs::remove_all(tmp_dir, ec);
    std::printf("[Unit] DDS roundtrip + Async TextureDumper dedup & manifest test PASSED\n");
    return 0;
}

int TestNeuralLatentCodecAndNtcPakMmap() {
    using namespace vstc;
    namespace fs = std::filesystem;

    constexpr uint32_t W = 256, H = 256;
    std::vector<uint8_t> rgba(static_cast<std::size_t>(W) * H * 4u);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * W + x) * 4u;
            if (x < 128 && y < 128) {
                rgba[idx+0] = 240; rgba[idx+1] = 20; rgba[idx+2] = 20; rgba[idx+3] = 255;
            } else {
                rgba[idx+0] = static_cast<uint8_t>((x * 2u) & 255u);
                rgba[idx+1] = static_cast<uint8_t>((y * 2u) & 255u);
                rgba[idx+2] = 90;
                rgba[idx+3] = 255;
            }
        }
    }

    std::vector<uint8_t> bc7;
    TEST_CHECK(EncodeRGBA8ToBCnCPU(DXGI_FORMAT_BC7_UNORM, W, H, rgba.data(), bc7), "CPU BC7 encode failed");
    std::vector<uint8_t> rgba_dec;
    TEST_CHECK(DecodeBCnToRGBA8(DXGI_FORMAT_BC7_UNORM, W, H, bc7.data(), static_cast<uint32_t>(bc7.size()), rgba_dec),
               "CPU BC7 decode failed");

    std::vector<uint8_t> vnl_payload;
    TEST_CHECK(CompressRGBA8ToNeuralLatent(W, H, rgba_dec.data(), vnl_payload), "Neural compress failed");
    TEST_CHECK(vnl_payload.size() < bc7.size(), "Neural payload must compress smaller than raw BC7");

    std::vector<uint8_t> gpu_blob;
    VnlGpuHeader hdr{};
    TEST_CHECK(UnpackNeuralLatentToGpuBlob(vnl_payload.data(), static_cast<uint32_t>(vnl_payload.size()), gpu_blob, hdr),
               "UnpackNeuralLatent failed");

    std::vector<uint8_t> neural_rgba;
    TEST_CHECK(DecodeNeuralLatentGpuBlobCPU(gpu_blob.data(), static_cast<uint32_t>(gpu_blob.size()), neural_rgba),
               "CPU neural decode failed");
    // Top-left solid red quadrant must reconstruct accurately
    TEST_CHECK(neural_rgba[0] > 210 && neural_rgba[1] < 40 && neural_rgba[2] < 40,
               "Neural solid quadrant color mismatch");

    const fs::path pak_path = fs::temp_directory_path() / L"vstc_unit_test.ntcpak";
    std::vector<NtcPakInputItem> items(2);
    items[0].fingerprint         = 0xAAAABBBBCCCCDDDDULL;
    items[0].width               = W;
    items[0].height              = H;
    items[0].dxgi_format         = DXGI_FORMAT_BC7_UNORM;
    items[0].mip_levels          = 9;
    items[0].codec_id            = static_cast<uint16_t>(ColdCodecId::VstcNeuralLatent);
    items[0].unpacked_mip0_bytes = static_cast<uint32_t>(bc7.size());
    items[0].payload             = vnl_payload;

    items[1].fingerprint         = 0x123456789ABCDEF0ULL;
    items[1].width               = W;
    items[1].height              = H;
    items[1].dxgi_format         = DXGI_FORMAT_BC1_UNORM;
    items[1].mip_levels          = 9;
    items[1].codec_id            = static_cast<uint16_t>(ColdCodecId::VstcNeuralLatent);
    items[1].unpacked_mip0_bytes = bcn::SliceSize(DXGI_FORMAT_BC1_UNORM, W, H);
    items[1].payload             = vnl_payload;

    TEST_CHECK(WriteNtcPakFile(pak_path.wstring(), ColdCodecId::VstcNeuralLatent, items), "WriteNtcPakFile failed");

    NtcPakArchive arc;
    TEST_CHECK(arc.Mount(pak_path.wstring()), "NtcPakArchive::Mount failed");
    TEST_CHECK(arc.EntryCount() == 2, "Pak entry count mismatch");

    NtcPakLookupResult res{};
    TEST_CHECK(arc.Lookup(0xAAAABBBBCCCCDDDDULL, res) && res.payload_size == vnl_payload.size(),
               "Pak mmap lookup 0 failed");
    TEST_CHECK(!arc.Lookup(0xDEADDEADDEADDEADULL, res), "Unknown fp should miss");
    arc.Unmount();

    NtcPakArchive arc_nommap;
    TEST_CHECK(arc_nommap.Mount(pak_path.wstring(), /*map_payloads=*/false),
               "NtcPakArchive::Mount(map_payloads=false) failed");
    TEST_CHECK(arc_nommap.IsMounted() && !arc_nommap.IsPayloadMapped() &&
               arc_nommap.MappedBytes() == 0 && arc_nommap.IndexBytes() > 0,
               "No-mmap archive state mismatch");
    NtcPakLookupResult res2{};
    TEST_CHECK(arc_nommap.Lookup(0xAAAABBBBCCCCDDDDULL, res2) &&
               res2.entry != nullptr && res2.payload == nullptr &&
               res2.payload_size == vnl_payload.size(),
               "No-mmap lookup 0 mismatch");
    std::vector<uint8_t> read_scratch;
    const uint8_t* read_ptr = nullptr;
    TEST_CHECK(arc_nommap.ReadPayload(*res2.entry, read_scratch, read_ptr) &&
               read_ptr != nullptr &&
               std::memcmp(read_ptr, vnl_payload.data(), vnl_payload.size()) == 0,
               "No-mmap ReadPayload verify failed");
    arc_nommap.Unmount();

    std::error_code ec;
    fs::remove(pak_path, ec);

    std::printf("[Unit] NeuralLatentCodec (ratio=%.2fx) + .ntcpak mmap/no-mmap O(1) lookup & ReadPayload test PASSED\n",
                static_cast<double>(bc7.size()) / static_cast<double>(vnl_payload.size()));
    return 0;
}

int TestDX12ComputeNeuralAndBCnParity() {
    using namespace vstc;
    ID3D11Device* d3d11_dev = nullptr;
    ID3D11DeviceContext* d3d11_ctx = nullptr;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = ::D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        &fl, 1, D3D11_SDK_VERSION, &d3d11_dev, nullptr, &d3d11_ctx);
    TEST_CHECK(SUCCEEDED(hr) && d3d11_dev && d3d11_ctx, "D3D11 hardware device creation failed");

    DX12ComputeBackend dx12;
    TEST_CHECK(dx12.Init(d3d11_dev, WriteBackChannelMode::Auto, L""), "DX12ComputeBackend Init failed");
    TEST_CHECK(!dx12.IsLegacyPoolMode(), "Default DX12 mode must be Slim 24MB lazy pool");
    TEST_CHECK(dx12.PoolAllocatedBytes() == 0u, "Slim DX12 pool must be lazy-allocated (0 before first use)");

    constexpr uint32_t W = 256, H = 256;
    std::vector<uint8_t> solid_green(static_cast<std::size_t>(W) * H * 4u);
    for (std::size_t i = 0; i < solid_green.size(); i += 4) {
        solid_green[i+0] = 0; solid_green[i+1] = 255; solid_green[i+2] = 0; solid_green[i+3] = 255;
    }
    std::vector<uint8_t> vnl;
    TEST_CHECK(CompressRGBA8ToNeuralLatent(W, H, solid_green.data(), vnl), "Compress solid green failed");

    const uint32_t bc7_sz = bcn::SliceSize(DXGI_FORMAT_BC7_UNORM, W, H);
    std::vector<uint8_t> gpu_bc7(bc7_sz, 0);

    ColdDecodeRequest req{};
    req.format              = DXGI_FORMAT_BC7_UNORM;
    req.width               = W;
    req.height              = H;
    req.mip_levels          = 1;
    req.codec_id            = ColdCodecId::VstcNeuralLatent;
    req.payload             = vnl.data();
    req.payload_size        = static_cast<uint32_t>(vnl.size());
    req.unpacked_mip0_bytes = bc7_sz;

    const ColdDecodeResult dec = dx12.DecodeToBCn(req, gpu_bc7.data(), static_cast<uint32_t>(gpu_bc7.size()));
    TEST_CHECK(dec.success && dec.bytes_written == bc7_sz, "DX12 Channel B neural->BC7 failed");
    TEST_CHECK(dx12.PoolAllocatedBytes() > 0u && dx12.PoolAllocatedBytes() <= config::kGpuComputePoolBytes,
               "DX12 pool budget invalid after allocation");

    std::vector<uint8_t> out_rgba;
    TEST_CHECK(DecodeBCnToRGBA8(DXGI_FORMAT_BC7_UNORM, W, H, gpu_bc7.data(), bc7_sz, out_rgba),
               "Decode GPU BC7 failed");
    TEST_CHECK(out_rgba[0] < 25 && out_rgba[1] > 220 && out_rgba[2] < 25,
               "GPU BC7 output color should be GREEN");

    // Verify DX12 Compute DownsampleBCnMip across BC1, BC2, BC3, BC4, BC5_SNORM, BC7 (512x512 -> 256x256, PSNR >= 28 dB)
    {
        constexpr uint32_t DS_W = 512, DS_H = 512, LOW_W = 256, LOW_H = 256;
        std::vector<uint8_t> src_rgba(static_cast<std::size_t>(DS_W) * DS_H * 4u);
        for (uint32_t y = 0; y < DS_H; ++y) {
            for (uint32_t x = 0; x < DS_W; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * DS_W + x) * 4u;
                src_rgba[idx + 0] = static_cast<uint8_t>((x * 255u) / (DS_W - 1u));
                src_rgba[idx + 1] = static_cast<uint8_t>((y * 255u) / (DS_H - 1u));
                src_rgba[idx + 2] = static_cast<uint8_t>(((x + y) * 127u) / (DS_W - 1u));
                src_rgba[idx + 3] = static_cast<uint8_t>(64u + ((x ^ y) & 0x7Fu));
            }
        }
        const DXGI_FORMAT kFmts[] = {
            DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC3_UNORM,
            DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC7_UNORM
        };
        for (DXGI_FORMAT fmt : kFmts) {
            std::vector<uint8_t> src_bcn, dec_src_rgba, gpu_low_bcn, dec_low_rgba;
            TEST_CHECK(EncodeRGBA8ToBCnCPU(fmt, DS_W, DS_H, src_rgba.data(), src_bcn), "CPU BCn encode failed in downsample test");
            TEST_CHECK(DecodeBCnToRGBA8(fmt, DS_W, DS_H, src_bcn.data(), static_cast<uint32_t>(src_bcn.size()), dec_src_rgba),
                       "CPU BCn decode failed in downsample test");

            float ds_ms = 0.0f;
            TEST_CHECK(dx12.DownsampleBCnMip(
                           fmt, DS_W, DS_H, LOW_W, LOW_H, 1u,
                           src_bcn.data(), static_cast<uint32_t>(src_bcn.size()),
                           gpu_low_bcn, &ds_ms),
                       "DX12 DownsampleBCnMip failed");
            TEST_CHECK(gpu_low_bcn.size() == bcn::SliceSize(fmt, LOW_W, LOW_H), "Downsample output size mismatch");
            TEST_CHECK(DecodeBCnToRGBA8(fmt, LOW_W, LOW_H, gpu_low_bcn.data(), static_cast<uint32_t>(gpu_low_bcn.size()), dec_low_rgba),
                       "CPU decode of GPU downsampled BCn failed");

            const bool is_bc4 = (fmt == DXGI_FORMAT_BC4_UNORM);
            const bool is_bc5 = (fmt == DXGI_FORMAT_BC5_SNORM);
            const uint32_t ch_count = is_bc4 ? 1u : (is_bc5 ? 2u : 4u);
            double mse = 0.0;
            for (uint32_t oy = 0; oy < LOW_H; ++oy) {
                for (uint32_t ox = 0; ox < LOW_W; ++ox) {
                    const std::size_t oi = (static_cast<std::size_t>(oy) * LOW_W + ox) * 4u;
                    for (uint32_t c = 0; c < ch_count; ++c) {
                        uint32_t sum = 0;
                        for (uint32_t dy = 0; dy < 2u; ++dy) {
                            for (uint32_t dx = 0; dx < 2u; ++dx) {
                                const std::size_t si = (static_cast<std::size_t>(oy * 2u + dy) * DS_W + (ox * 2u + dx)) * 4u;
                                sum += dec_src_rgba[si + c];
                            }
                        }
                        const double ref = static_cast<double>((sum + 2u) >> 2u);
                        const double diff = static_cast<double>(dec_low_rgba[oi + c]) - ref;
                        mse += diff * diff;
                    }
                }
            }
            mse /= static_cast<double>(LOW_W) * LOW_H * ch_count;
            const double psnr = (mse <= 1e-9) ? 99.0 : (10.0 * std::log10((255.0 * 255.0) / mse));
            std::printf("[Unit] DX12 DownsampleBCnMip fmt=%u (512->256): PSNR=%.2f dB, time=%.3f ms\n",
                        static_cast<unsigned>(fmt), psnr, ds_ms);
            if (psnr < 28.0) {
                std::printf("  src_blk0: ");
                for (int b = 0; b < 16; ++b) std::printf("%02x ", src_bcn[b]);
                std::printf("\n  low_blk0: ");
                for (int b = 0; b < 16; ++b) std::printf("%02x ", gpu_low_bcn[b]);
                std::printf("\n");
                for (uint32_t oy = 0; oy < 4u; ++oy) {
                    const std::size_t oi = (static_cast<std::size_t>(oy) * LOW_W) * 4u;
                    const std::size_t si = (static_cast<std::size_t>(oy * 2u) * DS_W) * 4u;
                    std::printf("  sample row %u: src0=(%u,%u,%u,%u) gpu_low=(%u,%u,%u,%u)\n",
                                oy, dec_src_rgba[si], dec_src_rgba[si+1], dec_src_rgba[si+2], dec_src_rgba[si+3],
                                dec_low_rgba[oi], dec_low_rgba[oi+1], dec_low_rgba[oi+2], dec_low_rgba[oi+3]);
                }
            }
            TEST_CHECK(psnr >= 28.0, "GPU DownsampleBCnMip PSNR dropped below 28 dB");
        }
    }

    // Verify 4096x4096 VNL1 chunked upload (> 5.5MB upload staging) + small <= 1.5ms submits inside 24MB pool
    {
        constexpr uint32_t K4 = 4096u;
        std::vector<uint8_t> rgba4k(static_cast<std::size_t>(K4) * K4 * 4u);
        for (uint32_t y = 0; y < K4; ++y) {
            for (uint32_t x = 0; x < K4; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * K4 + x) * 4u;
                rgba4k[idx + 0] = static_cast<uint8_t>((x * 255u) / (K4 - 1u));
                rgba4k[idx + 1] = static_cast<uint8_t>((y * 255u) / (K4 - 1u));
                rgba4k[idx + 2] = static_cast<uint8_t>(((x ^ y) & 0xFFu));
                rgba4k[idx + 3] = 255u;
            }
        }
        std::vector<uint8_t> vnl4k;
        TEST_CHECK(CompressRGBA8ToNeuralLatent(K4, K4, rgba4k.data(), vnl4k), "4K CompressRGBA8ToNeuralLatent failed");
        const uint32_t bc7_4k_sz = bcn::SliceSize(DXGI_FORMAT_BC7_UNORM, K4, K4);
        std::vector<uint8_t> dst4k(bc7_4k_sz, 0);
        ColdDecodeRequest req4k{};
        req4k.format              = DXGI_FORMAT_BC7_UNORM;
        req4k.width               = K4;
        req4k.height              = K4;
        req4k.mip_levels          = 1;
        req4k.codec_id            = ColdCodecId::VstcNeuralLatent;
        req4k.payload             = vnl4k.data();
        req4k.payload_size        = static_cast<uint32_t>(vnl4k.size());
        req4k.unpacked_mip0_bytes = bc7_4k_sz;
        const ColdDecodeResult d4k = dx12.DecodeToBCn(req4k, dst4k.data(), static_cast<uint32_t>(dst4k.size()));
        TEST_CHECK(d4k.success && d4k.bytes_written == bc7_4k_sz, "Slim DX12 4K VNL1 chunked decode failed");
        TEST_CHECK(d4k.max_submit_ms <= config::kDx12SubmitTargetMs + 0.5f, "Slim DX12 4K single submit too slow");
        std::printf("[Unit] Slim DX12 4K VNL1 chunked decode: total=%.3fms max_submit=%.3fms pool=%uMB\n",
                    d4k.gpu_elapsed_ms, d4k.max_submit_ms, dx12.PoolAllocatedBytes() / (1024u * 1024u));
    }

    const uint32_t pool_mb = dx12.PoolAllocatedBytes() / (1024u * 1024u);
    TEST_CHECK(dx12.ReleasePoolIfIdle(), "ReleasePoolIfIdle should free active slim pool");
    TEST_CHECK(dx12.PoolAllocatedBytes() == 0u, "PoolAllocatedBytes must be 0 after ReleasePoolIfIdle");

    dx12.Shutdown();
    d3d11_ctx->Release();
    d3d11_dev->Release();
    std::printf("[Unit] DX12 Compute Neural->BC7 + GPU Downsample test PASSED (pool=%uMB, gpu=%.3fms)\n",
                pool_mb, dec.gpu_elapsed_ms);
    return 0;
}

int TestBC2BC4FormatsDdsAndCpuCodec() {
    using namespace vstc;
    namespace fs = std::filesystem;

    // 1. Whitelist, block byte size & typeless normalization
    TEST_CHECK(bcn::IsSupportedBCn(DXGI_FORMAT_BC2_TYPELESS) &&
               bcn::IsSupportedBCn(DXGI_FORMAT_BC2_UNORM) &&
               bcn::IsSupportedBCn(DXGI_FORMAT_BC2_UNORM_SRGB),
               "BC2 must be supported");
    TEST_CHECK(bcn::IsSupportedBCn(DXGI_FORMAT_BC4_TYPELESS) &&
               bcn::IsSupportedBCn(DXGI_FORMAT_BC4_UNORM) &&
               bcn::IsSupportedBCn(DXGI_FORMAT_BC4_SNORM),
               "BC4 must be supported");
    TEST_CHECK(bcn::BlockByteSize(DXGI_FORMAT_BC2_UNORM) == 16u, "BC2 block size must be 16B");
    TEST_CHECK(bcn::BlockByteSize(DXGI_FORMAT_BC4_UNORM) == 8u, "BC4 block size must be 8B");
    TEST_CHECK(bcn::ToTypeless(DXGI_FORMAT_BC2_UNORM_SRGB) == DXGI_FORMAT_BC2_TYPELESS, "BC2 ToTypeless mismatch");
    TEST_CHECK(bcn::ToTypeless(DXGI_FORMAT_BC4_SNORM) == DXGI_FORMAT_BC4_TYPELESS, "BC4 ToTypeless mismatch");

    // 2. Legacy DX9 FourCC DDS parsing: DXT3, ATI1, BC4U, BC4S
    const fs::path tmp_dir = fs::temp_directory_path() / L"vstc_unit_bc24_dds";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    struct CaseFcc { uint32_t fcc; DXGI_FORMAT expected; } cases[] = {
        {0x33545844u, DXGI_FORMAT_BC2_UNORM}, // 'DXT3'
        {0x31495441u, DXGI_FORMAT_BC4_UNORM}, // 'ATI1'
        {0x55344342u, DXGI_FORMAT_BC4_UNORM}, // 'BC4U'
        {0x53344342u, DXGI_FORMAT_BC4_SNORM}, // 'BC4S'
    };
    struct LegacyHdr {
        uint32_t magic, size, flags, height, width, pitch, depth, mips, r1[11];
        uint32_t pf_sz, pf_flags, pf_fcc, pf_rgb, pf_rm, pf_gm, pf_bm, pf_am, caps, c2, c3, c4, r2;
    };
    for (size_t i = 0; i < std::size(cases); ++i) {
        LegacyHdr h{};
        h.magic = 0x20534444u; h.size = 124u;
        h.flags = 0x1u | 0x2u | 0x4u | 0x1000u | 0x20000u;
        h.width = 16u; h.height = 16u; h.mips = 1u;
        h.pf_sz = 32u; h.pf_flags = 0x4u; h.pf_fcc = cases[i].fcc; h.caps = 0x1000u;

        const uint32_t sz = bcn::SliceSize(cases[i].expected, 16u, 16u);
        std::vector<uint8_t> pay(sz, static_cast<uint8_t>(0x11u + i));
        const fs::path p = tmp_dir / (L"c" + std::to_wstring(i) + L".dds");
        {
            std::ofstream f(p, std::ios::binary);
            f.write(reinterpret_cast<const char*>(&h), sizeof(h));
            f.write(reinterpret_cast<const char*>(pay.data()), static_cast<std::streamsize>(pay.size()));
        }
        D3D11_TEXTURE2D_DESC out_desc{};
        std::vector<uint8_t> out_data;
        TEST_CHECK(ReadDDSFile(p.c_str(), out_desc, out_data), "ReadDDSFile failed for DX9 BC2/BC4 FourCC");
        TEST_CHECK(out_desc.Format == cases[i].expected && out_data == pay, "DX9 BC2/BC4 FourCC mismatch");
    }
    fs::remove_all(tmp_dir, ec);

    // 3. CPU BC2 + BC4 UNORM/SNORM roundtrip
    std::vector<uint8_t> pat(64u * 64u * 4u);
    for (uint32_t y = 0; y < 64u; ++y) {
        for (uint32_t x = 0; x < 64u; ++x) {
            const size_t idx = (static_cast<size_t>(y) * 64u + x) * 4u;
            pat[idx+0] = static_cast<uint8_t>(x * 4u);
            pat[idx+1] = static_cast<uint8_t>(y * 4u);
            pat[idx+2] = 120;
            pat[idx+3] = static_cast<uint8_t>(((x + y) * 2u) & 0xF0u);
        }
    }
    for (DXGI_FORMAT fmt : {DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM}) {
        std::vector<uint8_t> enc, dec;
        TEST_CHECK(EncodeRGBA8ToBCnCPU(fmt, 64, 64, pat.data(), enc), "CPU BC2/BC4 encode failed");
        TEST_CHECK(DecodeBCnToRGBA8(fmt, 64, 64, enc.data(), static_cast<uint32_t>(enc.size()), dec),
                   "CPU BC2/BC4 decode failed");
        TEST_CHECK(dec.size() == pat.size(), "CPU BC2/BC4 decoded size mismatch");
    }

    std::printf("[Unit] BC2/BC4 formats, FourCC DDS (DXT3/ATI1/BC4U/BC4S) & CPU codec PASSED\n");
    return 0;
}

int TestNoDx12CpuFastDecoderAndDownsampler() {
    using namespace vstc;

    // 1. Verify AVX2 / multi-thread DecodeNeuralLatentGpuBlobFast matches DecodeNeuralLatentGpuBlobCPU bit-for-bit
    constexpr uint32_t W = 512u, H = 512u;
    std::vector<uint8_t> pat(static_cast<std::size_t>(W) * H * 4u);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * W + x) * 4u;
            pat[i + 0] = static_cast<uint8_t>((x * 255u) / (W - 1u));
            pat[i + 1] = static_cast<uint8_t>((y * 255u) / (H - 1u));
            pat[i + 2] = static_cast<uint8_t>(((x ^ y) * 13u) & 0xFFu);
            pat[i + 3] = static_cast<uint8_t>(48u + ((x + y) & 0x7Fu));
        }
    }
    std::vector<uint8_t> vnl_pay, gpu_blob, ref_rgba, fast_rgba;
    TEST_CHECK(CompressRGBA8ToNeuralLatent(W, H, pat.data(), vnl_pay), "Compress 512 VNL1 failed");
    VnlGpuHeader hdr{};
    TEST_CHECK(UnpackNeuralLatentToGpuBlob(vnl_pay.data(), static_cast<uint32_t>(vnl_pay.size()), gpu_blob, hdr),
               "Unpack VNL1 failed");
    TEST_CHECK(DecodeNeuralLatentGpuBlobCPU(gpu_blob.data(), static_cast<uint32_t>(gpu_blob.size()), ref_rgba),
               "CPU ref decode failed");
    TEST_CHECK(DecodeNeuralLatentGpuBlobFast(gpu_blob.data(), static_cast<uint32_t>(gpu_blob.size()), fast_rgba),
               "AVX2 fast decode failed");
    TEST_CHECK(ref_rgba == fast_rgba, "DecodeNeuralLatentGpuBlobFast must be bit-exact with CPU reference");

    // 2. Verify DownsampleBCnCPU across BC1..BC7 (div_shift=1 & div_shift=2), PSNR >= 28 dB
    for (uint32_t shift : {1u, 2u}) {
        const uint32_t low_w = W >> shift;
        const uint32_t low_h = H >> shift;
        const uint32_t box   = (1u << shift);
        const DXGI_FORMAT kFmts[] = {
            DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC3_UNORM,
            DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC5_SNORM,
            DXGI_FORMAT_BC7_UNORM
        };
        for (DXGI_FORMAT fmt : kFmts) {
            std::vector<uint8_t> src_bcn, dec_src, cpu_low, dec_low;
            TEST_CHECK(EncodeRGBA8ToBCnCPU(fmt, W, H, pat.data(), src_bcn), "CPU encode failed");
            TEST_CHECK(DecodeBCnToRGBA8(fmt, W, H, src_bcn.data(), static_cast<uint32_t>(src_bcn.size()), dec_src),
                       "CPU decode src failed");
            float cpu_ms = 0.0f;
            TEST_CHECK(DownsampleBCnCPU(fmt, W, H, low_w, low_h, shift,
                                        src_bcn.data(), static_cast<uint32_t>(src_bcn.size()),
                                        cpu_low, &cpu_ms),
                       "DownsampleBCnCPU failed");
            TEST_CHECK(DecodeBCnToRGBA8(fmt, low_w, low_h, cpu_low.data(), static_cast<uint32_t>(cpu_low.size()), dec_low),
                       "CPU decode low failed");

            const bool is_bc4 = (fmt == DXGI_FORMAT_BC4_UNORM || fmt == DXGI_FORMAT_BC4_SNORM);
            const bool is_bc5 = (fmt == DXGI_FORMAT_BC5_SNORM);
            const uint32_t ch = is_bc4 ? 1u : (is_bc5 ? 2u : 4u);
            double mse = 0.0;
            for (uint32_t oy = 0; oy < low_h; ++oy) {
                for (uint32_t ox = 0; ox < low_w; ++ox) {
                    const std::size_t oi = (static_cast<std::size_t>(oy) * low_w + ox) * 4u;
                    for (uint32_t c = 0; c < ch; ++c) {
                        uint32_t sum = 0;
                        for (uint32_t dy = 0; dy < box; ++dy) {
                            for (uint32_t dx = 0; dx < box; ++dx) {
                                const std::size_t si =
                                    (static_cast<std::size_t>(oy * box + dy) * W + (ox * box + dx)) * 4u;
                                sum += dec_src[si + c];
                            }
                        }
                        const double ref = static_cast<double>((sum + (box * box) / 2u) / (box * box));
                        const double diff = static_cast<double>(dec_low[oi + c]) - ref;
                        mse += diff * diff;
                    }
                }
            }
            mse /= static_cast<double>(low_w) * low_h * ch;
            const double psnr = (mse <= 1e-9) ? 99.0 : (10.0 * std::log10((255.0 * 255.0) / mse));
            if (psnr < 28.0) {
                std::printf("[UnitDiag] DownsampleBCnCPU shift=%u fmt=%u PSNR=%.2fdB\n",
                            shift, static_cast<unsigned>(fmt), psnr);
            }
            TEST_CHECK(psnr >= 28.0, "DownsampleBCnCPU PSNR below 28 dB");
        }
    }

    // 3. Dedicated BC5_SNORM (fmt=84) negative/positive sign preservation test (no UNORM clamp/flip)
    {
        constexpr uint32_t SW = 64u, SH = 64u;
        const uint32_t bx = bcn::BlockCountX(SW), by = bcn::BlockCountY(SH);
        std::vector<uint8_t> snorm_src(static_cast<std::size_t>(bx) * by * 16u, 0u);
        for (std::size_t i = 0; i < static_cast<std::size_t>(bx) * by; ++i) {
            snorm_src[i * 16u + 0] = static_cast<uint8_t>(static_cast<int8_t>(-90));
            snorm_src[i * 16u + 1] = static_cast<uint8_t>(static_cast<int8_t>(-90));
            snorm_src[i * 16u + 8] = static_cast<uint8_t>(static_cast<int8_t>(85));
            snorm_src[i * 16u + 9] = static_cast<uint8_t>(static_cast<int8_t>(85));
        }
        std::vector<uint8_t> snorm_low, dec_sn;
        TEST_CHECK(DownsampleBCnCPU(DXGI_FORMAT_BC5_SNORM, SW, SH, SW / 2u, SH / 2u, 1u,
                                    snorm_src.data(), static_cast<uint32_t>(snorm_src.size()), snorm_low),
                   "BC5_SNORM downsample failed");
        TEST_CHECK(DecodeBCnToRGBA8(DXGI_FORMAT_BC5_SNORM, SW / 2u, SH / 2u,
                                    snorm_low.data(), static_cast<uint32_t>(snorm_low.size()), dec_sn),
                   "BC5_SNORM decode failed");
        const int r_signed = static_cast<int>(dec_sn[0]) - 128;
        const int g_signed = static_cast<int>(dec_sn[1]) - 128;
        TEST_CHECK(std::abs(r_signed - (-90)) <= 4 && std::abs(g_signed - 85) <= 4,
                   "BC5_SNORM (fmt=84) signed channel distortion detected!");
    }

    std::printf("[Unit] NoDx12 AVX2 neural decoder (bit-exact) + DownsampleBCnCPU + BC5_SNORM sign integrity PASSED\n");
    return 0;
}

int TestSettingsMip1AndRealNtcPak() {
    using namespace vstc;
    // Check default mip1_min_dim==2048, override to 1024/4096, backend parsing, and 8K BC2 slice capacity
    ::SetEnvironmentVariableW(L"VSTC_MIP1_MIN_DIM", nullptr);
    ::SetEnvironmentVariableW(L"VSTC_MAX_PROMOTE_DIM", nullptr);
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", nullptr);
    ::SetEnvironmentVariableW(L"VSTC_PAK_MMAP", nullptr);
    ::SetEnvironmentVariableW(L"VSTC_PURGE_TERRAIN_CACHE", nullptr);
    const RuntimeSettings def_cfg = LoadRuntimeSettings();
    TEST_CHECK(def_cfg.mip1_min_dim == 2048u, "Default mip1_min_dim must be 2048");
    TEST_CHECK(def_cfg.max_promote_dim == 4096u, "Default max_promote_dim must be 4096");
    TEST_CHECK(!def_cfg.pak_mmap, "Default pak_mmap must be false");
    TEST_CHECK(def_cfg.purge_terrain_cache, "Default purge_terrain_cache must be true");
    TEST_CHECK(bcn::SliceSize(DXGI_FORMAT_BC2_TYPELESS, 8192u, 8192u) <= config::kMaxSingleMipSliceBytes,
               "8192x8192 BC2 Mip 0 must fit kMaxSingleMipSliceBytes");
    TEST_CHECK(bcn::SliceSize(DXGI_FORMAT_BC3_UNORM, 8192u, 16384u) <= config::kMaxSingleMipSliceBytes,
               "8192x16384 BC3 Mip 0 (DCS atlas) must fit kMaxSingleMipSliceBytes (128 MB)");

    ::SetEnvironmentVariableW(L"VSTC_MIP1_MIN_DIM", L"1024");
    ::SetEnvironmentVariableW(L"VSTC_MAX_PROMOTE_DIM", L"8192");
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", L"nodx12");
    const RuntimeSettings ovr_cfg = LoadRuntimeSettings();
    TEST_CHECK(ovr_cfg.mip1_min_dim == 1024u, "VSTC_MIP1_MIN_DIM=1024 override failed");
    TEST_CHECK(ovr_cfg.max_promote_dim == 8192u, "VSTC_MAX_PROMOTE_DIM=8192 override failed");
    TEST_CHECK(ovr_cfg.backend_mode == BackendMode::NoDx12, "VSTC_BACKEND=nodx12 override failed");
    ::SetEnvironmentVariableW(L"VSTC_MIP1_MIN_DIM", nullptr);
    ::SetEnvironmentVariableW(L"VSTC_MAX_PROMOTE_DIM", nullptr);
    ::SetEnvironmentVariableW(L"VSTC_BACKEND", nullptr);

    // If user's MSFS vstream_assets.ntcpak exists, verify format compatibility & decode both DX12 and NoDx12
    const std::wstring real_pak = L"E:\\SteamLibrary\\steamapps\\common\\MicrosoftFlightSimulator\\vstream_assets.ntcpak";
    if (std::filesystem::exists(real_pak)) {
        NtcPakArchive arc;
        TEST_CHECK(arc.Mount(real_pak), "Failed to mount real MSFS vstream_assets.ntcpak");
        TEST_CHECK(arc.EntryCount() > 0u, "Real MSFS .ntcpak empty");

        // Sample up to 2 VstcNeuralLatent assets (prefer one <=2K and one 4K) via direct header parse
        std::ifstream f(real_pak, std::ios::binary);
        NtcPakHeader hdr{};
        f.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
        TEST_CHECK(std::memcmp(hdr.magic, kNtcPakMagic, 8) == 0 && hdr.entry_count == arc.EntryCount(),
                   "Real pak header mismatch");
        std::vector<NtcPakEntry> entries(hdr.entry_count);
        f.seekg(static_cast<std::streamoff>(hdr.entries_offset), std::ios::beg);
        f.read(reinterpret_cast<char*>(entries.data()), static_cast<std::streamsize>(hdr.entry_count * sizeof(NtcPakEntry)));

        const NtcPakEntry* sample_vnl_4k = nullptr;
        const NtcPakEntry* sample_vnl_2k = nullptr;
        const NtcPakEntry* sample_lz4    = nullptr;
        for (const auto& e : entries) {
            if (e.codec_id == static_cast<uint16_t>(ColdCodecId::VstcNeuralLatent)) {
                if (!sample_vnl_4k && e.width == 4096u && e.height == 4096u && e.dxgi_format == DXGI_FORMAT_BC7_UNORM) {
                    sample_vnl_4k = &e;
                } else if (!sample_vnl_2k && e.width == 2048u && e.height == 2048u) {
                    sample_vnl_2k = &e;
                }
            } else if (!sample_lz4 && e.codec_id == static_cast<uint16_t>(ColdCodecId::Lz4RawBCn)) {
                sample_lz4 = &e;
            }
        }
        const NtcPakEntry* target = sample_vnl_4k ? sample_vnl_4k : sample_vnl_2k;
        if (target) {
            NtcPakLookupResult lres{};
            TEST_CHECK(arc.Lookup(target->fingerprint, lres) && lres.payload, "Real pak Lookup failed");

            // Decode with CPU AVX2 (NoDx12 path)
            std::vector<uint8_t> vnl_blob, rgba_cpu, bcn_cpu;
            VnlGpuHeader vhdr{};
            TEST_CHECK(UnpackNeuralLatentToGpuBlob(lres.payload, lres.payload_size, vnl_blob, vhdr), "Real pak VNL1 unpack failed");
            TEST_CHECK(DecodeNeuralLatentGpuBlobFast(vnl_blob.data(), static_cast<uint32_t>(vnl_blob.size()), rgba_cpu),
                       "Real pak CPU AVX2 decode failed");
            TEST_CHECK(EncodeRGBA8ToBCnCPU(static_cast<DXGI_FORMAT>(target->dxgi_format), target->width, target->height,
                                           rgba_cpu.data(), bcn_cpu) && bcn_cpu.size() == target->unpacked_mip0_bytes,
                       "Real pak CPU BCn encode size mismatch");

            // Decode with Slim DX12 backend
            ID3D11Device* d11 = nullptr; ID3D11DeviceContext* dctx = nullptr;
            const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            if (SUCCEEDED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
                                            D3D11_SDK_VERSION, &d11, nullptr, &dctx)) && d11)
            {
                DX12ComputeBackend dx12;
                TEST_CHECK(dx12.Init(d11, WriteBackChannelMode::Auto, L""), "DX12 Init failed on real pak test");
                std::vector<uint8_t> bcn_gpu(target->unpacked_mip0_bytes, 0);
                ColdDecodeRequest dreq{};
                dreq.fingerprint = target->fingerprint;
                dreq.format = static_cast<DXGI_FORMAT>(target->dxgi_format);
                dreq.width = target->width; dreq.height = target->height;
                dreq.mip_levels = target->mip_levels;
                dreq.codec_id = ColdCodecId::VstcNeuralLatent;
                dreq.payload = lres.payload; dreq.payload_size = lres.payload_size;
                dreq.unpacked_mip0_bytes = target->unpacked_mip0_bytes;
                const ColdDecodeResult gd = dx12.DecodeToBCn(dreq, bcn_gpu.data(), static_cast<uint32_t>(bcn_gpu.size()));
                TEST_CHECK(gd.success && gd.bytes_written == target->unpacked_mip0_bytes, "Real pak Slim DX12 decode failed");

                std::vector<uint8_t> dec_cpu_rgba, dec_gpu_rgba;
                TEST_CHECK(DecodeBCnToRGBA8(dreq.format, dreq.width, dreq.height, bcn_cpu.data(), static_cast<uint32_t>(bcn_cpu.size()), dec_cpu_rgba) &&
                           DecodeBCnToRGBA8(dreq.format, dreq.width, dreq.height, bcn_gpu.data(), static_cast<uint32_t>(bcn_gpu.size()), dec_gpu_rgba),
                           "Real pak decode verify failed");
                double mse = 0.0;
                for (std::size_t i = 0; i < rgba_cpu.size(); ++i) {
                    const double d = static_cast<double>(dec_cpu_rgba[i]) - static_cast<double>(rgba_cpu[i]);
                    mse += d * d;
                }
                mse /= static_cast<double>(rgba_cpu.size());
                const double psnr = (mse <= 1e-9) ? 99.0 : (10.0 * std::log10((255.0 * 255.0) / mse));
                std::printf("[Unit] Real MSFS .ntcpak (%u assets) %ux%u fmt=%u CPU_PSNR=%.2fdB GPU_ms=%.2f\n",
                            arc.EntryCount(), dreq.width, dreq.height, static_cast<unsigned>(dreq.format), psnr, gd.gpu_elapsed_ms);
                TEST_CHECK(psnr >= 30.0, "Real MSFS .ntcpak 4K CPU BCn PSNR < 30 dB");
                if (sample_lz4) {
                    NtcPakLookupResult lres_lz4{};
                    TEST_CHECK(arc.Lookup(sample_lz4->fingerprint, lres_lz4) && lres_lz4.payload, "Real pak LZ4 lookup failed");
                    std::vector<uint8_t> lz4_out(sample_lz4->unpacked_mip0_bytes, 0);
                    ColdDecodeRequest lreq{};
                    lreq.fingerprint = sample_lz4->fingerprint;
                    lreq.format = static_cast<DXGI_FORMAT>(sample_lz4->dxgi_format);
                    lreq.width = sample_lz4->width; lreq.height = sample_lz4->height;
                    lreq.mip_levels = sample_lz4->mip_levels;
                    lreq.codec_id = ColdCodecId::Lz4RawBCn;
                    lreq.payload = lres_lz4.payload; lreq.payload_size = lres_lz4.payload_size;
                    lreq.unpacked_mip0_bytes = sample_lz4->unpacked_mip0_bytes;
                    const ColdDecodeResult ld = dx12.DecodeToBCn(lreq, lz4_out.data(), static_cast<uint32_t>(lz4_out.size()));
                    TEST_CHECK(ld.success && ld.bytes_written == sample_lz4->unpacked_mip0_bytes,
                               "Real MSFS .ntcpak Lz4RawBCn decode failed");
                }
                dx12.Shutdown();
                dctx->Release(); d11->Release();
            }
        }
        arc.Unmount();
    }

    std::printf("[Unit] Settings + Mip1MinDim + Real MSFS .ntcpak compatibility PASSED\n");
    return 0;
}

int TestDcsProcessFilterRectGateAndZipReader() {
    using namespace vstc;
    using namespace vstc::entry;

    // 1. DCS helper process bypass & caller module filter
    TEST_CHECK(ShouldBypassProcessName(L"E:\\DCS World\\bin\\edCefRenderProcess.exe"), "CEF render must bypass");
    TEST_CHECK(ShouldBypassProcessName(L"E:\\DCS World\\bin\\edCefCrashpadProcess.exe"), "CEF crashpad must bypass");
    TEST_CHECK(ShouldBypassProcessName(L"E:\\DCS World\\bin\\DCS_updater.exe"), "DCS updater must bypass");
    TEST_CHECK(ShouldBypassProcessName(L"E:\\DCS World\\bin\\edm_tool.exe"), "edm_tool must bypass");
    TEST_CHECK(!ShouldBypassProcessName(L"E:\\DCS World\\bin\\DCS.exe"), "DCS.exe must be active");
    TEST_CHECK(!ShouldBypassProcessName(L"E:\\DCS World\\bin-mt\\DCS.exe"), "DCS bin-mt must be active");
    TEST_CHECK(!ShouldBypassProcessName(L"E:\\DCS World\\bin\\ModelViewer2.exe"), "ModelViewer2 must be active");
    TEST_CHECK(!ShouldBypassProcessName(L"C:\\Test\\DCS.exe", L"dcs.exe, modelviewer2.exe"), "allowlist match");
    TEST_CHECK(ShouldBypassProcessName(L"C:\\Test\\Other.exe", L"dcs.exe, modelviewer2.exe"), "allowlist reject");

    TEST_CHECK(IsAuxiliaryCallerModuleName(L"E:\\DCS World\\bin\\libcef.dll"), "libcef must be aux");
    TEST_CHECK(IsAuxiliaryCallerModuleName(L"E:\\DCS World\\bin\\edWebviewBrowser.dll"), "edWebviewBrowser must be aux");
    TEST_CHECK(IsAuxiliaryCallerModuleName(L"C:\\Windows\\System32\\d3d10warp.dll"), "WARP must be aux");
    TEST_CHECK(!IsAuxiliaryCallerModuleName(L"E:\\DCS World\\bin\\dx11backend.dll"), "dx11backend must be primary");

    // 2. Rectangular DCS DDS memory parser & synthetic Store ZIP verification
    namespace fs = std::filesystem;
    const fs::path tmp_dir = fs::temp_directory_path() / L"vstc_dcs_zip_ut";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    D3D11_TEXTURE2D_DESC rdesc{};
    rdesc.Width            = 2048;
    rdesc.Height           = 512;
    rdesc.MipLevels        = 4;
    rdesc.ArraySize        = 1;
    rdesc.Format           = DXGI_FORMAT_BC7_UNORM;
    rdesc.SampleDesc.Count = 1;
    rdesc.Usage            = D3D11_USAGE_DEFAULT;
    rdesc.BindFlags        = D3D11_BIND_SHADER_RESOURCE;

    const uint64_t chain_sz = bcn::TotalMipChainSize64(rdesc.Format, rdesc.Width, rdesc.Height, rdesc.MipLevels);
    std::vector<uint8_t> raw_mips(static_cast<std::size_t>(chain_sz));
    for (std::size_t i = 0; i < raw_mips.size(); ++i) {
        raw_mips[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }

    const fs::path dds_path = tmp_dir / L"f16_cockpit_panel.dds";
    TEST_CHECK(WriteDDSFile(dds_path.c_str(), rdesc, raw_mips.data(), static_cast<uint32_t>(raw_mips.size())),
               "WriteDDSFile 2048x512 failed");

    std::ifstream ifs(dds_path, std::ios::binary | std::ios::ate);
    TEST_CHECK(ifs.is_open(), "Reopen 2048x512 DDS failed");
    const auto dds_bytes = static_cast<std::size_t>(ifs.tellg());
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> dds_file_buf(dds_bytes);
    ifs.read(reinterpret_cast<char*>(dds_file_buf.data()), static_cast<std::streamsize>(dds_bytes));
    ifs.close();

    D3D11_TEXTURE2D_DESC parsed_hdr{};
    uint32_t hdr_len = 0;
    TEST_CHECK(ParseDDSHeaderFromMemory(dds_file_buf.data(), 148u, parsed_hdr, hdr_len), "ParseDDSHeaderFromMemory failed");
    TEST_CHECK(hdr_len == 148u && parsed_hdr.Width == 2048 && parsed_hdr.Height == 512 && parsed_hdr.MipLevels == 4,
               "Parsed rectangular DDS header mismatch");

    std::vector<uint8_t> disk_m12, mem_m12, mem_m0;
    D3D11_TEXTURE2D_DESC d1{}, d2{}, d3{};
    TEST_CHECK(ReadDDSTopMips(dds_path.c_str(), 1u, 2u, d1, disk_m12), "ReadDDSTopMips disk failed");
    const uint32_t s0 = bcn::SliceSize(rdesc.Format, 2048, 512);
    const uint32_t s1 = bcn::SliceSize(rdesc.Format, 1024, 256);
    const uint32_t s2 = bcn::SliceSize(rdesc.Format, 512, 128);
    TEST_CHECK(ReadDDSTopMipsFromMemory(dds_file_buf.data(), hdr_len + s0 + s1 + s2, 1u, 2u, d2, mem_m12, true),
               "ReadDDSTopMipsFromMemory partial mip12 failed");
    TEST_CHECK(disk_m12 == mem_m12, "Disk vs Memory mip12 mismatch");
    TEST_CHECK(ReadDDSTopMipsFromMemory(dds_file_buf.data(), hdr_len + s0, 0u, 1u, d3, mem_m0, true),
               "ReadDDSTopMipsFromMemory partial mip0 failed");
    TEST_CHECK(mem_m0.size() == s0 && std::memcmp(mem_m0.data(), raw_mips.data(), s0) == 0,
               "Partial mip0 payload mismatch");

    // 3. Build a minimal valid Store ZIP containing the DDS + an encrypted dummy entry
    auto append_u16 = [](std::vector<uint8_t>& v, uint16_t x) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&x);
        v.insert(v.end(), p, p + 2);
    };
    auto append_u32 = [](std::vector<uint8_t>& v, uint32_t x) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&x);
        v.insert(v.end(), p, p + 4);
    };
    const std::string ename = "Textures/f16_panel.dds";
    const std::string enc_name = "Textures/protected.dds";
    std::vector<uint8_t> zip_blob;
    const uint32_t off1 = 0;
    append_u32(zip_blob, 0x04034B50u);
    append_u16(zip_blob, 20); append_u16(zip_blob, 0); append_u16(zip_blob, 0); // ver, flags, method=Store
    append_u16(zip_blob, 0);  append_u16(zip_blob, 0); append_u32(zip_blob, 0); // time, date, crc
    append_u32(zip_blob, static_cast<uint32_t>(dds_file_buf.size()));
    append_u32(zip_blob, static_cast<uint32_t>(dds_file_buf.size()));
    append_u16(zip_blob, static_cast<uint16_t>(ename.size())); append_u16(zip_blob, 0);
    zip_blob.insert(zip_blob.end(), ename.begin(), ename.end());
    zip_blob.insert(zip_blob.end(), dds_file_buf.begin(), dds_file_buf.end());

    const uint32_t cd_off = static_cast<uint32_t>(zip_blob.size());
    // CD entry 1 (valid Store DDS)
    append_u32(zip_blob, 0x02014B50u);
    append_u16(zip_blob, 20); append_u16(zip_blob, 20); append_u16(zip_blob, 0); append_u16(zip_blob, 0);
    append_u16(zip_blob, 0);  append_u16(zip_blob, 0);  append_u32(zip_blob, 0);
    append_u32(zip_blob, static_cast<uint32_t>(dds_file_buf.size()));
    append_u32(zip_blob, static_cast<uint32_t>(dds_file_buf.size()));
    append_u16(zip_blob, static_cast<uint16_t>(ename.size())); append_u16(zip_blob, 0); append_u16(zip_blob, 0);
    append_u16(zip_blob, 0); append_u16(zip_blob, 0); append_u32(zip_blob, 0); append_u32(zip_blob, off1);
    zip_blob.insert(zip_blob.end(), ename.begin(), ename.end());
    // CD entry 2 (encrypted DDS flag bit 0 -> must be skipped cleanly)
    append_u32(zip_blob, 0x02014B50u);
    append_u16(zip_blob, 20); append_u16(zip_blob, 20); append_u16(zip_blob, 1); append_u16(zip_blob, 8);
    append_u16(zip_blob, 0);  append_u16(zip_blob, 0);  append_u32(zip_blob, 0);
    append_u32(zip_blob, 128); append_u32(zip_blob, 256);
    append_u16(zip_blob, static_cast<uint16_t>(enc_name.size())); append_u16(zip_blob, 0); append_u16(zip_blob, 0);
    append_u16(zip_blob, 0); append_u16(zip_blob, 0); append_u32(zip_blob, 0); append_u32(zip_blob, off1);
    zip_blob.insert(zip_blob.end(), enc_name.begin(), enc_name.end());

    const uint32_t cd_sz = static_cast<uint32_t>(zip_blob.size()) - cd_off;
    append_u32(zip_blob, 0x06054B50u);
    append_u16(zip_blob, 0); append_u16(zip_blob, 0);
    append_u16(zip_blob, 2); append_u16(zip_blob, 2);
    append_u32(zip_blob, cd_sz); append_u32(zip_blob, cd_off); append_u16(zip_blob, 0);

    const fs::path zip_path = tmp_dir / L"sample_dcs.zip";
    {
        std::ofstream zos(zip_path, std::ios::binary);
        zos.write(reinterpret_cast<const char*>(zip_blob.data()), static_cast<std::streamsize>(zip_blob.size()));
    }

    std::vector<ZipDdsEntry> zentries;
    uint32_t enc_skipped = 0;
    TEST_CHECK(ListZipDdsEntries(zip_path.c_str(), zentries, &enc_skipped), "ListZipDdsEntries synthetic failed");
    TEST_CHECK(zentries.size() == 1u && enc_skipped == 1u, "Synthetic ZIP entry/encrypted counts mismatch");
    std::vector<uint8_t> extracted;
    TEST_CHECK(ExtractZipEntryPrefix(zip_path.c_str(), zentries[0], hdr_len + s0, extracted), "ExtractZipEntryPrefix Store failed");
    TEST_CHECK(extracted.size() == hdr_len + s0 &&
               std::memcmp(extracted.data(), dds_file_buf.data(), hdr_len + s0) == 0,
               "Extracted Store prefix mismatch");

    // 4. Test raw Deflate (BTYPE=0 stored + BTYPE=1 fixed Huffman "Hello Hello Hello!")
    // Stored raw deflate block: BFINAL=1, BTYPE=00 -> 0x01, LEN=5, NLEN=0xFFFA, "VSTC!"
    const uint8_t stored_deflate[] = { 0x01, 0x05, 0x00, 0xFA, 0xFF, 'V', 'S', 'T', 'C', '!' };
    std::vector<uint8_t> inf_out;
    TEST_CHECK(InflateRawDeflatePrefix(stored_deflate, sizeof(stored_deflate), 16, inf_out) &&
               inf_out.size() == 5 && std::memcmp(inf_out.data(), "VSTC!", 5) == 0,
               "Inflate stored block failed");
    // Fixed Huffman deflate of "ABCABCABCABC" (zlib.compressobj(9, DEFLATED, -15))
    const uint8_t fixed_deflate[] = { 0x73, 0x74, 0x72, 0x76, 0x84, 0x21, 0x00 };
    TEST_CHECK(InflateRawDeflatePrefix(fixed_deflate, sizeof(fixed_deflate), 64, inf_out) &&
               inf_out.size() == 12 && std::memcmp(inf_out.data(), "ABCABCABCABC", 12) == 0,
               "Inflate fixed Huffman + LZ77 overlap failed");
    TEST_CHECK(InflateRawDeflatePrefix(fixed_deflate, sizeof(fixed_deflate), 5, inf_out) &&
               inf_out.size() == 5 && std::memcmp(inf_out.data(), "ABCAB", 5) == 0,
               "Inflate prefix early-stop failed");

    // 5. Optional live test against real DCS World Deflate & ED-protected ZIPs when present
    const fs::path real_dcs_zip = L"E:\\DCS World\\Mods\\terrains\\Caucasus\\vfstextures\\AirfieldsTextures.zip";
    if (fs::exists(real_dcs_zip, ec)) {
        std::vector<ZipDdsEntry> real_entries;
        TEST_CHECK(ListZipDdsEntries(real_dcs_zip.c_str(), real_entries) && !real_entries.empty(),
                   "Real DCS AirfieldsTextures.zip listing failed");
        std::vector<uint8_t> probe;
        TEST_CHECK(ExtractZipEntryPrefix(real_dcs_zip.c_str(), real_entries[0], 148u, probe),
                   "Real DCS Deflate 148B header probe failed");
        D3D11_TEXTURE2D_DESC dcs_d{};
        uint32_t dcs_hl = 0;
        TEST_CHECK(ParseDDSHeaderFromMemory(probe.data(), probe.size(), dcs_d, dcs_hl) && dcs_d.Width >= 512,
                   "Real DCS Deflate DDS header parse failed");
        const uint32_t dcs_s0 = bcn::SliceSize(dcs_d.Format, dcs_d.Width, dcs_d.Height);
        std::vector<uint8_t> dcs_full_prefix, dcs_m0;
        D3D11_TEXTURE2D_DESC dcs_d2{};
        TEST_CHECK(ExtractZipEntryPrefix(real_dcs_zip.c_str(), real_entries[0], dcs_hl + dcs_s0, dcs_full_prefix) &&
                   ReadDDSTopMipsFromMemory(dcs_full_prefix.data(), dcs_full_prefix.size(), 0u, 1u, dcs_d2, dcs_m0, true) &&
                   dcs_m0.size() == dcs_s0,
                   "Real DCS Deflate Mip0 extract failed");
        std::printf("[Unit] Real DCS ZIP Deflate verified (%zu dds entries, sample=%ux%u mips=%u fmt=%u)\n",
                    real_entries.size(), dcs_d.Width, dcs_d.Height, dcs_d.MipLevels, static_cast<unsigned>(dcs_d.Format));
    }
    const fs::path ed_protected_zip = L"E:\\DCS World\\Mods\\terrains\\Caucasus\\vfstextures\\American_Beech.zip";
    if (fs::exists(ed_protected_zip, ec)) {
        std::vector<ZipDdsEntry> dummy;
        // Must not crash on ED-obfuscated archive (either returns false or extracts valid DDS safely)
        (void)ListZipDdsEntries(ed_protected_zip.c_str(), dummy);
    }

    fs::remove_all(tmp_dir, ec);
    std::printf("[Unit] DCS ProcessFilter + RectGate + ZIP/Deflate DDS reader PASSED\n");
    return 0;
}

int TestCrashLogDirectAppend() {
    namespace fs = std::filesystem;
    HMODULE self = ::GetModuleHandleW(nullptr);
    vstc::log::SetModuleHandle(self);

    vstc::log::Log("UnitTest", "CRASH_LOG_TEST_BEFORE");
    vstc::log::WriteCrashLogDirect("[VSTC CRASH] CRASH_LOG_TEST_DIRECT\n");
    vstc::log::Log("UnitTest", "CRASH_LOG_TEST_AFTER");
    vstc::log::Flush();

    wchar_t exe_path[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(self, exe_path, MAX_PATH);
    TEST_CHECK(len > 0 && len < MAX_PATH, "GetModuleFileNameW failed");
    const fs::path log_path = fs::path(exe_path).parent_path() / L"VStream-NTC.log";

    std::ifstream ifs(log_path, std::ios::binary);
    TEST_CHECK(ifs.is_open(), "Failed to open VStream-NTC.log for verification");
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());

    const std::size_t p1 = content.find("CRASH_LOG_TEST_BEFORE");
    const std::size_t p2 = content.find("CRASH_LOG_TEST_DIRECT");
    const std::size_t p3 = content.find("CRASH_LOG_TEST_AFTER");
    TEST_CHECK(p1 != std::string::npos && p2 != std::string::npos && p3 != std::string::npos,
               "Missing log marker in VStream-NTC.log");
    TEST_CHECK(p1 < p2 && p2 < p3, "Crash log markers out of order");
    std::printf("[Unit] CrashLogDirectAppend PASSED\n");
    return 0;
}

} // namespace

int main() {
    if (TestLRUHysteresisAndDeferredRelease() != 0)         return 1;
    if (TestBC2BC4FormatsDdsAndCpuCodec() != 0)             return 1;
    if (TestSPSCRingMultiThread() != 0)                     return 1;
    if (TestSRVMapTombstonesAndCompaction() != 0)           return 1;
    if (TestDeferredReleaseConcurrentEnqueue() != 0)        return 1;
    if (TestFingerprintDeterminismAndTwoMipFallback() != 0) return 1;
    if (TestDDSRoundtripAndAsyncDumper() != 0)              return 1;
    if (TestNeuralLatentCodecAndNtcPakMmap() != 0)          return 1;
    if (TestNoDx12CpuFastDecoderAndDownsampler() != 0)      return 1;
    if (TestDX12ComputeNeuralAndBCnParity() != 0)           return 1;
    if (TestSettingsMip1AndRealNtcPak() != 0)               return 1;
    if (TestDcsProcessFilterRectGateAndZipReader() != 0)    return 1;
    if (TestCrashLogDirectAppend() != 0)                    return 1;
    std::printf("[Unit] ALL UNIT TESTS PASSED!\n");
    return 0;
}
