# SPDX-License-Identifier: GPL-3.0-or-later
# CMake toolchain file for the PS5 (homebrew title, NXRT_PS5): LLVM clang with the x86_64-sie-ps5 target against the payload SDK
# and its libc++, the way tools/ps5 builds the gate titles (tools/ps5/build_titles.py PS5_CFLAGS). CMake builds static libraries
# only; tools/ps5/build_runtime.py links them into a signed eboot.bin with tools/ps5/ps5_link.py (the console's ELF loader
# needs a link CMake cannot express: wrapped symbols, a fixed linker script, ps5-native-tool).
#
# The toolchain bundle comes from tools/ps5/setup_toolchain.py: RECOMPIA_PS5_TOOLCHAIN (cache variable or environment) names its
# work folder, whose bundle/toolchain.json gives the SDK and LLVM paths.
set(CMAKE_SYSTEM_NAME FreeBSD)   # the console runs a FreeBSD-derived kernel; the SDK's own toolchain file says the same
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_SYSTEM_VERSION 9)
set(PS5 TRUE)                    # runtime/CMakeLists.txt turns this into NXRT_PS5

if(NOT RECOMPIA_PS5_TOOLCHAIN AND DEFINED ENV{RECOMPIA_PS5_TOOLCHAIN})
    set(RECOMPIA_PS5_TOOLCHAIN "$ENV{RECOMPIA_PS5_TOOLCHAIN}")
endif()
if(NOT RECOMPIA_PS5_TOOLCHAIN OR NOT EXISTS "${RECOMPIA_PS5_TOOLCHAIN}/bundle/toolchain.json")
    message(FATAL_ERROR "set RECOMPIA_PS5_TOOLCHAIN to the work folder of tools/ps5/setup_toolchain.py (it holds bundle/toolchain.json)")
endif()
set(RECOMPIA_PS5_TOOLCHAIN "${RECOMPIA_PS5_TOOLCHAIN}" CACHE PATH "tools/ps5/setup_toolchain.py's work folder")
# try_compile projects run this file again; they need the variable too.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES RECOMPIA_PS5_TOOLCHAIN)
file(READ "${RECOMPIA_PS5_TOOLCHAIN}/bundle/toolchain.json" _ps5_meta)
string(JSON PS5_SDK GET "${_ps5_meta}" sdk)
string(JSON _ps5_llvm GET "${_ps5_meta}" llvm_bin)
set(PS5_BUNDLE "${RECOMPIA_PS5_TOOLCHAIN}/bundle")

set(CMAKE_C_COMPILER "${_ps5_llvm}/clang")
set(CMAKE_CXX_COMPILER "${_ps5_llvm}/clang++")
set(CMAKE_ASM_COMPILER "${_ps5_llvm}/clang")
set(CMAKE_AR "${_ps5_llvm}/llvm-ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${_ps5_llvm}/llvm-ranlib" CACHE FILEPATH "")
set(CMAKE_C_COMPILER_TARGET x86_64-sie-ps5)
set(CMAKE_CXX_COMPILER_TARGET x86_64-sie-ps5)
set(CMAKE_ASM_COMPILER_TARGET x86_64-sie-ps5)
# Nothing is linked by CMake (see above), so its compiler checks build a static library instead of an executable, and an executable's
# link step writes a link manifest instead: the objects and libraries the link would take, in order, one line. build_runtime.py reads it.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_C_LINK_EXECUTABLE "<CMAKE_COMMAND> -E echo <OBJECTS> <LINK_LIBRARIES> > <TARGET>")
set(CMAKE_CXX_LINK_EXECUTABLE "<CMAKE_COMMAND> -E echo <OBJECTS> <LINK_LIBRARIES> > <TARGET>")

# The PS5 driver adds <sysroot>/target/include and target/include_common itself, as for the SDK's prospero-clang.
set(CMAKE_SYSROOT "${PS5_SDK}")
set(CMAKE_FIND_ROOT_PATH "${PS5_SDK}/target")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# The payload SDK's prospero-clang flags (its bin/prospero-clang, tools/ps5/build_titles.py PS5_CFLAGS): emulated TLS (the title's
# loader sets up no static TLS block), no stack protector or PLT, IEEE denormals (the target's default assumes flush-to-zero), and
# the console's CPU. -mcx16: the lifted code's 128-bit atomics (cmpxchg16b), as the Linux x86-64 build.
set(_ps5_flags "-fvisibility-nodllstorageclass=default -fno-stack-protector -fno-plt -femulated-tls -fdenormal-fp-math=ieee \
-march=znver2 -mcx16 -ffunction-sections -fdata-sections")
set(CMAKE_C_FLAGS_INIT "${_ps5_flags}")
# The target turns RTTI and exceptions off by default; the runtime (and the SDK's prospero-clang++) uses both.
set(CMAKE_CXX_FLAGS_INIT "${_ps5_flags} -frtti -fexceptions -stdlib++-isystem ${PS5_SDK}/target/include/c++/v1")
set(CMAKE_ASM_FLAGS_INIT "${_ps5_flags}")
