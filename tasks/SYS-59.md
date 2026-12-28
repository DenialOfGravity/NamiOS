# SYS-59: Base kernel KPI v2 small fixes: io_unmap offsets, coherent DMA flag, IRQ detach race and IRQ error codes

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-59` (worktree `~/wt27/SYS-59`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (wrong or unclear KPI behaviour that a new driver would run into; little effect on the Pixel 5 today) / 2/5 |
| Phone use | light (one RAM boot to check for regressions) |
| Owner needed | no |
| Depends on | nothing (merge after SYS-58 if both are open: both change `core/` and kext versions) |
| Related | SYS-58, SYS-60, SYS-61 (same review), SYS-43, SYS-56 |
| Learnings | `kernel`, `audio`, `build` |
| Visual check | no |
| Kernel changes | `core/nami_kpi.{h,c}`, `osfmk/platform/nami/nami_gic_spi.c`, perhaps `qcom/nami_sound.c`; stale comments in four files |

Line numbers are from `main` at `51db5926` (v27.3-alpha5). All of this was found by reading the source; nothing was reproduced.

## Problem

1. **`nami_kpi_io_unmap` mishandles unaligned addresses.** `io_map` returns the page base plus the offset inside the page.
   `nami_kpi_io_unmap` (`core/nami_kpi.c:142`) passes that address on to `ml_io_unmap`, which gives it unrounded to
   `pmap_remove` and `kmem_free`. With 16 KiB pages every 4 KiB-aligned block that is not 16 KiB-aligned is affected.
   One caller can hit it: `qcom/nami_sound.c:640`, when it skips an SMMU bank that is already enabled. PCIe BARs
   (`core/nami_pcie.c:987`) could too on other phones. Whether it panics or unmaps the wrong range is not known.
2. **`NAMI_DCACHE_DMA_COHERENT` skips a requested I-cache invalidate.** `core/nami_kpi.c:184` returns after `DMB ISH` without
   looking at the operation, so `NAMI_DCACHE_ICACHE_INV` does nothing. `DMB ISH` may also be too weak for a bus master
   in the outer shareable domain. No in-tree code uses the flag.
3. **IRQ detach can race with a running handler.** `nami_gic_irq_detach` (`nami_gic_spi.c:314`) clears the slot and returns
   without waiting. `sweet_spi_dispatch` (`:472`) reads `slot->fn` twice, so it can call NULL, and it can call the old
   handler with a cleared argument.
4. **IRQ calls return negative error codes** (-19, -22, -45) while the registration calls return positive `EINVAL`.
   `nami_kpi.h:142-145` does not say so. The callers seen only compare with 0.
5. **`nami_scm_dispatch`** (`core/nami_kpi.c:323`) returns only x0-x3 when no vendor driver is registered. Undocumented.
6. **Stale "KPI ABI 1" comments:** `core/nami_profile.h:11`, `core/nami_vfs_compat.c:418`, `NamiRootDomain.h:21`,
   `tools/tests/test_sys53_profile.py:24`.

## Goal

Each KPI does what its header says, for any aligned or unaligned block and any caller, without breaking ABI v2.

## Steps

1. Unmap: round the address down and the size up in `nami_kpi_io_unmap`, mirroring `io_map`. Fix it there, not in Apple's
   `ml_io_unmap`. Check the direct `ml_io_unmap` callers in `core/nami_pmem.c` as well.
2. Coherent flag: do the I-cache part even when the flag is set. Choose the barrier from the Arm ARM and say why in a comment.
3. IRQ: load handler and argument once, as a consistent pair. Make detach wait until no CPU runs the handler, and say in the
   header that it must not be called from that handler or with interrupts off. Check the dispatch cost: this is a hot path.
4. Error codes: document the negative values in `nami_kpi.h`. Changing the sign would change ABI v2, which has shipped, so
   leave that for a v3 unless there is a strong reason.
5. Document the x0-x3 limit, or return all registers if the fallback can do it. Correct the comments.
6. Add host tests for the rounding and the flag handling, and bump the version of any kext that changed.

## Done when

- Host: new tests pass, the ABI and layer audits pass, and the kernel and all device packs build.
- verified (driver): one Pixel 5 RAM boot with no new panics or `CRASH` lines.
- verified (userland): sound plays, and touch and Wi-Fi work.

## Stop and report if

- A fix needs a new `NAMI_KPI_ABI_VERSION`.
- Waiting in detach can deadlock with a caller in the tree.

## Result log
- 2026-12-28 21:23 SYS-59/claude [r27-sys58-3 (E5AA49AD)]: done: all six items confirmed and fixed (3eb), host tests test_sys59_kpi 4 OK; learnings read: kernel L9/L31, build L17/L19/L30/L31/L32, audio L4. next: build base+kexts under heavy lock, RAM boot
- 2026-12-28 21:48 SYS-59/claude [r27-sys62-1 (0DFC93F6)]: branch task/SYS-59 1169a61d, ready for coordinator review; NOT merged or pushed. host: full + driverless kernel, 5 device packs, full layer/abi/sync/version/diff audits, tools/tests 160 + installer/tests 194 + C tests passed; 18 alpha5 kexts link and pack on the new kernel (not booted). r27-sys59-1 (265D2B48, RAM, base r27-sys58-3): verified (userland) home, swipe, tap, Wi-Fi HTTPS, ringtone preview, 29 AP sleeps then touch/Wi-Fi/sound again; verified (driver) IRQ rates sane, panic 0, CRASH 0, merge-check ok. Seen: 7 widget-extension watchdog kills in the first 4 min (1-2 on earlier boots), cause not established. Not exercised on the phone: IRQ detach (no redfin caller), coherent flag. Phone: lease released, SYS-62 has booted over it. next: review, merge.
- 2026-12-28 22:11 local [r27-sys62-1 (0DFC93F6)]: merged: task/SYS-59 (1169a61d) into local main bb937f7c on the owner's yes; hook audits passed; not pushed. Coordinator review: pass. Unexercised on hardware: IRQ detach wait, coherent flag [no new learnings: merge only; the task's learnings were recorded at its 21:48 close-out]
