# iOS build profiles

`sites.toml` says how to find each place in iOS userland that the kernel patches in memory (by symbol, table key or
instruction pattern). `ios-<version>-<build>/profile.toml` is the result for one build: image UUIDs, addresses and the
words the kernel compares before it writes. The build in `device.toml` `[ios]` picks the profile that `mkimage.py` and the
installer put into the boot image.

A profile here does not mean the build is supported or was ever booted, only that every listed site was found:

| Profile | Caches | State |
|---|---|---|
| `ios-27.3-24C69` | iPhone12,3 and iPhone14,6 | the build NamiOS runs |
| `ios-27.3.1-24C101` | iPhone12,3 | sites found, never booted |

## A new iOS build

You need the dyld shared cache, `locationd` and `powerd` of the build, from your own IPSW, after `tools/pacstrip` (the phone
runs stripped files, and some compared words differ). `ipsw extract --remote --files --ranged` gets them without the whole
IPSW.

    pacstrip cache OUTDIR dyld_shared_cache_arm64e*
    pacstrip macho locationd locationd.stripped        # the same for powerd
    python3 tools/ios_profile.py resolve --version 27.3.1 --build 24C101 \
        --cache iPhone12,3=OUTDIR/dyld_shared_cache_arm64e \
        --macho /usr/libexec/locationd=locationd.stripped \
        --macho /System/Library/CoreServices/powerd.bundle/powerd=powerd.stripped

It takes seconds. `NOT RESOLVED` names a site it could not find or found more than once: fix its rule in `sites.toml`, or
leave it out, and the kernel keeps that feature off. `--check` compares with the committed profile; `list` shows what each
profile covers.

## A new site

Add a rule to `sites.toml` and the same name to `xnu/src/bsd/dev/nami/core/nami_ios_profile.h`, resolve every profile again,
and call `nami_ios_patch()` where the feature is decided. `tools/tests/test_ios_profile.py` checks that the names agree.
