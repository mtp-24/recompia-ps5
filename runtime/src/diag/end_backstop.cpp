// SPDX-License-Identifier: GPL-3.0-or-later
// The backstop of a deliberate end of the run (nxrt/diag.h end_process_after): the code that ends a run (the stage watchdog, the memory
// guard) logs and writes a report first, which takes the log's lock and the registry's; should a stuck thread hold one, this ends the
// process anyway. TerminateProcess is the end on every host (on the PS5 the title asks the shell to close it, os_posix_thread.cpp).
#include "nxrt/diag.h"

#include <windows.h>

#include <chrono>
#include <system_error>
#include <thread>

namespace nxrt {

void end_process_after(int code, unsigned seconds) {
    try {
        std::thread([code, seconds] {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
        }).detach();
    } catch (const std::system_error&) {
        // no thread to spare: the caller's end goes on without its backstop
    }
}

}  // namespace nxrt
