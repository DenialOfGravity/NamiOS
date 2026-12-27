# SYS-15: Generic Qualcomm modem/IPA, WCN399x Wi-Fi/BT, ADSP audio routing, and DWC3 USB drivers

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-15` (worktree `~/wt27/SYS-15`) |
| Priority | tier 3 of 4 |
| Value / complexity | 4/5 (makes our integrated Qualcomm connectivity, ADSP audio transport and USB gadget drivers reusable across same-family Snapdragon phones via version tables and FDT/board config) / 4/5 |
| Phone use | heavy (one RAM boot per subsystem: cellular data/voice, Wi-Fi, BT, speaker/mic audio, USB-Ethernet; boot slot untouched) |
| Owner needed | yes, once at the end: SIM unlock + cellular data/voice check, BT audio check, speaker/mic check |
| Depends on | `SYS-11`, `SYS-12`, `SYS-13`, `SYS-14` (`nami_geni`, `nami_tlmm`) |
| Related | `SYS-07`, `PWR-03`, `TEL-07`, `TEL-09` |
| Learnings | `cellular`, `wifi`, `bluetooth`, `audio`, `usb`, `kernel` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-15` in `xnu/src/bsd/dev/nami/qcom/` and `periph/` (AGENTS.md "NamiOS names and architecture") |

## Problem

Several major Qualcomm subsystem drivers already speak standard Qualcomm protocols, and `SYS-11`/`SYS-13` already
handle their addresses, IRQs and SMMU stream IDs — yet a few remaining hardcoded chip/board assumptions tie each one to
Pixel 5:

