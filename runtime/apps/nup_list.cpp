// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt_nup_list: what the runtime's .nup reader (nxrt/nup.h) makes of a package, for the tools that write packages to check against.
//   nxrt_nup_list PACKAGE
// Prints "version <n>", then one line per file the game would be served: "<exefs|romfs>\t<path>\t<offset>\t<size>". Exit 1 (and the
// reader's message on stderr) when the reader refuses the package. tools/ps5/make_nup.py runs it.
#include <cinttypes>
#include <cstdio>
#include <string>

#include "nxrt/nup.h"

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: nxrt_nup_list PACKAGE\n");
        return 2;
    }
    nxrt::nup::Content c;
    std::string err;
    if (!nxrt::nup::open(argv[1], c, &err)) {
        std::fprintf(stderr, "nxrt_nup_list: %s\n", err.c_str());
        return 1;
    }
    std::printf("version %u\n", c.version);
    for (const auto& f : c.exefs) std::printf("exefs\t%s\t%" PRIu64 "\t%" PRIu64 "\n", f.path.c_str(), f.offset, f.size);
    for (const auto& f : c.romfs) std::printf("romfs\t%s\t%" PRIu64 "\t%" PRIu64 "\n", f.path.c_str(), f.offset, f.size);
    return 0;
}
