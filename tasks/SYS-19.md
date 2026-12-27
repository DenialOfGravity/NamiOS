# SYS-19: Split Qualcomm FDT resolvers out of core/nami_fdt.c into qcom/

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-19` (worktree `~/wt27/SYS-19`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (makes `core/nami_fdt.{c,h}` a truly vendor-neutral DTB library so non-Qualcomm SoC drivers never touch `core/` or add global enum keys) / 2/5 |
| Phone use | light (one RAM boot verifying identical `nami.board.fdt_counts` `adt=135 fdt_resolved=122 diff=0`; boot slot untouched) |
| Owner needed | no |
| Depends on | `SYS-11`, `SYS-12`, `SYS-13` (all done) |
| Related | `SYS-13`, `SYS-14`, `SYS-15`, `SYS-17`, `SYS-24` |
| Learnings | `kernel`, `build` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-19` in `xnu/src/bsd/dev/nami/core/nami_fdt.{c,h}`, new `xnu/src/bsd/dev/nami/qcom/nami_qcom_fdt.c`, `xnu/src/bsd/conf/files`, `tools/test_nami_fdt.c` (AGENTS.md "NamiOS names and architecture") |

## Problem

`SYS-13`..`SYS-15` put both the generic flattened device-tree (FDT) parser and Qualcomm-specific lookup logic inside
`xnu/src/bsd/dev/nami/core/nami_fdt.c`:
- Interrupt translation hardcodes Qualcomm PDC (`qcom,pdc-ranges`) alongside standard ARM GIC SPI/PPI.
- Regulator parsing hardcodes Qualcomm `qcom,resource-name`, `qcom,pmic-id`, and `qcom,init-voltage`.
- The key resolver table (`nami_fdt_resolve_pa` / `irq` / `stream`) hardcodes Qualcomm compatibles (`qcom,smem`,
  `qcom,qmp-mbox`, `qcom,ipcc`, `qcom,tsens`, `qcom,llcc-*`, `qcom,csiphy`, `qcom,lmh-cpu-vdd`, etc.) inside `core/`.

Per `AGENTS.md`, `core/` must work on any phone without Qualcomm-specific knowledge. On a non-Qualcomm SoC (MediaTek,
Exynos, Tensor), `core/nami_fdt.c` should work untouched and let each SoC family register its own optional FDT
extensions (and let drivers probe their own `compatible` nodes directly).

## Goal

1. Keep `xnu/src/bsd/dev/nami/core/nami_fdt.{c,h}` as a **100% vendor-neutral FDT library**:
   - Generic DTB parsing, node traversal (`nami_fdt_find_compatible`, `nami_fdt_next_node`, path/phandle/parent),
     generic `reg` / `ranges` / `memory-region` / `*-gpios` / `status` / `operating-points-v2` helpers, and standard
     ARM GIC SPI/PPI interrupt translation.
   - Clean registration hooks in `core/nami_fdt.h` for vendor extensions:
     - Optional interrupt-controller translator (`nami_fdt_register_irq_domain(...)`, e.g. Qualcomm PDC)
     - Optional board-key resolver (`nami_fdt_register_soc_resolver(...)`, mapping `NAMI_PA_*` / `NAMI_IRQ_*` /
       `NAMI_STREAM_*` keys from FDT)
     - Optional vendor regulator name resolver (`nami_fdt_register_regulator_resolver(...)`)
2. Move all Qualcomm `qcom,*` FDT resolution logic out of `core/nami_fdt.c` into a new
   `xnu/src/bsd/dev/nami/qcom/nami_qcom_fdt.c` (gated by `optional config_nami_drivers` in `xnu/src/bsd/conf/files`),
   registered early via `STARTUP(TUNABLES)` (or right before `nami_fdt_init` runs its key resolution).
3. Keep `NAMI_NO_DRIVERS=1` linking and booting cleanly with zero Qualcomm FDT resolvers registered (resolving only
   generic GIC/CPU/memory/simple-framebuffer nodes).

## Steps

1. **Design & split (`core/nami_fdt.{c,h}` -> `qcom/nami_qcom_fdt.c`).** Check exact init timing (`nami_fdt_init` vs.
   `STARTUP(TUNABLES)` — ensure Qualcomm resolvers are registered before the first `nami_soc_{pa,irq,stream}()` lookup
   in early boot!). Add `qcom/nami_qcom_fdt.c` gated by `optional config_nami_drivers` in `xnu/src/bsd/conf/files`.
2. **Host unit tests (`tools/test_nami_fdt.c` / `tools/test_nami_fdt.py`).** Test BOTH modes on host:
   - Generic mode (no vendor resolver registered): standard FDT traversal, GIC SPI/PPI, generic regulator bounds, no
     crashes on Qualcomm DT nodes.
   - Qualcomm mode (`nami_qcom_fdt.c` linked): byte-exact same `122/135` key resolution on Pixel 5's DTB.
3. **Host builds & audits.** Verify `pa27 build xnu`, `NAMI_NO_DRIVERS=1` link (confirming `nami_qcom_fdt.o` is excluded),
   `layer-audit.py --check` (`call: 0, kpi: 0`), `xnu-diff-audit.py --check`, and `grep -i qcom core/nami_fdt.{c,h}`
   returns zero Qualcomm bindings.
