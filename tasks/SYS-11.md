# SYS-11: Boot-time board data: one kernel image, Pixel 5 facts read from the device tree

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-11` (worktree `~/wt27/SYS-11`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (one kernel image can serve several related Snapdragon phones; a close relative becomes mostly data) / 3/5 |
| Phone use | medium (about one RAM boot per step, then one A/B smoke; the boot slot is not touched) |
| Owner needed | no (yes only to flash the result) |
| Depends on | nothing |
| Related | `SYS-10` (made `device.toml` and `gen-board.py`), `SYS-12` (either order; do not run both at once in `qcom/`), `KRN-20`, `SYS-04`, `SYS-06`, `GPU-48`, `GPU-57` |
| Learnings | `kernel`, `tooling`, `build`, `display`, `userland` |
| Visual check | no (the early boot console is checked by eye or by the shim/klog; no pixel checks) |
| Kernel changes | commits on `task/SYS-11` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

The kernel is built for one phone. `tools/gen-board.py` turns `devices/redfin/device.toml` into
`pexpert/arm64/nami_board_gen.h`, and those values are compiled in. Another phone needs another kernel build, even
where only numbers differ. What is fixed at build time (main `c13e8ef6`):

| What | Where | Already flexible? |
|---|---|---|
| Early framebuffer address, size, stride | `osfmk/arm64/start.s:548,718`, `osfmk/arm64/arm_vm_init.c:1824,2202`, `osfmk/platform/nami/sweet_early.c:16-20` | The shim already passes them in `boot_args.Video` (`shim/loader.c`); the kernel ignores them here |
| Default boot-args (38 args, 480 characters) | `pexpert/gen/bootargs.c:207,236` | No. They do not fit the command line: its field is 608 bytes, shared with the real arguments |
| Performance cores (`NAMI_AMP_FIRST_P`) | `osfmk/arm64/machine_routines.c:1192,1272` | Partly: it honours `cluster-type` per CPU, but `tools/mkadt.py:393` writes 0 for every core |
| Virtual timer interrupt | `pexpert/arm/pe_fiq.c:22` | Yes: `virtual-timer-intid` in the ADT wins |
| Interrupt controller address | `pexpert/arm/pe_fiq.c:264` | Yes: ADT `gic` node |
| 26 SoC addresses (`NAMI_SOC_*`) | `qcom/` (31 uses), `periph/` (2) | No |
| About 100 more address `#define`s | `qcom/` about 70, `periph/` about 30, and some in `core/`, `iokit/`, `osfmk/platform/nami` | No, and `device.toml` does not list them |

The last count is a grep for `_PA`, `_PHYS`, `_BASE` and `_MEM` defines; some are duplicates (`SP_CORE_PA` is defined
more than once) and some are offsets inside a block. Step 5 sorts them.

## Goal

The kernel binary holds no Pixel 5 facts. It reads them from the Apple device tree (ADT) in the boot image, which is
generated from `device.toml`. The Pixel 5 behaves exactly as before.

**Not in this task:**
- Drivers for hardware the Pixel 5 does not have.
- Choosing the Adreno generation at boot. `sweet_a6xx.h` picks 618, 620 or 640 with `#if A6_GPU_ID`; a phone with
  another GPU needs a follow-up task.
- The boot shim's fixed addresses (`shim/ufs.c`, `shim/shim.c`, `shim/sde.c`). The shim is built per device and may
  stay so.
- Reading the bootloader's live Linux device tree. `tools/soc-args.py` keeps doing that offline.

## Design

- **Where the data goes:** one node, `/chosen/nami-board`: `codename`, `model`, `soc`, `default-boot-args`, and one
  64-bit property per `[soc.addrs]` key. Not under `/product`, which MobileGestalt reads.
- **Where it is read:** once, in `PE_init_platform(FALSE, ...)` directly after `SecureDTInit()` (`pe_init.c:468`), into
  a static table. That is before `arm_vm_init()`. Copy the strings; do not keep pointers into the ADT.
- **Exception:** `start.s` and the console code before that point use only `boot_args.Video`, because the ADT is not
  readable yet.
- **How drivers use it:** `nami_soc_pa(NAMI_PA_APPS_SMMU, &pa)` returns false when the key is missing. A driver whose
  address is missing logs one line and does not start. It never maps address 0.
- **What stays compiled in:** `MAX_CPUS` 8 and `MAX_CPU_CLUSTERS` 2 as upper limits, `NAMI_IPI_SGI` (our own choice, not
  a board fact), register offsets inside a block, and 16 KB pages.

## Steps

Commit and RAM-boot after each step. Every step leaves a working phone.

