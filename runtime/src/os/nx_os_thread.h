// SPDX-License-Identifier: GPL-3.0-or-later
// nx_os_thread.h: part of src/os/nx_os.h for the POSIX build -- the process and thread handles, threads and fibers (os_posix_thread.cpp, os_posix_fiber.cpp).
#pragma once

#if !defined(NX_OS_H_PARTS)
#error "nx_os_thread.h is a part of nx_os.h: include nx_os.h"
#endif

// ---- process and thread handles ----------------------------------------------------------------------------------
HANDLE GetCurrentProcess(void);
DWORD GetCurrentProcessId(void);
HANDLE GetCurrentThread(void);
DWORD GetCurrentThreadId(void);
// The calling thread's stack, [*low, *high), as the threads library knows it (pthread_getattr_np on Linux and Android,
// pthread_attr_get_np on the PS5, pthread_get_stackaddr_np / _stacksize_np on macOS). Both 0 when the host does not say.
void GetCurrentThreadStackLimits(PULONG_PTR low, PULONG_PTR high);
HANDLE OpenProcess(DWORD access, BOOL inherit, DWORD pid);
HANDLE OpenThread(DWORD access, BOOL inherit, DWORD tid);
BOOL TerminateProcess(HANDLE proc, UINT code);
void ExitProcess(UINT code);
void ExitThread(DWORD code);
#if defined(NXRT_PS5)
// Ends the title the way it must end (os_ps5_title.cpp): the shell is asked to close it (LoadExec "exit"), with one raw klog line
// naming `status`; a trap follows if the shell has not closed it in 5 s. Takes no lock, so any thread can call it at any time.
[[noreturn]] void nxos_ps5_end_title(int status);
// The same from a thread of its own after `ms` milliseconds: armed before work that may wait on a lock (flushing stdio), so the title
// ends even when that work never returns.
void nxos_ps5_end_title_after(int status, unsigned ms);
#endif
BOOL GetExitCodeProcess(HANDLE proc, PDWORD code);
BOOL GetExitCodeThread(HANDLE thread, PDWORD code);
BOOL CloseHandle(HANDLE h);
BOOL DuplicateHandle(HANDLE src_proc, HANDLE src, HANDLE dst_proc, HANDLE* out, DWORD access, BOOL inherit, DWORD options);
DWORD GetProcessHandleCount(HANDLE proc, PDWORD count);

#define DUPLICATE_CLOSE_SOURCE 0x00000001
#define DUPLICATE_SAME_ACCESS 0x00000002

#define SYNCHRONIZE 0x00100000L
#define PROCESS_TERMINATE 0x0001
#define PROCESS_QUERY_INFORMATION 0x0400
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#define PROCESS_VM_READ 0x0010
#define THREAD_TERMINATE 0x0001
#define THREAD_SUSPEND_RESUME 0x0002
#define THREAD_GET_CONTEXT 0x0008
#define THREAD_SET_CONTEXT 0x0010
#define THREAD_SET_INFORMATION 0x0020
#define THREAD_QUERY_INFORMATION 0x0040
#define THREAD_QUERY_LIMITED_INFORMATION 0x0800
#define THREAD_ALL_ACCESS 0x1FFFFF
#define STILL_ACTIVE 259

