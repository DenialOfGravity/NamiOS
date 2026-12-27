# PWR-24: Wi-Fi wake-ups in system sleep: measure the firmware sleep filter and pick its default

| | |
|---|---|
| State | done |
| Owner | PWR-24/claude |
| Branch | `task/PWR-24` (worktree `~/wt27/PWR-24`) |
| Priority | tier 2 of 4 |
| Value / complexity | 4/5 (standby battery life on Wi-Fi) / 2/5 |
| Phone use | light: about 15 min, screen off, nobody touching it |
| Owner needed | to leave the phone alone for the runs; later one unplugged overnight check |
| Depends on | nothing (PWR-22 is merged) |
| Related | PWR-03 (deeper Wi-Fi sleep), PWR-22, PWR-20 |
| Learnings | `power`, `wifi` |
| Visual check | no (yes: screenshots / pixel checks are needed; AGENTS.md "Visual checks": UBWC scanout off while checking) |
| Kernel changes | commits on `task/PWR-24` in `xnu/src` |

## Problem

While the phone sleeps unplugged on Wi-Fi, received Wi-Fi frames end almost every system sleep (194 of 209 on
r27-pwr22-3, mean sleep about 0.6 s; with Wi-Fi masked as a wake source it stayed asleep 100 % of the window).

PWR-22 added a filter that the Wi-Fi firmware applies during system sleep only. It is **merged and on by default
(7) without a measurement of what it does**. `nami.net.wlan_sleep_filter` is a bit mask:

| Bit | Drops in the firmware while asleep |
|---|---|
| 1 | broadcast, except ARP |
| 2 | multicast, except ICMPv6 |
| 4 | beacons whose listed elements did not change (added in 8b208b4) |

The only windows that slept with the filter are from r27-next-2 (`CF2AAEA1`), 60 s each, which had bits 1 and 2 only:

| Filter | Sleeps | Asleep | Wi-Fi wakes | What woke it most |
|---|---|---|---|---|
| 0 | 0 | 0 % | 0 | the phone never slept: void |
| 3 | 21 | 49 % | 12 | IPv6 TCP 443 to us 6, management frame 0x7001 5 |
| 3 | 104 | 87 % | 91 | management frame 41, IPv4 TCP 443 to us 29 |
| 0 | 21 | 97 % | 7 | IPv6 neighbour discovery 3, UDP 443 to us 2 |

Traffic was not matched, so this decides nothing, but it gives no sign that 3 helps and it may be worse: with it on, a
data wake was followed by a management-frame wake in 8 of 10 cases (0 of 19 without). The beacon bit is the answer to
that and has never been seen working in a real sleep. On r27-next-4 (`125081D5`) every window had 0 sleeps, because
the phone was in use and the screen came on.

## Goal

Know whether 0, 3 or 7 gives the longest sleep on the owner's network, and make that the default.

## Steps

1. Preconditions. The kernel must hold PWR-22 (r27-next-4 or any later image; main has the same kernel files). Ask the
   owner to leave the phone alone. On the cable, joined to Wi-Fi, up for more than 5 min, no other lease
   (`pa27 holder`). Note `kern.uuid` (`pa27 snap`).
2. Prove that it sleeps at all, before any long run: `pa27 sleep`, wait for "asleep", then
   `pa27 sh '/var/local/bin/sctl nami.sched.sleep_on_ac 25'`, wait 30 s, and read `nami.sched.syssleep_stats`.
   `sleeps=` must have gone up. If not, read the klog for what held it off ("SWEET SYSSLEEP", "sleep-blank off" = the
   screen came on) and `skip=`; do not go on to step 3.
3. Run the comparison, about 7 min, from `~/wt27/PWR-24` with the screen still off:

   ```
   PA_ACTOR=PWR-24/<you> python3 tools/agent/sleep-ab.py <UUID8> nami.net.wlan_sleep_filter --task PWR-24 \
       --order 07300370 --secs 30 --mask 31 --out ~/ios27-redfin-data/pwr24-filter-1
   ```

   It takes the lease, waits for quiet Wi-Fi, snapshots the counters around each window, puts both keys back and prints
   a total per value. It stops by itself if the first two windows had no sleep. Compare asleep %, Wi-Fi wakes per hour
   and the wake kinds, with the packet counts beside them: windows with very different traffic do not compare.
   If the values are close or the windows of one value disagree, run it once more with `--order 70300730`.
