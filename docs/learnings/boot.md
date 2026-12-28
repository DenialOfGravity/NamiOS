# Learnings: boot

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa27 learn boot --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-28 03:03 · INS-03/antigravity · r27-sys40-8 (F8C188F9) · inferred
On iOS 27.3, reboot(RB_HALT) (0x08) routes through bsd/kern/kern_xxx.c:reboot() -> reboot_kernel() -> host_reboot(HOST_REBOOT_HALT) -> halt_all_cpus(FALSE) -> PEHaltRestart(kPEHaltCPU) -> NamiPlatformExpert::sweet_halt_restart(kPEHaltCPU), which clears PMIC reboot reason (0x00) and IMEM cookie, sets PM8150 PS_HOLD=SHUTDOWN (0x4), and calls sweet_psci_system_off() with no MACF system_check_reboot block for root/setuid callers; by contrast, flame-cmd.py reboot (UDP 5141 in bsd/dev/nami/qcom/nami_usb.c:3304) triggers PSCI SYSTEM_RESET directly without clearing the shim's PMIC bootloader reason (0x02), so USB to-fastboot always enters fastboot regardless of nami.power.reboot_fastboot (extends ios16/boot L2).
Evidence: source trace at task/INS-03 f0986b71: xnu/src/bsd/kern/kern_xxx.c:106, kern_shutdown.c:359, osfmk/kern/machine.c:217, osfmk/arm64/machine_routines.c:941, iokit/Kernel/arm/nami/NamiPlatformExpert.cpp:205, bsd/dev/nami/qcom/nami_usb.c:3304