// ---- threads -----------------------------------------------------------------------------------------------------
#define CREATE_SUSPENDED 0x00000004
#define CREATE_NEW_CONSOLE 0x00000010
#define CREATE_NO_WINDOW 0x08000000
#define DETACHED_PROCESS 0x00000008
#define STACK_SIZE_PARAM_IS_A_RESERVATION 0x00010000
#define THREAD_PRIORITY_IDLE (-15)
#define THREAD_PRIORITY_LOWEST (-2)
#define THREAD_PRIORITY_BELOW_NORMAL (-1)
#define THREAD_PRIORITY_NORMAL 0
#define THREAD_PRIORITY_ABOVE_NORMAL 1
#define THREAD_PRIORITY_HIGHEST 2
#define THREAD_PRIORITY_TIME_CRITICAL 15
#define THREAD_MODE_BACKGROUND_BEGIN 0x00010000
#define THREAD_MODE_BACKGROUND_END 0x00020000
#define IDLE_PRIORITY_CLASS 0x00000040
#define BELOW_NORMAL_PRIORITY_CLASS 0x00004000
#define NORMAL_PRIORITY_CLASS 0x00000020
#define ABOVE_NORMAL_PRIORITY_CLASS 0x00008000
#define HIGH_PRIORITY_CLASS 0x00000080
#define REALTIME_PRIORITY_CLASS 0x00000100

HANDLE CreateThread(void* sa, SIZE_T stack, PTHREAD_START_ROUTINE start, LPVOID arg, DWORD flags, DWORD* tid);
// The stack size a runtime thread asks pthread_create for, given the size it wants (0: the host's default). The size as asked
// everywhere but the PS5. There a thread asking for less than 2 MiB is given 2 MiB of direct memory with a guard page by the platform
// layer (ps5platform's pthread_create wrap, which also frees it), and anything larger would come from the title's 640 MiB of
// flexible memory, which a few 64 MiB guest stacks exhaust: so the request is capped there (one log line names the first).
size_t nxos_thread_stack_bytes(size_t want);
// The calling thread records its own CPU time, where the kernel cannot read another thread's clock (the PS5): GetThreadTimes of another
// thread then answers what it last recorded. Cheap (a clock read and a store); nothing elsewhere. Called from busy paths every so often:
// the system-call dispatch of guest threads, the presented frame on the render thread, the hitch monitor.
void nxos_publish_thread_cpu(void);
// True when other threads' CPU times come from what they recorded (above): threads that never record show none.
bool nxos_thread_cpu_recorded(void);
// The calling thread may be stopped while it runs (SuspendThread on a running thread, then GetThreadContext: the sampler and the
// freeze watchdog's dump). On the PS5 the stop is a signal, and a system call it interrupts may return EINTR whatever SA_RESTART
// says (a kevent wait among them); the runtime's own waits retry, but the platform layer's and the Vulkan driver's waits are not
// known to, and any thread can be inside one. So there only a thread that calls this is stopped, and SuspendThread fails on the
// others; the caller accepts that risk (diag/sampler.cpp prof_allow_stop: guest threads, only while a [prof] tool that stops
// threads is configured).
// Elsewhere every thread can be stopped: nothing to do.
void nxos_thread_allow_stop(void);
BOOL SetThreadPriority(HANDLE thread, int priority);
int GetThreadPriority(HANDLE thread);
BOOL SetThreadPriorityBoost(HANDLE thread, BOOL disable);
DWORD_PTR SetThreadAffinityMask(HANDLE thread, DWORD_PTR mask);
typedef struct _PROCESSOR_NUMBER {
    WORD Group;
    BYTE Number;
    BYTE Reserved;
} PROCESSOR_NUMBER, *PPROCESSOR_NUMBER;
BOOL GetThreadIdealProcessorEx(HANDLE thread, PPROCESSOR_NUMBER out);
DWORD SetThreadIdealProcessorEx(HANDLE thread, const PROCESSOR_NUMBER* ideal, PDWORD previous);
DWORD GetCurrentProcessorNumber(void);
DWORD GetCurrentProcessorNumberEx(PPROCESSOR_NUMBER out);
BOOL SetThreadStackGuarantee(PULONG guarantee);
BOOL IsBadReadPtr(LPCVOID addr, UINT_PTR size);
BOOL IsBadWritePtr(LPVOID addr, UINT_PTR size);

// Processor topology (kernel/sched.cpp maps the guest's three cores onto host processors). Windows answers through
// GetLogicalProcessorInformationEx; the shim answers from sysctl, in the same structure.
typedef struct _GROUP_AFFINITY {
    DWORD_PTR Mask;
    WORD Group;
    WORD Reserved[3];
} GROUP_AFFINITY, *PGROUP_AFFINITY;

