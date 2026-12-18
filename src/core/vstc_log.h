#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Thread-safe file + console telemetry logger
// ═══════════════════════════════════════════════════════════════════
//
//  Writes to:
//    1. <dll_dir>\VStream-NTC.log  (always flushed so crashes keep full trail)
//    2. stdout                     (when a console is already attached)
//
//  Also provides deduplicated COM QueryInterface IID logging so we can
//  immediately spot any unexpected interfaces requested by target apps.
//
// ═══════════════════════════════════════════════════════════════════
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <share.h>
#include <string>
#include <unordered_set>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <guiddef.h>

#include "core/vstc_config.h"

namespace vstc::log {

enum class Level : uint8_t { Info, Warn, Error };

struct LoggerState {
    std::mutex                   mutex;
    std::FILE*                   file = nullptr;
    HMODULE                      self_mod = nullptr;
    bool                         file_open_attempted = false;
    std::unordered_set<std::string> seen_iids;
    uint64_t                     qpc_freq = 1;
    uint64_t                     start_qpc = 0;

    LoggerState() {
        LARGE_INTEGER f{}, s{};
        ::QueryPerformanceFrequency(&f);
        ::QueryPerformanceCounter(&s);
        qpc_freq  = static_cast<uint64_t>(f.QuadPart > 0 ? f.QuadPart : 1);
        start_qpc = static_cast<uint64_t>(s.QuadPart);
    }

