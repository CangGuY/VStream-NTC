// ═══════════════════════════════════════════════════════════════════
//  VStream-NTC  –  Offline Cold Archive Packer (vstc_packer.exe)
// ═══════════════════════════════════════════════════════════════════
//
//  Recursively scans dumped `.dds` files or MSFS `Community` folders,
//  parses DX9 FourCC & DX10 DDS headers, aligns XXH3_64bits asset
//  fingerprints via normalized format family + compact RowPitch rows,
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
    if (d.Width < vstc::config::kMinManagedWidth || d.Height < vstc::config::kMinManagedHeight)
        return false;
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
        "Usage: vstc_packer.exe [--in <dump_or_community_dir> | --community] --out <archive.ntcpak> [options]\n"
        "Options:\n"
        "  --community               Auto-detect MSFS Community folder from UserCfg.opt\n"
        "  --codec neural|lz4|hybrid Cold payload codec (default: neural; hybrid=min(Neural,LZ4) on 16B BCn)\n"
        "  --min-hits <N>            Only pack assets with manifest hit_count >= N (default: 0)\n"
        "  --threads <N>        Worker thread count (default: logical cores)\n"
        "  --ntc-dir <dir>      Optional directory containing official <16hex>.ntc blobs\n"
        "  --limit <N>          Optional max deduplicated files to encode (for sampling/testing)\n"
        "  --verify <pak>       Verify mmap mount, 64-bit offsets, O(1) lookup, and XXH32 checksums\n");
}

struct CandidateTask {
    fs::path             path;
    D3D11_TEXTURE2D_DESC desc{};
    uint64_t             fingerprint = 0;
    uint64_t             hit_hint    = 0;
};

} // namespace

int wmain(int argc, wchar_t** argv) {
    fs::path in_path;
    fs::path out_path;
    fs::path ntc_dir;
    fs::path verify_path;
    vstc::ColdCodecId codec = vstc::ColdCodecId::VstcNeuralLatent;
    bool hybrid_codec = false;
    uint64_t min_hits = 0;
    uint32_t threads  = std::max(1u, std::thread::hardware_concurrency());
    uint32_t limit_n  = 0;
    bool use_community = false;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if ((arg == L"--in" || arg == L"-i") && i + 1 < argc) {
            in_path = argv[++i];
        } else if ((arg == L"--out" || arg == L"-o") && i + 1 < argc) {
            out_path = argv[++i];
        } else if (arg == L"--codec" && i + 1 < argc) {
            const std::wstring c = argv[++i];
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
        } else if (arg == L"--help" || arg == L"-h") {
            PrintUsage();
            return 0;
        }
    }

    if (!verify_path.empty()) {
        return VerifyArchive(verify_path);
    }

    if (use_community) {
        fs::path comm, pkg_root;
        if (!TryResolveCommunityDir(comm, pkg_root)) {
            std::fwprintf(stderr, L"[Packer] Failed to locate Community directory from UserCfg.opt\n");
            return 1;
        }
        in_path = comm;
        if (out_path.empty()) {
            out_path = pkg_root / L"vstream_assets.ntcpak";
        }
    }

    if (in_path.empty()) {
        PrintUsage();
        return 1;
    }

    const fs::path dump_dir = fs::is_directory(in_path) ? in_path : in_path.parent_path();
    const fs::path manifest_path = fs::is_directory(in_path) ? (dump_dir / L"dump_manifest.json") : in_path;
    if (out_path.empty()) {
        out_path = dump_dir / L"vstream_assets.ntcpak";
    }

    const auto t0 = std::chrono::steady_clock::now();

    std::unordered_map<std::wstring, ManifestRecord> by_file;
    if (fs::exists(manifest_path)) {
        for (auto& r : ParseManifestJson(manifest_path)) {
            by_file[Utf8ToWide(r.file)] = r;
        }
    }

    std::vector<fs::path> dds_files;
    if (fs::exists(dump_dir) && fs::is_directory(dump_dir)) {
        std::error_code ec;
        for (const auto& ent : fs::recursive_directory_iterator(
                 dump_dir, fs::directory_options::skip_permission_denied, ec))
        {
            if (!ent.is_regular_file(ec)) continue;
            auto ext = ent.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
            if (ext == L".dds") {
                dds_files.push_back(ent.path());
            }
        }
    }

    const wchar_t* codec_label = hybrid_codec ? L"hybrid" :
        ((codec == vstc::ColdCodecId::Lz4RawBCn) ? L"lz4" : L"neural");
    std::wprintf(L"[Packer] Scanned %zu DDS files in %s (threads=%u, codec=%s)\n",
                 dds_files.size(), dump_dir.c_str(), threads, codec_label);
    std::fflush(stdout);

    if (dds_files.empty()) {
        std::fwprintf(stderr, L"[Packer] No .dds files found under %s\n", dump_dir.c_str());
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
                while (true) {
                    const std::size_t idx = scan_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= dds_files.size()) break;

                    const fs::path& file_path = dds_files[idx];
                    const std::wstring fname = file_path.filename().wstring();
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
                    if (!vstc::ReadDDSTopMips(file_path.c_str(), 1u, 2u, desc, mips12) ||
                        !IsManagedCandidateDesc(desc))
                    {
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
                        dedup_map[fp] = CandidateTask{file_path, desc, fp, hit_hint};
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
                    D3D11_TEXTURE2D_DESC read_desc{};
                    if (!vstc::ReadDDSTopMips(task.path.c_str(), 0u, 1u, read_desc, mip0))
                        continue;

                    const uint32_t mip0_bytes = vstc::bcn::SliceSize(
                        task.desc.Format, task.desc.Width, task.desc.Height);
                    if (mip0_bytes == 0 || mip0.size() < mip0_bytes)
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
