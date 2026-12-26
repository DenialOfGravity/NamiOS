# USR-19: Standalone on-device iCloud sign-in (Absinthe/NAC), smooth Settings & clean Sign Out

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/USR-19` (worktree `~/wt27/USR-19`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (replaces `appleid-construct` promotion with real `setup.icloud.com` iCloud sign-in, fixes spinning Settings iCloud menus, and makes Settings Sign Out clean and non-hanging) / 4/5 |
| Phone use | medium (deploy `naminacd` + `sweet_icloud_shim.dylib`, test `--test-once` NAC handshake, live Settings iCloud sign-in/menus/sign-out) |
| Owner needed | yes (hands-on Settings iCloud sign-in / iCloud menu / Sign Out verification with owner's Apple ID) |
| Depends on | `USR-13` (done — `FairPlayIOKit` + `adid` GSA Anisette + `kern.sweet_exec_inject` / `nami.sec.exec_inject`) |
| Related | `USR-13`, `USR-18` |
| Learnings | `swfp`, `userland`, `macho`, `launchd` |
| Visual check | no |
| Kernel changes | add `sweet_icloud_shim.dylib` targets to `xnu/src/bsd/dev/nami/core/sweet_exec_inject.c` default list (zero modified Apple binaries on disk) |

## Scope and permission

- Owner explicitly asked (2026-12-26) to start a new task wiring up the standalone iCloud login fix (Absinthe/NAC) plus the smoother Settings (`cdpd`, BAA/non-SEP, IDS timeout) and clean Sign Out hooks inspired by `tiann/iauth`, keeping zero Apple binaries in git and zero modified Apple binaries on disk.

## Plan

1. **Build dependencies (out-of-git under `~/redfin27-build/`):**
   - Cross-compile `unicorn-2.1.1` (`aarch64` target only, strict W^X `mprotect` for iOS `arm64`) and MIT `WindySha/iOSStore` (`core`/`emu`/`assets`/`sap` NAC subset) via our Linux `ios-clang` / `ios-clang++` toolchain.
2. **`naminacd` daemon (`127.0.0.1:19836`):**
   - Clean-room standalone daemon under `phone/store/naminacd.mm` (plus `org.iosonpixel.naminacd.plist`).
   - Fetches & SHA-256-verifies macOS 27.0.1 (`26A434`) `AppleAccount` (`4,771,992 B`, zero Apple binaries bundled) on demand from Apple's official CDN via `WindySha/iOSStore` Range requests and caches it under `/var/local/lib/sweetnac/AppleAccount_26A434`.
   - Runs `NACInit` / `NACKeyEstablishment` / `NACSign` against `https://setup.icloud.com/setup/qualify/{cert,session}` using a persistent synthetic Mac identity (`Mac14,2`, bitmask `0x03`, `IOPower:/` omitted).
   - Serves `GET /health` and `POST /absinthe-sign` on `127.0.0.1:19836`, plus `--fetch-only` and `--test-once`.
