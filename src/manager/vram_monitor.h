#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  VRAM monitor via IDXGIAdapter3
// ═══════════════════════════════════════════════════════════════════
//
//  Queries physical dedicated-VRAM usage every frame via
//  IDXGIAdapter3::QueryVideoMemoryInfo.  Provides the raw numbers
//  and watermark state to the LRU scheduler.
//
// ═══════════════════════════════════════════════════════════════════
#include <cstdlib>
#include <cstdint>
#include <cwchar>

#include <d3d11.h>
#include <dxgi1_4.h>   // IDXGIAdapter3

#include "core/vstc_config.h"
#include "core/vstc_log.h"

namespace vstc {

struct VRAMInfo {
    uint64_t budget_bytes    = 0;   // OS-assigned budget (may be < physical size)
    uint64_t usage_bytes     = 0;   // Current usage
    float    usage_fraction  = 0.f; // usage / budget
    bool     above_high      = false;
    bool     below_low       = true;
};

class VRAMMonitor {
public:
    // Initialise from the device.  Call once after device creation.
    bool Init(ID3D11Device* device) {
        IDXGIDevice* dxgi_device = nullptr;
        if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_device))))
            return false;

        IDXGIAdapter* adapter = nullptr;
        HRESULT hr = dxgi_device->GetAdapter(&adapter);
        dxgi_device->Release();
        if (FAILED(hr)) return false;

        hr = adapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter3_));
        adapter->Release();
        if (FAILED(hr)) {
            VSTC_WARN("VRAM", "IDXGIAdapter3 not available – VRAM monitoring disabled");
            adapter3_ = nullptr;
            return false;
        }

        wchar_t buf[32]{};
        const DWORD len = ::GetEnvironmentVariableW(L"VSTC_VRAM_BUDGET_MB", buf, 32);
        if (len > 0 && len < 32) {
            const unsigned long mb = std::wcstoul(buf, nullptr, 10);
            if (mb >= 64ul) {
                budget_override_bytes_ = static_cast<uint64_t>(mb) * 1024ULL * 1024ULL;
            }
        }

        VSTC_LOG("VRAM", "VRAM monitor initialised");
        return true;
    }

    // Query current VRAM state.  Call once per Present().
    VRAMInfo Query() {
        VRAMInfo info{};
        if (!adapter3_) return info;

        DXGI_QUERY_VIDEO_MEMORY_INFO mem{};
        HRESULT hr = adapter3_->QueryVideoMemoryInfo(
            0,  // node index (single-GPU)
            DXGI_MEMORY_SEGMENT_GROUP_LOCAL,
            &mem);

        if (SUCCEEDED(hr)) {
            info.budget_bytes = (budget_override_bytes_ > 0 && mem.Budget > 0)
                ? ((budget_override_bytes_ < mem.Budget) ? budget_override_bytes_ : mem.Budget)
                : mem.Budget;
            info.usage_bytes  = mem.CurrentUsage;
            info.usage_fraction = (info.budget_bytes > 0)
                ? static_cast<float>(mem.CurrentUsage) / static_cast<float>(info.budget_bytes)
                : 0.f;
            info.above_high = (info.usage_fraction >= config::kVRAMHighWatermark);
            info.below_low  = (info.usage_fraction <= config::kVRAMLowWatermark);
        }
        return info;
    }

    void Shutdown() {
        if (adapter3_) { adapter3_->Release(); adapter3_ = nullptr; }
        budget_override_bytes_ = 0;
    }

    ~VRAMMonitor() { Shutdown(); }

private:
    IDXGIAdapter3* adapter3_              = nullptr;
    uint64_t       budget_override_bytes_ = 0;
};

} // namespace vstc
