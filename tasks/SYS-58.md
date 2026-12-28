# SYS-58: Weak-stub overrides that do nothing in kext builds: GPU surface evict/refill, cable events to the sleep policy, and a linker check

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-58` (worktree `~/wt27/SYS-58`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (two features that work in a monolithic kernel silently do nothing in the shipped kext images) / 2/5 |
| Phone use | light (one RAM boot of a kext image, then two short checks) |
| Owner needed | yes, briefly: unplug and replug the USB cable once (or a tester who can) |
| Depends on | nothing |
| Related | SYS-59, SYS-60, SYS-61, SYS-62 (same review), GPU-23, GPU-43, SYS-12, SYS-56 |
| Learnings | `surface`, `power`, `build`, `kernel` |
| Visual check | no |
| Kernel changes | `core/nami_gpu.{h,c}`, `iokit/Kernel/arm/nami/NamiSurface.cpp`, `iokit/Kernel/arm/nami/qcom/NamiAccelerator.cpp`, `qcom/nami_qcom_gpu.c`, `periph/nami_charger.c`; tools: `tools/nami-kext-link.py`, `tools/nami-core.exports`, `tools/tests/test_nami_kext.py` |

Line numbers are from `main` at `51db5926` (v27.3-alpha5).

## Problem

The base kernel is fully linked before any kext is added. A strong definition in a kext therefore cannot replace a weak stub
in the kernel, and a weak stub inside a kext wins over the kernel's real function. A monolithic build hides both cases.
The alpha5 kext set (`release-v27.3-alpha5`, all 18 Pixel 5 kexts) links without a warning and has three such symbols.

1. **GPU surface evict/refill is a no-op** (base kernel + `QcomAdrenoA6xx`). `NamiSurface.cpp:4976` and `:4985` hold weak
   stubs of `sweet_mtl_evict_surface` and `sweet_mtl_reback_surface` that return 0. The callers (`:1967`, `:2064`) branch
   to those stubs. The real versions, `NamiAccelerator.cpp:385` and `:441`, are never called.
   Expected effect, not observed: an emptied purgeable IOSurface does not give its memory back, and after a refill the GPU
   still maps the old pages. That undoes GPU-23 and GPU-43.
2. **Cable events never reach the sleep policy** (`NamiPMICQcom`). `nami_charger.c:1547` has an empty weak
   `sweet_pm_notify_external_changed`; its call at `:1576` goes there and not to `NamiRootDomain.cpp:175`.
   Expected effect, not observed: after boot on a cable the "NAMI external power" assertion is not taken, so the phone may
   sleep while cabled. After a wake on the cable it is taken, and unplugging does not release it, so system sleep can stay
   blocked on battery until `nami.sched.sleep_on_ac` is written or the phone reboots.
3. **The linker lets this through.** `nami-kext-link.py` (`prelink_kexts`, about `:864-896`) reports duplicates between kexts
   only, never between a kext and the kernel. `_resolve_sym_va` (`:764`) also looks at other kexts before the kernel and
   before the allow-list, so a kext that exports a kernel symbol's name takes over that import for every other kext.

The disassembly and relocations confirm 1 and 2 in the built binaries. Nothing was checked on a phone.

## Goal

Both features work in kext images as they do in a monolithic build, and the linker refuses any new case.

## Steps

1. **Linker first**, because it proves the other two. Refuse a kext that defines an external symbol the base kernel also
   defines, weak or strong, naming both sides. Resolve kernel symbols so that a kext cannot shadow one. Add tests: strong in
   kext, weak in kext, and shadowing by a third kext. Run it on the alpha5 kexts: it must report exactly these three symbols.
   The released `NamiPMICQcom` has the weak copy, so a plain refusal also blocks that kext on newer kernels in the installer.
   Decide between refusing it with "update this kext" and a warning for weak copies, and write the choice here.
2. **GPU.** Add a new, separate ops table for evict and reback in `core/nami_gpu.{h,c}`. The GPU driver registers it,
   `NamiSurface.cpp` calls it, and both weak stubs go. No table registered means return 0, as now. Do not add members to
   `struct nami_gpu_surface_ops`: `NAMI_ABI_CHECK` wants the exact struct size, so a new kernel would then reject
   the whole table of the released alpha5 GPU kext (see SYS-62, step 1).
3. **Cable.** Remove the weak stub, declare the function `extern`, and add `_sweet_pm_notify_external_changed` to
   `tools/nami-core.exports`, next to `_sweet_pm_notify_display_changed`, which already works this way.
4. Look at the other weak stubs, `redwood_sound_*` and `redwood_mic_*` (`nami_adsp.c:164-170`). They do not collide today;
   remove them if nothing defines a real version.
5. Raise the version of every kext that changed (`build-device-kexts.py --bump-versions`) and run the kext, ABI and layer audits.

## Done when

- Host: the linker tests pass, the three alpha5 symbols are reported, the new set links without a report, and the monolithic build still links.
- verified (driver), on a kext image: `gpu_evicted` and `gpu_remapped` in the surface stats rise as surfaces are purged and
  refilled. First read them on alpha5, where they should stay 0.
- verified (driver), on a kext image: unplugging releases the "NAMI external power" assertion and plugging in takes it.
- verified (userland): Photos, Safari and the app switcher show no wrong or stale pictures after memory pressure, and the
  phone goes to sleep on battery after an unplug.

## Stop and report if

- `gpu_evicted` already rises on an alpha5 kext image: the analysis above is then wrong.
- Real eviction causes GPU faults or wrong pictures. The path has not run in kext images before.

## Decision: released kexts that carry the weak copy (step 1)

The linker refuses every kext/kernel pair, except the exact released ones, listed by kext name, symbol and version in
`RELEASED_COLLISIONS` (`tools/nami-kext-link.py`), and only while one side is weak. Those link with a warning
("update this kext").

- Refusing instead would stop the installer (which links on users' machines) from installing any released set, or from
  keeping a released `NamiPMICQcom` on a newer kernel: the phone would lose its charger driver over a missing sleep
  notification. The warned case behaves exactly as released.
- The list needs more than the brief said: `QcomAdrenoA6xx` (strong) against the released kernels' weak stubs is the
  same kind of pair, and v27.3-alpha1 had it under the combined names `qcom-sm7250` and `periph-redfin`.
- A rebuilt kext has a new version, so a new weak copy is refused.
- Not chosen: binding a kext's weak copy to the kernel's function. It would repair old `NamiPMICQcom` on new kernels,
  but changes what released code does, untested.

A new `QcomAdrenoA6xx` 2.0.1 needs a kernel with `nami_gpu_surface_mem_register`: on an alpha5 kernel it does not link.

## OWNER ACTION: cable tests (about 10 minutes)

Use `r27-sys58-3` (this branch plus SYS-60's chip gate, commit 6d0407d3). The phone was left running it from RAM.
If it was rebooted: `pa27 to-fastboot`, then `pa27 boot r27-sys58-3`.

**A. Unplug and replug.**

1. Press the power key so the screen is off, then unplug the USB cable.
2. Leave it alone for 3 minutes (the first system sleep takes about 60 s to start).
3. Plug the cable back in, wait 30 s.
4. Read (or ask an agent to): `pa27 klog --grep 'external power|Sleep Reason'` and
   `pa27 sh '/var/local/bin/sctl nami.sched.syssleep_stats'`

Expected: at boot `external power 1, sleep_on_ac 0: system sleep held off`; at unplug `SWEET CHG: external power
gone` and `external power 0 ... system sleep allowed`; then `Sleep Reason ... Idle Sleep` and `sleeps=` above 0;
after replugging `external power present` and `external power 1 ... held off`.

**B. Boot on battery** (the closest possible with a RAM-booted image, which needs the cable to be sent).

1. `pa27 to-fastboot`, then `pa27 boot r27-sys58-3`. As soon as it prints `Booting ... OKAY`, pull the cable (the
   first cable reading is about 25 s later). The command may then fail to verify the boot: expected.
2. Wait until the lock screen is up, press the power key so the screen is off, leave it 3 minutes.
3. Plug in, run `pa27 snap`, then the two commands from A4.

Expected: the first `SWEET SYSSLEEP` line is `external power 0, sleep_on_ac 0: system sleep allowed` (no `-1`, no
`held off` before the replug), `sleeps=` above 0, then `external power 1 ... held off`.

## Result log
- 2026-12-28 20:09 SYS-58/claude [r27-alpha5-1 (F3C4511B)]: host done (2a58a439): linker refuses kext/kernel and weak/strong kext pairs, layer-audit 'weak' check, GPU mem ops table, cable import; kernels+18 kexts build, full layer audit and 25 tests OK. Released pairs warn (decision in result log). Next: RAM boot of kext image, gpu_evicted before/after. Learnings read: surface, power, build, kernel (build L17 shared nodrivers headers).
- 2026-12-28 20:25 SYS-58/claude [r27-sys58-1 (E5AA49AD)]: branch 674d28da. verified (driver) on r27-sys58-1 (E5AA49AD, RAM): gpu_evicted/remapped 0/0 on alpha5 -> 12/10 (34/10 under forced purge), same Vision hashes, no GPU faults/panics; cabled assertion held, 0 sleeps in >3 min screen off (alpha5 idle-slept cabled). verified (userland): Photos/Safari/switcher draw right (iOS redraw shots). Left on phone: r27-sys58-1 RAM-booted (undo: reboot to slot r27-sys54-2, or pa27 boot r27-alpha5-1); test binary removed. UNCHECKED, OWNER ACTION: unplug/replug, steps in tasks/SYS-58.md on the branch. Not merged, not pushed.
- 2026-12-28 20:27 SYS-58/claude [r27-sys60-1 (F3C4511B)]: branch a0e9d5e7: added the missed QcomAudioADSP 2.0.1 bump; all 18 kexts rebuild and verify, 20 host checks pass, merge-check ok against r27-sys58-1. Cable unplug/replug still OWNER ACTION. [no new learnings: version bump only]
- 2026-12-28 20:50 SYS-58/claude [r27-sys58-3 (E5AA49AD)]: branch ef71535f (code 6d0407d3: cable-ops fix 2526bce4 + task/SYS-60 merged in). r27-sys58-3 (driverless kernel + 18 kexts from 6d0407d3, RAM): first and only cable line 'external power 1', no SM7250 decline, gpu_evicted 12/remapped 10 (35 forced purge), verified (userland) home, swipe/tap, front preview (rear streams, dark scene), HEVC hardware decode, Wi-Fi; 0 panics. merge-check SYS-58 and SYS-60 ok. tools/tests 156 passed, installer/tests 194 passed, C tests ok. USB net stalled once, reattach fixed. UNCHECKED, OWNER ACTION: unplug/replug and boot on battery, tasks/SYS-58.md on the branch. Not merged, not pushed.
- 2026-12-28 21:17 SYS-58/coord [r27-sys58-3 (E5AA49AD)]: merged: task/SYS-58 (ef71535f) into main as 7a6ef990, with task/SYS-60 step 1; code 6d0407d3. r27-sys58-3 (E5AA49AD, RAM; slot still r27-sys54-2) verified (driver): gpu_evicted 0->12, gpu_remapped 0->10; owner cable tests A (unplug/replug) and B (boot on battery) done 2026-12-28, klog read by coordinator: first line 'external power 0 ... allowed' on battery, sleeps after unplug, held off on replug. 156 tools + 194 installer tests pass. Undo: reboot to slot. Adreno 2.0.1 needs this kernel: release kernel and kexts together.
