# SYS-21: Generic ARMv8 early boot, multi-cluster FDT CPU topology, and runtime PAC gating

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-21` (worktree `~/wt27/SYS-21`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (prepares `osfmk/platform/nami/` and CPU topology for 1/2/3-cluster ARM64 SoCs and PAC-capable ARMv8.3+ phones, not just 2-cluster non-PAC SM7250) / 3/5 |
| Phone use | medium (one RAM boot verifying 6E+2P topology, CLPC/scheduler placement, idle/sleep, and non-PAC arm64e userland; boot slot untouched) |
| Owner needed | no |
| Depends on | `SYS-11`, `SYS-12`, `SYS-13` (all done); wait for `SYS-17` and `SYS-18` to merge before editing `devices/redfin/device.toml` and `tools/mkadt.py` |
| Related | `SYS-11`, `SYS-13`, `SYS-18`, `SYS-24` |
| Learnings | `kernel`, `power`, `sched` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-21` in `xnu/src/osfmk/platform/nami/`, `xnu/src/pexpert/arm/`, `tools/mkadt.py`, `devices/redfin/device.toml` (AGENTS.md "NamiOS names and architecture") |

## Problem

Three ARM64 / Pixel 5 assumptions still sit in our early-boot and platform layer:
1. **2-cluster CPU assumption (`amp_first_p`):** `devices/redfin/device.toml` and `tools/mkadt.py` classify CPUs using
   a single cutoff `amp_first_p = 6` (`core >= amp_first_p ? 'P' : 'E'`). Modern Snapdragon, Tensor, and MediaTek SoCs
   are commonly **3-cluster** (e.g., 4 Efficiency + 3 Performance + 1 Prime, or 2+2+4), and every Linux DTB already
   advertises per-CPU `capacity-dmips-mhz` (and `cpu-map` clusters).
2. **Non-PAC assumption:** SM7250 (Kryo 475 / Cortex-A76/A55) lacks ARMv8.3 Pointer Authentication (PAC), so our XNU
   port enables non-PAC `arm64e` userland fixups unconditionally. Newer Snapdragon 8 Gen 1/2/3 and Tensor chips *do*
   implement hardware PAC (`ID_AA64ISAR1_EL1.{APA,API,GPA,GPI}`), so non-PAC workarounds should be gated cleanly on a
   runtime CPU feature probe (while staying active whenever the CPU lacks PAC or `nami.sec.force_nopac=1` is set).
3. **`osfmk/platform/nami/` early-boot & sleep audit:** verify `sweet_early.c`, `sweet_power.c`, `sweet_clpc.c`, and
   `sweet_ui_sched.c` rely only on standard ARMv8 primitives (GICv3, ARM Generic Timer, PSCI) when no SoC drivers are
   present, with zero hardcoded SM7250 cluster counts or Qualcomm-specific register accesses.

## Goal

1. **Multi-cluster CPU topology from FDT / `device.toml`:**
   - Parse per-CPU `capacity-dmips-mhz` (and/or `cpu-map`) from live FDT in `nami_fdt` / `nami_board` (with optional
     explicit per-CPU list in `device.toml`, keeping `amp_first_p` backwards-compatible) and map 1-, 2-, or 3-cluster
     CPUs cleanly into XNU's `E` / `P` cluster types (e.g., lowest capacity tier -> `E`, higher tiers -> `P`, plus a
     read-only `nami.sched.cpu_topology` sysctl showing per-CPU MPIDR, cluster, and DMIPS capacity).
   - Ensure `sweet_clpc.c` and `sweet_ui_sched.c` derive E-core / P-core masks dynamically from XNU's cluster topology
     rather than hardcoding `0..5` / `6..7` or `8` CPUs.
2. **Runtime PAC capability probe:**
   - Probe `ID_AA64ISAR1_EL1` once at early boot and expose a clean read-only `nami.sec.hw_pac` (0 on SM7250, 1 on
     ARMv8.3+ PAC silicon) + `nami.sec.nopac_compat` indicator so non-PAC fixups can be cleanly reasoned about and
     tested without `#ifdef` forks.
3. **Standard ARMv8 early-boot audit:**
   - Confirm `osfmk/platform/nami/` has zero direct Qualcomm hardware assumptions (GICv3 + ARM timer + PSCI only;
     optional SoC callbacks fail closed / no-op cleanly when absent) so `SYS-24` (driverless QEMU boot) can run
     straight on top of it.

## Steps

1. **Audit `osfmk/platform/nami/` & `pexpert/arm/`.** List every hardcoded core count (`6`, `8`, `0x3f`, `0xc0`),
   cluster assumption, or SoC-specific path in `sweet_early.c`, `sweet_power.c`, `sweet_clpc.c`, `sweet_ui_sched.c`,
   and `sweet_emulate.c`.
2. **Dynamic FDT CPU topology.** Parse `capacity-dmips-mhz` / `reg` MPIDRs from FDT (with host unit tests covering
   symmetric 4-core, 6E+2P Pixel 5, and 4E+3M+1Prime tri-cluster DTBs); replace hardcoded core masks in `sweet_clpc.c`
   and `sweet_ui_sched.c`; update `mkadt.py` to support explicit per-CPU cluster lists alongside `amp_first_p`.
3. **Runtime PAC probe & `nami.sec.hw_pac`.** Add early CPU feature probe + sysctls; keep Pixel 5 (`hw_pac=0`)
   behaviour 100% unchanged.
