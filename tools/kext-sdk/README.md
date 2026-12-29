# NamiOS kext SDK (KPI ABI v2)

Everything needed to compile, version, and check a drop-in kext (`.kext`) for NamiOS without building the kernel first, except the compiler:

- `include/nami/core/`, `include/nami/qcom/`, `include/nami/iokit/`, `include/pexpert/`: NamiOS's KPI ABI v2 interface (`NAMI_KPI_ABI_VERSION = 2u`, including `nami_iface.h`, pure-data hardware profile headers, and the versioned `QcomSoC` platform header `nami_qcom_soc.h`)
- `include/Kernel.framework/Headers/`, `include/EXTERNAL_HEADERS/`: the **public** headers of the open-source XNU kernel (portable builds do not use `PrivateHeaders`, `XNU_KERNEL_PRIVATE`, `KERNEL_PRIVATE`, or `PRIVATE`)
- `kpi-exports.txt`: the **closed** KPI export list (Apple public `BSDKernel`/`IOKit`/`Libkern`/`Mach` exports + `tools/nami-core.exports`; unlisted `_nami_*` symbols are refused)
- `nami-kext-sdk.json`: SDK manifest (`kpi_abi_version = 2`, `default_class = "portable"`)
- `tools/`:
  - `mk-nami-kext.py`: compiles a kext (`--kext-toml` or `--bundle-meta` stamps `NAMI_KEXT_META` and validates SemVer, KPI ABI, and platform ABI)
  - `nami-kext-link.py`: inspects and prelink-checks a kext against a base kernel (including versioned platform kext interfaces)
  - `nami_links.py`: inter-kext link, loop, and platform ABI rules
  - `kext_version.py`: validates SemVer and checks/bumps `version` in `kext.toml` across releases

You need Python 3, a clang that accepts `-mkernel` and `-fapple-kext` for arm64 iOS, and Apple's open-source linker
(cctools `ld64`). The NamiOS repository's `tools/agent/localbuild/setup.sh` builds both. If they are not in
`~/redfin27-build/toolchain`, name them with `XNU_CLANG` and `XNU_LD`.

## Build from `kext.toml` (recommended)

Declare your kext in `kext.toml` with strict numeric SemVer `MAJOR.MINOR.PATCH` (`MAJOR >= kpi_abi_version`, so `2.0.0` or higher for KPI ABI v2). Standalone SDK kexts default to **`class = "portable"`**, which compiles against public XNU `Kernel.framework/Headers` + NamiOS `core/` headers only, enforces the closed KPI export list, and keeps linking across **every** KPI v2 NamiOS kernel update without rebuilding:

```toml
[kext]
name = "MyDriver"
version = "2.0.0"
kpi_abi_version = 2
class = "portable"
provides = ["nami_panel_ops"]   # core/ interfaces registered by this kext (checked by check-kext-ifaces.py)
sources = ["src/my_driver.c"]
```

If a driver genuinely requires private XNU headers (`class = "build-bound"`), it must be built against the target kernel's `LC_UUID` (`--kernel kernel.development.nami` or `--kernel-uuid <UUID>`), which is embedded in `__DATA_CONST,__nami_build_id` and verified by `nami-kext-link.py`, `mkimage.py`, and the installer. When updating the kernel, the installer pairs the matching build-bound kext pack automatically while portable kexts remain unchanged.

If your driver probes hardware that is absent on the current phone, call `nami_iface_decline("nami_panel_ops", "chip-absent")` (from `nami_iface.h`) before returning so `nami.debug.ifaces` records it as `declined` rather than an error.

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
