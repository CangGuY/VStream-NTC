#pragma once
// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC-DCS  –  Host Process & Caller Module Filtering
// ═══════════════════════════════════════════════════════════════════
//
//  DCS World places helper executables (edCefRenderProcess.exe,
//  edCefCrashpadProcess.exe, DCS_updater.exe, edm_tool.exe, etc.)
//  in the same `bin/` directory as `DCS.exe`.  They will also load
//  a colocated `d3d11.dll`.  Bypassing them transparently prevents
//  log truncation, wasted memory, and Chromium/CEF GPU instability.
//
//  Inside `DCS.exe`, embedded CEF/WebView or Media Foundation helper
//  modules may create auxiliary D3D11 devices; filtering their caller
//  module ensures only `dx11backend.dll` (or the main game engine)
//  claims the primary VStream-NTC device slot.
//
// ═══════════════════════════════════════════════════════════════════
#include <cwctype>
#include <string>
#include <string_view>

namespace vstc::entry {

inline std::wstring ExtractLowerBasename(std::wstring_view path) {
    const std::size_t slash = path.find_last_of(L"\\/");
    std::wstring_view base = (slash != std::wstring_view::npos) ? path.substr(slash + 1) : path;
    std::wstring out;
    out.reserve(base.size());
    for (wchar_t ch : base) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

/// Returns true if the host process should run in pure transparent passthrough mode
/// (no logging, no VEH/UEF, no VSTCCore initialization).
/// If `allow_list_csv` is non-empty (e.g. from `VSTC_ALLOW_PROCESS`), only matching
/// process basenames activate VStream-NTC.
inline bool ShouldBypassProcessName(
    std::wstring_view exe_path_or_name,
    std::wstring_view allow_list_csv = {})
{
    const std::wstring base = ExtractLowerBasename(exe_path_or_name);
    if (base.empty()) return false;

    if (!allow_list_csv.empty()) {
        std::size_t pos = 0;
        while (pos < allow_list_csv.size()) {
            std::size_t end = allow_list_csv.find_first_of(L",;", pos);
            if (end == std::wstring_view::npos) end = allow_list_csv.size();
            std::wstring_view tok = allow_list_csv.substr(pos, end - pos);
            while (!tok.empty() && std::iswspace(tok.front())) tok.remove_prefix(1);
            while (!tok.empty() && std::iswspace(tok.back())) tok.remove_suffix(1);
            if (!tok.empty() && ExtractLowerBasename(tok) == base) {
                return false;
            }
            pos = end + 1;
        }
        return true;
    }

    static constexpr std::wstring_view kBypassProcesses[] = {
        L"edcefrenderprocess.exe",
        L"edcefcrashpadprocess.exe",
        L"dcs_updater.exe",
        L"crashpad_handler.exe",
        L"edm_tool.exe",
        L"luae.exe",
        L"steamwebhelper.exe",
        L"cefsubprocess.exe",
        L"dcs_launcher.exe",
    };
    for (std::wstring_view blocked : kBypassProcesses) {
        if (base == blocked) return true;
    }
    return false;
}

/// Returns true if the DLL invoking D3D11CreateDevice is a known non-3D helper
/// (CEF/Chromium WebView, Media Foundation, Direct2D, WARP) that must NOT steal
/// the primary VStream-NTC device slot from DCS `dx11backend.dll`.
inline bool IsAuxiliaryCallerModuleName(std::wstring_view module_path_or_name) {
    const std::wstring base = ExtractLowerBasename(module_path_or_name);
    if (base.empty()) return false;

    static constexpr std::wstring_view kAuxCallers[] = {
        L"libcef.dll",
        L"edwebviewbrowser.dll",
        L"lua-gui_webview.dll",
        L"d3d10warp.dll",
        L"mfplat.dll",
        L"mfreadwrite.dll",
        L"evr.dll",
        L"dxva2.dll",
        L"d2d1.dll",
        L"libglesv2.dll",
        L"libegl.dll",
    };
    for (std::wstring_view aux : kAuxCallers) {
        if (base == aux) return true;
    }
    return false;
}

} // namespace vstc::entry