4. **Host audits & Pixel 5 RAM-boot verification.** Verify `test_nami_fdt.py`, `layer-audit.py --check` (`call: 0, kpi: 0`),
   `xnu-diff-audit.py --check`, `NAMI_NO_DRIVERS=1` link; RAM-boot on Pixel 5 and confirm 6E+2P topology, `nami.sched.cpu_topology`,
   `nami.sec.hw_pac=0`, sleep/wake, UI scroll benchmark parity, and 0 panics / 0 CRASH in 5 min.

## Done when

- **Host:** host tests pass for 1-cluster, 2-cluster (Pixel 5), and 3-cluster DTBs; zero hardcoded Pixel 5 core counts
  or E/P bitmasks in `osfmk/platform/nami/`; `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`,
  and `NAMI_NO_DRIVERS=1` link pass.
- **verified (driver + userland):** Pixel 5 boots with exact 6E+2P topology, sleep/wake works, transition-bench matches
  baseline, and 0 panics / 0 CRASH in 5 min.

## Stop and report if

- Changing E/P core mask derivation alters CLPC/UI-sched thread placement or regresses idle CPU / scroll pacing on
  Pixel 5: compare against `r27-sys12-final2` baseline and fix before merging.

## Result log
- 2026-12-27 12:17 SYS-21/antigravity [r27-sys20-1 (6D945E52)]: Host-side complete on task/SYS-21 (b1f571b2, merged main 40814549 incl. SYS-19). Learnings read: kernel L17/L16/L15/L14, power L33/L32/L3/L2, build L13/L11/L10/L4. Done: (1) audited osfmk/platform/nami/ & pexpert/arm/ and replaced hardcoded Pixel 5 core counts/masks (6/8/0xFF, phys_id>>8, MPIDR 0) in sweet_ui_sched.c, sweet_clpc.c, sweet_power.c, sweet_gic_sleep.c, and machine_routines.c; (2) added dual-compiled core/nami_cpu_topo.{c,h} parsing FDT /cpus capacity-dmips-mhz + clock-frequency + cpu-map for 1/2/3-cluster topologies, wired into nami_board_dt.c + machine_routines.c, exposed read-only nami.sched.cpu_topology, and added [device].cpu_clusters support in tools/mkadt.py (keeping amp_first_p backwards-compatible); (3) added early ID_AA64ISAR1_EL1.{APA,API,GPA,GPI} PAC probe + nami.sec.hw_pac / nami.sec.nopac_compat sysctls (with nami.sec.force_nopac=1 override) gating sweet_emulate.c FEAT_PAuth emulation (Pixel 5 hw_pac=0 behaviour unchanged). Host-verified: test_sys21_cpu_topo.py 9/9 (1-cluster, 2-cluster synthetic+real Pixel 5 DTB, 3-cluster 4E+3M+1P, big-first, clock-fallback, mkadt cpu_clusters, PAC decode), test_nami_fdt.py 5/5, test_sys11_board_adt.py 3/3, test_sys18_persona_adt.py, gen-board.py --check, NAMI_NO_DRIVERS=1 build ok (6.25 MB, ISA ok), normal build ok (builds/xnu/task_SYS-21-b1f571b2a7, 7.35 MB, ISA ok), layer-audit.py --check ok (call:0, kpi:0, hw:5/0 new), xnu-diff-audit.py --check PASS. Next: Pixel 5 RAM-boot verification (6E+2P topology, nami.sched.cpu_topology, nami.sec.hw_pac=0, nami.sec.nopac_compat=1, sleep/wake, 5 min soak) once phone is free.
- 2026-12-27 12:43 SYS-21/antigravity [r27-sys21-1 (90EE4F30)]: merged: task/SYS-21 (7b6bc9f5, tip 4a15200d, impl 9336f7c5..b1f571b2) into main. Verified (driver + userland) on Pixel 5 RAM-boot r27-sys21-1 (kern.uuid 90EE4F30-D3EC-3AA6-93BD-52121BAB5641, base r27-sys22-1, left RAM-running with zero temp overrides): exact 6E+2P topology (nami.sched.cpu_topology src=fdt+adt ncpus=8 clusters=2(hw=3,tiers=2) e_mask=0x3f p_mask=0xc0 dmips=1024/1740; edge_psets E 0x3f / P 0xc0; fdt_counts adt=135 fdt_resolved=122 diff=0), runtime PAC probe (NAMI SEC: hw_pac=0 nopac_compat=1 isar1=0x100001; nami.sec.hw_pac=0, nami.sec.nopac_compat=1), sleep/wake ok (4 AOSS sleeps, 2770ms total, err=0, cpu off_e=0/on_e=0, 921k PSCI idle resumes err=0), UI transition-bench sys21-1 (2 rounds) parity vs sys12-final2 (median-p50 11.1ms, display 9108/7049/0ms 0% little, rs 605/783/0ms 0% little, gpu busy 29%, key->disp 95ms, 4+v 3.1%, hitch3+ 6.3%), SpringBoard/touch/Wi-Fi en0/cellular sweetbb/audio ok, 365s (>6m) uptime with 0 panics / 0 CRASH. Host: test_sys21_cpu_topo.py 9/9, test_nami_fdt.py 5/5, NAMI_NO_DRIVERS=1 ok (6.27 MB, ISA ok), full build ok (7.35 MB, ISA ok), layer-audit ok (call:0, kpi:0, hw:5/0 new), xnu-diff-audit PASS. [no new learnings: Mechanism learnings already recorded in sched L1 and kernel L18 before pause; Pixel 5 RAM-boot r27-sys21-1 confirmed all mechanisms (SM7250 isar1=0x100001, 6E+2P FDT parity, AOSS sleep/wake) with no new surprises.]
