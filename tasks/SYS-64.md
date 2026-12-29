# SYS-64: Fingerprint through the core, and one versioned QcomSoC interface (SYS-62 steps 5 to 7)

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-64` (worktree `~/wt27/SYS-64`) |
| Priority | tier 2 of 4 |
| Value / complexity | 5/5 (finishes the kext separation: no unversioned links are left) / 4/5 |
| Phone use | light (one or two RAM boots), only after SYS-62 step 4 is finished with the phone |
| Owner needed | yes: a finger for the fingerprint test |
| Depends on | SYS-62 step 4 for the phone and for the final build; the code can be written before |
| Related | SYS-62 (the plan, steps 1-4), SYS-61 (after this) |
| Learnings | `kernel`, `build`, `swfp` |
| Visual check | no |
| Kernel changes | `core/` (trusted app interface), `qcom/nami_qsee.c`, `periph/nami_fpc*.c`, one header for the `QcomSoC` calls; `kexts/**/kext.toml`, `tools/{nami-kext-link,nami_links,build-device-kexts}.py` |

Split from SYS-62 so that it can be written while step 4 (display and GPU) is still being tested. `tasks/SYS-62.md` holds the
rule the owner agreed, the reasons and the list of links.

## Steps

1. **Fingerprint** (SYS-62 step 5). Add a chip-neutral interface in `core/` for trusted apps (load, send a command, file
   callbacks), which `QcomSoC` registers. `NamiFPC` then has no Qualcomm calls and no direct link to `QcomSoC`.
   Keep fingerprint data out of logs. "No provider yet" and "never a provider" are different: neither may be remembered
   as a permanent failure, nor may the driver need a fixed start order.
2. **`QcomSoC` interface** (SYS-62 step 6). Give the calls that stay (SCM, RPMh, SPMI, TLMM, GENI, SMMU, modem link) one
   header and a version that the linker compares. Do not put them in `core/`. A kext built against another version is refused
   with a message that names both versions. Decide how the linker treats released kexts, which carry no version.
3. **Finish** (SYS-62 step 7). `depends` in each `kext.toml`, versions of the kexts that changed,
   `docs/namios-architecture.md` section 2.1, the kext guide and the SDK.

## Done when

- Host: the audits pass; `NamiFPC` imports nothing from `QcomSoC`; tests cover a matching, a different and a missing
  interface version; the packs of all five phones build; the pack links without `NamiFPC`.
- verified (userland) on a Pixel 5: screen, touch, Wi-Fi, mobile data, sound and Bluetooth work as before.
- human-verified: fingerprint unlock works.

## Stop and report if

- A change needs `NAMI_KPI_ABI_VERSION` = 3 or a new layout of the kext metadata.
- Released kexts would stop linking in a way SYS-62 has not already listed.
- Fingerprint enrolment data would have to change.

## Result log
- 2026-12-29 00:09 SYS-64/antigravity [r27-sys62-5 (A9AC7C6D)]: Host work done for SYS-64 steps 1-3 on branch task/SYS-64 (commits c2574b38, 9004f324, d4d2b643; read learnings kernel, build, swfp, apfs L14, userland L26/L31, stability L7). Note: pa27 start was blocked by SYS-62 exclusive lease, so worktree was created via track.py worktree without touching the lease or phone. All host checks pass: full xnu + nodrivers xnu + all 5 device kext packs (redfin, bramble, barbet, sunfish, flame), layer-audit --check (slot 0 + --kexts), check-nami-abi --check --kexts, build-device-kexts --all-devices --check-sync/--check-versions, xnu-diff-audit --check, 33/33 tools/tests modules, 194/194 installer/tests, Pixel 5 link without NamiFPC (17/17 OK), and full alpha5 compatibility link matrix. Waiting for SYS-62 step 4 to finish so we can merge it, remove temporary -include flags on QcomDisplayMDSS/QcomAdrenoA6xx, pack and run phone verification.
- 2026-12-29 00:45 SYS-64/antigravity [r27-sys64-1 (11506D06)]: Merged main (SYS-62 step 4, bb6e9e3d) and finished Step 2 GPU/display follow-ups (4d842f02; layer-audit link=0). Rebuilt full + nodrivers kernels and all 5 device packs (redfin, bramble, barbet, sunfish, flame). All host checks pass: layer-audit (slot 0 + --kexts, link=0), check-nami-abi (57/57 structs, 18 kexts), --all-devices --check-sync/--check-versions, xnu-diff-audit, 34/34 tools/tests, 194/194 installer/tests. Phone-verified on Pixel 5 (RAM boot, base r27-sys62-5, MKIMAGE_RTCOFF=0): r27-sys64-1 (UUID 11506D06-1F91-3F91-9A73-C08F159DB3BD, 18 kexts, SpringBoard, 7 scanout slots, Wi-Fi en0 active, 363.8s soak with panic 0 / CRASH 0, nami.input.qsee_state provider=1 appid=4 smcs=29 lsnr=4 errs=0, 188B SWCT v1 catacomb loaded fids=0 dbid=0xb5e1409b5953eba0, 0 secrets in klog); r27-sys64-1-nofpc (17 kexts, clean boot without NamiFPC, panic 0); restored r27-sys64-1 running. pa27 merge-check SYS-64 ok. Waiting on review and owner hands-on finger test.
- 2026-12-29 00:59 SYS-64/claude [r27-sys64-2 (11506D06)]: done: reviewed; fixed one regression (bd80558d: a failed trusted-app call during capture counted as a good image; new test_sys64_capture_errors.py), bounce buffer cleared on failure, bounded provider wait. r27-sys64-2 booted verified from RAM and left running: 18 kexts, TA loaded, empty template DB loaded, Wi-Fi ok, 0 panic/CRASH (short look). Owner's finger test passed on r27-sys64-1 ('all good, fingerprint deleted and lock removed'), before that fix; not repeated on r27-sys64-2. merge-check, audits, ABI, sync, tool and installer tests pass. next: owner's yes to merge
- 2026-12-29 01:00 SYS-64/claude [r27-sys64-2 (11506D06)]: merged: task/SYS-64 (bd80558d) as merge commit 8c946f80, on the owner's yes. Phone RAM-runs r27-sys64-2 (left on, recorded in [boot]); boot slot still r27-sys62-2; undo: restart. human-verified: enrol/match/delete on r27-sys64-1 (before the capture error fix; not repeated after it). nothing pushed or flashed [no new learnings: merge only; the learnings (swfp: errno clash, start order, no-NamiFPC boot; kernel: platform ABI) were recorded at the previous close-out]
