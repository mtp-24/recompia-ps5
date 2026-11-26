#!/usr/bin/env python3
"""Run the M1.5 probe (title/probe_main.c) and the M1.5b lazy-backing probe (title/lazy_main.c) on the build machine
against a host model of the console's memory calls (title/host_model.c), at reduced sizes, and check their stepping,
their 80% limits, the lazy probe's fault handling, and their cleanup.

The model aborts the run if a probe maps outside its reservations, changes the protection of a page another view
maps, or releases direct memory that is still mapped. Vulkan is absent in the model, so M1.5's import step is skipped
and its overall result is FAIL by design; the test checks the other fields of its summary line. M1.5b needs no GPU for
its measurements, so its result is checked whole. Its kernel-copy verdicts are the host's (macOS), not the console's.

Usage: python3 -I tools/ps5/test_probe_host.py [--work DIR]   (after setup_toolchain.py, for the SDK headers)
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from setup_toolchain import DEFAULT_WORK  # noqa: E402

# macOS keeps 64-128 GiB to itself, so the host run moves the window to 512-576 GiB (same offsets) and scales sizes down.
SIZES = ["-DSECTION_SIZE=MIB(512)", "-DALIAS_SIZE=MIB(128)", "-DCHURN_MIN_OFFSET=MIB(128)",
         "-DWIN_BASE=0x8000000000ull", "-DSECTION_BASE=0x8000000000ull", "-DALIAS_BASE=0x8400000000ull"]
LAZY_SIZES = ["-DLAZY_SIZE=MIB(256)", "-DSEQ_SIZE=MIB(128)", "-DWIN_BASE=0x8000000000ull",
              "-DLAZY_BASE=0x8000000000ull"]


def summary(log: str, tags=("M15 SUMMARY", "M15 SUMMARY2")) -> dict:
    out = {}
    for tag in tags:
        m = re.search(re.escape(tag) + r" (.*)", log)
        if not m:
            raise AssertionError(f"no {tag} line")
        out.update({k: v.strip('"') for k, v in re.findall(r'(\w+)=("[^"]*"|\S+)', m.group(1))})
    return out


def run_case(exe: Path, tmp: Path, name: str, dmem_mib: int, fragment: bool = False,
             tags=("M15 SUMMARY", "M15 SUMMARY2")) -> tuple:
    env = {**os.environ, "MODEL_DMEM_MIB": str(dmem_mib), "MODEL_FILE": str(tmp / f"{name}.dmem")}
    if fragment:
        env["MODEL_FRAGMENT"] = "1"
    r = subprocess.run([str(exe)], capture_output=True, text=True, env=env, timeout=300)
    log = r.stderr
    (tmp / f"{name}.log").write_text(log)
    if "SAFETY BREACH" in log or r.returncode not in (0, 1):
        raise AssertionError(f"{name}: exit {r.returncode}\n{log[-3000:]}")
    return summary(log, tags), log


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--work", type=Path, default=Path(os.environ.get("RECOMPIA_PS5_TOOLCHAIN", DEFAULT_WORK)))
    a = ap.parse_args()
    work = a.work.resolve()
    platform_inc = next((work / "x/src-platform").glob("*/platform/include"))
    with tempfile.TemporaryDirectory() as t:
        tmp = Path(t)
        exe = tmp / "probe-host"
        title = HERE / "title"
        cflags = ["cc", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                  f"-I{title}", f"-I{platform_inc}", f"-I{work / 'bundle/include'}"]
        subprocess.run([*cflags, *SIZES, str(title / "probe_main.c"), str(title / "title_common.c"),
                        str(title / "host_model.c"), "-o", str(exe)], check=True)
        app_file = tmp / "param.json"
        app_file.write_text('{"titleId": "host model"}\n')
        lazy = tmp / "lazy-host"
        subprocess.run([*cflags, *LAZY_SIZES, f'-DAPP_FILE="{app_file}"', str(title / "lazy_main.c"),
                        str(title / "title_common.c"), str(title / "host_model.c"), "-o", str(lazy)], check=True)
        lazy_short = tmp / "lazy-host-short"
        subprocess.run([*cflags, *LAZY_SIZES, f'-DAPP_FILE="{app_file}"', "-DLAZY_TEST_SHORT_ALLOWANCE=5",
                        str(title / "lazy_main.c"), str(title / "title_common.c"), str(title / "host_model.c"), "-o",
                        str(lazy_short)], check=True)
        lazy_cap = tmp / "lazy-host-cap"   # the busy-thread step's time caps, made tiny
        subprocess.run([*cflags, *LAZY_SIZES, f'-DAPP_FILE="{app_file}"', "-DTHREAD_WALL_NS=1ull",
                        "-DBUSY_LIFE_NS=20000000ull", str(title / "lazy_main.c"), str(title / "title_common.c"),
                        str(title / "host_model.c"), "-o", str(lazy_cap)], check=True)
        lazy_exp = tmp / "lazy-host-expire"   # busy threads that stop on their own before the main thread measures
        subprocess.run([*cflags, *LAZY_SIZES, f'-DAPP_FILE="{app_file}"', "-DBUSY_LIFE_NS=20000000ull",
                        str(title / "lazy_main.c"), str(title / "title_common.c"), str(title / "host_model.c"), "-o",
                        str(lazy_exp)], check=True)
        failures = []

        def check(case: str, cond: bool, what: str) -> None:
            print(f"  {'ok ' if cond else 'FAIL'} {case}: {what}")
            if not cond:
                failures.append(f"{case}: {what}")

        # 1. Plenty of direct memory: the whole (scaled) section is backed, aliases and churn pass, all is released.
        s, log = run_case(exe, tmp, "roomy", 2048)
        check("roomy", s["section_exact"] == "1", "section reserved at its exact address")
        check("roomy", s["section_backed_mib"] == "512", f"whole section backed ({s['section_backed_mib']} MiB)")
        check("roomy", s["alias_mib"] == "128" and s["aliases_ok"] == "1", "alias views mapped and coherent")
        check("roomy", s["import_ok"] == "0", "import skipped without the extension")
        check("roomy", s["churn_ok"] == "1", "mprotect churn completed and pages intact")
        check("roomy", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        # 2. Tight direct memory: backing must stop at 80% of what was available, never past it.
        s, log = run_case(exe, tmp, "tight", 400)
        avail = int(s["dmem_free_start_mib"])
        backed = int(s["section_backed_mib"])
        check("tight", backed <= avail * 0.8, f"backed {backed} MiB <= 80% of {avail} MiB")
        check("tight", backed >= avail * 0.8 - 64 - 1, "stopped within 64 MiB of the limit")
        check("tight", "limit" in s["section_stop"], f"stop reason names the limit ({s['section_stop']})")
        check("tight", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        # 3. Fragmented: the console's "available" call answers one area; the limits must use the free total.
        s, log = run_case(exe, tmp, "fragmented", 512, fragment=True)
        free = int(s["dmem_free_start_mib"])
        backed = int(s["section_backed_mib"])
        check("fragmented", free == 448 and int(s["dmem_largest_start_mib"]) == 0, f"free total {free} MiB, "
              f"largest area {s['dmem_largest_start_mib']} MiB, in {s['dmem_areas_start']} areas")
        check("fragmented", free * 0.8 - 64 - 1 <= backed <= free * 0.8, f"backed {backed} MiB, near 80% of the total")
        check("fragmented", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        # 4. Too little to alias the import chunk: the probe must skip cleanly, not fail unsafely.
        s, log = run_case(exe, tmp, "tiny", 64)
        check("tiny", s["aliases_ok"] == "0" and s["import_ok"] == "0", "aliases and import skipped")
        check("tiny", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        # M1.5b, lazy backing. 5. Plenty of memory: every measurement runs and passes, everything is released.
        tags = ("M15B SUMMARY", "M15B SUMMARY2", "M15B SUMMARY3", "M15B SUMMARY4")
        s, log = run_case(lazy, tmp, "lazy-roomy", 2048, tags=tags)
        check("lazy-roomy", "M15B RESULT: PASS" in log, "result PASS")
        check("lazy-roomy", s["seq_faults"] == "2048/2048" and s["sparse_faults"] == "64/64",
              f"every unit backed by a fault (seq {s['seq_faults']}, sparse {s['sparse_faults']})")
        check("lazy-roomy", s["watch_faults"] == "4096/4096" and s["watch_missed"] == "0", "every armed write faulted")
        check("lazy-roomy", s["kread_pipe"] == "EFAULT" and s["kwrite_pipe"] == "EFAULT" and
              s["kread_file"] == "EFAULT" and s["kread_ro_page"] == "EFAULT",
              "the host kernel answers EFAULT for unbacked and read-only pages")
        check("lazy-roomy", s["pt_stats"] == "faulted-in" and s["flex_size"] == "faulted-in",
              "a user-space getter faults its page in")
        check("lazy-roomy", s["threads_made"] == "32/32" and s["churn_frames"] == "600", "threads and frames ran")
        check("lazy-roomy", log.index("M15B SUMMARY2") < log.index("busy threads started"),
              "the fault summaries are printed before the busy threads start")
        check("lazy-roomy", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        # 6. Tight: the sequential part must stop at the 80% limit, the rest must stay safe, all is released.
        s, log = run_case(lazy, tmp, "lazy-tight", 100, tags=tags)
        backed = int(s["seq_faults"].split("/")[0]) * 64 // 1024
        avail = int(s["dmem_free_start_mib"])
        check("lazy-tight", backed <= avail * 0.8, f"faults backed {backed} MiB <= 80% of {avail} MiB")
        check("lazy-tight", int(s["limit_refusals"]) >= 1 and "reason=lazy-sequential" in log,
              f"stopped by the limit ({s['limit_refusals']} refusals), reported as lazy-sequential")
        check("lazy-tight", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        # 7. The handler refuses a fault past its step's allowance: it must return to the probe, which stops and
        #    releases everything (the allowance is 5 units short here).
        s, log = run_case(lazy_short, tmp, "lazy-refuse", 2048, tags=tags)
        check("lazy-refuse", "the handler stopped at unit 1019: the step's unit limit" in log,
              "the handler refused the 1,020th fault and returned to the probe")
        check("lazy-refuse", s["seq_faults"] == "1019/2048" and "reason=lazy-sequential" in log,
              f"stopped there ({s['seq_faults']}), reported as lazy-sequential")
        check("lazy-refuse", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        # 8. The busy-thread step stops at its time cap: partial results, a threads FAIL, everything released.
        s, log = run_case(lazy_cap, tmp, "lazy-cap", 2048, tags=tags)
        cap_log = log
        check("lazy-cap", s["thread_capped"] == "1/1/1" or "(stopped at the time cap)" in log,
              f"the main thread's calls stopped at the cap ({s['thread_capped']})")
        check("lazy-cap", "reason=threads" in log and s["churn_frames"] == "600",
              "reported as threads, after the frames ran")
        check("lazy-cap", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        # 9. Busy threads gone before the main thread measures: the round is NOT VALID and the step fails.
        s, log = run_case(lazy_exp, tmp, "lazy-expire", 2048, tags=tags)
        check("lazy-expire", s["thread_expired"] == "0/1/0" and "NOT VALID" in log and "reason=threads" in log,
              f"the 8-thread round is marked expired ({s['thread_expired']}) and the step fails")
        check("lazy-expire", s["cleanup_ok"] == "1" and s["leak_mib"] == "0", "everything released")

        if failures:
            print("test_probe_host: FAILED\n  " + "\n  ".join(failures))
            return 1
        print("test_probe_host: all checks passed")
        return 0


if __name__ == "__main__":
    sys.exit(main())
