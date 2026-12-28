# SYS-48: Kext SDK that compiles on its own, Metal tests link without Mesa, README features kexts

| | |
|---|---|
| State | doing |
| Owner | claude |
| Branch | `task/SYS-48` (worktree `~/wt27/SYS-48`) |
| Priority | - |
| Value / complexity | 3/5 / 2/5 |
| Phone use | none |
| Owner needed | no |
| Depends on | nothing |
| Related | SYS-29, SYS-31, SYS-47 |
| Learnings | `build` |
| Visual check | no (yes: screenshots / pixel checks are needed; MAINTAINER.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | none |

## Problem

Found while rewriting the docs (SYS-47):

- `nami-kext-sdk` (releases up to `v27.3-alpha3`) cannot compile any kext. XNU's headers are missing, and `nami_board.h` lies in a
  folder that is not searched.
- `make -C metal test` does not link without `MESA=1`: `compiler_test.cpp` uses `cacheSealed()`, which only the Mesa build defined.
- The rewritten README hardly mentions kexts, the project's main idea.

## Goal

The SDK alone builds the same `.kext` as a repository with a kernel build, and contains only files that may be passed on.

## Steps

1. `tools/mk-nami-kext.py --export-sdk`: add XNU's installed `Kernel.framework` headers and the top level of `EXTERNAL_HEADERS`; leave out
   files under corecrypto's licence and anything from Apple's macOS SDK; refuse to export without a kernel build.
2. Move the cache checksum in `metal/core/compiler_cache.cpp` out of the Mesa guard.
3. README, kext guide, `metal/README.md`.

## Done when

- a kext built from an unpacked SDK is byte-identical to the normal one (`tools/tests/test_nami_kext.py`), host-only
- `make -C metal test` passes, and `metal-mesa` still does, host-only

## Result log