typedef struct _PROCESSOR_RELATIONSHIP {
    BYTE Flags;
    BYTE EfficiencyClass;
    BYTE Reserved[20];
    WORD GroupCount;
    GROUP_AFFINITY GroupMask[1];
} PROCESSOR_RELATIONSHIP, *PPROCESSOR_RELATIONSHIP;

typedef struct _SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX {
    int Relationship;
    DWORD Size;
    union {
        PROCESSOR_RELATIONSHIP Processor;
        BYTE Reserved[64];
    };
} SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, *PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX;

#define RelationProcessorCore 0
#define RelationNumaNode 1
#define RelationCache 2
#define RelationProcessorPackage 3
#define RelationGroup 4

BOOL GetLogicalProcessorInformationEx(int relationship, SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* buffer, PDWORD len);
BOOL GetProcessAffinityMask(HANDLE proc, PDWORD_PTR proc_mask, PDWORD_PTR sys_mask);
BOOL SetPriorityClass(HANDLE proc, DWORD cls);

// Power throttling (kernel/sched.cpp turns Windows 11's EcoQoS off for the whole process). macOS has no such state: the
// scheduler decides, and there is no timer-resolution floor to opt out of, so SetProcessInformation reports failure.
#define PROCESS_POWER_THROTTLING_CURRENT_VERSION 1
#define PROCESS_POWER_THROTTLING_EXECUTION_SPEED 0x1
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
typedef struct _PROCESS_POWER_THROTTLING_STATE {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
} PROCESS_POWER_THROTTLING_STATE, *PPROCESS_POWER_THROTTLING_STATE;
#define ProcessPowerThrottling 4
BOOL SetProcessInformation(HANDLE proc, int cls, LPVOID info, DWORD size);
DWORD GetPriorityClass(HANDLE proc);
DWORD SuspendThread(HANDLE thread);
DWORD ResumeThread(HANDLE thread);
BOOL SwitchToThread(void);
void Sleep(DWORD ms);
DWORD SleepEx(DWORD ms, BOOL alertable);
DWORD WaitForSingleObject(HANDLE h, DWORD ms);
DWORD WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL alertable);
DWORD WaitForMultipleObjects(DWORD count, const HANDLE* handles, BOOL all, DWORD ms);
DWORD WaitForMultipleObjectsEx(DWORD count, const HANDLE* handles, BOOL all, DWORD ms, BOOL alertable);

#define MAXIMUM_WAIT_OBJECTS 64
#define THREAD_PRIORITY_ERROR_RETURN 0x7FFFFFFF
#define THREAD_PRIORITY_ERROR_RETURN_VALUE THREAD_PRIORITY_ERROR_RETURN
#define INFINITE 0xFFFFFFFF
#define WAIT_OBJECT_0 0x00000000
#define WAIT_ABANDONED 0x00000080
#define WAIT_ABANDONED_0 0x00000080
#define WAIT_TIMEOUT 0x00000102
#define WAIT_FAILED 0xFFFFFFFF

// ---- fibers (os_posix_fiber.cpp, over ucontext) ------------------------------------------------------------------
// The calls services/network_cloud.cpp makes. A fiber runs on whichever thread switches to it, and thread-local
// storage stays that thread's, as with Windows fibers.
#define ERROR_ALREADY_FIBER 1280L
typedef void (*LPFIBER_START_ROUTINE)(LPVOID param);
LPVOID ConvertThreadToFiber(LPVOID param);
LPVOID CreateFiberEx(SIZE_T commit, SIZE_T reserve, DWORD flags, LPFIBER_START_ROUTINE start, LPVOID param);
void SwitchToFiber(LPVOID fiber);
BOOL IsThreadAFiber(void);
LPVOID GetCurrentFiber(void);
