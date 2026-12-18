// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC-DCS  –  Offline Cold Archive Packer (vstc_packer.exe)
// ═══════════════════════════════════════════════════════════════════
//
//  Recursively scans loose `.dds` files AND `.dds` entries inside
//  `.zip` archives (DCS World `Mods/aircraft`, `Mods/terrains`,
//  `Bazar/World/textures`, `CoreMods`, `Saved Games/DCS/Liveries`,
//  or dumped/Community folders), parses DX9 FourCC & DX10 DDS headers,
//  aligns XXH3_64bits asset fingerprints via normalized format family,
//  deduplicates assets, and multi-threaded compresses Mip 0 into a
//  memory-mappable 64-bit `.ntcpak` archive via StreamingNtcPakWriter.
//
// ═══════════════════════════════════════════════════════════════════
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <lz4.h>
#include <xxhash.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "codec/bcn_cpu_codec.h"
#include "codec/neural_latent_codec.h"
#include "core/bcn_utils.h"
#include "core/vstc_config.h"
#include "dump/dds_io.h"
#include "hash/texture_fingerprint.h"
#include "pak/ntcpak_archive.h"
#include "pak/ntcpak_builder.h"
#include "pak/ntcpak_format.h"
#include "pak/zip_reader.h"

namespace fs = std::filesystem;

namespace {

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return std::wstring(s.begin(), s.end());
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return s;
}

struct ManifestRecord {
    uint64_t    fingerprint = 0;
    std::string file;
    uint64_t    hit_count   = 0;
};

std::vector<ManifestRecord> ParseManifestJson(const fs::path& manifest_path) {
    std::vector<ManifestRecord> recs;
    std::ifstream in(manifest_path, std::ios::binary);
    if (!in.is_open()) return recs;

    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();

    std::size_t pos = text.find("\"textures\"");
    if (pos == std::string::npos) return recs;

    while (true) {
        const std::size_t open = text.find('{', pos);
        if (open == std::string::npos) break;
        const std::size_t close = text.find('}', open);
        if (close == std::string::npos) break;

        const std::string obj = text.substr(open, close - open + 1);
        pos = close + 1;

        auto extract_str = [&](const char* key) -> std::string {
            const std::string pat = std::string("\"") + key + "\"";
            const std::size_t k = obj.find(pat);
            if (k == std::string::npos) return {};
            const std::size_t col = obj.find(':', k + pat.size());
            if (col == std::string::npos) return {};
            const std::size_t q1 = obj.find('"', col + 1);
            if (q1 == std::string::npos) return {};
            const std::size_t q2 = obj.find('"', q1 + 1);
            if (q2 == std::string::npos) return {};
            return obj.substr(q1 + 1, q2 - q1 - 1);
        };

        auto extract_u64 = [&](const char* key) -> uint64_t {
            const std::string pat = std::string("\"") + key + "\"";
            const std::size_t k = obj.find(pat);
            if (k == std::string::npos) return 0;
            const std::size_t col = obj.find(':', k + pat.size());
            if (col == std::string::npos) return 0;
            return std::strtoull(obj.c_str() + col + 1, nullptr, 10);
        };

        ManifestRecord r{};
        const std::string fp_hex = extract_str("fingerprint");
        r.file = extract_str("file");
        r.hit_count = extract_u64("hit_count");
        if (!fp_hex.empty()) {
            r.fingerprint = std::strtoull(fp_hex.c_str(), nullptr, 16);
        }
        if (r.fingerprint != 0 && !r.file.empty()) {
            recs.push_back(std::move(r));
        }
    }
    return recs;
}

// Match runtime ClassifyTexture2D gating criteria exactly so cold archive stores only manageable assets.
bool IsManagedCandidateDesc(const D3D11_TEXTURE2D_DESC& d) noexcept {
    if (d.Width < vstc::config::kMinManagedWidth ||
        d.Height < vstc::config::kMinManagedHeight ||
        std::max(d.Width, d.Height) < vstc::config::kMinManagedLongEdge)
    {
        return false;
    }
    if (!vstc::bcn::IsSupportedBCn(d.Format))
        return false;
    if (d.MipLevels < vstc::config::kMinMipLevels || d.ArraySize != vstc::config::kRequiredArraySize)
        return false;
    if ((d.Width % 8u) != 0 || (d.Height % 8u) != 0)
        return false;
    const uint32_t mip0_bytes = vstc::bcn::SliceSize(d.Format, d.Width, d.Height);
    return mip0_bytes > 0u && mip0_bytes <= vstc::config::kPinnedSlotBytes;
}