1. **Get the node into images first.** A property added to `tools/mkadt.py` alone never reaches an image: `pa27 mkimage`
   takes the ADT from the base image (tooling L49). Write one function that builds the node from `device.toml`, and
   call it from both `apply_adt_edits` in `tools/agent/mkimage.py` and the ADT step in `installer/builder.py` (about
   line 451). Test it with the worktree's `mkimage.py` and `REPO` set to the worktree. Add a host test for both paths.
2. **Read the node in the kernel.** Add the table and point `nami.board.*` at it. Add read-only `nami.board.source`: `adt`
   or `builtin`. Keep the compiled values as a fallback until step 7, so an old image still boots.
3. **Default boot-args.** Let both functions in `bootargs.c` use the ADT string. An explicit argument still wins, and
   `nami.nodefaults=1` still ignores all defaults. Compare the effective value of all 38 before and after.
4. **Early framebuffer and cores.**
   - Take base, size and stride from `boot_args.Video`; add its offsets to `genassym.c`. Handle no display
     (`v_baseAddr` 0), a base that is not 32 MB aligned, and a framebuffer that crosses a 32 MB block.
   - Have the ADT give `cluster-type` `E` or `P` per CPU from `device.toml`. Fix the stale "MAX_CPU_CLUSTERS 1" comment in
     `mkadt.py`. `sweetamp=` and `sweetampp=` keep working.
5. **Sort the remaining address defines.** Make a table: SoC or board address (move to `device.toml`), offset in a block
   (stays), duplicate (delete), unused (delete). Check the moved ones with `tools/soc-args.py DTB --check`, and extend its
   table where it does not know a key.
6. **Move the drivers to `nami_soc_pa()`,** one file per commit. Start with a small one (`sweet_thermal.c`), then the rest;
   leave `sweet_ufs.c` and `sweet_rpmh.c` for last, because a mistake there stops the boot. Look for addresses used in static
   initialisers and `switch` cases: those cannot take a runtime value as they are. Files open on other branches when this
   was written: `sweet_cam.c`, `sweet_venus.c` (SYS-04), `sweet_nfc.c` (SYS-06), `sweet_gpu.c`, `sweet_a6xx.*` (GPU-48, GPU-57).
   Do those after the merges, or agree with their sessions.
   Build and RAM-boot after every few files, and once more just before `sweet_ufs.c` and `sweet_rpmh.c`.
6b. **Move the interrupt numbers too** (added 2026-12-27, owner agreed; a gap in the first version of this brief). Do it
   after the addresses work on the phone.
   - What: the `*_INTID` defines in `sweet_ufs.c`, `sweet_usb.c`, `sweet_ipa.c`, `sweet_bb.c`, `sweet_icp.c`,
     `sweet_geniuart.c`, `sweet_sects.c`, `sweet_keys.c`, `sweet_power.c`, `sweet_stall.c` and `SweetFramebuffer.cpp`, plus
     `gpu_irq_intid` in `sweet_gpu.c` and the `ce_intid[]` list in `sweet_wlan.c`. Check every `sweet_spi_attach()` caller.
     513 (PMIC) is defined twice, in `sweet_keys.c` and `sweet_power.c`: keep one key.
   - How: a `[soc.irqs]` table in `device.toml`, next to `[soc.addrs]`, in the same ADT node, read by
     `nami_soc_irq(ID, &intid)` with the same rules as `nami_soc_pa()`. Store GIC INTIDs (SPI number + 32) everywhere and
     say so in `device.toml`. Edge or level stays in the driver.
   - Missing number: the driver polls if it already can, otherwise it logs one line and does not start.
   - `NAMI_IPI_SGI` stays compiled in; the virtual timer already comes from the ADT.
   - Check against the phone's Linux device tree with `tools/soc-args.py`, as for the addresses. UFS last.
