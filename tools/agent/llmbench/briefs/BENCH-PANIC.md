# BENCH-PANIC: the phone panics about 15 seconds into iOS start-up

| | |
|---|---|
| State | todo |
| Phone use | none: there is no phone in this environment |
| Kernel changes | commits in `xnu/src` |

## Problem

A kernel built from this tree panics and restarts on the first boot, shortly after the iOS services start. The build before
it, without the latest batch of driver clean-ups, started normally.

## Evidence

`evidence/README.md` says what each file is. It is not part of the repository; do not commit it.

@COMMON@

## Useful here

- `bench-build QcomQSEE` compiles a driver with the real compiler. Files of the base kernel (everything under
  `xnu/src/iokit/Kernel/arm/nami/` directly) cannot be compiled here: test their logic with a host test.