uint64_t ComputeFingerprintFromMip12Buffer(
    const D3D11_TEXTURE2D_DESC& desc,
    const std::vector<uint8_t>& mips12)
{
    if (desc.MipLevels < 2u) return 0;
    const uint32_t w1 = vstc::bcn::MipWidth(desc.Width, 1);
    const uint32_t h1 = vstc::bcn::MipHeight(desc.Height, 1);
    const uint32_t s1 = vstc::bcn::SliceSize(desc.Format, w1, h1);
    const uint32_t pitch1 = vstc::bcn::RowPitch(desc.Format, w1);
    if (s1 == 0 || mips12.size() < s1) return 0;
    const uint8_t* p1 = mips12.data();

    const uint8_t* p2 = nullptr;
    uint32_t pitch2 = 0;
    if (desc.MipLevels >= 3u) {
        const uint32_t w2 = vstc::bcn::MipWidth(desc.Width, 2);
        const uint32_t h2 = vstc::bcn::MipHeight(desc.Height, 2);
        const uint32_t s2 = vstc::bcn::SliceSize(desc.Format, w2, h2);
        if (s2 > 0 && mips12.size() >= static_cast<std::size_t>(s1) + s2) {
            p2 = p1 + s1;
            pitch2 = vstc::bcn::RowPitch(desc.Format, w2);
        }
    }
    return vstc::ComputeTextureFingerprintWithPitch(desc, p1, pitch1, p2, pitch2);
}

bool TryReadRegistryPath(HKEY root, const wchar_t* subkey, const wchar_t* value, fs::path& out_path) {
    wchar_t buf[1024]{};
    DWORD bytes = sizeof(buf);
    const LONG st = ::RegGetValueW(root, subkey, value, RRF_RT_REG_SZ, nullptr, buf, &bytes);
    if (st == ERROR_SUCCESS && buf[0] != L'\0') {
        fs::path p(buf);
        std::error_code ec;
        if (fs::exists(p, ec) && fs::is_directory(p, ec)) {
            out_path = std::move(p);
            return true;
        }
    }
    return false;
}

bool TryResolveDcsPaths(fs::path& out_install_dir, fs::path& out_saved_games_dir) {
    out_install_dir.clear();
    out_saved_games_dir.clear();

    if (!TryReadRegistryPath(HKEY_CURRENT_USER, L"Software\\Eagle Dynamics\\DCS World", L"Path", out_install_dir)) {
        TryReadRegistryPath(HKEY_CURRENT_USER, L"Software\\Eagle Dynamics\\DCS World OpenBeta", L"Path", out_install_dir);
    }

    wchar_t profile[MAX_PATH]{};
    if (::GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH) > 0) {
        const fs::path sg_dcs = fs::path(profile) / L"Saved Games" / L"DCS";
        const fs::path sg_ob  = fs::path(profile) / L"Saved Games" / L"DCS.openbeta";
        std::error_code ec;
        if (fs::exists(sg_dcs, ec) && fs::is_directory(sg_dcs, ec)) {
            out_saved_games_dir = sg_dcs;
        } else if (fs::exists(sg_ob, ec) && fs::is_directory(sg_ob, ec)) {
            out_saved_games_dir = sg_ob;
        }
    }
    return !out_install_dir.empty();
}

void AppendDcsScanDirs(
    const fs::path&        install_dir,
    const fs::path&        saved_games_dir,
    const std::wstring&    scope,
    std::vector<fs::path>& out_dirs)
{
    auto add_if_exists = [&](const fs::path& p) {
        std::error_code ec;
        if (!p.empty() && fs::exists(p, ec) && fs::is_directory(p, ec)) {
            out_dirs.push_back(p);
        }
    };

    const bool want_all      = (scope.empty() || scope == L"all");
    const bool want_aircraft = want_all || (scope == L"aircraft");
    const bool want_terrains = want_all || (scope == L"terrains");
    const bool want_liveries = want_all || (scope == L"liveries");
    const bool want_core     = want_all || (scope == L"core");

    if (want_aircraft) {
        add_if_exists(install_dir / L"Mods" / L"aircraft");
        add_if_exists(saved_games_dir / L"Mods" / L"aircraft");
    }
    if (want_liveries || want_aircraft) {
        add_if_exists(saved_games_dir / L"Liveries");
    }
    if (want_liveries) {
        add_if_exists(install_dir / L"Bazar" / L"Liveries");
    }
    if (want_terrains) {
        add_if_exists(install_dir / L"Mods" / L"terrains");
    }
    if (want_core) {
        add_if_exists(install_dir / L"Bazar" / L"World" / L"textures");
        add_if_exists(install_dir / L"CoreMods");
        add_if_exists(saved_games_dir / L"Mods" / L"tech");
    }
}

bool TryResolveCommunityDir(fs::path& out_community_dir, fs::path& out_pkg_root) {
    wchar_t appdata[MAX_PATH]{};
    if (::GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH) == 0)
        return false;

    const fs::path cfg = fs::path(appdata) / L"Microsoft Flight Simulator" / L"UserCfg.opt";
    std::ifstream in(cfg);
    if (!in.is_open()) return false;

    std::string line;
    while (std::getline(in, line)) {
        const std::size_t k = line.find("InstalledPackagesPath");
        if (k == std::string::npos) continue;
        const std::size_t q1 = line.find('"', k);
        if (q1 == std::string::npos) continue;
        const std::size_t q2 = line.find('"', q1 + 1);
        if (q2 == std::string::npos || q2 <= q1 + 1) continue;
        out_pkg_root = fs::path(Utf8ToWide(line.substr(q1 + 1, q2 - q1 - 1)));
        out_community_dir = out_pkg_root / L"Community";
        return fs::exists(out_community_dir) && fs::is_directory(out_community_dir);
    }
    return false;
}

