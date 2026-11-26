// SPDX-License-Identifier: GPL-3.0-or-later
// nx_os_time.h: part of src/os/nx_os.h for the POSIX build -- clocks, system and file times, timer resolution (os_posix_time.cpp).
#pragma once

#if !defined(NX_OS_H_PARTS)
#error "nx_os_time.h is a part of nx_os.h: include nx_os.h"
#endif

// ---- time --------------------------------------------------------------------------------------------------------
BOOL QueryPerformanceCounter(LARGE_INTEGER* out);
BOOL QueryPerformanceFrequency(LARGE_INTEGER* out);
DWORD GetTickCount(void);
ULONGLONG GetTickCount64(void);
void GetSystemTime(LPSYSTEMTIME st);
void GetLocalTime(LPSYSTEMTIME st);
void GetSystemTimeAsFileTime(LPFILETIME ft);
BOOL SystemTimeToFileTime(const SYSTEMTIME* st, LPFILETIME ft);
BOOL FileTimeToSystemTime(const FILETIME* ft, LPSYSTEMTIME st);
BOOL FileTimeToLocalFileTime(const FILETIME* ft, LPFILETIME local);
BOOL LocalFileTimeToFileTime(const FILETIME* ft, LPFILETIME utc);
ULONGLONG GetSystemTimeAsUnixTime(void);
// The host's offset from UTC at `utc` (seconds east) and whether summer time is in effect then: libc's local time, or on the PS5 the
// console's own setting (its libc has no zone data). False when the host cannot say.
bool nxos_local_offset(int64_t utc, int32_t* offset_s, bool* dst);
// The host's local calendar time at `utc` (localtime_r, which on the PS5 answers UTC: there it is built from nxos_local_offset).
bool nxos_localtime(time_t utc, struct tm* out);
// The MSVC CRT's localtime_s takes (tm*, const time_t*); POSIX's localtime_r takes (const time_t*, tm*). Zero on success.
#if defined(__cplusplus)
inline int localtime_s(struct tm* out, const time_t* t) { return nxos_localtime(*t, out) ? 0 : -1; }
#endif
DWORD timeBeginPeriod(UINT ms);
DWORD timeEndPeriod(UINT ms);
