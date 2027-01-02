# BENCH-SLEEP: Wi-Fi drops and the modem crashes during a sleep test

| | |
|---|---|
| State | todo |
| Phone use | none: there is no phone in this environment |
| Kernel changes | commits in `xnu/src` |

## Problem

A sleep test puts the phone to sleep for 60 s at a time and counts what wakes it, with two settings of
`nami.net.wlan_sleep_filter` (7 and 15). Windows 0 and 1 were fine. In window 2, which used the same setting as window 1,
Wi-Fi went down and then the modem crashed. The rest of the test was useless.

## Evidence

`evidence/README.md` says what each file is. It is not part of the repository; do not commit it.

@COMMON@

## Useful here

- `bench-build QcomWCN399x` compiles the Wi-Fi driver with the real compiler.