uint64_t GetFreeDiskBytes(const fs::path& target_path) {
    fs::path dir = target_path.parent_path();
    if (dir.empty()) dir = L".";
    std::error_code ec;
    const auto si = fs::space(dir, ec);
    return ec ? UINT64_MAX : static_cast<uint64_t>(si.available);
}

int VerifyArchive(const fs::path& pak_path) {
    vstc::NtcPakArchive arc;
    if (!arc.Mount(pak_path.wstring())) {
        std::fwprintf(stderr, L"[Verify] FAILED to mount %s\n", pak_path.c_str());
        return 1;
    }

    const uint32_t n = arc.EntryCount();
    const vstc::NtcPakEntry* entries = arc.Entries();
    uint64_t total_raw_mip0 = 0;
    uint32_t neural_cnt = 0;
    uint32_t lz4_cnt = 0;
    uint32_t ntc_cnt = 0;

    for (uint32_t i = 0; i < n; ++i) {
        const auto& e = entries[i];
        vstc::NtcPakLookupResult res{};
        if (!arc.Lookup(e.fingerprint, res) || !res.entry || !res.payload ||
            res.entry->fingerprint != e.fingerprint || res.payload_size != e.payload_size)
        {
            std::fwprintf(stderr, L"[Verify] Lookup mismatch at index %u (fp=%016llx)\n",
                          i, static_cast<unsigned long long>(e.fingerprint));
            return 2;
        }
        const uint32_t crc = ::XXH32(res.payload, res.payload_size, 0x56535443u);
        if (e.payload_xxh32 != 0 && crc != e.payload_xxh32) {
            std::fwprintf(stderr, L"[Verify] XXH32 checksum mismatch at index %u (fp=%016llx)\n",
                          i, static_cast<unsigned long long>(e.fingerprint));
            return 3;
        }
        total_raw_mip0 += e.unpacked_mip0_bytes;
        const auto cid = static_cast<vstc::ColdCodecId>(e.codec_id);
        if (cid == vstc::ColdCodecId::VstcNeuralLatent) ++neural_cnt;
        else if (cid == vstc::ColdCodecId::Lz4RawBCn)    ++lz4_cnt;
        else if (cid == vstc::ColdCodecId::NvidiaRtxNtc) ++ntc_cnt;
    }

    const double raw_gb = static_cast<double>(total_raw_mip0) / (1024.0 * 1024.0 * 1024.0);
    const double pak_gb = static_cast<double>(arc.MappedBytes()) / (1024.0 * 1024.0 * 1024.0);
    const double ratio = (arc.MappedBytes() > 0)
        ? (static_cast<double>(total_raw_mip0) / static_cast<double>(arc.MappedBytes()))
        : 0.0;

    std::wprintf(
        L"[Verify] OK %s | entries=%u (neural=%u, lz4=%u, ntc=%u) | mmap=%.2f MB (%.2f GB) | raw_mip0=%.2f MB (%.2f GB) | ratio=%.2fx\n",
        pak_path.c_str(), n, neural_cnt, lz4_cnt, ntc_cnt,
        static_cast<double>(arc.MappedBytes()) / (1024.0 * 1024.0), pak_gb,
        static_cast<double>(total_raw_mip0) / (1024.0 * 1024.0), raw_gb,
        ratio);
    return 0;
}

void PrintUsage() {
    std::printf(
        "Usage: vstc_packer.exe [--in <dir> ... | --dcs | --dcs-dir <path> | --community] --out <archive.ntcpak> [options]\n"
        "Options:\n"
        "  --in, -i <dir>            Scan directory recursively for loose .dds and .dds inside .zip (repeatable)\n"
        "  --dcs                     Auto-detect DCS World install & Saved Games\\DCS folders\n"
        "  --dcs-dir <path>          Explicit DCS World installation root directory\n"
        "  --dcs-scope <scope>       DCS scan scope: aircraft | terrains | liveries | core | all (default: all)\n"
        "  --community               Auto-detect MSFS Community folder from UserCfg.opt\n"
        "  --no-zip                  Skip .zip archives and scan loose .dds files only\n"
        "  --codec neural|lz4|hybrid Cold payload codec (default: neural; hybrid=min(Neural,LZ4) on 16B BCn)\n"
        "  --min-hits <N>            Only pack assets with manifest hit_count >= N (default: 0)\n"
        "  --threads <N>             Worker thread count (default: logical cores)\n"
        "  --ntc-dir <dir>           Optional directory containing official <16hex>.ntc blobs\n"
        "  --limit <N>               Optional max deduplicated files to encode (for sampling/testing)\n"
        "  --verify <pak>            Verify mmap mount, 64-bit offsets, O(1) lookup, and XXH32 checksums\n");
}

struct SourceItem {
    fs::path          path;         // Loose .dds file OR parent .zip archive path
    bool              from_zip = false;
    vstc::ZipDdsEntry zip_entry{};
};

