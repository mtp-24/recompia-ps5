# The build machine's Mesa tools RADV's build runs (mesa_clc, vtn_bindgen2: poly's OpenCL C kernels to SPIR-V and NIR), built from
# the same Mesa source in a Linux container: they need LLVM, Clang, libclc and the SPIR-V LLVM translator of one LLVM version, which
# Ubuntu packages together and macOS has not. setup_toolchain.py builds this image and runs the tools in it.
# The base is pinned by digest; the packages are Ubuntu's when the image is built, and build_radv.py records their versions.
FROM ubuntu:24.04@sha256:73b999393d07f2bf65a40373778a44dc9a6d54ad7718d29247d8ff9413c4d6a8
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    build-essential ninja-build pkg-config python3 python3-pip python3-mako python3-yaml python3-packaging \
    bison flex glslang-tools llvm-18-dev libclang-18-dev clang-18 libclang-cpp18-dev libclc-18-dev libclc-18 \
    libllvmspirvlib-18-dev spirv-tools zlib1g-dev libzstd-dev libelf-dev \
    && pip3 install --break-system-packages meson==1.6.1 \
    && rm -rf /var/lib/apt/lists/*