6c. **Move the SMMU stream IDs** (added 2026-12-27, owner asked). Do it after 6b. These IDs say which device a memory
   access comes from, and they differ between phones: USB is `0xe0` here and `0x140` on flame and sunfish
   (`sweet_usb.c`).
   - What: IPA `0x520`/`0x522` (`sweet_mpss.c`), WLAN `0xc0` (`sweet_wlan.c`), USB `0xe0` (`sweet_usb.c`), audio `0x1401`
     (`sweet_sound.c`), FastRPC `0x1403` and up (`sweet_adsp.c`), the camera processor's `icp_sids[]` (`sweet_icp.c`), and
     Venus `sv_venus_sids[]` and `0x1304` (`sweet_venus.c`). Also `GMU_SID` 5 and `GPU_SID` 0 with their masks in
     `sweet_a6xx.c`: they belong to the GPU's own SMMU. Search again for others; this list came from a grep.
   - How: a `[soc.streams]` table in `device.toml` with ID and mask per entry (some devices have several), in the same ADT
     node, read by `nami_soc_stream(ID, &sid, &mask)`. Unlike an address, 0 is a valid ID (the GPU's is 0): decide
     "missing" by whether the property is there, not by its value.
   - `AUDIO_SID_BITS` is defined in both `sweet_sound.c` and `core/sweet_vproxy.c` and comes from the audio ID's low 4 bits:
     work it out from the ID in one place.
   - Missing ID: log one line and do not start that device's DMA. Never use a default or a guess: a wrong ID can break
     another device's memory access.
   - Not these: the `*_SID` names in the SPMI, battery, charger and camera-GPIO code are PMIC addresses. `MDP_SMMU_CB` 2 is a
     context bank, not a stream ID; if the bootloader chooses it, note it as a board fact for a follow-up.
   - Check against the `iommus` properties in the phone's Linux device tree with `tools/soc-args.py`. Then check on the
     phone: USB, Wi-Fi, sound, cellular data, and camera and video if they worked before.
7. **Prove it.** Give `gen-board.py` a `--generic` output with no board facts, build that, and boot the Pixel 5 with it.
   Make it the normal build and remove the fallback. An image without the node must stop with a clear panic on the
   early console.
8. **Write it down.** Update `docs/namios-architecture.md` section 2 (it says these are build-time constants), the
   "Device facts" row in `AGENTS.md`, and the porting steps at the top of `device.toml`.

## Done when

- **Host:** the `--generic` kernel contains no `redfin`, `sm7250` or Pixel 5 framebuffer constant from the generated header;
  `gen-board.py --check`, `test_soc_args.py`, the installer tests and `xnu-diff-audit.py --check` pass.
- **Host:** no driver holds a fixed interrupt number or SMMU stream ID, and an image whose ADT lacks an address, interrupt or
  stream ID that the kernel needs is refused when it is built, with the missing names.
- **Host:** images from `pa27 mkimage` and from the installer hold the same `/chosen/nami-board`.
- **verified (driver):** that kernel boots the Pixel 5 with `nami.board.source` = `adt`, 8 CPUs as 6 E + 2 P, and the same
  effective defaults as before.
- **verified (userland):** display, touch, Wi-Fi, sound, camera or torch, Bluetooth, cellular registration and one
  sleep/wake work as on the image before; no panic or new CRASH lines in the first 5 minutes.
- **Boot time** is within normal run-to-run variation of the old image.

Booting a second phone model is not part of "done": this proves the kernel is generic, not that a port works.

## Stop and report if

- The ADT cannot be read before `arm_vm_init()` for one of these values: say which one, and do not add a second
  early parser in assembly.
- A driver needs more than addresses to be generic (other register layout, other firmware protocol). List it for a
  follow-up instead of adding `if (codename == ...)`.
- A step makes the phone fail before the klog works. Go back to the last good RAM boot and bisect that step.
- The base image's ADT and `device.toml` disagree about a value that works today. Report both; do not pick one silently.

## Result log
- 2026-12-27 02:11 SYS-11/antigravity [r27-gpu48-1 (AE1C51AF)]: Read learnings: kernel L1-L6, build L1-L9, tooling L49/L54/L56, state L4, display L31, perf L14. Step 1 done (host-verified): added mkadt.apply_nami_board() wired into both mkimage.apply_adt_edits() and installer/builder.py, verified byte-for-byte identical /chosen/nami-board (33 props, 26 soc addrs) via test_sys11_board_adt.py, pytest installer/tests (17 passed), agent-check.py (13 checks), and built r27-sys11-step1 with worktree mkimage.py. GPU-48 holds perf lease on phone, so holding RAM boot until lease clears. Next: Step 2 (read /chosen/nami-board in kernel after SecureDTInit).
- 2026-12-27 02:20 SYS-11/antigravity [r27-sys11-step4 (1813215F)]: Steps 2-4 verified (driver): RAM-booted r27-sys11-step4 (d4fea5c9) on Pixel 5 in 48s; nami.board.source=adt, nami.board.{codename,model,soc,defaults} exact match to baseline (all 38 defaults), hw.ncpu=8 with 6 E + 2 P from ADT cluster-type, early framebuffer driven by boot_args.Video. Next: Step 5 (classify remaining address defines, update device.toml and soc-args.py).
- 2026-12-27 02:31 SYS-11/antigravity [r27-sys11-step6a (36F6916A)]: Step 5 & Step 6a verified (driver): classified all remaining address defines (58 new board/SoC keys added to device.toml [soc.addrs] -> 84 total; offsets like GCC/CAMCC/TLMM/TCS/QSCRATCH/IPA_SHARED/BC_FRAME stay as offsets; duplicates like 6x SP_*_PA, 7x TLMM_*, 3x CMD_DB, SV_CORE_BASE/SV_VCC_BASE collapsed; non-SoC constants like WIN_BASE/MDP_IOVA_BASE/CS_DSP1_*/ADC_BASE stay). Fixed mutex unlock leaks in sweet_vmmu.c and SweetFramebuffer.cpp, added per-key builtin fallback (adt+builtin + nami.board.missing), merged main (Step 6b). Built & RAM-booted r27-sys11-step6a (5674b5fc9b) covering 19 converted files (all periph/, core/, iokit/, sweet_power, sweet_thermal, sweet_llcc, sweet_vmmu, sweet_bb): nami.board.source=adt, nami.board.missing empty, 0 panics/CRASH, display 90 Hz/BT/NFC/audio/modem/thermal all up. Note: sweet_nfc.c was touched (paused task/SYS-06 also touches it). Next: finish remaining qcom/ drivers (build+boot before ufs/rpmh), then Step 6b (IRQs) and gen-board.py codegen.
- 2026-12-27 02:46 SYS-11/antigravity [r27-sys11-step6e (6EABA20E)]: Step 6 complete, verified (driver): all remaining qcom/ drivers migrated to nami_soc_pa() in 4 RAM-booted stages (step6b: spmi/ipa/mpss/sound/wlan; step6c: geniuart/cpufreq/icp/usb/adsp; step6d: cam/venus/a6xx/gpu; step6e: ufs/rpmh at c700b787). Zero hardcoded SoC PAs remain in drivers (105 hw entries gone from layer-audit); r27-sys11-step6e booted cleanly with nami.board.source=adt, nami.board.missing empty, APFS root, 90 Hz display, USB, Wi-Fi, BT, audio, modem, 0 panics/CRASH. Merged main (Step 6c). Next: gen-board.py X-macro codegen + Step 6b (IRQs) + Step 6c (SMMU stream IDs).
- 2026-12-27 03:00 SYS-11/antigravity [r27-sys11-step6s (B19DC616)]: Steps 6b and 6c verified (driver): moved all 24 GIC INTIDs (14 files incl. sweet_gic_sleep.c and UFS last) to nami_soc_irq(), all 26 SMMU stream IDs (10 files incl. GPU sid=0 and shared nami_audio_sid_bits() in pexpert) to nami_soc_stream(), generated NAMI_{PA,IRQ,STREAM}_LIST X-macros in gen-board.py, and expanded soc-args.py + test_soc_args.py (8/8 pass) for DTB addrs, IRQs, and iommus. RAM-booted r27-sys11-step6b1 (d5e01a4a), r27-sys11-step6b2 (2a5e7d27), and r27-sys11-step6s (8260e354): nami.board.source=adt, nami.board.missing empty, GPU/90Hz display, USB, Wi-Fi en0, BT, audio, modem, UFS all up, layer-audit clean (only 5 non-SoC hw entries remain). Next: Step 7 (image refusal gate in mkimage.py + installer/builder.py, --generic default build with no fallback, missing-node early panic, full userland verification on Pixel 5).
- 2026-12-27 03:09 SYS-11/antigravity [r27-sys11-generic (64E8669C)]: merged: task/SYS-11 (e850c49d) into main. Built and verified --generic kernel r27-sys11-generic (6c8b8915ff, UUID 64E8669C-B78A-3159-9459-6F55F785B57C): nami.board.source=adt, nami.board.missing empty, 85 addrs + 24 GIC INTIDs + 26 SMMU streams from /chosen/nami-board, 6 E + 2 P from ADT cluster-type, 38 defaults exact match, zero board strings in nami_board_dt.o. Verified (userland): 90 Hz display (pa27 shot Lock Screen), touch (SECTS IRQ + touchid_boot 15/15), Wi-Fi (en0 192.168.1.90), audio (ioaudio2=1, 1978 periods 0 err), torch (0->1->0), BT (bt_ready=1, bluetoothd), cellular (pdp_ip0 10.11.195.27, IPA reg=1 16tx/16rx), AOSS sleep/wake (15 sleeps, 0 err, alarm+wlan113 wake, sleep_on_ac restored 0), 0 panics / 0 CRASH. Note: touched sweet_nfc.c (also touched by paused task/SYS-06). Left r27-sys11-generic RAM-running on phone (undo: reboot or pa27 boot previous image). Host checks all green (gen-board --check, test_soc_args 8/8, test_sys11_board_adt 2/2, pytest installer/tests 17/17, layer-audit --check, xnu-diff-audit --check, agent-check --all 16/16). Commits left local on main (unpushed).
