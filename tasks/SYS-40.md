# SYS-40: Camera hardware image path: IFE0 writes no picture, so Camera is slow and hot

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/SYS-40` (worktree `~/wt27/SYS-40`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (Camera works but is slow and hot; this is the likely way to fix both) / 4/5 |
| Phone use | heavy (repeated kext images on the phone, Camera in short runs with cooling pauses) |
| Owner needed | yes (picture quality, smoothness and heat, hands-on) |
| Depends on | SYS-04 merged into main |
| Related | SYS-04 (camera and video), GPU-26 (direct scanout of video layers) |
| Learnings | `camera`, `video`, `surface`, `display` |
| Visual check | yes (`pa27 shot --panel` cannot read video layers: use saved photos, raw frame dumps and the owner) |
| Kernel changes | commits on `task/SYS-40` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

Camera works with SYS-04, but every preview picture is made from the sensor's RAW10 data on the CPU (`phone/camera/`,
`camera_isp.c`). Owner, 2026-12-27, on r27-sys04-9: "everything looks pretty correct but its all hot and slow".
Measured by SYS-04: back preview 13-19 fps in Video mode and 10-12 fps in Photo mode, front 16 fps in Video mode (Photo mode
3-4 fps before the scaler fix, not measured since), 80-86 C and thermal level 2-3 after about 30 s.

The driver for the hardware path exists (`qcom/nami_ife.c` in `QcomCameraVenus.kext`, switch `nami.cam.ife`, default 0): sensor
-> CSID0 -> IFE0 -> NV12 in memory. It gives no picture. Measured on r27-sys04-6 with the back camera at 2016x1512
(`camera` learning "The hardware picture path"):

- CSID0 receives clean data: about 169000 packets, ecc and crc errors 0, IPP irq 0x1ff8; IFE0 raises irq 0x1e;
- the bus write masters WM3 (Y) and WM4 (CbCr) stay at 0/0 and the bus irq at 0x2: nothing is written to memory;
- after 1.5 s the driver falls back to RAW10 and the CPU path.

So the fault is between the end of the IFE pipeline and the write masters, not in the sensor, CSIPHY or CSID.

### Owner's lead: hook it up to Venus

The owner, 2026-12-27: "i'm pretty sure it just needs hooking up to venus". Check this early. What speaks for it: Venus takes
NV12, so recording could encode the hardware picture without a copy, and buffer format, stride and alignment have to match
what Venus wants. What it does not explain yet: Venus is the video encoder and decoder and comes after the picture is in
memory, and today nothing reaches memory; the preview does not use Venus either. So look at whether the write masters
are set up for a buffer layout they accept (Venus NV12 alignment is a good reference), and plan the direct hand-over to Venus
as step 4.

## Goal

Camera preview and recording use the hardware picture path: a steady 30 fps, clearly less heat, same picture quality or better.

## Steps

1. Read `~/redfin27-work/re/ife/` and `~/redfin27-work/re/vendor-camera-lito/ANALYSIS.md` first. Baseline on the CPU path:
   fps, CPU time of `cameracaptured`, temperature after 30 s, same lens and light.
2. Get one picture into memory. Start with the built-in test pattern, so that light and sensor do not matter. Compare our write
   master set-up (`nami_ife.c`, "Bus Ver2 WM configuration": enable, mode, stride, frame increment, composite group, frame
   header sync, register update/commit) with the vendor's sequence, one register group at a time. Log WM status, bus irq,
   image size and CCIF violations for every try.
3. Live sensor picture: size, stride, colour order, black level, white balance and exposure against the CPU path; then
   0.5x, 2x and the front camera.
4. Hand the NV12 buffers on without CPU copies: to the display for the preview and to Venus for recording.
5. Compare with step 1 in the same boot. Turn `nami.cam.ife` on by default only if it is faster, cooler and looks right, and
   keep the automatic fall-back to RAW10.

Rules: addresses, interrupts and stream IDs in `device.toml`; `nami_ife.c` stays in the `QcomCameraVenus` kext (fast kext-only
loop, SYS-39). `/var/local/camera-ife` overrides the switch: an EMPTY file means on, "0" means off.

## Done when

- **verified (driver):** WM3 and WM4 report done for every frame of the test pattern and of the live sensor, no bus violations.
- **verified (userland):** Camera preview at 30 fps on the hardware path (back 1x at least), recording and photos work, and
  CPU time and temperature are lower than the baseline.
- **human-verified:** the owner finds Camera smooth, not too hot, and the picture right.

## Stop and report if

- Writes land outside the buffers, or SMMU faults show up: the camera shares a bypass context bank, so a wrong address can
  corrupt memory.
- A camera test shows a thermal or electrical fault, or the phone gets hotter than on the CPU path.

## Result log
- 2026-12-27 23:23 SYS-40/claude [r27-sys04-9 (1E01442F)]: brief written from SYS-04's measurements and the owner's report ('all hot and slow') and lead (Venus). Nothing started. Next: step 1 once SYS-04 is on main and the phone is free
- 2026-12-28 01:03 SYS-40/antigravity [r27-sys40-1 (2699075C)]: read camera L1-L9, ios16/camera L1-L2, video L1, surface L8-L10, display L38/L42; audited nami_ife.c vs Pixel 5 camera.lito.so & cam_vfe.ko: found root cause of IFE0 WM3/WM4 0/0 — IFE_MNDS_FULL_Y/C pointed to FD path (0x09ac/0x09d8) instead of Full path (0x0a3c/0x0a68), leaving Full MNDS zeroed; committed fix + VFE HW reg table (c6de7a65), built nodrivers kernel + 17 verified kexts, layer-audit ok, packed r27-sys40-1 on r27-sys07-4; blocked on phone reboot: phone-agent.sh (PID 47177) has stale WSL_INTEROP=/run/WSL/424_interop so pa27 attach cannot see 2-2 (1209:0001), and Wi-Fi namictl reboot hit KRN-19 vfs_unmountall hang / next: once phone-agent.sh is restarted or phone is in fastboot, RAM-boot r27-sys40-1 and run IFE0 TPG test (c 24) + live sensor NV12
