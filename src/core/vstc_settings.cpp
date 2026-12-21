// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Runtime Settings Loader Implementation
// ═══════════════════════════════════════════════════════════════════
#include "core/vstc_settings.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace vstc {

namespace {

EXTERN_C IMAGE_DOS_HEADER __ImageBase;

std::string TrimAscii(std::string s) {
    auto is_ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && is_ws(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && is_ws(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

std::string LowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return std::wstring(utf8.begin(), utf8.end());
    std::wstring w(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), w.data(), needed);
    return w;
}

bool TryGetEnvWide(const wchar_t* name, std::wstring& out) {
    DWORD len = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (len == 0) return false;
    out.resize(len);
    const DWORD written = ::GetEnvironmentVariableW(name, out.data(), len);
    if (written == 0) return false;
    out.resize(written);
    return true;
}

bool TryParseBool(const std::string& val, bool fallback) {
    const std::string low = LowerAscii(TrimAscii(val));
    if (low == "1" || low == "true" || low == "yes" || low == "on") return true;
    if (low == "0" || low == "false" || low == "no" || low == "off") return false;
    return fallback;
}

void ApplyKeyValue(RuntimeSettings& cfg, const std::string& key_raw, const std::string& val_raw) {
    const std::string key = LowerAscii(TrimAscii(key_raw));
    const std::string val = TrimAscii(val_raw);
    if (key.empty() || val.empty()) return;

    if (key == "dump" || key == "vstc_dump") {
        cfg.dump_enabled_at_start = TryParseBool(val, cfg.dump_enabled_at_start);
    } else if (key == "dump_dir" || key == "vstc_dump_dir") {
        cfg.dump_dir = Utf8ToWide(val);
    } else if (key == "dump_max_mb" || key == "vstc_dump_max_mb") {
        const unsigned long long mb = std::strtoull(val.c_str(), nullptr, 10);
        if (mb > 0) cfg.dump_quota_bytes = mb * 1024ull * 1024ull;
    } else if (key == "pak" || key == "pak_path" || key == "vstc_pak") {
        cfg.pak_path = Utf8ToWide(val);
    } else if (key == "libntc" || key == "vstc_libntc") {
        cfg.libntc_path = Utf8ToWide(val);
    } else if (key == "channel" || key == "vstc_channel") {
        const std::string low = LowerAscii(val);
        if (low == "a" || low == "nthandle" || low == "shared") {
            cfg.channel_mode = WriteBackChannelMode::ForceChannelA;
        } else if (low == "b" || low == "staging" || low == "pinned") {
            cfg.channel_mode = WriteBackChannelMode::ForceChannelB;
        } else {
            cfg.channel_mode = WriteBackChannelMode::Auto;
        }
    } else if (key == "codec" || key == "vstc_codec") {
        const std::string low = LowerAscii(val);
        if (low == "neural" || low == "ntc") cfg.preferred_codec = PreferredColdCodec::ForceNeural;
        else if (low == "lz4") cfg.preferred_codec = PreferredColdCodec::ForceLz4;
        else cfg.preferred_codec = PreferredColdCodec::Auto;
    } else if (key == "frame_budget_mb" || key == "vstc_frame_budget_mb") {
        const unsigned long mb = std::strtoul(val.c_str(), nullptr, 10);
        if (mb >= 1ul && mb <= 64ul) {
            cfg.frame_budget_bytes = static_cast<uint32_t>(mb) * 1024u * 1024u;
        }
    } else if (key == "gpu_budget_ms" || key == "vstc_gpu_budget_ms") {
        const float ms = std::strtof(val.c_str(), nullptr);
        if (ms > 0.1f && ms <= 50.0f) {
            cfg.gpu_budget_ms = ms;
        }
    } else if (key == "gpu_backend" || key == "vstc_gpu_backend") {
        cfg.enable_gpu_backend = TryParseBool(val, cfg.enable_gpu_backend);
    } else if (key == "backend" || key == "vstc_backend") {
        const std::string low = LowerAscii(val);
        if (low == "nodx12" || low == "cpu" || low == "no_dx12" || low == "off") {
            cfg.backend_mode = BackendMode::NoDx12;
        } else if (low == "dx12") {
            cfg.backend_mode = BackendMode::Dx12;
        } else {
            cfg.backend_mode = BackendMode::Auto;
        }
    } else if (key == "manage_mip1" || key == "vstc_manage_mip1") {
        cfg.manage_mip1 = TryParseBool(val, cfg.manage_mip1);
    } else if (key == "mip1_min_dim" || key == "vstc_mip1_min_dim") {
        const unsigned long dim = std::strtoul(val.c_str(), nullptr, 10);
        if (dim >= 1024ul && dim <= 8192ul) {
            cfg.mip1_min_dim = static_cast<uint32_t>(dim);
        }
    } else if (key == "max_promote_dim" || key == "vstc_max_promote_dim") {
        const unsigned long dim = std::strtoul(val.c_str(), nullptr, 10);
        if (dim >= 1024ul && dim <= 16384ul) {
            cfg.max_promote_dim = static_cast<uint32_t>(dim);
        }
    } else if (key == "lz4_ram_max_mb" || key == "vstc_lz4_ram_max_mb") {
        const unsigned long long mb = std::strtoull(val.c_str(), nullptr, 10);
        if (mb >= 64ull) cfg.lz4_ram_budget_bytes = mb * 1024ull * 1024ull;
    } else if (key == "pak_mmap" || key == "vstc_pak_mmap") {
        cfg.pak_mmap = TryParseBool(val, cfg.pak_mmap);
    } else if (key == "purge_terrain_cache" || key == "vstc_purge_terrain_cache") {
        cfg.purge_terrain_cache = TryParseBool(val, cfg.purge_terrain_cache);
    } else if (key == "vram_high_pct" || key == "vstc_vram_high_pct") {
        const float pct = std::strtof(val.c_str(), nullptr);
        if (pct >= 40.0f && pct <= 95.0f) {
            cfg.vram_high_watermark = pct * 0.01f;
        }
    } else if (key == "vram_low_pct" || key == "vstc_vram_low_pct") {
        const float pct = std::strtof(val.c_str(), nullptr);
        if (pct >= 30.0f && pct <= 90.0f) {
            cfg.vram_low_watermark = pct * 0.01f;
        }
    } else if (key == "manage_tex_arrays" || key == "vstc_manage_tex_arrays") {
        cfg.manage_tex_arrays = TryParseBool(val, cfg.manage_tex_arrays);
    } else if (key == "manage_rgba8" || key == "vstc_manage_rgba8") {
        cfg.manage_rgba8 = TryParseBool(val, cfg.manage_rgba8);
    } else if (key == "vr_flush_tick" || key == "vstc_vr_flush_tick") {
        cfg.vr_flush_tick = TryParseBool(val, cfg.vr_flush_tick);
    }
}

void ApplyEnvVar(RuntimeSettings& cfg, const wchar_t* env_name, const char* key_name) {
    std::wstring wval;
    if (!TryGetEnvWide(env_name, wval) || wval.empty()) return;
    if (std::string(key_name) == "dump_dir") {
        cfg.dump_dir = std::move(wval);
        return;
    }
    if (std::string(key_name) == "pak_path") {
        cfg.pak_path = std::move(wval);
        return;
    }
    if (std::string(key_name) == "libntc") {
        cfg.libntc_path = std::move(wval);
        return;
    }
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wval.c_str(), static_cast<int>(wval.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return;
    std::string utf8(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wval.c_str(), static_cast<int>(wval.size()), utf8.data(), needed, nullptr, nullptr);
    ApplyKeyValue(cfg, key_name, utf8);
}

} // namespace

std::wstring GetDllDirectory() {
    wchar_t mod_path[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), mod_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return L".\\";
    std::wstring path(mod_path, len);
    const std::size_t slash = path.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? path.substr(0, slash + 1) : L".\\";
}

RuntimeSettings LoadRuntimeSettings() {
    RuntimeSettings cfg{};
    const std::wstring dir = GetDllDirectory();
    cfg.dump_dir    = dir + L"vstc_dump";
    cfg.pak_path    = dir + L"vstream_assets.ntcpak";
    cfg.libntc_path = dir + L"libntc.dll";

    // 1. Optional INI beside DLL: VStream-NTC.ini
    const std::filesystem::path ini_path = std::filesystem::path(dir) / L"VStream-NTC.ini";
    std::ifstream ini(ini_path);
    if (ini.is_open()) {
        std::string line;
        while (std::getline(ini, line)) {
            const std::size_t comment = line.find_first_of("#;");
            if (comment != std::string::npos) line.resize(comment);
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            ApplyKeyValue(cfg, line.substr(0, eq), line.substr(eq + 1));
        }
    }

    // 2. Environment variables override INI for scripts/tests/deployment
    ApplyEnvVar(cfg, L"VSTC_DUMP", "dump");
    ApplyEnvVar(cfg, L"VSTC_DUMP_DIR", "dump_dir");
    ApplyEnvVar(cfg, L"VSTC_DUMP_MAX_MB", "dump_max_mb");
    ApplyEnvVar(cfg, L"VSTC_PAK", "pak_path");
    ApplyEnvVar(cfg, L"VSTC_LIBNTC", "libntc");
    ApplyEnvVar(cfg, L"VSTC_CHANNEL", "channel");
    ApplyEnvVar(cfg, L"VSTC_CODEC", "codec");
    ApplyEnvVar(cfg, L"VSTC_FRAME_BUDGET_MB", "frame_budget_mb");
    ApplyEnvVar(cfg, L"VSTC_GPU_BUDGET_MS", "gpu_budget_ms");
    ApplyEnvVar(cfg, L"VSTC_GPU_BACKEND", "gpu_backend");
    ApplyEnvVar(cfg, L"VSTC_BACKEND", "backend");
    ApplyEnvVar(cfg, L"VSTC_MANAGE_MIP1", "manage_mip1");
    ApplyEnvVar(cfg, L"VSTC_MIP1_MIN_DIM", "mip1_min_dim");
    ApplyEnvVar(cfg, L"VSTC_MAX_PROMOTE_DIM", "max_promote_dim");
    ApplyEnvVar(cfg, L"VSTC_LZ4_RAM_MAX_MB", "lz4_ram_max_mb");
    ApplyEnvVar(cfg, L"VSTC_PAK_MMAP", "pak_mmap");
    ApplyEnvVar(cfg, L"VSTC_PURGE_TERRAIN_CACHE", "purge_terrain_cache");
    ApplyEnvVar(cfg, L"VSTC_VRAM_HIGH_PCT", "vram_high_pct");
    ApplyEnvVar(cfg, L"VSTC_VRAM_LOW_PCT", "vram_low_pct");
    ApplyEnvVar(cfg, L"VSTC_MANAGE_TEX_ARRAYS", "manage_tex_arrays");
    ApplyEnvVar(cfg, L"VSTC_MANAGE_RGBA8", "manage_rgba8");
    ApplyEnvVar(cfg, L"VSTC_VR_FLUSH_TICK", "vr_flush_tick");

    if (cfg.vram_low_watermark >= cfg.vram_high_watermark - 0.04f) {
        cfg.vram_low_watermark = std::max(0.30f, cfg.vram_high_watermark - 0.10f);
    }
    cfg.vram_pause_watermark = std::clamp(
        cfg.vram_high_watermark - 0.05f, cfg.vram_low_watermark, cfg.vram_high_watermark);

    // Resolve relative paths (e.g. "..\bin\vstream_assets.ntcpak" in DCS bin-mt\VStream-NTC.ini)
    // against the DLL directory so process CWD never breaks asset lookup.
    auto resolve_rel = [&](std::wstring& p) {
        if (p.empty()) return;
        std::filesystem::path fp(p);
        if (!fp.is_absolute()) {
            p = (std::filesystem::path(dir) / fp).lexically_normal().wstring();
        }
    };
    resolve_rel(cfg.dump_dir);
    resolve_rel(cfg.pak_path);
    resolve_rel(cfg.libntc_path);

    return cfg;
}

} // namespace vstc
