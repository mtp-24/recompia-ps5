# Notices for tools/ps5

Code in `tools/ps5/` that is adapted from **Mario Kart World: Pit Stop**
([exploitizm/mkw-pit-stop](https://github.com/exploitizm/mkw-pit-stop) at `5e797ad`) keeps Pit Stop's MIT notices:

- [`LICENSE.mkw-pit-stop`](LICENSE.mkw-pit-stop): Pit Stop's `LICENSE` (Copyright (c) 2026 Adrià).
- [`LICENSE.totk-pc-recomp`](LICENSE.totk-pc-recomp): Pit Stop's `runtime/LICENSE.totk-pc-recomp`
  (Copyright (c) 2026 Valiantsin Dzerakh), for the runtime code Pit Stop took from totk-pc-recomp.

Which files are adapted, and from what:

| File | Adapted from |
| --- | --- |
| `ps5_link.py` | Pit Stop `tools/ps5/prepare_ps5.py` (ELF/ar readers, `link_ps5_eboot`, its wrap and defsym tables) |
| `setup_toolchain.py` | Pit Stop `tools/ps5/release_ps5.py` (`stage_ps5_bundle`); the libc.prx reproduction re-implements PS5_Vulkan's `tools/rebuild-libc.sh` (GPL-3.0-or-later) |
| `titlectl.c` | Pit Stop `tools/ps5/titlectl.c` |
| `title/vk_base.c` | Pit Stop `runtime/gfx/nvn/host/ps5_window.c`, itself after PS5_VulkanTemplate `base/VulkanSwapChain.cpp` (MIT, Sascha Willems and Mihawk) |
| `title/title_common.c` | PS5_VulkanTemplate `ps5/src/platform.c` (MIT, Mihawk), as Pit Stop's title uses it |
| `title/probe_main.c` | Pit Stop `tools/ps5/memory_probe.c`, `alias_probe.c`, `page_table_probe.c` (calls, signatures and the measuring approach; double mapping of one physical unit as in `page_table_probe.c` `probe_alias_2m`) |
| `title/title_common.c` `dmem_free_scan` | Pit Stop `runtime/platform/ps5_guest_memory.c` `dmem_free_scan` |
| `make_nup.py` `write_nup` | Pit Stop `tools/ps5/nup_writer.py` (the NUP v1 writer: superblock, table of contents, stored files) |
| `runtime/src/os/os_ps5_vm.cpp` `nxos_ps5_direct_free` | Pit Stop `runtime/platform/ps5_guest_memory.c` `dmem_free_scan`, through `title/title_common.c` |
| `radv/ps5_mesa-*.patch` | Pit Stop `tools/ps5/ps5_mesa-*.patch`, copied unchanged (patches to Mesa: Mesa's licences, `licenses/radv/` in each title) |
| `build_radv.py`, `radv/ps5-cross.ini` | PS5_Vulkan's `tools/build-radv.sh` and `tooling/radv/ps5-cross.ini` (GPL-3.0-or-later, re-implemented and adapted); Pit Stop `tools/ps5/build_radv.py` (the patch digest) |
| `release_ps5.py` | Pit Stop `tools/ps5/release_notices.py` (`source_archives`: the corresponding source of each part, `SOURCES.txt`) |
| `title/lazy_main.c` (the fault handler) | Pit Stop `runtime/platform/ps5_guest_memory.c` (`fault_handler`, `back_unit_locked`, `install_signal_handlers`: demand backing of 64 KiB units from SIGSEGV/SIGBUS on an alternate stack) |

**The built titles are GPL-3.0-or-later as a whole**, like Pit Stop's: they link the PS5 payload SDK fork's platform
layer and PS5_Vulkan's start-up code, which are GPL-3.0-or-later. `ps5_link.py` (`link_title`) puts the licence texts
of every linked part into each title folder (`licenses/`, `LEGAL.txt`). The source of each part is pinned by SHA-256 in
`setup_toolchain.py`.
