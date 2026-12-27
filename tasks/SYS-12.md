# SYS-12: Separate the kernel layers: core stops calling qcom and periph drivers by name

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-12` (worktree `~/wt27/SYS-12`) |
| Priority | tier 3 of 4 |
| Value / complexity | 3/5 (drivers can be swapped, left out or later shipped as a kext; no visible change for the user) / 4/5 |
| Phone use | medium (one RAM boot per subsystem, plus a call, sleep and panic test at the end) |
| Owner needed | yes, once at the end: a phone call (audio both ways) and a feel/listen check of haptics and speaker |
| Depends on | nothing (`SYS-11` first is easier: it settles how a driver learns that its hardware is absent) |
| Related | `SYS-10`, `SYS-11`, `SYS-04`, `SYS-06`, `GPU-47`, `GPU-48`, `GPU-57`, `KRN-20` |
| Learnings | `kernel`, `build`, `stability`, `power`, `cellular`, `audio`, `perf` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-12` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

The folders `core/`, `qcom/` and `periph/` look like layers, but the code does not respect them. Files call functions
in the other folders by name, in both directions, so the kernel cannot link without the Pixel 5 drivers.

Distinct symbols used across folders, from `llvm-nm` on the build objects of 27 December 2026:

| Caller | to `qcom` | to `periph` | to `core` | to `iokit` | to `osfmk` |
|---|---|---|---|---|---|
| `core` | **68** | **6** | - | 73 | 17 |
| `osfmk/platform/nami` | **17** | **6** | 1 | 1 | - |
| `iokit/.../nami` | **91** | **10** | 71 | - | 25 |
| `qcom` | - | 26 | 81 | 27 | 36 |
| `periph` | 31 | - | 7 | 10 | 2 |

Bold means general code calling hardware code: the wrong direction. Apple's own files also call 13 `qcom`/`periph`
symbols directly, in `IOPMrootDomain.cpp`, `debug.c`, `printf.c`, `serial_console.c`, `pcb.c` and `IOKitBSDInit.cpp`.

Three causes:
1. **Qualcomm code sits in `core/`.** `sweet_qmux.c`, `sweet_efs.c`, `sweet_ims.c`, `sweet_loc.c`, `sweet_ssr.c`, `sweet_sensors.c`,
   `sweet_mic.c`, `sweet_voice.c` and `sweet_vproxy.c` speak the Qualcomm modem's and audio DSP's protocols;
   `flame_wlan.c` drives the WCN3990 radio.
2. **Missing interfaces.** For example, `sweet_passcode.c` calls the haptics driver and `redwood_apple80211.c` calls 13
   functions of `sweet_wlan.c`.
3. **The storage driver starts everything.** `sweet_ufs_init()` (`qcom/sweet_ufs.c:2915-2964`) makes 27 start calls in a
   fixed order, nearly all for other subsystems.

## Goal

General code never names a hardware driver. Drivers register with it, and the kernel links with `qcom/` and `periph/` left
out. The Pixel 5 behaves exactly as before.

**Not in this task:** loading kexts, a stable binary interface for other people's kexts, moving `iokit/` files into a kext,
splitting `qcom` from `periph` (they may keep calling each other), and renaming files or symbols for style.

## Design

- **Allowed directions:** `qcom` and `periph` may call `core`, `iokit` helpers, `osfmk` and XNU. Never the reverse.
- **Interfaces:** one small `struct nami_<area>_ops` per area in `core/`, for example Wi-Fi radio, haptics, cpufreq, sleep,
  crash log. The driver registers its struct once at start. Callers go through a helper that gives a defined "not
  present" result when nothing is registered.
- **Shape them by need, not by driver:** the caller asks for "play this haptic", not `sweet_haptic_request()`. Aim for few
  functions; do not copy all 74 symbols into structs.
- **Hot paths:** `pcb.c` (every context switch), `sweet_clpc.c` and the frame path must not gain a lock or a lookup. Publish the
  pointer once (release), read it plainly (acquire), and keep the existing "is it on" flag test in front.
- **Panic and sleep paths** (`debug.c`, `sweet_stall.c`, `sweet_power.c`): no allocation, no locks, and safe when nothing is
  registered.
- **The log ring moves to `core/`.** `sweet_log_append()` takes lines from the first `printf`, long before UFS starts. A hook would
  lose them. Move the ring and its writer; only flushing to disk is the UFS driver's operation. Keep the symbols
  `sweet_log_ring` and `sweet_log_total`: `tools/mkpayload.py:233` looks them up for the shim's log rescue.