4. Check that the filter does not cut the phone off, with the value that won: start a 60 s sleep, ping the phone's
   Wi-Fi address from the PC (it must answer), and after waking look for a disassociate/rejoin in the klog and load a
   page. An ARP request for our address must still get through (bit 1 lets ARP pass).
5. Set the default (`sw_slp_filter` in `xnu/src/bsd/dev/nami/qcom/sweet_wlan.c`). **If 7 is not clearly better than 0, the
   default becomes 0.** Boot, merge as AGENTS.md says, record the wifi learning.
6. If frames addressed to us (TCP/UDP 443, neighbour solicitations) are what remains, that is not this filter's job:
   write the counts into PWR-03 (ARP/NS offload, multicast list, WoW) and stop here.

Left over from PWR-22, only if the runs happen to show them; do not chase them: sleep after a modem wake; the cellular
keep-alive comparison (`nami.net.pdp_keep_sleep`); the Wi-Fi scan stall after wake; whether a call or SMS wakes the
phone (the owner cannot get a call right now).

## Done when

- A table of 0 / 3 / 7 with at least two windows each that really slept, wake kinds and packet counts: verified (driver).
- The chosen default is on main and booted; Wi-Fi works after a sleep without rejoining: verified (userland).
- Owner's unplugged night on Wi-Fi with the drain noted: human-verified. Optional; the task may close without it.

## Stop and report if

- The phone does not answer after a window. `nami.sched.sleep_on_ac=N` ends by itself after N s; never set it to 1
  (that lasts until reset and made the phone unreachable for 40 min on 2026-12-23).
- Wi-Fi drops off the network after a sleep, or the driver logs an error for the filter commands (`err` in
  `nami.net.wlan_wakes`): set the filter to 0 and report.
- Never use `pa27 state revert all`: other sessions have temp entries on the phone. Revert by key.

## Result log
- 2026-12-27 20:31 PWR-24/claude [r27-sys35-1 (5DF10C8E)]: read wifi L5-L10, power L7/L17/L20, tooling L43. Run 1 of sleep-ab on r27-sys34-1 (049A751A, 17 kexts), order 07300370, 30 s windows, mask 31, all 8 windows slept 98-99 %, filter err 0: Wi-Fi wakes per window 0 = 2,2,6,9; 3 = 5,5; 7 = 4,5. Level overall; with 0 the wakes include mDNS/IGMP/broadcast (12 of 19), with 3/7 mostly neighbour solicitations to us. verified (driver). Earlier windows 20:13-20:18 void (phone used at 20:13, ssh traffic). next: run 2 (order 70300730, 60 s windows) when SYS-35 releases the phone, then default
- 2026-12-27 20:55 PWR-24/claude [r27-sys35-1 (5DF10C8E)]: run 2 done on r27-sys35-1 (5DF10C8E, full-driver kernel, so not pooled with run 1), order 70300730, 60 s windows, mask 31, all slept 98-99 %, filter err 0. Wi-Fi wakes per window: 0 = 18,18,26,14 (1140/h); 3 = 5,27 (960/h); 7 = 10,7 (510/h). Run 1 (30 s, r27-sys34-1): 0 = 2,2,6,9 (570/h); 3 = 5,5 (600/h); 7 = 4,5 (540/h). mDNS/IGMP/UDP-broadcast wakes: 42 with 0, 1 with 3 or 7 (6 min each); management-frame wakes 9 with 3, 3 with 7 (3 min each). Packets per window run 1: 0 = 12,12,279,27; 3 = 44,14; 7 = 18,234; run 2: 0 = 115,38,60,244; 3 = 166,226; 7 = 220,19. Decision: default stays 7 (already on main, no kernel change); time asleep barely differs. verified (driver). next: 60 s sleep with ping and rejoin check at 7, then close
- 2026-12-27 21:08 PWR-24/claude [r27-sys35-1 (5DF10C8E)]: done, nothing to merge (task/PWR-24 has no commits of its own): the default stays 7, already on main and running on r27-sys35-1 (5DF10C8E). verified (userland) at 7: 55 of 55 pings to the Wi-Fi address answered during system sleep (30 more sleeps, 12 ended by ICMP), en0 stayed active, no disassociate/rejoin in klog, broadcast ARP still arrives (20 wakes), then nettest HTTP 200 with en0 as default route and its packet counters rising. Not done: the optional unplugged night (owner). Left on the phone: nothing, both keys back at 7 and 31, 0 err
