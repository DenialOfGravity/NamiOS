# iOS 27.3 Apple Account & App Store Support (`USR-13` / `USR-19` / `USR-20`)

Zero Apple userland binaries are modified on disk. Everything runs through:

1. **`phone/store/sweet_mescal_shim.m`** (`sweet_mescal_shim.dylib`) — injected at `exec` time via
   `nami.sec.exec_inject` into `AppStore`, `appstored`, `itunesstored`, `accountsd`, and `amsaccountsd`:
   - Mescal (`AMSMescal` / `SSVFairPlaySAPSession`) signing routed to `namisapd` (`127.0.0.1:8099/sign`)
   - No-passcode `akpu`/`SecAccessControl` → `cku` keychain downgrade in `ACDKeychain*`
   - `AMSDevice.hardwarePlatform` (`t8030`), `AMSDevice.deviceGUID` (`021122334455`), `Configurator/2.21` UA,
     and `X-Set-Apple-Store-Front` / `X-Apple-Set-Storefront` (`,29`) normalization so `MZAuth` accepts `namisapd`
     signatures and natively provisions Store Anisette (`adid` slot `-1` via `auth/v1/otp/1.5/finish`)
   - 24C69 `reversePushType = 2`, Private Access Token (PAT) 30s timeout bypass, gzipped `STDRDL` →
     `volumeStoreDownloadProduct` rewrite, `STDQ` empty-`songList` follow-up, and real `KBSYNC` injection
     (`GET 127.0.0.1:8099/kbsync.bin`) + SAP-200 signing for both rewritten `STDQ` and non-rewritten `MZBuy`
     (paid apps / IAPs) requests
   - `AAAccountNotificationPlugin canSaveAccount:inStore:` override for `AppleAccount`, plus bidirectional
     `-[ACDServer accountStore:didSaveAccount:changeType:]` sync (stands down synthetic auto-promote while
     `naminacd` is active for native iCloud sign-in)
2. **`namisapd` (`org.iosonpixel.namisapd`)** — clean-room native arm64 Store SAP-200 + `KBSYNC` HTTP daemon
   on `127.0.0.1:8099` (`phone/store/namisapd.mm`, statically linked with MIT `apple-auth v0.1.3` +
   Apache-2.0 `MbedTLS 3.6.2`). Replaces legacy `sapd-ios` (x86-64 Unicorn + macOS CoreFP/CommerceKit assets)
   with sub-second startup, <10 MB RSS, zero Apple binaries, and real `KBSYNC`. Endpoints: `GET /health`,
   `POST /sign` (alias `/v1/mescal-sign`), `GET /kbsync?dsid=...&guid=...`, `GET /kbsync.bin?dsid=...&guid=...`,
   `POST /sap-reset`, and `--test-once` self-test.
3. **`namifpcd` (`org.iosonpixel.sweetfpw`)** — FairPlay App Store auto-decrypt + CodeDirectory re-hash
   daemon (`phone/store/sweetfpcd.c` + `sweetfp.c`). Uses `kqueue` `EVFILT_VNODE` on
   `/var/containers/Bundle/Application` plus short-lived `O_EVTONLY` watches on newly created `<UUID>`
   containers for ~50 ms post-install decryption (with 10 s fallback poll; set `SFPD_POLL_ONLY=1` to force
   polling).
4. **`naminacd` (`org.iosonpixel.naminacd`)** + **`sweet_icloud_shim.dylib`** (`USR-19`) — standalone
   iCloud Absinthe/NAC daemon (`127.0.0.1:19836`) and non-SEP iCloud/Settings Sign-Out shim.
5. **`appleid-construct`** — standalone fallback CLI for manual promote, `APPLEID_RESET=1` (cleans up
   `AppleAccount` + `idms` + `AppleIDAuthentication`), or `APPLEID_RESET_ALL=1` (also removes `iTunesStore`).

## Installed files & out-of-git staging

- `/var/local/bin/namisapd` — built by `phone/store/build.sh` (`namisapd.mm`; deps via `build-sap-deps.sh`)
- `/var/local/bin/namifpcd` — built by `phone/store/build.sh` (`sweetfpcd.c`)
- `/var/local/bin/sweetfpdecrypt` — built by `phone/store/build.sh` (`sweetfp.c`)
- `/var/local/bin/naminacd` — built by `phone/store/build.sh` (`naminacd.mm`; deps via `build-nac-deps.sh`)
- `/var/local/lib/ios27-shims/sweet_mescal_shim.dylib` — built by `phone/store/build.sh`
- `/var/local/lib/ios27-shims/sweet_icloud_shim.dylib` — built by `phone/store/build.sh`
- `/var/local/bin/appleid-construct` — built by `phone/store/build.sh`
- `/var/local/lib/sweetfp/cred.bin` — owner's 16-byte FairPlay account key (out-of-git, mode `600`)

## Runtime toggles (`/var/local/scratch/sapd/`)

All behaviors are independently disableable without rebuilding:

- `debug_log` — enable non-PII diagnostic logging to `/var/local/scratch/sapd/shim.log`
- `no_mescal`, `no_kbsync`, `no_kc_downgrade`, `no_ua_fix`, `no_sf_fix`, `no_cansave`, `no_auto_promote`,
  `no_guid_override`, `no_revpush_fix`, `no_pat_fix`, `no_vol_rewrite`, `no_stdq_auto`
- `auth_ua`, `guid_override` — override User-Agent or 6-byte hex GUID
