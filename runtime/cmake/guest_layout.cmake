# SPDX-License-Identifier: GPL-3.0-or-later
# The guest address space's base on the target (include/nxrt/memory.h places every region at a fixed offset from it). Not set (every
# desktop target): the canonical 0x7000000000 that every site list, config and document is written for, and nothing here acts. A target
# that needs another base sets NXRT_GUEST_BASE here and nowhere else (Android, below). Its readers: the runtime (a compile
# definition), the developer lifts and module header (NX_GUEST_BASE, recomp/cmake/NxRecomp.cmake, through
# game-build/release_b/guest_layout.py) and the player build (guest_base.txt next to the runtime library, which a kit ships as
# sdk/guest_base.txt for pkp_build.py).
# Included by every project that compiles runtime code or lifts; the first include wins and the directories below inherit it.
include_guard(GLOBAL)
# Android: a phone's user address space is 39 bits and its top (0x7f..) holds the stack, the linker and the libraries (the mmap area
# grows down from there), so the canonical range is taken. 0x1000000000 (64 to 128 GiB) is clear in an app process: ART's heaps end
# under 4 GiB. CMake's own ANDROID (set by the NDK toolchain file at project()), because this file runs before the runtime's
# CMakeLists.txt sets NXRT_ANDROID.
if(ANDROID AND NOT DEFINED NXRT_GUEST_BASE)
    set(NXRT_GUEST_BASE 0x1000000000)
endif()
# PS5 (cmake/ps5_toolchain.cmake's PS5): the same base. 64 to 128 GiB is clear in a title: the platform heap reserves from 128 GiB
# (ps5platform/heap.h PS5_HEAP_HINT) and the Vulkan driver's device memory lies at 256 to 512 GiB. Pit Stop's guest held it on a console
# and the M1.5 probe backed an 8 GiB section there (docs/ps5/GATES.md).
if(PS5 AND NOT DEFINED NXRT_GUEST_BASE)
    set(NXRT_GUEST_BASE 0x1000000000)
endif()
if(DEFINED NXRT_GUEST_BASE)
    add_compile_definitions(NXRT_GUEST_BASE=${NXRT_GUEST_BASE}ull)
    set(NX_GUEST_BASE ${NXRT_GUEST_BASE})
endif()
