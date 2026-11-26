// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt_shader_archive_check: does the runtime's shader cache serve, from a shader archive alone, every shader that was packed?
//   nxrt_shader_archive_check ARCHIVED_DIR LOOSE_DIR HASH_LIST
// ARCHIVED_DIR is a cache directory with results.tsv and no loose .spv files, beside its <dir>.archive/ segments (the PS5 layout that
// tools/ps5/pack_shaders.py writes); LOOSE_DIR is the cache the archive was made from; HASH_LIST names the packed shaders, one 16-digit
// hash per line. The check goes through the runtime's own ShaderCache (src/gfx/nvn/nvn_shaders.cpp), as the game does: for every listed
// hash the cache must make a ShaderInfo from the archive (load_stub reads it with read_spv and must record SpirvFrom::Archive: not the
// preload pack, not a loose file), and the words the cache gives back for it (words(): its copy of the recently used, else the archive
// again) must equal LOOSE_DIR/<hash>.spv byte for byte. The caches run with the preload pack, the boot preload and the rescan thread off
// (set in the environment before they open, which the config reads first), so opening them writes or renames nothing beside either
// directory. Prints one summary line; exit 0 only when every listed shader is served from the archive byte for byte. A listed shader
// both caches refuse (it does not reflect against its row) fails too: the game could not use it either.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "nvn_shaders.h"
#include "nxrt/log.h"

namespace be = nxrt::nvn::be;

namespace {

bool read_all(const std::filesystem::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

bool is_hash_spv(const std::string& name) {
    if (name.size() != 20 || name.compare(16, 4, ".spv") != 0) return false;
    return std::all_of(name.begin(), name.begin() + 16, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: nxrt_shader_archive_check ARCHIVED_DIR LOOSE_DIR HASH_LIST\n");
        return 2;
    }
    nxrt::LogOptions lo;
    lo.path = "";             // warnings and errors to stderr only
    nxrt::log_init(lo);
    // No preload pack (read, written or renamed), no boot preload, no rescan thread: the check is the archive, and it changes nothing.
    setenv("NXRT_NVN_SHADER_PACK", "0", 1);
    setenv("NXRT_NVN_SHADER_ORDER", "", 1);
    setenv("NXRT_NVN_SHADER_RESCAN_MS", "0", 1);
    const std::string archived = argv[1], loose = argv[2];
    std::vector<std::string> hashes;
    for (const auto& e : std::filesystem::directory_iterator(archived))
        if (is_hash_spv(e.path().filename().string())) {
            std::fprintf(stderr, "nxrt_shader_archive_check: %s holds loose shaders: the check is of the archive alone\n", archived.c_str());
            return 2;
        }
    {
        std::ifstream list(argv[3]);
        for (std::string line; std::getline(list, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (!is_hash_spv(line + ".spv")) {
                std::fprintf(stderr, "nxrt_shader_archive_check: %s: '%s' is not a shader hash\n", argv[3], line.c_str());
                return 2;
            }
            hashes.push_back(line);
        }
        if (!list.eof() || hashes.empty()) {
            std::fprintf(stderr, "nxrt_shader_archive_check: %s lists no shader\n", argv[3]);
            return 2;
        }
    }
    std::sort(hashes.begin(), hashes.end());
    hashes.erase(std::unique(hashes.begin(), hashes.end()), hashes.end());

    be::ShaderCache archive_cache, loose_cache;
    if (!archive_cache.open(archived) || !loose_cache.open(loose)) {
        std::fprintf(stderr, "nxrt_shader_archive_check: a cache did not open (results.tsv?)\n");
        return 2;
    }
    std::atomic<size_t> next{0}, matched{0}, both_refuse{0}, only_loose{0}, mismatched{0}, not_archive{0};
    std::vector<std::thread> workers;
    const unsigned n = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    for (unsigned t = 0; t < n; ++t)
        workers.emplace_back([&] {
            for (size_t i; (i = next.fetch_add(1)) < hashes.size();) {
                const std::string& h = hashes[i];
                const be::ShaderInfo* s = archive_cache.load_stub(h);
                if (!s) {
                    if (loose_cache.load_stub(h)) {
                        if (only_loose.fetch_add(1) < 5) std::fprintf(stderr, "shader %s: served by the loose cache only\n", h.c_str());
                    } else {
                        if (both_refuse.fetch_add(1) < 5) std::fprintf(stderr, "shader %s: refused by both caches (no row, or it does not reflect)\n", h.c_str());
                    }
                    continue;
                }
                if (s->spirv_from != be::SpirvFrom::Archive) {
                    if (not_archive.fetch_add(1) < 5) std::fprintf(stderr, "shader %s: served, but not from the archive\n", h.c_str());
                    continue;
                }
                const be::SpirvWords w = archive_cache.words(s);
                std::string want;
                if (w && read_all(std::filesystem::path(loose) / (h + ".spv"), want) && want.size() == w->size() * 4 &&
                    std::memcmp(want.data(), w->data(), want.size()) == 0) {
                    matched.fetch_add(1);
                } else if (mismatched.fetch_add(1) < 5) {
                    std::fprintf(stderr, "shader %s: the archive's words differ from the loose file\n", h.c_str());
                }
            }
        });
    for (auto& w : workers) w.join();
    std::printf("shaders %zu: %zu served from the archive byte for byte, %zu refused by both caches, %zu served by the loose cache only, "
                "%zu served from elsewhere, %zu mismatched\n",
                hashes.size(), matched.load(), both_refuse.load(), only_loose.load(), not_archive.load(), mismatched.load());
    nxrt::log_flush();
    std::fflush(nullptr);
    // The caches' threads (rescan) are not joined by a destructor that waits: leave without running them down.
    std::_Exit(matched.load() == hashes.size() ? 0 : 1);
}
