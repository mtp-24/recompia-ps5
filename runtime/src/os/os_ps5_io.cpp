// SPDX-License-Identifier: GPL-3.0-or-later
// os_ps5_io.cpp: the libc calls that hand the kernel a buffer of the caller's, on the PS5.
//
// With lazy backing ([memory] backing = lazy, os_ps5_lazy.h) a page of guest memory has no backing until something touches it, and the
// kernel does not fault a page in on behalf of a system call: read() into such a page fails with EFAULT instead. Guest memory reaches
// these calls from everywhere (a file read into a game buffer, a socket's receive into an IPC buffer), so every one the runtime's code
// makes is linked through a wrap (tools/ps5/build_runtime.py, IO_CALLS; the link refuses the vector calls, which have no wrap) that backs
// the buffer first: nxos_back_range, which is nothing but one load while no lazy view exists. Its answer is not checked: a buffer it could
// not back makes the call fail with EFAULT, as it would have without it. Calls inside the system libraries never see guest memory. fread
// and fwrite are here because libc reads and writes a large transfer straight from and into the caller's buffer.
//
// A call that fails with EFAULT anyway (a page the write tracker made read-only that the caller did not open with OsWriteScope, or one that
// could not be backed) is written to the kernel log, the first few, with the call and the buffer.
#include "nx_os.h"

#if defined(NXRT_PS5)

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>

#include "ps5platform/klog.h"

extern "C" {
ssize_t __real_read(int fd, void* buf, size_t n);
ssize_t __real_write(int fd, const void* buf, size_t n);
ssize_t __real_pread(int fd, void* buf, size_t n, off_t off);
ssize_t __real_pwrite(int fd, const void* buf, size_t n, off_t off);
ssize_t __real_recv(int s, void* buf, size_t n, int flags);
ssize_t __real_recvfrom(int s, void* buf, size_t n, int flags, struct sockaddr* from, socklen_t* fromlen);
ssize_t __real_send(int s, const void* buf, size_t n, int flags);
ssize_t __real_sendto(int s, const void* buf, size_t n, int flags, const struct sockaddr* to, socklen_t tolen);
size_t __real_fread(void* buf, size_t size, size_t count, FILE* f);
size_t __real_fwrite(const void* buf, size_t size, size_t count, FILE* f);
}

namespace {

std::atomic<unsigned> g_efaults{0};

ssize_t note(ssize_t r, const char* call, const void* buf, size_t n) {
    if (r < 0 && errno == EFAULT && g_efaults.fetch_add(1, std::memory_order_relaxed) < 16) {
        const int saved = errno;
        char line[160];
        snprintf(line, sizeof line, "[nxrt] %s on [%p, +%#zx) failed with EFAULT\n", call, buf, n);
        sceKernelDebugOutText(0, line);
        errno = saved;
    }
    return r;
}

// fread and fwrite's size * count, or 0 when it does not fit (the C library then fails the call as it would).
size_t product(size_t size, size_t count) { return count && size > SIZE_MAX / count ? 0 : size * count; }

}  // namespace

extern "C" {

ssize_t __wrap_read(int fd, void* buf, size_t n) {
    nxos_back_range(buf, n);
    return note(__real_read(fd, buf, n), "read", buf, n);
}
ssize_t __wrap_write(int fd, const void* buf, size_t n) {
    nxos_back_range(buf, n);
    return note(__real_write(fd, buf, n), "write", buf, n);
}
ssize_t __wrap_pread(int fd, void* buf, size_t n, off_t off) {
    nxos_back_range(buf, n);
    return note(__real_pread(fd, buf, n, off), "pread", buf, n);
}
ssize_t __wrap_pwrite(int fd, const void* buf, size_t n, off_t off) {
    nxos_back_range(buf, n);
    return note(__real_pwrite(fd, buf, n, off), "pwrite", buf, n);
}
ssize_t __wrap_recv(int s, void* buf, size_t n, int flags) {
    nxos_back_range(buf, n);
    return note(__real_recv(s, buf, n, flags), "recv", buf, n);
}
ssize_t __wrap_recvfrom(int s, void* buf, size_t n, int flags, struct sockaddr* from, socklen_t* fromlen) {
    nxos_back_range(buf, n);
    return note(__real_recvfrom(s, buf, n, flags, from, fromlen), "recvfrom", buf, n);
}
ssize_t __wrap_send(int s, const void* buf, size_t n, int flags) {
    nxos_back_range(buf, n);
    return note(__real_send(s, buf, n, flags), "send", buf, n);
}
ssize_t __wrap_sendto(int s, const void* buf, size_t n, int flags, const struct sockaddr* to, socklen_t tolen) {
    nxos_back_range(buf, n);
    return note(__real_sendto(s, buf, n, flags, to, tolen), "sendto", buf, n);
}
size_t __wrap_fread(void* buf, size_t size, size_t count, FILE* f) {
    nxos_back_range(buf, product(size, count));
    return __real_fread(buf, size, count, f);
}
size_t __wrap_fwrite(const void* buf, size_t size, size_t count, FILE* f) {
    nxos_back_range(buf, product(size, count));
    return __real_fwrite(buf, size, count, f);
}

}  // extern "C"

#endif  // NXRT_PS5