3. **`sweet_icloud_shim.dylib` (`phone/store/sweet_icloud_shim.m`):**
   - Injected via `nami.sec.exec_inject` into `Preferences`, `accountsd`, `appleaccountd`, `akd`, `cdpd`, `cloudd`, `ind`, `familycircled` (with `NSBundle` + `_dyld_register_func_for_add_image` dynamic re-hooking).
   - **Absinthe / NAC hooks:** `AAURLSessionContext._additionalAbsintheHeadersForData:withFlowID:completion:`, `AAAbsintheSigner.signatureForData:completion:`, `AKAbsintheSigner.signatureForURLRequest:` / `signatureForURLRequest:completionHandler:` → `127.0.0.1:19836/absinthe-sign` (with clean 5 s fail-fast backoff so local `absd` never injects `-42184` poison headers).
   - **HSA device provisioning:** `AADeviceProvisioningSession.deviceProvisioningInfo` falls back to live `AKAnisetteProvisioningController` `mid_data` / `otp_data` (from our native `adid` + `FairPlayIOKit`) when local HSA returns `-45061`.
   - **Smooth Settings & non-SEP guards:** `AKDevice.isStrongDeviceIdentitySupported -> NO`, `AKNativeAnisetteService._isProcessExemptedFromVMBAA -> YES`, `AKStrongDeviceIdentitySigner._shouldExcludeBAAForProcessName:requestHostName:completion: -> YES`; `cdpd` `CDPDStateMachine.shouldAllowCDPEnrollment -> NO` and `CDPDClientHandler` interactive/repair/escrow short-circuits; `IDSSignInController` `signInTimeout` + `waitUntilRegistered=NO` (avoids 180 s APNs stall); `ACDAccountStore` duplicate renewal storm rate-limiting.
   - **Clean Sign Out:** `AAUISignOutFlowControllerDelegate._completedRestoreFromiCloud: -> YES`, `AAUIDeviceLocatorService.isStateKnown -> YES / isEnabled -> NO`, `AAFeatureFlags.isBetterSignOutEnabled -> NO`, `AAUIFeatureFlags.isSignOutRedesignEnabled -> NO`, `AAUISignOutController._dataclassOptions -> @{}`, `ACDAccountNotifier.canRemoveAccount:inStore:error:` overriding `ACErrorDeniedByPlugin` (17) for `com.apple.account.AppleAccount`.
   - Zero-PII diagnostic trace log in `/var/local/scratch/nacd/icloud_shim.log`.
4. **Live verification & persistence:**
   - Verify `naminacd --test-once` on-device (live `qualify/cert` → `qualify/session` → `NACSign` OK).
   - Verify live Settings iCloud sign-in (`POST /setup/signin/v2/login` `HTTP 200 status=0`), iCloud menu loading, and clean Settings Sign Out (`human-verified`).
   - Wire `org.iosonpixel.naminacd` into `tools/ios27root/gen-launchd-plist.py`, `phone/store/build.sh`, `tools/agent/localbuild/build.sh`, `xnu/src/bsd/dev/nami/core/sweet_exec_inject.c`, `state/redfin.toml`, and `CREDITS.md`.

## Done when

- **verified (userland):** `naminacd --test-once` completes live `setup.icloud.com/setup/qualify/{cert,session}` + `NACSign` on Pixel 5; `sweet_icloud_shim.dylib` loads cleanly across target daemons with 0 crashes; `setup.icloud.com` requests carry `X-MMe-Nas-Qualify` and return `HTTP 200`.
- **human-verified:** Owner confirms Settings Apple Account / iCloud sign-in, iCloud menu opening cleanly, and Settings Sign Out working cleanly without hangs.

## Result log
- 2026-12-26 19:34 USR-19/antigravity [r27-usr19-1 (0907B69D)]: merged: task/USR-19 (30e1e206). Read: userland L74, swfp L5, ios16/launchd L2. Left on phone: r27-usr19-1 (kern.uuid 0907B69D-35E2-39BD-AB8B-ECE031855719, verified cold RAM-boot, panic 0 CRASH 0, Wi-Fi HTTP 200), /var/local/bin/naminacd (58ba8b34, 256 MB Jetsam limit, verified under launchd with live /absinthe-sign), /var/local/lib/ios27-shims/sweet_icloud_shim.dylib (3293c7d6), /var/local/lib/ios27-shims/sweet_mescal_shim.dylib (d0274f9b), /var/local/dsc-alt/launchd.plist (+org.iosonpixel.naminacd; handed off to SYS-10 to add namifpcd). Verified (human-verified): owner confirmed Settings Sign Out, native iCloud Sign In (CloudKit+IMAPMail+7 child accounts), iCloud menu loading cleanly, and iCloud Photos syncing into Gallery. Undo: pa27 boot r27-sys10-7 or touch /var/local/scratch/nacd/disable_all.
