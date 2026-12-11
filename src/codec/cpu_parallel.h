#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Win32 Threadpool Parallel Helper & AVX2 Probe
// ═══════════════════════════════════════════════════════════════════
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <thread>
#include <type_traits>

namespace vstc {

inline bool CpuHasAVX2() noexcept {
    static const bool s_has_avx2 = []() noexcept -> bool {
        int cpu_info[4]{};
        __cpuid(cpu_info, 0);
        if (cpu_info[0] < 7) return false;

        __cpuid(cpu_info, 1);
        const bool has_osxsave = (cpu_info[2] & (1 << 27)) != 0;
        const bool has_avx     = (cpu_info[2] & (1 << 28)) != 0;
        if (!has_osxsave || !has_avx) return false;

        const unsigned long long xcr0 = ::_xgetbv(0);
        if ((xcr0 & 0x6ull) != 0x6ull) return false;

        __cpuidex(cpu_info, 7, 0);
        return (cpu_info[1] & (1 << 5)) != 0; // AVX2
    }();
    return s_has_avx2;
}

/// Runs `fn(begin, end)` across `[0, total_items)` using up to `max_workers`
/// Win32 threadpool work items at BELOW_NORMAL priority plus caller participation.
/// Zero static threads -> 100% safe against Windows DLL Loader Lock at process exit.
template <typename Fn>
inline void CpuParallelFor(
    uint32_t total_items,
    uint32_t chunk_size,
    uint32_t max_workers,
    Fn&&     fn)
{
    if (total_items == 0u) return;
    if (chunk_size == 0u) chunk_size = 1u;
    const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
    const uint32_t cap_workers = std::min(max_workers, std::max(1u, hw > 2u ? hw - 2u : 1u));
    const uint32_t num_chunks = (total_items + chunk_size - 1u) / chunk_size;

    if (num_chunks <= 1u || cap_workers <= 1u) {
        fn(0u, total_items);
        return;
    }

    struct Context {
        std::remove_reference_t<Fn>* func;
        uint32_t                     total;
        uint32_t                     chunk;
        std::atomic<uint32_t>        next_chunk{0};
    } ctx{&fn, total_items, chunk_size};

    auto run_chunks = [](Context& c, bool lower_prio) noexcept {
        HANDLE thr = nullptr;
        int old_prio = THREAD_PRIORITY_NORMAL;
        if (lower_prio) {
            thr = ::GetCurrentThread();
            old_prio = ::GetThreadPriority(thr);
            if (old_prio > THREAD_PRIORITY_BELOW_NORMAL) {
                ::SetThreadPriority(thr, THREAD_PRIORITY_BELOW_NORMAL);
            }
        }
        const uint32_t total_chunks = (c.total + c.chunk - 1u) / c.chunk;
        for (;;) {
            const uint32_t idx = c.next_chunk.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= total_chunks) break;
            const uint32_t b = idx * c.chunk;
            const uint32_t e = std::min(c.total, b + c.chunk);
            (*c.func)(b, e);
        }
        if (lower_prio && old_prio > THREAD_PRIORITY_BELOW_NORMAL) {
            ::SetThreadPriority(thr, old_prio);
        }
    };

    auto tp_cb = +[](PTP_CALLBACK_INSTANCE, PVOID param, PTP_WORK) {
        auto* c = static_cast<Context*>(param);
        const HANDLE thr = ::GetCurrentThread();
        const int old_prio = ::GetThreadPriority(thr);
        if (old_prio > THREAD_PRIORITY_BELOW_NORMAL) {
            ::SetThreadPriority(thr, THREAD_PRIORITY_BELOW_NORMAL);
        }
        const uint32_t total_chunks = (c->total + c->chunk - 1u) / c->chunk;
        for (;;) {
            const uint32_t idx = c->next_chunk.fetch_add(1u, std::memory_order_relaxed);
            if (idx >= total_chunks) break;
            const uint32_t b = idx * c->chunk;
            const uint32_t e = std::min(c->total, b + c->chunk);
            (*c->func)(b, e);
        }
        if (old_prio > THREAD_PRIORITY_BELOW_NORMAL) {
            ::SetThreadPriority(thr, old_prio);
        }
    };

    PTP_WORK work = ::CreateThreadpoolWork(tp_cb, &ctx, nullptr);
    if (!work) {
        run_chunks(ctx, false);
        return;
    }

    const uint32_t submit_cnt = std::min(cap_workers - 1u, num_chunks - 1u);
    for (uint32_t i = 0; i < submit_cnt; ++i) {
        ::SubmitThreadpoolWork(work);
    }
    // Caller participates directly to maximize throughput and prevent thread starvation
    run_chunks(ctx, false);
    ::WaitForThreadpoolWorkCallbacks(work, FALSE);
    ::CloseThreadpoolWork(work);
}

} // namespace vstc
