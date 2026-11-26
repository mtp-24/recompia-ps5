// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_libc.cpp: C library functions the console's libc does not export, which code linked into the title calls. The payload SDK's
// headers declare them, so the build finds nothing missing; the title's post-link import check (tools/ps5/ps5_link.py) does, because
// no system library the title loads has them. The platform layer covers the larger gaps (ps5platform/libc.h, bound by ps5_link.py's
// --defsym list); these two are what is left for the runtime:
//   fnmatch   the shim's FindFirstFile pattern match (os_posix_file.cpp), flags 0: '*' and '?' and literal characters. The shim's
//             patterns are Win32 ones, which have no [sets] and no escapes.
//   pathconf  libc++'s std::filesystem (operations.cpp) asks the longest path; the answers are FreeBSD's limits.
// The system libraries' stubs name both, so the linker would export them, and ps5-native-tool converts no title that exports a symbol:
// tools/ps5/build_runtime.py keeps them local (a version script; a visibility attribute does not hold against the PS5 target's
// -fvisibility-nodllstorageclass=default).
#if defined(NXRT_PS5)

#include <errno.h>
#include <fnmatch.h>
#include <limits.h>
#include <unistd.h>

#include "ps5platform/klog.h"

extern "C" int fnmatch(const char* pattern, const char* string, int flags) {
    if (flags != 0) {   // no caller asks for more (see above): say so rather than answer wrongly in silence
        sceKernelDebugOutText(0, "[nxrt] fnmatch: flags are not supported here (os_ps5_libc.cpp); no match\n");
        return FNM_NOMATCH;
    }
    // The usual backtracking match: on a mismatch after a '*', the star takes one more character.
    const char* star = nullptr;
    const char* resume = nullptr;
    while (*string) {
        if (*pattern == '*') {
            star = pattern++;
            resume = string;
        } else if (*pattern == '?' || *pattern == *string) {
            ++pattern;
            ++string;
        } else if (star) {
            pattern = star + 1;
            string = ++resume;
        } else {
            return FNM_NOMATCH;
        }
    }
    while (*pattern == '*') ++pattern;
    return *pattern ? FNM_NOMATCH : 0;
}

extern "C" long pathconf(const char*, int name) {
    switch (name) {
        case _PC_PATH_MAX: return PATH_MAX;
        case _PC_NAME_MAX: return NAME_MAX;
        default: errno = EINVAL; return -1;
    }
}

#endif  // NXRT_PS5
