# NamiOS kext SDK (KPI ABI v2)

Everything needed to compile, version, and check a drop-in kext (`.kext`) for NamiOS without building the kernel first, except the compiler:

- `include/nami/core/`, `include/nami/qcom/`, `include/nami/iokit/`, `include/pexpert/`: NamiOS's KPI ABI v2 interface (`NAMI_KPI_ABI_VERSION = 2u`, including `NamiSurface.h`, `NamiTrace.h`, `SweetMotion.h`, and the versioned `QcomSoC` platform header `nami_qcom_soc.h`)
- `include/Kernel.framework/`, `include/EXTERNAL_HEADERS/`: the headers of the open-source XNU kernel this release is built from
- `kpi-exports.txt`: the kernel functions a kext may call (KPI v2 only; v1 compat shims were removed)
- `nami-kext-sdk.json`: SDK manifest (`kpi_abi_version = 2`)
- `tools/`:
  - `mk-nami-kext.py`: compiles a kext (`--kext-toml` or `--bundle-meta` stamps `NAMI_KEXT_META` and validates SemVer, KPI ABI, and platform ABI)
  - `nami-kext-link.py`: inspects and prelink-checks a kext against a base kernel (including versioned platform kext interfaces)
  - `nami_links.py`: inter-kext link, loop, and platform ABI rules
  - `kext_version.py`: validates SemVer and checks/bumps `version` in `kext.toml` across releases

You need Python 3, a clang that accepts `-mkernel` and `-fapple-kext` for arm64 iOS, and Apple's open-source linker
(cctools `ld64`). The NamiOS repository's `tools/agent/localbuild/setup.sh` builds both. If they are not in
`~/redfin27-build/toolchain`, name them with `XNU_CLANG` and `XNU_LD`.

## Build from `kext.toml` (recommended)

Declare your kext in `kext.toml` with strict numeric SemVer `MAJOR.MINOR.PATCH` (`MAJOR >= kpi_abi_version`, so `2.0.0` or higher for KPI ABI v2):

```toml
[kext]
name = "MyDriver"
version = "2.0.0"
kpi_abi_version = 2
sources = ["src/my_driver.c"]
```

Then build, inspect, and check it against the release's driverless kernel:

```bash
python3 tools/mk-nami-kext.py --kext-toml kext.toml -o MyDriver.kext
python3 tools/nami-kext-link.py inspect MyDriver.kext
gunzip -k kernel.development.nami.gz       # the driverless kernel of the same release
python3 tools/nami-kext-link.py check --kernel kernel.development.nami MyDriver.kext
```

`--kext-toml` validates `version` (strict `MAJOR.MINOR.PATCH`, max 23 chars, no git-SHA suffixes) and `kpi_abi_version` against `nami-kext-sdk.json`, automatically stamps `NAMI_KEXT_META(name, version)` into `__DATA_CONST,__nami_kext_meta` (so your `.c` file does not need its own `NAMI_KEXT_META` macro), and verifies the built `.kext` binary.

To stamp metadata without a `kext.toml` (or when compiling a single source file that already declares `NAMI_KEXT_META("MyDriver", "2.0.0")`):

```bash
python3 tools/mk-nami-kext.py --bundle-meta MyDriver:2.0.0 -o MyDriver.kext my_driver.c
# or with NAMI_KEXT_META(...) in my_driver.c:
python3 tools/mk-nami-kext.py -o MyDriver.kext my_driver.c
```

## Release version bumping

Before tagging a new release of your kext repository, verify that every modified kext incremented its `version` since the previous `v*` tag (so the NamiOS installer's Kext Manager detects the update cleanly):

```bash
python3 tools/kext_version.py --check-versions [--since v2.0.0] [--kext-toml kext.toml]
python3 tools/kext_version.py --bump-versions  [--since v2.0.0] [--kext-toml kext.toml]
```

`--bump-versions` increments `X.Y.Z -> X.Y.(Z+1)` (or `<abi>.0.0` when `kpi_abi_version` increases) in-place in `kext.toml`.

---

Not included: `corecrypto`, because Apple does not allow its headers to be passed on. The few XNU headers that include it
(`libkern/crypto/*`, `sys/cprotect.h`) do not compile with this SDK.

The XNU headers are as a kernel build installs them, except that private e-mail addresses in comments were removed.
`TargetConditionals.h` is NamiOS's own.

How to write a kext: `docs/building-and-releasing-kexts.md` in the NamiOS repository. Licences: `licenses/`.