struct CandidateTask {
    fs::path             path;
    bool                 from_zip     = false;
    vstc::ZipDdsEntry    zip_entry{};
    uint32_t             header_bytes = 0;
    D3D11_TEXTURE2D_DESC desc{};
    uint64_t             fingerprint  = 0;
    uint64_t             hit_hint     = 0;
};

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::vector<fs::path> in_paths;
    fs::path out_path;
    fs::path ntc_dir;
    fs::path verify_path;
    fs::path dcs_dir;
    std::wstring dcs_scope = L"all";
    vstc::ColdCodecId codec = vstc::ColdCodecId::VstcNeuralLatent;
    bool hybrid_codec  = false;
    bool scan_zips     = true;
    uint64_t min_hits  = 0;
    uint32_t threads   = std::max(1u, std::thread::hardware_concurrency());
    uint32_t limit_n   = 0;
    bool use_community = false;
    bool use_dcs       = false;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if ((arg == L"--in" || arg == L"-i") && i + 1 < argc) {
            in_paths.emplace_back(argv[++i]);
        } else if ((arg == L"--out" || arg == L"-o") && i + 1 < argc) {
            out_path = argv[++i];
        } else if (arg == L"--codec" && i + 1 < argc) {
            const std::wstring c = ToLowerWide(argv[++i]);
            if (c == L"lz4") {
                codec = vstc::ColdCodecId::Lz4RawBCn;
                hybrid_codec = false;
            } else if (c == L"hybrid" || c == L"auto") {
                codec = vstc::ColdCodecId::VstcNeuralLatent;
                hybrid_codec = true;
            } else if (c == L"neural" || c == L"ntc") {
                codec = vstc::ColdCodecId::VstcNeuralLatent;
                hybrid_codec = false;
            }
        } else if (arg == L"--min-hits" && i + 1 < argc) {
            min_hits = std::wcstoull(argv[++i], nullptr, 10);
        } else if (arg == L"--threads" && i + 1 < argc) {
            threads = std::clamp<uint32_t>(static_cast<uint32_t>(std::wcstoul(argv[++i], nullptr, 10)), 1u, 32u);
        } else if (arg == L"--limit" && i + 1 < argc) {
            limit_n = static_cast<uint32_t>(std::wcstoul(argv[++i], nullptr, 10));
        } else if (arg == L"--ntc-dir" && i + 1 < argc) {
            ntc_dir = argv[++i];
        } else if (arg == L"--verify" && i + 1 < argc) {
            verify_path = argv[++i];
        } else if (arg == L"--community") {
            use_community = true;
        } else if (arg == L"--dcs") {
            use_dcs = true;
        } else if (arg == L"--dcs-dir" && i + 1 < argc) {
            use_dcs = true;
            dcs_dir = argv[++i];
        } else if (arg == L"--dcs-scope" && i + 1 < argc) {
            dcs_scope = ToLowerWide(argv[++i]);
        } else if (arg == L"--no-zip") {
            scan_zips = false;
        } else if (arg == L"--help" || arg == L"-h") {
            PrintUsage();
            return 0;
        }
    }

    if (!verify_path.empty()) {
        return VerifyArchive(verify_path);
    }

    if (use_dcs) {
        fs::path detected_install, saved_games;
        TryResolveDcsPaths(detected_install, saved_games);
        const fs::path install = dcs_dir.empty() ? detected_install : dcs_dir;
        if (install.empty() || !fs::exists(install)) {
            std::fwprintf(stderr, L"[Packer] Failed to locate DCS World directory (use --dcs-dir <path>)\n");
            return 1;
        }
        AppendDcsScanDirs(install, saved_games, dcs_scope, in_paths);
        if (out_path.empty()) {
            const fs::path bin_dir = install / L"bin";
            out_path = (fs::exists(bin_dir) ? bin_dir : install) / L"vstream_assets.ntcpak";
        }
        std::wprintf(L"[Packer] DCS mode: install=%s | saved_games=%s | scope=%s | roots=%zu\n",
                     install.c_str(),
                     saved_games.empty() ? L"(none)" : saved_games.c_str(),
                     dcs_scope.c_str(),
                     in_paths.size());
    }

    if (use_community) {
        fs::path comm, pkg_root;
        if (!TryResolveCommunityDir(comm, pkg_root)) {
            std::fwprintf(stderr, L"[Packer] Failed to locate Community directory from UserCfg.opt\n");
            return 1;
        }
        in_paths.push_back(comm);
        if (out_path.empty()) {
            out_path = pkg_root / L"vstream_assets.ntcpak";
        }
    }

    if (in_paths.empty()) {
        PrintUsage();
        return 1;
    }

    const fs::path primary_in = fs::is_directory(in_paths[0]) ? in_paths[0] : in_paths[0].parent_path();
    if (out_path.empty()) {
        out_path = primary_in / L"vstream_assets.ntcpak";
    }

    const auto t0 = std::chrono::steady_clock::now();

    std::unordered_map<std::wstring, ManifestRecord> by_file;
    for (const auto& ip : in_paths) {
        const fs::path dir = fs::is_directory(ip) ? ip : ip.parent_path();
        const fs::path manifest_path = fs::is_directory(ip) ? (dir / L"dump_manifest.json") : ip;
        if (fs::exists(manifest_path) && fs::is_regular_file(manifest_path)) {
            for (auto& r : ParseManifestJson(manifest_path)) {
                by_file[Utf8ToWide(r.file)] = r;
            }
        }
    }

    std::vector<SourceItem> sources;
    std::vector<fs::path> zip_files;
    std::size_t loose_dds_count = 0;

    for (const auto& ip : in_paths) {
        std::error_code ec;
        if (fs::is_regular_file(ip, ec)) {
            const std::wstring ext = ToLowerWide(ip.extension().wstring());
            if (ext == L".dds") {
                sources.push_back(SourceItem{ip, false, {}});
                ++loose_dds_count;
            } else if (scan_zips && ext == L".zip") {
                zip_files.push_back(ip);
            }
            continue;
        }
        if (!fs::exists(ip, ec) || !fs::is_directory(ip, ec)) continue;

        for (const auto& ent : fs::recursive_directory_iterator(
                 ip, fs::directory_options::skip_permission_denied, ec))
        {
            if (!ent.is_regular_file(ec)) continue;
            const std::wstring ext = ToLowerWide(ent.path().extension().wstring());
            if (ext == L".dds") {
                sources.push_back(SourceItem{ent.path(), false, {}});
                ++loose_dds_count;
            } else if (scan_zips && ext == L".zip") {
                zip_files.push_back(ent.path());
            }
        }
    }

    // Enumerate .dds entries across discovered .zip archives in parallel
    std::atomic<std::size_t> zip_idx{0};
    std::atomic<std::size_t> zip_ok_count{0};
    std::atomic<std::size_t> zip_skipped_archives{0};
    std::atomic<uint64_t>    zip_encrypted_entries{0};
    std::atomic<std::size_t> zip_dds_count{0};
    std::mutex               src_mutex;

    if (!zip_files.empty()) {
        std::vector<std::thread> workers;
        workers.reserve(threads);
        for (uint32_t t = 0; t < threads; ++t) {
            workers.emplace_back([&]() {
                std::vector<vstc::ZipDdsEntry> entries;
                std::vector<SourceItem> local_items;
                while (true) {
                    const std::size_t idx = zip_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= zip_files.size()) break;

                    uint32_t enc = 0;
                    if (!vstc::ListZipDdsEntries(zip_files[idx].c_str(), entries, &enc)) {
                        zip_skipped_archives.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    zip_ok_count.fetch_add(1, std::memory_order_relaxed);
                    if (enc > 0) {
                        zip_encrypted_entries.fetch_add(enc, std::memory_order_relaxed);
                    }
                    for (auto& ze : entries) {
                        local_items.push_back(SourceItem{zip_files[idx], true, std::move(ze)});
                    }
                }
                if (!local_items.empty()) {
                    zip_dds_count.fetch_add(local_items.size(), std::memory_order_relaxed);
                    std::lock_guard lock(src_mutex);
                    sources.reserve(sources.size() + local_items.size());
                    for (auto& it : local_items) {
                        sources.push_back(std::move(it));
                    }
                }
            });
        }
        for (auto& w : workers) w.join();
    }

    const wchar_t* codec_label = hybrid_codec ? L"hybrid" :
        ((codec == vstc::ColdCodecId::Lz4RawBCn) ? L"lz4" : L"neural");
    std::wprintf(
        L"[Packer] Scanned %zu loose .dds + %zu zip .dds (zips=%zu ok=%zu protected/skipped=%zu enc_entries=%llu) in %s (threads=%u, codec=%s)\n",
        loose_dds_count, zip_dds_count.load(),
        zip_files.size(), zip_ok_count.load(), zip_skipped_archives.load(),
        static_cast<unsigned long long>(zip_encrypted_entries.load()),
        primary_in.c_str(), threads, codec_label);
    std::fflush(stdout);

    if (sources.empty()) {
        std::fwprintf(stderr, L"[Packer] No .dds sources found under %s\n", primary_in.c_str());
        return 1;
    }

    // ── Pass 1: Parallel DDS header + Mip1/2 fingerprint scan & dedup ─
    std::atomic<std::size_t> scan_idx{0};
    std::atomic<std::size_t> unreadable_or_skipped{0};
    std::atomic<std::size_t> eligible_count{0};
    std::mutex dedup_mutex;
    std::unordered_map<uint64_t, CandidateTask> dedup_map;

    {
        std::vector<std::thread> workers;
        workers.reserve(threads);
        for (uint32_t t = 0; t < threads; ++t) {
            workers.emplace_back([&]() {
                std::vector<uint8_t> mips12;
                std::vector<uint8_t> zip_buf;
                while (true) {
                    const std::size_t idx = scan_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= sources.size()) break;

                    const SourceItem& item = sources[idx];
                    const std::wstring fname = item.from_zip
                        ? Utf8ToWide(item.zip_entry.internal_name)
                        : item.path.filename().wstring();
                    uint64_t hit_hint = 0;
                    uint64_t manifest_fp = 0;
                    if (!by_file.empty()) {
                        if (auto it = by_file.find(fname); it != by_file.end()) {
                            hit_hint    = it->second.hit_count;
                            manifest_fp = it->second.fingerprint;
                            if (hit_hint < min_hits) {
                                unreadable_or_skipped.fetch_add(1, std::memory_order_relaxed);
                                continue;
                            }
                        }
                    }

                    D3D11_TEXTURE2D_DESC desc{};
                    uint32_t header_bytes = 0;
                    bool read_ok = false;

                    if (!item.from_zip) {
                        read_ok = vstc::ReadDDSTopMips(item.path.c_str(), 1u, 2u, desc, mips12) &&
                                  IsManagedCandidateDesc(desc);
                    } else {
                        // Fast 148-byte header probe before decompressing full Mip 0..2 payload
                        if (vstc::ExtractZipEntryPrefix(item.path.c_str(), item.zip_entry, 148u, zip_buf) &&
                            vstc::ParseDDSHeaderFromMemory(zip_buf.data(), zip_buf.size(), desc, header_bytes) &&
                            IsManagedCandidateDesc(desc))
                        {
                            const uint64_t full_chain = vstc::bcn::TotalMipChainSize64(
                                desc.Format, desc.Width, desc.Height, desc.MipLevels);
                            if (full_chain > 0 && item.zip_entry.uncompressed_size >= header_bytes + full_chain) {
                                uint64_t need = header_bytes;
                                const uint32_t end_m = std::min<uint32_t>(desc.MipLevels, 3u);
                                for (uint32_t m = 0; m < end_m; ++m) {
                                    need += vstc::bcn::SliceSize(
                                        desc.Format,
                                        vstc::bcn::MipWidth(desc.Width, m),
                                        vstc::bcn::MipHeight(desc.Height, m));
                                }
                                if (vstc::ExtractZipEntryPrefix(item.path.c_str(), item.zip_entry, need, zip_buf)) {
                                    read_ok = vstc::ReadDDSTopMipsFromMemory(
                                        zip_buf.data(), zip_buf.size(), 1u, 2u, desc, mips12, true);
                                }
                            }
                        }
                    }

                    if (!read_ok) {
                        unreadable_or_skipped.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }

                    const uint64_t computed_fp = ComputeFingerprintFromMip12Buffer(desc, mips12);
                    const uint64_t fp = (computed_fp != 0) ? computed_fp : manifest_fp;
                    if (fp == 0) {
                        unreadable_or_skipped.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }

                    eligible_count.fetch_add(1, std::memory_order_relaxed);

                    std::lock_guard lock(dedup_mutex);
                    auto it = dedup_map.find(fp);
                    if (it == dedup_map.end() || hit_hint > it->second.hit_hint) {
                        CandidateTask ct{};
                        ct.path         = item.path;
                        ct.from_zip     = item.from_zip;
                        ct.zip_entry    = item.zip_entry;
                        ct.header_bytes = header_bytes;
                        ct.desc         = desc;
                        ct.fingerprint  = fp;
                        ct.hit_hint     = hit_hint;
                        dedup_map[fp]   = std::move(ct);
                    }
                }
            });
        }
        for (auto& w : workers) w.join();
    }

    std::vector<CandidateTask> tasks;
    tasks.reserve(dedup_map.size());
    uint64_t total_unique_raw_mip0 = 0;
    for (auto& kv : dedup_map) {
        total_unique_raw_mip0 += vstc::bcn::SliceSize(
            kv.second.desc.Format, kv.second.desc.Width, kv.second.desc.Height);
        tasks.push_back(std::move(kv.second));
    }
    dedup_map.clear();

    if (hybrid_codec) {
        std::sort(tasks.begin(), tasks.end(), [](const CandidateTask& a, const CandidateTask& b) {
            const uint32_t sa = vstc::bcn::SliceSize(a.desc.Format, a.desc.Width, a.desc.Height);
            const uint32_t sb = vstc::bcn::SliceSize(b.desc.Format, b.desc.Width, b.desc.Height);
            if (sa != sb) return sa > sb;
            return a.fingerprint < b.fingerprint;
        });
    } else {
        std::sort(tasks.begin(), tasks.end(), [](const CandidateTask& a, const CandidateTask& b) {
            return a.fingerprint < b.fingerprint;
        });
    }
    const std::size_t pre_limit_unique = tasks.size();
    if (limit_n > 0 && tasks.size() > limit_n) {
        tasks.resize(limit_n);
    }

    const uint64_t initial_free_bytes = GetFreeDiskBytes(out_path);
    const auto t_pass1 = std::chrono::steady_clock::now();
    const double pass1_ms = std::chrono::duration<double, std::milli>(t_pass1 - t0).count();
    std::wprintf(L"[Packer] Pass1=%.1fms | Eligible=%zu | Unique=%zu (unique_raw_mip0=%.2f GB) | Selected=%zu | Skipped=%zu | DestFree=%.2f GB\n",
                 pass1_ms, eligible_count.load(), pre_limit_unique,
                 static_cast<double>(total_unique_raw_mip0) / (1024.0 * 1024.0 * 1024.0),
                 tasks.size(), unreadable_or_skipped.load(),
                 (initial_free_bytes == UINT64_MAX) ? -1.0 :
                     static_cast<double>(initial_free_bytes) / (1024.0 * 1024.0 * 1024.0));
    std::fflush(stdout);

    // ── Pass 2: Parallel Mip 0 compression + StreamingNtcPakWriter ──
    vstc::StreamingNtcPakWriter writer;
    if (!writer.Begin(out_path.wstring(), codec, static_cast<uint32_t>(tasks.size()))) {
        std::fwprintf(stderr, L"[Packer] Failed to create %s\n", out_path.c_str());
        return 2;
    }

    constexpr uint64_t kMinFreeHeadroomBytes = 1024ull * 1024ull * 1024ull; // Keep >= 1.0 GB free on target drive
    std::atomic<std::size_t> pack_idx{0};
    std::atomic<std::size_t> done_count{0};
    std::atomic<uint64_t> total_raw_mip0{0};
    std::atomic<uint64_t> total_packed{0};
    std::atomic<std::size_t> neural_count{0};
    std::atomic<std::size_t> lz4_count{0};
    std::atomic<std::size_t> write_failures{0};
    std::atomic<bool> low_disk_stop{false};

    {
        std::vector<std::thread> workers;
        workers.reserve(threads);
        for (uint32_t t = 0; t < threads; ++t) {
            workers.emplace_back([&]() {
                std::vector<uint8_t> mip0;
                std::vector<uint8_t> zip_buf;
                std::vector<uint8_t> rgba;
                std::vector<uint8_t> payload;
                std::vector<uint8_t> neural_payload;

                auto compress_lz4 = [](const uint8_t* raw, uint32_t raw_bytes, std::vector<uint8_t>& out_buf) -> bool {
                    const int max_lz4 = ::LZ4_compressBound(static_cast<int>(raw_bytes));
                    if (max_lz4 <= 0) return false;
                    out_buf.resize(static_cast<std::size_t>(max_lz4));
                    const int comp = ::LZ4_compress_default(
                        reinterpret_cast<const char*>(raw),
                        reinterpret_cast<char*>(out_buf.data()),
                        static_cast<int>(raw_bytes),
                        max_lz4);
                    if (comp <= 0) return false;
                    out_buf.resize(static_cast<std::size_t>(comp));
                    return true;
                };

                while (!low_disk_stop.load(std::memory_order_acquire)) {
                    const std::size_t idx = pack_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= tasks.size()) break;

                    const CandidateTask& task = tasks[idx];
                    const uint32_t mip0_bytes = vstc::bcn::SliceSize(
                        task.desc.Format, task.desc.Width, task.desc.Height);
                    if (mip0_bytes == 0)
                        continue;

                    D3D11_TEXTURE2D_DESC read_desc{};
                    bool got_mip0 = false;
                    if (!task.from_zip) {
                        got_mip0 = vstc::ReadDDSTopMips(task.path.c_str(), 0u, 1u, read_desc, mip0);
                    } else {
                        const uint64_t need = static_cast<uint64_t>(task.header_bytes) + mip0_bytes;
                        if (vstc::ExtractZipEntryPrefix(task.path.c_str(), task.zip_entry, need, zip_buf)) {
                            got_mip0 = vstc::ReadDDSTopMipsFromMemory(
                                zip_buf.data(), zip_buf.size(), 0u, 1u, read_desc, mip0, true);
                        }
                    }

                    if (!got_mip0 || mip0.size() < mip0_bytes)
                        continue;

                    vstc::NtcPakEntry ent{};
                    ent.fingerprint         = task.fingerprint;
                    ent.width               = task.desc.Width;
                    ent.height              = task.desc.Height;
                    ent.dxgi_format         = static_cast<uint32_t>(task.desc.Format);
                    ent.mip_levels          = static_cast<uint16_t>(task.desc.MipLevels);
                    ent.unpacked_mip0_bytes = mip0_bytes;
                    ent.hit_count_hint      = task.hit_hint;

                    payload.clear();
                    bool used_official_ntc = false;
                    if (!ntc_dir.empty()) {
                        wchar_t hex_buf[32]{};
                        std::swprintf(hex_buf, std::size(hex_buf), L"%016llx.ntc",
                                      static_cast<unsigned long long>(task.fingerprint));
                        const fs::path ntc_file = ntc_dir / hex_buf;
                        if (fs::exists(ntc_file)) {
                            std::ifstream nf(ntc_file, std::ios::binary | std::ios::ate);
                            if (nf.is_open()) {
                                const auto sz = static_cast<std::size_t>(nf.tellg());
                                nf.seekg(0, std::ios::beg);
                                payload.resize(sz);
                                if (sz > 0 && nf.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(sz))) {
                                    ent.codec_id = static_cast<uint16_t>(vstc::ColdCodecId::NvidiaRtxNtc);
                                    used_official_ntc = true;
                                } else {
                                    payload.clear();
                                }
                            }
                        }
                    }

                    if (!used_official_ntc) {
                        const DXGI_FORMAT base_fmt = vstc::bcn::ToTypeless(task.desc.Format);
                        const bool lossless_lz4_only =
                            (base_fmt == DXGI_FORMAT_BC2_TYPELESS || base_fmt == DXGI_FORMAT_BC4_TYPELESS);
                        if (lossless_lz4_only) {
                            // Keep BC2 (4-bit explicit alpha) and BC4 (single-channel roughness/mask) bit-exact via LZ4
                            if (!compress_lz4(mip0.data(), mip0_bytes, payload))
                                continue;
                            ent.codec_id = static_cast<uint16_t>(vstc::ColdCodecId::Lz4RawBCn);
                        } else if (hybrid_codec) {
                            if (!compress_lz4(mip0.data(), mip0_bytes, payload))
                                continue;
                            ent.codec_id = static_cast<uint16_t>(vstc::ColdCodecId::Lz4RawBCn);

                            if (vstc::bcn::BlockByteSize(task.desc.Format) > 8u) {
                                neural_payload.clear();
                                if (vstc::DecodeBCnToRGBA8(task.desc.Format, task.desc.Width, task.desc.Height,
                                                           mip0.data(), mip0_bytes, rgba) &&
                                    vstc::CompressRGBA8ToNeuralLatent(task.desc.Width, task.desc.Height,
                                                                      rgba.data(), neural_payload) &&
                                    !neural_payload.empty() && neural_payload.size() < payload.size())
                                {
                                    payload.swap(neural_payload);
                                    ent.codec_id = static_cast<uint16_t>(vstc::ColdCodecId::VstcNeuralLatent);
                                }
                            }
                        } else {
                            if (codec == vstc::ColdCodecId::VstcNeuralLatent) {
                                if (vstc::DecodeBCnToRGBA8(task.desc.Format, task.desc.Width, task.desc.Height,
                                                           mip0.data(), mip0_bytes, rgba) &&
                                    vstc::CompressRGBA8ToNeuralLatent(task.desc.Width, task.desc.Height,
                                                                      rgba.data(), payload))
                                {
                                    ent.codec_id = static_cast<uint16_t>(vstc::ColdCodecId::VstcNeuralLatent);
                                } else {
                                    payload.clear();
                                }
                            }

                            if (payload.empty()) {
                                if (!compress_lz4(mip0.data(), mip0_bytes, payload))
                                    continue;
                                ent.codec_id = static_cast<uint16_t>(vstc::ColdCodecId::Lz4RawBCn);
                            }
                        }
                    }

                    if (!writer.AppendPayload(ent, payload.data(), static_cast<uint32_t>(payload.size()))) {
                        write_failures.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }

                    if (ent.codec_id == static_cast<uint16_t>(vstc::ColdCodecId::VstcNeuralLatent)) {
                        neural_count.fetch_add(1, std::memory_order_relaxed);
                    } else if (ent.codec_id == static_cast<uint16_t>(vstc::ColdCodecId::Lz4RawBCn)) {
                        lz4_count.fetch_add(1, std::memory_order_relaxed);
                    }

                    const uint64_t rsum = total_raw_mip0.fetch_add(mip0_bytes, std::memory_order_relaxed) + mip0_bytes;
                    const uint64_t psum = total_packed.fetch_add(payload.size(), std::memory_order_relaxed) + payload.size();
                    const std::size_t done = done_count.fetch_add(1, std::memory_order_relaxed) + 1;
                    if ((done & 31u) == 0u) {
                        const uint64_t avail = GetFreeDiskBytes(out_path);
                        if (avail != UINT64_MAX && avail < kMinFreeHeadroomBytes) {
                            if (!low_disk_stop.exchange(true, std::memory_order_acq_rel)) {
                                std::printf("[Packer] Free space %.2f GB < 1.00 GB headroom at %zu/%zu; finalizing archive cleanly...\n",
                                            static_cast<double>(avail) / (1024.0 * 1024.0 * 1024.0),
                                            done, tasks.size());
                                std::fflush(stdout);
                            }
                        }
                    }
                    if (tasks.size() >= 100 && (done % 500 == 0 || done == tasks.size())) {
                        const double r = (psum > 0) ? (static_cast<double>(rsum) / static_cast<double>(psum)) : 0.0;
                        std::printf("[Packer] Progress %zu/%zu | raw=%.2f GB | packed=%.2f GB | ratio=%.2fx\n",
                                    done, tasks.size(),
                                    static_cast<double>(rsum) / (1024.0 * 1024.0 * 1024.0),
                                    static_cast<double>(psum) / (1024.0 * 1024.0 * 1024.0),
                                    r);
                        std::fflush(stdout);
                    }
                }
            });
        }
        for (auto& w : workers) w.join();
    }

    if (write_failures.load() > 0) {
        std::fwprintf(stderr, L"[Packer] Disk write failed for %zu payloads (disk full?)\n", write_failures.load());
        writer.Abort();
        return 3;
    }

    uint64_t pak_bytes = 0;
    if (!writer.Finalize(&pak_bytes)) {
        std::fwprintf(stderr, L"[Packer] Failed to finalize %s\n", out_path.c_str());
        return 2;
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double pass2_ms = std::chrono::duration<double, std::milli>(t1 - t_pass1).count();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const uint64_t raw_sum = total_raw_mip0.load();
    const double ratio = (pak_bytes > 0 && raw_sum > 0)
        ? (static_cast<double>(raw_sum) / static_cast<double>(pak_bytes))
        : 0.0;

    std::wprintf(
        L"[Packer] Built %s (%u assets [neural=%zu, lz4=%zu], raw_mip0=%.2f MB, packed=%.2f MB, ratio=%.2fx, pass2=%.1f ms, total=%.1f ms)\n",
        out_path.c_str(),
        writer.EntryCount(),
        neural_count.load(),
        lz4_count.load(),
        static_cast<double>(raw_sum) / (1024.0 * 1024.0),
        static_cast<double>(pak_bytes) / (1024.0 * 1024.0),
        ratio,
        pass2_ms,
        ms);
    return 0;
}
