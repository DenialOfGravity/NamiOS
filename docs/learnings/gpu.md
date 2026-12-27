# Learnings: gpu

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa27 learn gpu --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-27 04:09 · SYS-16/antigravity · r27-sys16-1 (9F250747) · observed
On Pixel 5 SM7250 downstream Android FDT, qcom,kgsl-3d0@3d00000 splits GPU OPPs across two nodes: child qcom,gpu-pwrlevel-bins/qcom,gpu-pwrlevels-{0,1,3} holds descending qcom,gpu-freq (Hz) per qcom,speed-bin (0 and 0x84: 625/500/400/275/0 MHz; 0x73: 540/400/275/0 MHz), while operating-points-v2 (gpu-opp-table) maps all 8 frequencies to their RPMh ARC voltage corner inside opp-microvolt (0x40=64, 0x80=128, 0xc0=192, 0x100=256, 0x140=320, 0x180=384) instead of upstream opp-level; qcom,gmu@3d6a000 has no operating-points-v2 so GMU OPP (200 MHz @ corner 48) falls back to the chip catalog.
Evidence: Pixel 5 PVT DTB (700572 B) + live RAM-boot r27-sys16-1 (UUID 9F250747): nami.gpu.chip_info opp(fdt:pwrlevels)=275@64,400@128,500@192,625@256 gmu(catalog)=200@48