    ~LoggerState() {
        if (file) {
            std::fflush(file);
            std::fclose(file);
            file = nullptr;
        }
    }
};

inline std::atomic<HMODULE>     g_self_mod{nullptr};
inline std::atomic<const char*> g_last_stage{"Startup"};
inline std::atomic<uint64_t>    g_last_stage_frame{0};

inline void SetLastStage(const char* stage, uint64_t frame = 0) noexcept {
    if (frame != 0) {
        g_last_stage_frame.store(frame, std::memory_order_relaxed);
    }
    g_last_stage.store(stage ? stage : "Unknown", std::memory_order_release);
}

inline const char* GetLastStage(uint64_t* out_frame = nullptr) noexcept {
    if (out_frame) {
        *out_frame = g_last_stage_frame.load(std::memory_order_relaxed);
    }
    return g_last_stage.load(std::memory_order_acquire);
}

inline void BuildSiblingPathW(const wchar_t* filename, wchar_t* out_path, DWORD cap) noexcept {
    if (!out_path || cap == 0) return;
    out_path[0] = L'\0';
    wchar_t mod_path[MAX_PATH]{};
    const HMODULE mod = g_self_mod.load(std::memory_order_acquire);
    const DWORD len = mod ? ::GetModuleFileNameW(mod, mod_path, MAX_PATH) : 0;
    DWORD dir_len = 0;
    if (len > 0 && len < MAX_PATH) {
        for (DWORD i = len; i > 0; --i) {
            if (mod_path[i - 1] == L'\\' || mod_path[i - 1] == L'/') {
                dir_len = i;
                break;
            }
        }
    }
    DWORD pos = 0;
    for (DWORD i = 0; i < dir_len && pos + 1 < cap; ++i) {
        out_path[pos++] = mod_path[i];
    }
    if (filename) {
        for (const wchar_t* p = filename; *p && pos + 1 < cap; ++p) {
            out_path[pos++] = *p;
        }
    }
    out_path[pos] = L'\0';
}

// Lock-free emergency writer used by VEH / UnhandledExceptionFilter.
// Bypasses LoggerState::mutex and C stdio locks to eliminate crash-time deadlocks.
inline void WriteCrashLogDirect(const char* text, int len = -1) noexcept {
    if (!text) return;
    DWORD byte_len = 0;
    if (len >= 0) {
        byte_len = static_cast<DWORD>(len);
    } else {
        while (text[byte_len] && byte_len < 16384) ++byte_len;
    }
    if (byte_len == 0) return;

    wchar_t log_path[MAX_PATH]{};
    BuildSiblingPathW(L"VStream-NTC.log", log_path, MAX_PATH);
    HANDLE h = ::CreateFileW(
        log_path,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        ::WriteFile(h, text, byte_len, &written, nullptr);
        ::FlushFileBuffers(h);
        ::CloseHandle(h);
    }
    ::OutputDebugStringA(text);
}

inline LoggerState& State() {
    static LoggerState s;
    return s;
}

inline void SetModuleHandle(HMODULE mod) noexcept {
    g_self_mod.store(mod, std::memory_order_release);
    auto& st = State();
    std::lock_guard lock(st.mutex);
    st.self_mod = mod;
}

inline void EnsureFileLocked(LoggerState& st) {
    if (!config::kEnableFileLog || st.file_open_attempted)
        return;
    st.file_open_attempted = true;

    wchar_t path[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(st.self_mod, path, MAX_PATH);
    std::wstring log_path = L"VStream-NTC.log";
    if (len > 0 && len < MAX_PATH) {
        std::wstring full(path, len);
        const auto pos = full.find_last_of(L"\\/");
        if (pos != std::wstring::npos) {
            log_path = full.substr(0, pos + 1) + L"VStream-NTC.log";
        }
    }

    // Truncate fresh per-run log, then reopen in append + _SH_DENYNO mode so
    // WriteCrashLogDirect (FILE_APPEND_DATA) can append without ERROR_SHARING_VIOLATION
    // and subsequent LogV writes (e.g. Watchdog) never overwrite crash lines.
    if (std::FILE* trunc = _wfsopen(log_path.c_str(), L"w", _SH_DENYNO)) {
        std::fclose(trunc);
    }
    st.file = _wfsopen(log_path.c_str(), L"a", _SH_DENYNO);
    if (st.file) {
        wchar_t proc[MAX_PATH]{};
        ::GetModuleFileNameW(nullptr, proc, MAX_PATH);
        std::fprintf(st.file, "=== VStream-NTC Log Opened | Host=%ls ===\n", proc);
        std::fflush(st.file);
    }
}

inline void LogV(Level lvl, const char* category, const char* fmt, va_list args) {
    const char* prefix = "[VSTC]";
    switch (lvl) {
        case Level::Warn:  prefix = "[VSTC WARN]";  break;
        case Level::Error: prefix = "[VSTC ERROR]"; break;
        default: break;
    }

    char msg[2048];
    std::vsnprintf(msg, sizeof(msg), fmt, args);

    auto& st = State();
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    const double sec = static_cast<double>(static_cast<uint64_t>(now.QuadPart) - st.start_qpc)
                     / static_cast<double>(st.qpc_freq);
    const DWORD tid = ::GetCurrentThreadId();

    std::lock_guard lock(st.mutex);
    EnsureFileLocked(st);

    if (st.file) {
        std::fprintf(st.file, "%s [%8.3f] [tid=%5lu] [%s] %s\n", prefix, sec, tid, category, msg);
        std::fflush(st.file);
    }

    if (config::kEnableConsoleLog && ::GetConsoleWindow() != nullptr) {
        std::fprintf(stdout, "%s [%.3f] [%s] %s\n", prefix, sec, category, msg);
    }

    if (lvl == Level::Error) {
        char dbg[2200];
        std::snprintf(dbg, sizeof(dbg), "%s [%s] %s\n", prefix, category, msg);
        ::OutputDebugStringA(dbg);
    }
}

inline void Log(const char* category, const char* fmt, ...) {
    va_list args; va_start(args, fmt);
    LogV(Level::Info, category, fmt, args);
    va_end(args);
}

inline void Warn(const char* category, const char* fmt, ...) {
    va_list args; va_start(args, fmt);
    LogV(Level::Warn, category, fmt, args);
    va_end(args);
}

inline void Error(const char* category, const char* fmt, ...) {
    va_list args; va_start(args, fmt);
    LogV(Level::Error, category, fmt, args);
    va_end(args);
}

inline void LogUnhandledIID(const char* where, REFIID riid) {
    char key[128];
    std::snprintf(key, sizeof(key),
        "%s:{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        where,
        riid.Data1, riid.Data2, riid.Data3,
        riid.Data4[0], riid.Data4[1], riid.Data4[2], riid.Data4[3],
        riid.Data4[4], riid.Data4[5], riid.Data4[6], riid.Data4[7]);

    auto& st = State();
    bool first_time = false;
    {
        std::lock_guard lock(st.mutex);
        if (st.seen_iids.size() < 256) {
            first_time = st.seen_iids.emplace(key).second;
        }
    }
    if (first_time) {
        Warn("QI", "Unhandled QueryInterface in %s", key);
    }
}

inline void Flush() {
    auto& st = State();
    std::lock_guard lock(st.mutex);
    if (st.file) std::fflush(st.file);
}

} // namespace vstc::log

// ── Convenience macros ────────────────────────────────────────────
#define VSTC_LOG(cat, fmt, ...)   ::vstc::log::Log  (cat, fmt, ##__VA_ARGS__)
#define VSTC_WARN(cat, fmt, ...)  ::vstc::log::Warn (cat, fmt, ##__VA_ARGS__)
#define VSTC_ERROR(cat, fmt, ...) ::vstc::log::Error(cat, fmt, ##__VA_ARGS__)
