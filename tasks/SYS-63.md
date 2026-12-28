# SYS-63: Microphone silent since alpha3: the RT5514 driver opens the chip's SPI bus instead of its I2C bus

| | |
|---|---|
| State | done |
| Owner | unassigned |
| Branch | `task/SYS-63` (worktree `~/wt27/SYS-63`) |
| Priority | tier 1 of 4 |
| Value / complexity | 5/5 (no microphone in Camera, Voice Memos and probably calls; in the public alpha3 to alpha5) / 1/5 |
| Phone use | light (one RAM boot and a recording) |
| Owner needed | yes: the call test, together with SYS-62 |
| Depends on | nothing |
| Related | SYS-45 (introduced it), SYS-62 (tested in the same image) |
| Learnings | `audio` |
| Visual check | no |
| Kernel changes | `periph/nami_rt5514.c` (`NamiRT5514` only) |

## Problem

The Pixel 5's device tree lists the RT5514 twice: on I2C (control, address 0x57) and on SPI (`spi@890000`, for its DSP).
Since `a5386378` the driver takes the bus address from the parent of the first `realtek,rt5514` node, which is the SPI
one. Opening that as I2C fails (`NAMI GENI (spi@890000): bad FW/FIFO (... proto=1 want=3 ...)`), the codec is never set
up and every recording is silent.

## Goal

The driver uses only a node that is an I2C device, and the board data (`mic_se`) when there is none.

## Steps

1. Skip nodes that are not I2C devices. Host test with both nodes, in either order, and with the SPI node only.
2. Bump `NamiRT5514`, build, boot from RAM and record: the codec answers and the samples are not all zero.
3. The owner's call test (with SYS-62): the other side hears them.

## Verification needed to finish

- Host: the new test passes, and fails on the old driver.
- verified (userland): a recording made through iOS has sound in it.
- human-verified: the other side of a call hears the owner.

## Stop and report if

- The codec answers on I2C but the samples stay zero.

## Result log
- 2026-12-28 22:17 SYS-63/claude [r27-sys62-2 (62C735E9)]: fixed on task/SYS-63 (793531e8, test import fix after it): NamiRT5514 2.0.1 takes the I2C node. host: new test 3/3 ok. verified (userland) on r27-sys62-2 (with SYS-59 + SYS-62): mic_test records room sound through CoreAudio, not zeros. Also found: nami_fdt_find_compatible cannot continue past its start node's parent (not fixed; learning in kernel). next: owner's call test, then merge
- 2026-12-28 22:23 SYS-63/claude [r27-sys62-2 (62C735E9)]: merged: task/SYS-63 (5227bc5c) into local main with task/SYS-62 (e1cb7480) on the owner's go; not pushed. human-verified on r27-sys62-2: owner's call test (both directions, speaker and back, keypad tones, sound after the call, own recording): 'all the test points check out'. Released alpha3-alpha5 still have the fault [no new learnings: learnings recorded at the previous checkpoint]
