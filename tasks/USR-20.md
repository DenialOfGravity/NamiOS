# USR-20: Native clean-room Store SAP-200 + KBSYNC (`namisapd`) and instant `kqueue` FairPlay decrypt (`namifpcd`)

| | |
|---|---|
| State | done |
| Owner | USR-20/antigravity |
| Branch | `task/USR-20` (worktree `~/wt27/USR-20`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (replaces slow x86-64 Unicorn `sapd-ios` + out-of-band Apple `CoreFP` assets with instant-startup MIT `apple-auth` + Apache-2.0 MbedTLS `namisapd` with real `KBSYNC`, improves App Store `buyProduct` / paid / IAP / update flows, and replaces `namifpcd`'s 5 s poll with instant `kqueue` `EVFILT_VNODE` decryption) / 3/5 |
| Phone use | light (deploy `namisapd`, updated `sweet_mescal_shim.dylib`, updated `namifpcd`, and `launchd.plist`; verify `--test-once`, live `kqueue` decrypt, and App Store GET/install — zero kernel changes) |
| Owner needed | optional (hands-on App Store GET / instant launch check) |
| Depends on | `USR-13` (done), `USR-19` (done) |
| Related | `USR-13`, `USR-19`, `KRN-19` |
| Learnings | `swfp`, `userland`, `macho`, `launchd` |
| Visual check | no |
| Kernel changes | none (pure userland + build/manifest tooling; XNU VFS `kpi_vfs.c` already fires `NOTE_WRITE` on `apfs_rw`) |

## Scope and permission

- Owner explicitly requested (2026-12-26) both upgrades:
  1. Replace `sapd-ios` (x86-64 Unicorn + proprietary macOS `CoreFP` assets) with clean-room `apple-auth` + MbedTLS (`namisapd`) providing instant-startup SAP-200 Mescal signing + real `KBSYNC`, wired into `sweet_mescal_shim.m`.
  2. Replace `namifpcd`'s 5 s post-install polling loop with an instant event-driven `kqueue` (`EVFILT_VNODE`) watcher so newly installed App Store apps are decrypted and `CodeDirectory`-rehashed within milliseconds.

## Plan

1. **Build dependencies (`phone/store/build-sap-deps.sh`, out-of-git under `$BR/sap-deps`):**
   - Cross-compile `MbedTLS 3.6.2` (`libmbedcrypto.a`, `libmbedx509.a`, Apache-2.0, SHA-256 verified) and `apple-auth v0.1.3` (`libapple_auth.a`, MIT, pinned SHA `98c862f7bebc`) for iOS 27 `arm64e`.
2. **`namisapd` daemon (`phone/store/namisapd.mm`, `127.0.0.1:8099`):**
   - Drop-in replacement for `sapd-ios`: `GET /health`, `POST /sign` (SAP-200 via `apple_auth::SapSession(SapPlatform::macos)`), `GET /kbsync?dsid=...&guid=...` (real `KBSYNC` via `apple_auth::generate_kbsync`), and `--test-once` live self-test.
   - Instant startup, <10 MB RSS, zero Apple binaries or assets.
3. **`sweet_mescal_shim.m` `KBSYNC` + `buyProduct` improvements:**
   - Fetch real `KBSYNC` from `namisapd` (`/kbsync`) for the request's `X-Dsid` + `guid` and inject it into `MZBuy`/`MZFinance` `buyProduct` plists (free apps, paid apps, IAPs, updates), plus SAP-200 signing on non-rewritten paid/IAP `MZBuy` bodies (independently toggleable via `/var/local/scratch/sapd/no_kbsync`).
4. **Instant `kqueue` `EVFILT_VNODE` watcher in `namifpcd` (`phone/store/sweetfpcd.c`):**
   - Watch `/var/containers/Bundle/Application` via `kqueue` (`EVFILT_VNODE`, `NOTE_WRITE | NOTE_EXTEND | NOTE_LINK | NOTE_RENAME | NOTE_ATTRIB`) AND attach short-lived `O_EVTONLY` vnode watches to newly created `<UUID>` bundle directories so decryption triggers immediately when `installd` moves `<App>.app` into place (with a 10 s safety-net fallback timeout).
5. **Deploy, live verify & persistence:**
   - Verify `namisapd --test-once` on-device (live SAP-200 handshake + sign + KBSYNC).
   - Verify `namifpcd` wakes via `kqueue` in <100 ms on directory/bundle creation in a test root and on `/var/containers/Bundle/Application`.
   - Swap live `sapd-ios` -> `namisapd` on `:8099` + deploy `sweet_mescal_shim.dylib` + `namifpcd`, verify App Store GET/download + zero crashes, and update `gen-launchd-plist.py`, `build.sh`, `localbuild/build.sh`, `state/redfin.toml`, and `CREDITS.md`.

## Done when

- **verified (userland):** `namisapd --test-once` passes live SAP-200 + KBSYNC on Pixel 5; `namisapd` serves `:8099` with zero Apple `CoreFP` binaries; `sweet_mescal_shim.dylib` injects real `KBSYNC` + SAP-200 cleanly; `namifpcd` wakes instantaneously on `kqueue` `EVFILT_VNODE` events; live App Store download/decrypt verified with 0 crashes.

## Result log
- 2026-12-26 19:55 USR-20/antigravity [r27-usr19-1 (0907B69D)]: merged: task/USR-20 (bcf2029d). Read learnings: swfp L1-L6, userland L73-L74, L76, macho L1-L4, ios16/launchd L1; recorded swfp L7. Built clean-room arm64 namisapd (apple-auth v0.1.3 + MbedTLS 3.6.2, zero Apple binaries), wired real KBSYNC + non-rewritten MZBuy signing into sweet_mescal_shim.dylib, and upgraded namifpcd to kqueue EVFILT_VNODE (~50ms wake-to-decrypt). Verified (userland) on flashed r27-usr19-1 (kern.uuid 0907B69D, 0 panics, 0 CRASH): namisapd --test-once (747ms cold SAP-200, 485B sig, 212B kbsync), cold-boot launchd org.iosonpixel.namisapd (:8099 /health+/sign+/kbsync+/kbsync.bin 200 OK), org.iosonpixel.sweetfpw (mode=kqueue fallback=10s, two-step synthetic fixture ~50ms PLAINTEXT_MATCH=OK), org.iosonpixel.naminacd (:19836 OK), and appstored/accountsd/amsaccountsd/itunesstored healthy. Left deployed on phone (pinned in state/redfin.toml): /var/local/bin/namisapd, /var/local/bin/namifpcd, /var/local/lib/ios27-shims/sweet_mescal_shim.dylib, /var/local/dsc-alt/launchd.plist (undo: restore .st-prev files or revert commit bcf2029d and run pa27 state apply + reboot; legacy /var/local/sapd/ left untouched on disk). Lease released; main left local (unpushed).
- 2026-12-26 20:11 USR-20/antigravity [r27-usr19-1 (0907B69D)]: merged: task/USR-20 (41f29cac). Follow-up fix for early-boot MZAuth Retry-After race (read swfp L4/L7, recorded swfp L8): set org.iosonpixel.namisapd POSIXSpawnType=Interactive (ThrottleInterval=2), added -1004 retry (6x500ms) + fail-closed Mescal in sweet_mescal_shim.dylib (never fall back to native AMSMescalFairPlay unless /var/local/scratch/sapd/allow_native_mescal_fallback exists). Verified (userland) on r27-usr19-1 (0907B69D): auth/v1/native succeeded with namisapd 501B SAP-200 sig (HTTP 200 st=0, 2883B); deployed updated sweet_mescal_shim.dylib (35ccf3b0) and dsc-alt/launchd.plist (f89ad37c) without interrupting live App Store session. Left local (unpushed).
- 2026-12-26 21:12 USR-20/antigravity [r27-usr19-1 (0907B69D)]: merged: task/USR-20 (f869966d). Fixed TikTok decrypt failure (read swfp L7-L8, recorded swfp L9): namifpcd hit launchd's 6 MB default Jetsam limit ('crossed memory high watermark (6 MB); EXC_RESOURCE') on TikTok's large supf+CodeSignature and crash-looped every 10s. Raised Jetsam limits via memorystatus_control (256 MB for namifpcd, 64 MB for namisapd) and extended placeholder <UUID> O_EVTONLY kqueue watch to 30 min (5s rapid settle, 0% idle CPU while downloading). Deployed and respawned live on r27-usr19-1 (namifpcd 34ba0606 PID 1470 memlimit=256MB; namisapd 7f362a0b PID 1472 :8099 200 OK). Left local (unpushed).