4. **Pixel 5 RAM-boot verification.** Pack with a post-`SYS-13` base (`NAMIFDT` preserved), RAM-boot on Pixel 5, confirm
   `nami.board.source=adt+fdt`, `nami.board.fdt_counts` exact parity (`adt=135 fdt_resolved=122 diff=0`), and 5 min
   uptime with 0 panics / 0 CRASH and display/touch/Wi-Fi/cellular/audio all up.

## Done when

- **Host:** zero `qcom,` strings in `core/nami_fdt.{c,h}`; `test_nami_fdt.py` passes in both generic and Qualcomm modes;
  `NAMI_NO_DRIVERS=1` links cleanly without `nami_qcom_fdt.o`; `layer-audit.py --check` (`call: 0, kpi: 0`) and
  `xnu-diff-audit.py --check` pass.
- **verified (driver + userland):** Pixel 5 RAM-boot reports identical `nami.board.fdt_counts` (`diff=0`), 0 panics /
  0 CRASH, and normal Wi-Fi/display/touch/audio/cellular operation.

## Stop and report if

- Early boot (`PE_init_platform` before `STARTUP(TUNABLES)`) calls `nami_soc_pa()` before `nami_qcom_fdt.c` can
  register: handle via lazy re-resolution or an explicit `NAMI_FDT_EARLY_RESOLVER` linker section (`__DATA,__nami_fdt`)
  rather than calling `qcom/` by name from `core/`.

## Result log
- 2026-12-27 11:51 SYS-19/antigravity [r27-sys17-1 (5C2A3C8F)]: Steps 1-3 complete on host (task/SYS-19 528ccf87; read learnings: kernel L1-L16, build L1-L12; host-only, Pixel 5 untouched). Split Qualcomm PDC IRQ domain, RPMh regulator naming, and SYS-11 board-schema resolvers out of core/nami_fdt.{c,h} into qcom/nami_qcom_fdt.c (gated by optional config_nami_drivers in bsd/conf/files), using runtime registration hooks (nami_fdt_register_{irq_domain,regulator_resolver,soc_resolver}) plus early linker-section auto-registration (NAMI_FDT_EARLY_RESOLVER in __DATA_CONST,__nami_fdt) so resolvers run in PE_init_platform(FALSE) before nami_board_init_dt() lookups. Verified (host): grep -i qcom core/nami_fdt.{c,h} = 0 (and 0 qcom strings in nami_fdt.o); python3 tools/test_nami_fdt.py -v 5/5 PASS in both generic mode (core/nami_fdt.c only) and Qualcomm mode (exact 122/135 = 72 PA + 24 IRQ + 26 stream parity on merged Pixel 5 DTB, 0 diffs); normal XNU build builds/xnu/task_SYS-19-528ccf8744 ok (27s, ISA ok, __nami_fdt 32B); NAMI_NO_DRIVERS=1 build builds/xnu/task_SYS-19-528ccf8744-nodrivers ok (24s, ISA ok, nami_qcom_fdt.o excluded, __nami_fdt 0B); layer-audit --check call:0 kpi:0 hw:5(0 new); xnu-diff-audit --check PASS. Next: awaiting Pixel 5 access for Step 4 RAM-boot verification (pack with post-SYS-13 NAMIFDT base, confirm nami.board.fdt_counts adt=135 fdt_resolved=122 diff=0, 5 min uptime).
- 2026-12-27 12:10 SYS-19/antigravity [r27-sys19-1 (439F8EA9)]: merged: task/SYS-19 (5bc8e27a, tip ee4bcfaf) into main. Split Qualcomm PDC IRQ domain, RPMh regulator naming, and SYS-11 board-schema resolvers out of core/nami_fdt.{c,h} into qcom/nami_qcom_fdt.c (optional config_nami_drivers) with NAMI_FDT_EARLY_RESOLVER (__DATA_CONST,__nami_fdt) for PE_init_platform(FALSE) init. Verified (host): 0 qcom strings in core/nami_fdt.{c,h} and nami_fdt.o; tools/test_nami_fdt.py 5/5 PASS (generic + Qualcomm 122/135 Pixel 5 DTB parity); builds/xnu/task_SYS-19-ee4bcfafcb ok + NAMI_NO_DRIVERS=1 builds/xnu/task_SYS-19-ee4bcfafcb-nodrivers ok (nami_qcom_fdt.o excluded); layer-audit --check call:0 kpi:0 hw:5(0 new); xnu-diff-audit --check PASS. Verified (driver + userland): RAM-booted r27-sys19-1 (UUID 439F8EA9-7BAF-314C-83A4-D6474331F360, base r27-sys18-1) on Pixel 5; nami.board.fdt_counts='adt=135 fdt=0 fdt_resolved=122 diff=0', nami.board.missing='', nami.board.fdt_diff='', nami.gpu.caps Adreno 620, SpringBoard UI live (23 targets, 90 Hz), Wi-Fi en0 + cellular pdp_ip0 + BT + USB + MPSS/RPMh regulators + IOAudio2/sound + battery all up, 319.4s uptime with 0 panics / 0 CRASH. Left r27-sys19-1 RAM-running (boot slot untouched, zero temp overrides added, lease released; undo: RAM-boot r27-sys18-1 or power-cycle). [no new learnings: mechanism already recorded in kernel L17 during host close-out; Pixel 5 RAM-boot confirmed __DATA_CONST,__nami_fdt early registration cleanly with zero new surprises]