| Subsystem | Files | What is already generic | What is still Pixel 5 / SM7250 specific |
|---|---|---|---|
| Integrated Modem + IPA | `qcom/sweet_mpss.c`, `qcom/sweet_ipa.c` | PAS boot, SMP2P, QMP, GLINK/QRTR/QMI, EFS serving (serves that phone's own calibration/IMEI partitions untouched), reads `IPA_COMP_HW_VERSION` | Rejects any IPA version != `4.7` (`0x40070000`); hardcodes IPA 4.7 shared-RAM section map (`0x288`/`0x488`/`0x688`/`0x27d8`), GSI v4.5 channel layout, and `PAS_MODEM`/`PAS_IPA` / SMP2P IDs |
| WCN399x SNOC Wi-Fi | `qcom/sweet_wlan.c` | QMI WLFW (`0x45`), CE rings, ATH10K HTT/WMI, `redwood_apple80211` | Hardcoded `BDF_PATH` (`bdwlan-redfin.bin`), regulator list, and CE IRQ/MSA assumptions |
| WCN399x UART BT | `qcom/sweet_bt.c` | Reads `SOC_ID` over EDL and formats `crbtfw%02x.tlv` / `crnv%02x.bin` dynamically | Hardcoded regulator array `ldo[]` and Pixel 5 UART SE5 wiring |
| ADSP Audio & Voice | `qcom/sweet_sound.c`, `sweet_voice.c`, `sweet_mic.c` | Q6 APR/AFE/ADM/ASM and CVD MVM/CVS/CVP protocols | Hardcoded AFE ports (`0x9040` QUIN_TDM_RX_0, `0x9001` PRI_TDM_TX_0), bit clocks (`0x208`, `0x200`), TDM slot count/mask, LPI/APPS GPIOs, and Realtek ALC5513 mic codec mixed directly into `sweet_mic.c` |
| DWC3 USB Gadget | `qcom/sweet_usb.c` | Synopsys DWC3 gadget core + CDC-ECM / USB-Ethernet | Hardcoded SM7250 GCC reset/clock offsets (`0x0f000`/`0x12000`/`0x50000`), QUSB2 femto PHY tuning sequence, and `ldoa5`/`ldoa12`/`ldoa2` regulator names |

*(Note: `sweet_ufs.c`, `sweet_qsee.c`, `sweet_bb.c`, `sweet_adsp.c` and `sweet_sensors.c` already use standard UFSHCI,
QSEECOM, SMEM/IPCC/GLINK/QRTR, PAS and ADSP SEE QMI protocols and need no separate driver rewrite once `SYS-11`/`SYS-13`
supply their FDT resources.)*

## Goal

Each driver above becomes reusable across its Qualcomm hardware family — configured from hardware version probes,
FDT (`SYS-13`) and minimal board tables in `device.toml` — without changing Pixel 5 behaviour.

**Not in this task (and explicitly out of scope):**
- External PCIe modems (e.g. X55 on SD865) or PCIe Wi-Fi (QCA6390/WCN6855): those need a Qualcomm PCIe RC + MHI
  transport driver, though our upper QMI/QMUX/WMI/Apple80211 layers remain reusable.
- Adding and testing IPA versions other than 4.7 without hardware: build the clean version-keyed descriptor structure
  for 4.7 now so adding 4.2/4.5/4.9/4.11 on a second phone is a pure data entry (like Linux `drivers/net/ipa/ipa_data-*.c`).
- Supporting non-WCN399x Bluetooth chips or non-Qualcomm audio DSPs.

## Design

- **Modem + IPA (`sweet_mpss.c`, `sweet_ipa.c`):**
  - Read `PAS_MODEM` / `PAS_IPA`, `SMP2P` SMEM item IDs, and reserved memory regions from FDT (`qcom,mss`, `qcom,ipa`).
  - Extract IPA 4.7 / GSI 4.5 constants (shared-memory partition offsets, endpoint/channel counts, header/filter table
    limits) into a `struct nami_ipa_data` table keyed by `IPA_COMP_HW_VERSION` (read from hardware at probe). On an
    unlisted IPA version, log the detected version clearly and decline to start mobile data instead of touching
    unknown registers.
- **WCN399x Wi-Fi (`sweet_wlan.c`):**
  - Read board-data filename from `/chosen/nami-board` (`[firmware].wlan_board_data`, falling back to `bdwlan.bin` in
    `/private/var/local/fw/modem/`), and read WCSS/MSA/SMMU/CE IRQs/regulators from FDT (`qcom,icnss`).
- **WCN399x BT (`sweet_bt.c`):**
  - Read regulator supply names/voltages from FDT (`qcom,wcn3990-bt` / `qcom,wcn3991-bt`) and obtain its UART handle
    from `nami_geni` (`SYS-14`).
- **ADSP Audio & Voice (`sweet_sound.c`, `sweet_voice.c`, `sweet_mic.c`):**
  - Split the Pixel-5-specific Realtek ALC5513 mic codec out into `periph/nami_rt5514.c` behind a tiny codec ops hook
    (or board-selected codec), leaving Q6 AFE TX capture generic.
  - Move AFE RX/TX port IDs, group IDs, bit-clock IDs, TDM/MI2S format/slot masks, and LPI/APPS TDM pin descriptors
    into board config (`device.toml` `[audio]` / ADT) so phones wired to PRI/SEC/TERT/QUIN TDM or SLIMbus/SoundWire
    reuse the same Q6 AFE/ADM/ASM/MVM/CVS/CVP code.
- **DWC3 USB (`sweet_usb.c`):**
  - Separate the standard Synopsys DWC3 gadget engine from the SoC glue (`usb_soc_glue`: regulator names, GCC clock/BCR
    offsets, QUSB2 PHY register sequence).
  - Read regulators from FDT (`qcom,dwc3` / `qcom,qusb2-phy`), and when ABL has already left USB clocks & PHY running
    (the normal fastboot-boot case), allow a "warm attach" path that skips SoC-specific GCC/PHY reset on unfamiliar
    SoCs instead of hard-failing.

## Steps

Commit and RAM-boot after each numbered step. Keep USB-Ethernet working first so `pa27` stays fast!

1. **DWC3 USB split (`sweet_usb.c`).** Separate SoC GCC/PHY glue from DWC3 core; read regulators from FDT; verify
   cold/warm USB-Ethernet attach and sustained bulk transfer (no `USB-01` regressions).
2. **Modem + IPA version table (`sweet_mpss.c`, `sweet_ipa.c`).** Move IPA 4.7 / GSI 4.5 constants into
   `struct nami_ipa_data` keyed by `IPA_COMP_HW_VERSION`; move PAS/SMP2P/memory config to FDT. Verify cellular
   registration, data (`pdp_ip0`) and clean fail-closed logging if a synthetic unknown version is tested.
3. **WCN399x Wi-Fi & BT (`sweet_wlan.c`, `sweet_bt.c`).** Move `bdwlan` path to board config and Wi-Fi/BT regulators +
   UART binding to FDT / `nami_geni`. Verify Wi-Fi scan/join/throughput and BT scan/A2DP.
4. **ADSP audio/voice & ALC5513 split (`sweet_sound.c`, `sweet_voice.c`, `sweet_mic.c`).** Extract `periph/nami_rt5514.c`
   and parameterize AFE RX/TX port/clock/TDM/LPI-pin descriptors from board config. Verify media playback, Voice Memos
   recording, and two-way voice call audio.
5. **Audit.** Run `layer-audit.py --check` and `xnu-diff-audit.py --check`.

## Done when

- **Host:** `layer-audit.py --check` and `xnu-diff-audit.py --check` pass; none of the five drivers hardcodes
  `redfin` filenames, SM7250 regulator names, or unguarded single-chip IPA constants.
- **verified (driver):** USB, MPSS/IPA, WCN399x Wi-Fi/BT, and ADSP sound/mic/voice all probe cleanly from FDT/board
  data with zero panics or new CRASH lines in 5 minutes.
- **verified (userland):** USB-Ethernet (`pa27`), Wi-Fi join + traffic, cellular data (`pdp_ip0`), Voice Memos mic
  recording, and media playback work as before.
- **human-verified:** speaker/mic quality, Bluetooth audio, and a two-way cellular voice call confirmed by the owner.

## Stop and report if

- Separating `sweet_usb.c` breaks USB-Ethernet early recovery or re-introduces the bulk-IN wedge (`USB-01`).
- Active branches (`SYS-07`, `PWR-03`, `TEL-07`, `TEL-09`) touch `sweet_bt.c`, `sweet_wlan.c` or `sweet_ipa.c`: merge
  or coordinate before editing those files.
- Splitting ALC5513 out of `sweet_mic.c` breaks the SE7 I2C sharing with `sweet_nfc.c` (`SYS-14` `nami_geni` should
  own SE7 first).

## Result log
- 2026-12-27 05:02 SYS-15/antigravity [r27-sys12-final2 (358130A0)]: Read learnings: cellular L37/L30, wifi L10, bluetooth L3, audio L4, usb L4/L7-L9, kernel L7-L9/L12, build L10-L11. Completed Steps 1-3 host-side on task/SYS-15 (421c723d, 9c946067, 6526cedd), conflict-free with SYS-12 (did not touch sweet_mic.c, sweet_geniuart.c, or layer-audit.allow; zero phone contact). Step 1: added nami_fdt_get_regulator()/nami_fdt_find_regulator() (tested via tools/test_nami_fdt.py), FDT-backed bounds in sweet_rpmh_vreg_enable(), separated SM7250 GCC/PHY glue into struct usb_soc_glue in sweet_usb.c with FDT HS/SS regulators + param-override-seq + warm-attach path for unfamiliar SoCs. Step 2: extracted IPA 4.7/GSI 4.5 constants into version-keyed struct nami_ipa_data in sweet_ipa.{h,c} (clean fail-closed on unknown COMP_HW_VERSION + nami.net.ipa_hw_ver + nami_ipa_test_ver override) and moved PAS IDs, SMP2P items/doorbell, ARC rails, and IPA FW memory config to FDT in sweet_mpss.c. Step 3: packed [firmware].wlan_board_data into /chosen/nami-board (mkadt.py + nami_board_dt.c + nami.board.wlan_bdf), moved sweet_wlan.c BDF/rails/MSA size to board/FDT, moved sweet_bt.c rails/SW_CTRL GPIO to FDT, and bound BT UART through nami_geni_uart_get() in nami_geni.{h,c}. Verified host-only: pa27 build xnu task/SYS-15 -> builds/xnu/task_SYS-15-6526ceddd4/kernel.development.nami.gz ok (26 s, ISA ok), full layer-audit.py --check ok (0 new call/hw/kpi), xnu-diff-audit.py --check PASS, test_nami_fdt.py ok. Pausing cleanly because SYS-12 still holds exclusive lease on Pixel 5 and has not merged to main yet. Next: once SYS-12 merges, rebase/merge main into task/SYS-15, RAM-boot and verify Steps 1-3 on Pixel 5 (USB-Ethernet + cold/warm, MPSS/IPA + pdp_ip0 + synthetic unknown version fail-closed, WCN399x Wi-Fi/BT), then implement and verify Step 4 (ADSP audio/voice + periph/nami_rt5514.c extraction).
- 2026-12-27 11:20 SYS-15/antigravity [r27-sys15-final (59092565)]: Steps 1-4 implemented on task/SYS-15 (HEAD 02270f2a), host-audited (layer-audit: call=0 hw=5(0 new) kpi=0; xnu-diff-audit: PASS; NAMI_NO_DRIVERS=1 linked cleanly without nami_rt5514.o; test_nami_fdt 2/2 OK; merge-check SYS-15 ok), and RAM-boot verified (driver+userland) on Pixel 5 via r27-sys15-final (UUID 59092565-C2A9-3F12-806B-B6B039BACA96, panic=0 CRASH=0, fb_frames=1508, nfc_id=4). Verified: (1) USB DWC3 warm+cold (sweetusb=3 on r27-sys15-test) + 32 MB bulk transfer (0 new stuck/reattaches); (2) MPSS/IPA v4.7 FDT/table (pdp_ip0 10.34.21.47 + IPv6, VoLTE IMS reg=2, 0 mmio refused) + synthetic fail-closed nami_ipa_test_ver=0x40090000 on r27-sys15-test; (3) WCN399x Wi-Fi (nami.board.wlan_bdf=bdwlan-redfin.bin, 5 FDT rails, en0 active, nettest HTTP 200) + BT (4 FDT rails, sw_ctrl=73, nami_geni 3Mbd, bt_ready=1, bluetoothd 59P/58P); (4) periph/nami_rt5514.c split + board ADT audio-cfg (NAU1 220B) across sweet_sound/sweet_voice/sweet_mic (RX 0x9040 iOS audio peak 6604, TX 0x9001 + RT5514P live /dev/redwood-mic capture 48000 frames/s 0 errors, clean teardown). Left r27-sys15-final RAM-running on Pixel 5 (no temp overrides; undo via pa27 boot r27-sys12-final2); exclusive lease released. Next: awaiting OWNER ACTION hands-on verification (SIM unlock + cellular data/voice call, BT audio, speaker/mic) before merging task/SYS-15 to main.
- 2026-12-27 11:25 SYS-15/antigravity [r27-sys15-final (59092565)]: merged: task/SYS-15 (02270f2a, merge 63692fab) into main. Human-verified by owner on r27-sys15-final (UUID 59092565-C2A9-3F12-806B-B6B039BACA96, 7.4+ min uptime, 0 panics, 0 CRASH): cellular, speaker, and mic confirmed; Bluetooth scanning confirmed (full BT audio hands-on deferred by owner). Agent-verified (driver+userland): USB warm+cold+32MB transfer, MPSS/IPA v4.7 + synthetic fail-closed, WCN399x Wi-Fi/BT, periph/nami_rt5514.c split + board ADT audio-cfg. Host audits: layer-audit call=0 hw=5(0 new) kpi=0, xnu-diff-audit PASS, NAMI_NO_DRIVERS=1 linked cleanly. Left r27-sys15-final RAM-running on Pixel 5 (no temp overrides; undo via pa27 boot r27-sys12-final2). [no new learnings: Learnings already recorded before paused checkpoint (kernel L13, tooling MKPAYLOAD_DIR); only owner confirmation, merge, and close-out since pause.]
