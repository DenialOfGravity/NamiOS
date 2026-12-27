# SYS-33: Extract NamiCoreCrypto.kext and NamiAMFI.kext to shrink Apple XNU crypto/AMFI diffs

| | |
|---|---|
| State | done |
| Owner | SYS-33/antigravity |
| Branch | `task/SYS-33` (worktree `~/wt27/SYS-33`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (replaces ~439 lines of BearSSL/PRNG patches across 6 Apple `libkern/crypto/` + `osfmk/prng/` files with a genuine drop-in `NamiCoreCrypto.kext` using Apple's stock `register_crypto_functions()` / `register_and_init_prng()` hooks, and packages NamiOS's AMFI MACF policy + `AppleMobileFileIntegrity` IOService + entitlements parser as a drop-in `NamiAMFI.kext` — mirroring Apple's own stock iOS kext split and making future iOS 28 XNU rebases cleaner) / 4/5 |
| Phone use | medium (QEMU `virt` proof first, then one clean Pixel 5 RAM-boot proving both `NAMI_NO_DRIVERS=1` + `NamiCoreCrypto.kext` + `NamiAMFI.kext` + `qcom-sm7250.kext` + `periph-redfin.kext` AND monolithic build boot cleanly with Touch ID, Keychain/entitlements, PosterBoard/lsd, Wi-Fi, and 5-min uptime; boot slot untouched) |
| Owner needed | no (unless the Pixel 5 is currently in active device maintenance/repartitioning — coordinate via `pa27 holder`) |
| Depends on | `SYS-31` (done — multi-kext C + C++ `OSMetaClass` drop-in kext boot + `tools/build-device-kexts.py` + `tools/mk-release.py`) |
| Related | `KRN-03` (XNU diff hygiene), `SYS-29`, `SYS-31` |
| Learnings | `kernel`, `build`, `tooling`, `userland` |
| Visual check | no |
| Kernel changes | commits on `task/SYS-33` in `xnu/src` |

## Problem

In `tools/xnu-diff-audit.py`, two of our eight modified Apple XNU topics stand in for closed-source kexts that Apple
itself ships as loadable/prelinked kexts on stock iOS:

1. **`crypto` (`+439/-9` across 6 stock Apple files):**
   - `xnu/src/libkern/crypto/corecrypto_aes.c` (`+15/-4`)
   - `xnu/src/libkern/crypto/corecrypto_md5.c` (`+58/-0`)
   - `xnu/src/libkern/crypto/corecrypto_rand.c` (`+90/-0`)
   - `xnu/src/libkern/crypto/corecrypto_sha1.c` (`+58/-0`)
   - `xnu/src/libkern/crypto/corecrypto_sha2.c` (`+70/-5`)
   - `xnu/src/osfmk/prng/prng_random.c` (`+148/-0`)
   Because stock XNU already provides `register_crypto_functions(const crypto_functions_t funcs)`
   (`libkern/crypto/register_crypto.c`) and `register_and_init_prng(struct cckprng_ctx *ctx, const struct cckprng_funcs *funcs)`
   (`osfmk/prng/prng_random.c`), patching BearSSL/PRNG fallbacks directly into those 6 Apple files is unnecessary once
   a kext can register both tables before `vm_map_store_crypto_init()` (`STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE)`).
   Note: `nami_kext_early_init()` and `nami_kext_apply_protections()` already execute BEFORE `STARTUP_SUB_TUNABLES`
   -> `STARTUP_SUB_ZALLOC` -> `STARTUP_SUB_EARLY_BOOT`.

2. **AMFI stand-in (`bsd/kern/sweet_amfi.c`, `iokit/Kernel/arm/nami/NamiAMFI.cpp`, `iokit/Kernel/arm/nami/NamiEntitlements.cpp`):**
   - Stock iOS implements `AppleMobileFileIntegrity` (`amfi_interface_register()` + MACF `mac_policy_register()` +
     `AppleMobileFileIntegrity` IOKit `IOService`/UserClient) as a kext.
   - Extracting our generic AMFI stand-in into `NamiAMFI.kext` cleanly decouples it from the base kernel while
     keeping minimal safety hooks in `kern_cs.c` (`cs_invalid_page` keeping `CS_VALID` for Keychain `-34018`) and
     `kern_trustcache.c` (`trust_cache_runtime_init` coping with `amfi->TrustCache.version < 2`) untouched unless
     they can be cleanly satisfied through the AMFI interface itself without breaking `securityd` or `lsd`.

## Goal

1. **`NamiCoreCrypto.kext`:**
   - Implement a generic, platform-independent `NamiCoreCrypto.kext` (backed by BearSSL + ChaCha/SplitMix/hardware-seeded
     PRNG) that registers with stock XNU via `register_crypto_functions()` and `register_and_init_prng()` at early boot
     (before `vm_map_store_crypto_init()` and any early `SHA`/`AES`/`MD5`/`PRNG` caller).
   - Shrink the Apple-file diff in `libkern/crypto/corecrypto_{aes,md5,rand,sha1,sha2}.c` and `osfmk/prng/prng_random.c`
     as close to **0 lines** as safely possible (verify every early caller before `STARTUP_SUB_EARLY_BOOT` — e.g.
     `early_random()` — so nothing dereferences a NULL `g_crypto_funcs` or `prng_fns` pointer).
   - Keep a clean build toggle (e.g. `config_nami_corecrypto` / `NAMI_EXTERNAL_CORECRYPTO=1` or default-compiled-in
     with drop-in kext override / removal mode) so monolithic builds AND `NAMI_NO_DRIVERS=1` + drop-in kext builds
     both work seamlessly without breaking `tools/qemu-smoke.py`!

2. **`NamiAMFI.kext`:**
   - Package NamiOS's AMFI interface (`sweet_amfi.c` -> `nami_amfi.c`), MACF policy (`mac_policy_register`),
     `AppleMobileFileIntegrity` IOService (`NamiAMFI.cpp`), and `NamiEntitlements.cpp` as a standalone generic drop-in
     `NamiAMFI.kext` (C + C++ `OSMetaClass`), cleanly selectable out of the base kernel (`config_nami_amfi` /
     `NAMI_EXTERNAL_AMFI=1` or equivalent) while keeping monolithic builds intact.
   - Audit `kern_cs.c`, `kern_trustcache.c`, and `lockdown_mode.c`: remove any dead/redundant lines if `NamiAMFI.kext`
     subsumes them, and keep any genuinely required base-kernel hooks minimal and documented (never break Keychain
     `CS_VALID`, `lsd` extension cache, or `PosterBoard`).

3. **Tooling & Release Pack Integration:**
   - Support building `NamiCoreCrypto.kext` and `NamiAMFI.kext` via `tools/mk-nami-kext.py` / `tools/build-device-kexts.py`
     (e.g. as generic/base kexts alongside device kexts in `devices/redfin/kexts.toml` or a shared generic kext spec),
     and ensure `tools/mk-release.py` + `tools/qemu-smoke.py` + `tools/tests/test_nami_kext.py` test them cleanly.

## Steps

1. **Audit early-boot call order & crypto/AMFI symbol surfaces:**
   - Trace every caller of `g_crypto_funcs`, `corecrypto_{aes,md5,rand,sha1,sha2}.c`, `prng_random.c`, `early_random()`,
     `amfi_interface_register()`, and `mac_policy_register()` during XNU boot (from `arm_init` through `bsd_init`).
   - Verify whether `nami_kext.c` needs a `STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, ...)` dispatch phase (or earlier
     dispatch in `STARTUP_SUB_TUNABLES`) so `NamiCoreCrypto.kext` registers before `vm_map_store_crypto_init()` and
     `prng_init()`.
   - Verify all symbols needed by `NamiCoreCrypto.kext` and `NamiAMFI.kext` against Apple's `xnu/src/config/*.exports`
     and `tools/nami-core.exports` (add any missing wrappers cleanly to `core/nami_kpi.{h,c}` with a `# why` comment
     if needed; keep `layer-audit.py` at `call: 0, kpi: 0`).

2. **Implement `NamiCoreCrypto.kext` & shrink the 6 Apple crypto files:**
   - Build a clean `crypto_functions_t` + `cckprng_funcs` provider using our existing BearSSL implementation, calling
     stock `register_crypto_functions()` and `register_and_init_prng()`.
   - Remove the direct BearSSL/PRNG `#if defined(ARM64_BOARD_CONFIG_SWEET)` fallback implementations from
     `corecrypto_{aes,md5,rand,sha1,sha2}.c` and `prng_random.c` (keeping only whatever tiny guard is provably needed
     for pre-kext `early_random()` if any, documented clearly).
   - Verify `NAMI_NO_DRIVERS=1` + `NamiCoreCrypto.kext` boots cleanly on QEMU `virt` (`tools/qemu-smoke.py`) and passes
     SHA-1 / SHA-256 / MD5 / AES-CBC / `cckprng` self-tests.

3. **Implement `NamiAMFI.kext`:**
   - Make `sweet_amfi.c` + `NamiAMFI.cpp` + `NamiEntitlements.cpp` build cleanly both in-tree (monolithic) and as a
     standalone drop-in `NamiAMFI.kext` (C + C++ `OSMetaClass` + MACF `mac_policy_register()` + `amfi_interface_register()`).
   - Verify on QEMU `virt` that `NAMI_NO_DRIVERS=1` + `NamiCoreCrypto.kext` + `NamiAMFI.kext` activates both kexts,
     registers `AppleMobileFileIntegrity` and the AMFI MACF policy, and reaches BSD root-wait with 0 panics.
   - Audit `kern_cs.c`, `kern_trustcache.c`, and `lockdown_mode.c` and trim any redundant code cleanly without
     regressing `CS_VALID` or trust-cache null-safety.

4. **Host tests, audits & release-pack integration:**
   - Add host unit tests in `tools/tests/test_nami_kext.py` covering `NamiCoreCrypto.kext` and `NamiAMFI.kext`.
   - Run `python3 tools/xnu-diff-audit.py --check` and record the exact before/after Apple-file line delta in `crypto`
     and `vfs-amfi-sandbox`.
   - Restore a full-driver build in `xnu-slot-0` (`40814549`) and pass `python3 tools/layer-audit.py --check`,
     `python3 tools/check-nami-abi.py --check`, `python3 tools/validate-repo.py`, `tools/tests`, and `pytest -q installer/tests`.

5. **Live Pixel 5 verification (only when Pixel 5 is free in `pa27 holder`!):**
   - RAM-boot `r27-sys33-1` (base: post-SYS-13 image such as `r27-sys31-1` or `r27-sys32-1`, per learning `f194fb68`)
     using `NAMI_NO_DRIVERS=1` (crypto/AMFI externalized) + `NamiCoreCrypto.kext` + `NamiAMFI.kext` +
     `qcom-sm7250.kext` + `periph-redfin.kext`.
   - Verify `nami.board.kexts` lists all 4 kexts, `AppleMobileFileIntegrity` is published in `ioreg`, `SpringBoard` +
     `PosterBoard` + `lsd` + `securityd` (Keychain/entitlements) + `biometrickitd` (Touch ID) + Wi-Fi + Metal + 90 Hz
     display all run cleanly for >=5 min with **0 panics / 0 CRASH**.
   - Also confirm monolithic `build.sh xnu` builds cleanly and passes `layer-audit.py --check`.

## Done when

- `tools/xnu-diff-audit.py --check` shows the `crypto` topic reduced dramatically (BearSSL/PRNG fallback blocks removed
  from stock Apple `libkern/crypto/corecrypto_*.c` and `osfmk/prng/prng_random.c`), with 0 uncategorized files.
- `NamiCoreCrypto.kext` and `NamiAMFI.kext` build via `tools/mk-nami-kext.py` / `tools/build-device-kexts.py` and boot
  cleanly on QEMU `virt` (`NAMI_NO_DRIVERS=1`) and live Pixel 5 (`r27-sys33-1`, >=5 min uptime, 0 panics / 0 CRASH,
  userland verified: `SpringBoard`, `PosterBoard`, `lsd`, `securityd`, `biometrickitd`, Wi-Fi, 90 Hz Metal).
- All host audits (`layer-audit.py --check`, `check-nami-abi.py --check`, `xnu-diff-audit.py --check`,
  `validate-repo.py`) and test suites (`tools/tests`, `installer/tests`) pass with full-driver `xnu-slot-0` restored.

## Stop and report if

- A `corecrypto` or `prng` caller executes *before* `nami_kext_early_init()` / W^X protection in `arm_init`, making a
  zero-line Apple diff unsafe without an earlier kext-activation stage: document the exact early call stack and keep
  only the minimal safe stub in Apple's file.
- Another session (such as the owner's Pixel 5 repartitioning maintenance session) is using the Pixel 5: finish all
  host + QEMU `virt` work, checkpoint `--state paused`, and wait cleanly until `pa27 holder` is idle.
- Never flash the boot slot, push to GitHub, or publish a GitHub Release without explicit owner approval.

## Result log
- 2026-12-27 18:35 SYS-33/antigravity [r27-sys32-1 (BCCC7018)]: audit done: read kernel L14/L17/L19/L20/L22/L23, build L4/L7/L9/L10/L11/L12/L13/L14, tooling L71-L74, userland L1/L3; baseline crypto +439/-9 (6 Apple files) can drop to 0 lines via NamiCoreCrypto.kext + STARTUP(EARLY_BOOT, RANK_FIRST) kext dispatch before vm_map_store_crypto_init(); NamiAMFI.kext needs only 2 small core/nami_kpi wrappers + bsd_init policy hook; FS-07 holds exclusive phone lease so doing all host+QEMU work first
- 2026-12-27 18:54 SYS-33/antigravity [r27-sys32-1 (BCCC7018)]: host+QEMU complete on task/SYS-33 (d7035258); paused awaiting Pixel 5 (FS-07 holds exclusive lease). Verified (host+QEMU): Apple crypto topic 6 files +439/-9 -> 0 files +0/-0 (total churn 3692 -> 3213, build +310/-31 -> +276/-32); NamiCoreCrypto.kext (33 KiB, 446 relocs) + NamiAMFI.kext (63 KiB, 1224 relocs) + qcom-sm7250.kext + periph-redfin.kext all compile/prelink clean against NAMI_NO_DRIVERS=1 (0 crypto/AMFI/driver symbols); 4 QEMU virt 4-CPU boots PASS 0 panics (default auto-crypto 2.44s, crypto+AMFI 2.31s, all 4 kexts 2.35s, monolithic 6.36s, KAT selftest + AppleMobileFileIntegrity + MACF policies verified); full-driver xnu-slot-0 restored (builds/xnu/task_SYS-33-d7035258ab); layer-audit call:0 kpi:0 hw:5/0, xnu-diff-audit PASS, check-nami-abi PASS, validate-repo PASS, tools/tests 37/37, test_nami_names 7/7, installer/tests 23/23, mk-release.py 4-kext OSS pack PASS. Next once pa27 holder is idle: RAM-boot r27-sys33-1 (base r27-sys32-1, MKPAYLOAD_DIR=/home/rory/wt27/SYS-33/tools, NAMI_NO_DRIVERS=1 + 4 kexts), verify >=5 min clean uptime + SpringBoard/PosterBoard/lsd/securityd/biometrickitd/Wi-Fi/90Hz Metal + nami.board.kexts, then merge task/SYS-33 into local main.
- 2026-12-27 19:35 SYS-33/antigravity [r27-sys33-1 (F4D37094)]: merged: task/SYS-33 (2258a0dc, branch tip d7035258) into local main. Verified (userland + driver + QEMU + host): Pixel 5 RAM-boot r27-sys33-1 (kern.uuid F4D37094-49C8-3023-94E6-936ED64EED18, NAMI_NO_DRIVERS=1 + NamiAMFI/NamiCoreCrypto/periph-redfin/qcom-sm7250 kexts, ufsroot=userdata) ran 318s+ (klog 344s) with panic 0 / CRASH 0, thermal 0; nami.board.kexts=NamiAMFI@1.0.0,NamiCoreCrypto@1.0.0,periph-redfin@1.0.0,qcom-sm7250@1.0.0; NAMI CRYPTO KAT OK + WLAN crypto selftest OK + en0 192.168.1.90 active; AppleMobileFileIntegrity=1 (trust cache query trusted) + NamiEntitlements=399; SpringBoard/backboardd/PosterBoard/lsd/securityd/biometrickitd/wifid all stable on boot PIDs; 90 Hz Metal (all on hm, fb_frames=3352). Apple crypto topic reduced +439/-9 (6 files) -> +0/-0 (0 files); layer-audit call:0 kpi:0 hw:5/0, xnu-diff-audit PASS, check-nami-abi PASS, validate-repo PASS, tools/tests 37/37, test_nami_names 7/7, installer/tests 23/23, 4 QEMU virt boots PASS. Left RAM-booted r27-sys33-1 running on phone (0 temp overrides added; reboot returns to untouched flashed r27-pwr27-userdata).