- **Start order:** each driver declares itself in a linker section with a rank, like XNU's own `STARTUP()`. General code runs
  the list once, after the root disk is up. The ranks reproduce today's order exactly.

## Steps

Commit after each numbered step, and after each area in step 5. RAM-boot whenever behaviour could have changed.

1. **Measure automatically.** Done and on `main`: `tools/layer-audit.py` (tests in `tools/agent/test_layer_audit.py`), today's
   state in `tools/layer-audit.allow`, the rules in `AGENTS.md` "Keep layers separable". It does not fail on `iokit/` yet:
   turn that on in step 6. When a listed file moves or is renamed, its lines must be edited by hand.
2. **Move Qualcomm code out of `core/`** with `git mv` and no other edits, updating `bsd/conf/files`: the nine modem and DSP files
   and `flame_wlan.c`. Rerun the audit: some moved files are used by files that stay (`sweet_abp.c`, `sweet_pdp.c`,
   `redwood_apple80211.c`), so new wrong-direction edges will appear. Decide each: move that file too, or give it an interface.
3. **Fix the start order.** Replace the block in `sweet_ufs_init()` with the ranked list. Log every start with its rank, and
   compare the order with the klog of the image before.
4. **Move the log ring** as described above, and check it with a deliberate panic (`debug.panic_test` 4, tooling L50).
5. **Add interfaces, one area per commit,** easiest first: haptics (`sweet_passcode.c`, `sweet_audio.c`), Bluetooth, Wi-Fi, bring-up
   debug (`sweet_poke.c`: let drivers register their own commands), power and sleep (`sweet_power.c`,
   `IOPMrootDomain.cpp`), cpufreq and CPU counters (`sweet_clpc.c`, `pcb.c`), root disk (`IOKitBSDInit.cpp`).
6. **`iokit/`, last.** Of its 101 hardware symbols, `SweetFramebuffer.cpp` uses 47 and `SweetAccelerator.cpp` 21. First decide per
   file whether it is a general Apple-facing class or hardware code. Hardware code moves to a `qcom` folder under `iokit/` and
   needs no interface. Write the decision in the log before you change GPU or display files: GPU-47, GPU-48, GPU-57 and
   SYS-04 have open work there.
7. **Reduce the `kpi` list** (28 Apple functions that are not exported, 107 uses). First replace what has an exported twin,
   for example the two private CRC-32 copies (`sweet_crc32` in `sweet_ufs.c`, `crc32_le` in `sweet_fpcd.c`: `crc32(0, buf, len)`),
   and the per-driver `sleep_ms()` copies (`IOSleep()`, where sleeping is allowed; not in panic or spin-lock paths). Then
   `core/nami_kpi.{c,h}` for the rest. Keep direct calls in measured hot paths, with a "# why".
8. **Prove it.** Add a build option that leaves out all hardware files. That kernel must link; it is not meant to boot.
   (`layer-audit.py --check` is already wired into `tools/hooks/pre-merge-commit` and `--source-only` into
   `tools/hooks/agent-check.py`, 2026-12-27.)
9. **Write it down.** Put the allowed directions and "how to add an interface" in `docs/namios-architecture.md`, and one
   line in `AGENTS.md`.

Steps 1-4 are useful alone and can be merged as a first part.

## Done when

- **Host:** `layer-audit.py --check` reports 0 calls from `core`, `osfmk/platform/nami`, general `iokit` files or Apple's files into
  `qcom` or `periph`, with no `call` lines left in the allow-list.
- **Host:** the kernel links without the hardware files, and `xnu-diff-audit.py --check` passes.
- **verified (driver):** same drivers started in the same order; a deliberate panic still leaves its text for the next boot
  and on the USB log; early klog lines are still there.
- **verified (userland):** Wi-Fi join and scan, Bluetooth, cellular data, location, sensors, camera or torch, Touch ID, and
  sleep/wake over a few cycles; no panic or new CRASH lines in the first 5 minutes.
- **Performance:** no measurable regression in the scroll benchmark and idle CPU against the image before
  (`.claude/skills/verify/SKILL.md` says how to A/B it).
- **human-verified:** a phone call with audio both ways, and haptics and speaker feel and sound the same.

## Stop and report if

- An interface needs more than about ten functions, or passes a driver's private structs. The split is in the wrong place:
  describe it before going on.
- The start order must change to make something work. That is a hidden dependency: record it as a learning first.
- A hot path gets measurably slower and one direct pointer read does not fix it.
- A move conflicts with an open branch. Let that branch merge first, or agree with its session.

## Result log
- 2026-12-27 01:52 SYS-12/claude [r27-gpu57-1 (8CA14EF0)]: Step 1 done: read build L5-L7, kernel L1 L5, tooling L49. Rules in AGENTS.md (owner approved the six rules in chat 2026-12-27) and tools/layer-audit.py on main (7685c14d). Baseline: call 134 uses/105 names, kpi 107/28, hw 122/107. Host-checked only: 7 tests, --check passes on a build of main and fails on each kind of new entry. No kernel source change, nothing on the phone. Not wired into tools/hooks (needs the owner). Next: step 2, moving the modem/DSP files out of core/
- 2026-12-27 03:23 SYS-12/antigravity [r27-sys11-generic (64E8669C)]: Read learnings (kernel L4-L7, build L7-L9, stability L6-L8, power L29-L31, cellular L35-L37, audio L2-L4, perf L65-L67, tooling L50/L65-L70). Fast-forwarded task/SYS-12 to main (50c18265). Audited Step 2 moves (11 .c + sweet_ssr.h from core/ to qcom/, incl. flame_sta.c) and verified klog.py +8 layout requirement. Next: execute Step 2 move, build, and run layer-audit.
- 2026-12-27 03:32 SYS-12/antigravity [r27-sys13-fdtonly2 (D2460416)]: Steps 2-4 implemented and host-verified on task/SYS-12 (9e980b55, a6a75524, 4d45eb4e): moved 11 Qualcomm/WCN3990 .c + sweet_ssr.h from core/ to qcom/, replaced sweet_ufs_init() 26-call block with __DATA_CONST,__nami_init ranked linker section (26 entries verified in binary), moved console log ring + crash mirrors to core/nami_log.{c,h} with nami_log_register_sink() and _Static_assert/+8 _sweet_log_total/_sweet_log_ring layout. layer-audit --check ok (call 134->65, hw 5, kpi 123), xnu-diff-audit --check ok, 63/63 agent tests ok. Waiting on phone (SYS-13 active) for RAM-boot verification of Steps 2-4.
- 2026-12-27 03:42 SYS-12/antigravity [r27-sys12-s24b (19F77229)]: Steps 2-4 merged into main (4058390b) and verified (driver + userland) on r27-sys12-s24b (kern.uuid 19F77229-B2B1-3604-8EB3-036F3CE8B87A, built from 038e86c5). Verified: (1) 26/26 NAMI STARTUP entries ran in exact baseline order [10..260] in 23 ms; (2) early klog lines captured from first printf, pa27 klog read 757 KB cleanly at PA 0x101ec6e90; (3) deliberate panic (debug.panic_test=4) logged SWEET PANIC: xnu_vs_xnu_panic_test over USB netlog and persisted to UFS crash #30 (verified on reboot via nami.ufs.lastlog + nami.ufs.lastlog_text); (4) 0 panics / 0 CRASH across 200 s first boot (prior to panic test) + 149 s second boot, Wi-Fi (en0 192.168.1.90), 90 Hz display (1329 frames), NFC (id=4), /dev/{wlan,redwood-audio,redwood-haptic,cu.bluetooth} up. Left r27-sys12-s24b running on phone (undo: pa27 to-fastboot && pa27 boot r27-pwr27-1), temp panic probe removed and reverted. Host audits: layer-audit --check ok (call 134->65, hw 5, kpi 123), xnu-diff-audit --check ok, 63/63 agent tests ok. Next: Step 5 interfaces (haptics, audio, BT, poke, pmem, baseband, Wi-Fi, power/sleep, cpufreq/PMU, rootdev).
- 2026-12-27 03:59 SYS-12/antigravity [r27-sys12-s5 (340F44EF)]: Step 5 interfaces merged into main (be611ddb; verified driver + userland on r27-sys12-s5, kern.uuid 340F44EF-056D-3935-8474-890308FC8805). Added core interfaces for haptics (nami_haptic), audio/voice (nami_audio), BT autostart (rank 155), baseband (nami_baseband), pmem RPMh (nami_pmem), bring-up poke registry (nami_poke), hot-path cpufreq/PMU (nami_cpufreq + nami_pmu + moved sleep_on_ac to core), panic/stall netlog (nami_log), rootdev section (__nami_rootdev), power/sleep (nami_sleep), and Wi-Fi SoftAP/PS (nami_wlan_ap_ops). Wrong-direction calls dropped 134 -> 1 (apple->qcom 0, apple->periph 0, osfmk->qcom 0, osfmk->periph 0, core->periph 0, core->qcom 1: only sweet_poke -> sweet_gpu_irq_cmd, deferred while SYS-16 owns sweet_gpu.c). Verified on r27-sys12-s5 (231s uptime, 0 panics/0 CRASH, 35/35 NAMI STARTUP entries, en0 192.168.1.90, ap1 created, pdp_ip0 UP, bb_stats router ready 1 / 27 clients / SIM known, BT UP 3 Mbps, POKE a->0 + w stat, 90 Hz display 1445 frames, NFC id=4). Left r27-sys12-s5 running on phone (undo: pa27 to-fastboot && pa27 boot r27-pwr27-1). Recorded kernel + build learnings. Next: wire p gpuirq after SYS-16 merges, then Steps 6-9 (iokit split, KPI reduction, driverless link check, docs).
- 2026-12-27 04:21 SYS-12/antigravity [r27-sys16-1 (9F250747)]: Resumed SYS-12 (merged main 14b4a72d incl. SYS-16). Closed final core->qcom call edge (sweet_gpu_irq_cmd via nami_poke_register_p_cmd -> 0 calls from core/osfmk/apple). Step 6 iokit/ classification decision: move hardware drivers SweetFramebuffer.cpp (+SweetDisplayMask.h), SweetAccelerator.cpp (+SweetGPUABI.h), SweetM2Scaler.cpp, SweetVenus.cpp to iokit/Kernel/arm/nami/qcom/; keep general Apple-facing classes (SweetSurface/Coh, SweetABP, SweetFPKext, SweetMesa, SweetAudio2, SweetNFC, SweetBattery, SweetPlatformExpert, etc.) in iokit/Kernel/arm/nami/ with core/ interfaces (deferring SYS-14-owned files SweetBattery, SweetPlatformExpert, sweet_mic, sweet_nfc, sweet_fpc until SYS-14 merges).
- 2026-12-27 04:30 SYS-12/antigravity [r27-sys14-1 (B4ECBCFD)]: Step 6 host-complete (conflict-free): moved SweetFramebuffer, SweetAccelerator, SweetM2Scaler, SweetVenus to iokit/Kernel/arm/nami/qcom/ and sweet_fb_sysctl.c to bsd/dev/nami/qcom/; added core/nami_{display,gpu,fw,touchid} + __nami_iokit_pub + nami_poke_register_p_fallback; enabled iokit/ & iokit_qcom/ enforcement in tools/layer-audit.py. Host build 22409ef0 + layer-audit --check + xnu-diff-audit --check + 64 agent tests green (0 call from core/osfmk/apple, 0 into iokit_qcom, 19 iokit/ calls deferred for active SYS-14). Next: Step 7 KPI reduction on non-SYS-14 files.
- 2026-12-27 04:38 SYS-12/antigravity [r27-sys14-2 (B63E3FCC)]: Step 7 host-complete (conflict-free): created core/nami_kpi.{h,c} (real wrappers for unexported XNU KPIs with # why comments), replaced private CRC-32 copies (sweet_ufs, sweet_fpcd) with exported crc32(0,...), replaced 4 pure sleep_ms() copies (sweet_fpcd, sweet_qsee, sweet_cam, sweet_bt) with exported IOSleep(), switched SweetFramebuffer to IOMallocData + __atomic_compare_exchange_n and sweet_usb to exported ether_frameout + local broadcast addr, and migrated all 29 non-SYS-14 driver files. Host build cb3bc767 + layer-audit --check + xnu-diff-audit --check green: kpi 131 -> 22 (0 non-SYS-14 KPI uses remaining; all 22 remaining KPIs + 19 remaining iokit calls are in active SYS-14 files). Next: Step 9 docs and Step 8 driverless-link build option.
- 2026-12-27 04:42 SYS-12/antigravity [r27-sys14-3 (8619A0AA)]: Steps 5-closeout, 6 (conflict-free), 7 (conflict-free), and 9 complete on task/SYS-12 (HEAD f7b795d1; host-verified build f7b795d139, ISA check ok, layer-audit --check ok, xnu-diff-audit --check PASS, 64 agent tests ok). Closed final Step 5 call edge (gpuirq); moved SweetFramebuffer/SweetAccelerator/SweetM2Scaler/SweetVenus to iokit/Kernel/arm/nami/qcom/ and sweet_fb_sysctl.c to bsd/dev/nami/qcom/; added core/nami_{display,gpu,fw,touchid,sensors,kpi} + __nami_iokit_pub + nami_poke_register_p_fallback; decoupled SweetSurface{,Coh}/SweetABP/SweetFPKext/SweetKeyStore/SweetMesa(5/6)/SweetHID(11/12); enabled iokit/iokit_qcom/ours in layer-audit.py; migrated all 29 non-SYS-14 drivers to exported KPIs (crc32, IOSleep, IOMallocData, ether_frameout) and core/nami_kpi (kpi 131 -> 22); wrote Step 9 docs in docs/namios-architecture.md §2.1 & AGENTS.md. Zero overlap with active SYS-14 (currently verifying r27-sys14-3 on phone). Next after SYS-14 merges: merge main, close remaining 20 SYS-14-deferred calls (call -> 0) and 22 KPIs, prove Step 8 driverless link (CONFIG_NAMI_DRIVERS), RAM-boot verify on Pixel 5, and request owner hands-on call/speaker/haptics check.
- 2026-12-27 05:06 SYS-12/antigravity [r27-sys12-final2 (358130A0)]: All SYS-12 steps (1-9) host-verified and agent-verified (driver + userland) on r27-sys12-final2 (e74d94ae, kern.uuid 358130A0-0B6D-3FE7-8739-7A5CFA915D9C). Merged main (SYS-14 e20e376d); closed final 20 call edges (audio mic, FPC, NFC, cpufreq boost, early STARTUP(TUNABLES) PMIC/SPMI + charger/battery) and remaining 22 KPIs -> tools/layer-audit.py --check: 0 call, 0 kpi, 5 hw (0 new, 0 gone). Step 8 driverless link proof: NAMI_NO_DRIVERS=1 linked cleanly with 0/52 hardware driver objects (6.25 MB gz vs 7.32 MB full-driver bit-identical 94fac769). Host checks: xnu-diff-audit --check PASS, 64/64 agent tests + 18/18 agent-check --all PASS, pa27 merge-check SYS-12 ok. Verified on Pixel 5 (r27-sys12-final2, 275s+ uptime, 0 panics, 0 CRASH): 40/40 NAMI STARTUP entries, RTC + NamiBattery 29.9C at boot (0 fails), 90 Hz display (vsync 89.8 Hz, 7 scanout slots), Wi-Fi en0 192.168.1.90 + nettest HTTPS 200, cellular pdp_ip0 IPv4+IPv6 + bb_stats ready/27 clients/0 resets, BT UP 3 Mbps, NFC id=4, Touch ID 15/15 ok + QSEE running (0 errs), 6/6 sensors, LOC up, IOAudio2 5 devices + ASM sound + /dev/redwood-mic + drv2624 haptic + torch ready, USB-ECM rtt 1.6ms, sleep/wake cycle ok (frames 1916->2022), 2-round transition-bench p50 11.1ms / hitch3+ 5.0% / 4+v 1.7% / p95max 44.5ms / GPU busy 29% / slumber prewakes 3/3 (no regression vs 5.5-6.3% baseline), settled idle CPU 7.5% at 53.8C. Left r27-sys12-final2 RAM-running on Pixel 5 (0 temp overrides added by SYS-12; undo: pa27 to-fastboot && pa27 boot r27-sys14-3). Waiting on OWNER ACTION: hands-on two-way phone call audio + speaker/haptics feel/listen check before merging task/SYS-12 into main.
- 2026-12-27 11:02 SYS-12/antigravity [r27-sys12-final2 (358130A0)]: merged: task/SYS-12 (e74d94ae, merge 063845ca) into main. Host-verified (tools/layer-audit.py --check: 0 call, 0 kpi, 5 hw; NAMI_NO_DRIVERS=1 driverless link proof 0/52 driver objs; xnu-diff-audit --check PASS; 64/64 agent tests; 18/18 agent-check --all), verified (driver + userland) on r27-sys12-final2 (kern.uuid 358130A0, 275s+ uptime, 0 panics/0 CRASH, all 40 startup entries, display/90Hz, Wi-Fi/cellular/BT/NFC/TouchID/sensors/audio/haptics/torch/battery/sleep-wake, transition-bench p50 11.1ms hitch3+ 5.0% no regression), and human-verified by owner on r27-sys12-final2 ('confirmed the two way call speaker and haptic'). Left r27-sys12-final2 RAM-running on Pixel 5 (0 temp overrides; undo: pa27 to-fastboot && pa27 boot r27-sys14-3). Commits left local. [no new learnings: Learnings kernel L14 and build L12 already recorded on the same e74d94ae / r27-sys12-final2 build prior to owner hands-on check]
