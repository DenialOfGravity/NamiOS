# DSP-23: HDR video under controls: controls too bright against the video, and shaded corners around the PiP window

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/DSP-23` (worktree `~/wt27/DSP-23`) |
| Priority | tier 2 of 4 |
| Value / complexity | 3/5 (HDR video looks wrong whenever something is drawn over it) / 3/5 for part A, unknown for part B |
| Phone use | medium (HDR video in Safari with controls, Control Center and PiP; one or two RAM boots if the kernel changes) |
| Owner needed | yes (brightness and the PiP corners on the real panel; screenshots do not show panel brightness) |
| Depends on | nothing |
| Related | GPU-23 (the HDR hold), GPU-26 and GPU-47 (P010 sampling, the green-video fix), SYS-04 (video decode) |
| Learnings | `display`, `hmetal`, `video` |
| Visual check | yes (UBWC scanout off while checking. `pa27 shot --panel` cannot read a 10-bit P010 video layer, and no screenshot shows the backlight level: use the layer list, klog and the owner) |
| Kernel changes | commits on `task/DSP-23` in `xnu/src` (new switches `nami.<sub>.<leaf>`, new classes `Nami*`, new files in `bsd/dev/nami/{core,qcom,periph}/` or `iokit/Kernel/arm/nami/`: AGENTS.md "NamiOS names and architecture") |

## Problem

Seen by the owner on 2026-12-27, on the NamiMetal build with GPU-47's fix. HDR video under the controls is no longer green
(human-verified: "not green anymore at least"), but two faults are left:

- **A. Brightness:** "the player controls are brighter than the video in a slightly strange way".
- **B. PiP corners:** "there are some corners shaded around the PiP window even though the corners are rounded in pip".

Not known yet: whether B also happens with SDR video, and whether either is older than GPU-47.

### Lead for A (from reading the code, not measured)

`NamiFramebuffer.cpp`, comment "GPU-23: EDR on a display without a display-side EDR factor" (switch `nami.display.edr`,
default 1). CoreAnimation draws HDR video darker by the boost it expects from the panel. While that video is on a VIG
pipe, the driver holds the panel at the SDR level and gives only the video that boost as gain. Controls over the video send
it back to composition: no VIG pipe, so no gain, but the hold goes on for up to 10 s after the layer was last seen
(`sweet_edr_maybe_release`). In that time the video should be too dark beside normal controls, which is what the owner
describes. After the release the panel follows CoreBrightness: the comment calls that "UI blown out, video dark".

### Leads for B (guesses)

The dark corners could be the square video layer showing outside PiP's rounded mask, PiP's shadow drawn from the square
bounds, or a corner mask blended with the wrong alpha. First find out which layer the shade belongs to and whether the
video is scanned out directly or composited at that moment.

## Goal

HDR video and whatever is drawn over it have the right brightness relative to each other, with no visible jump when controls
come and go, and a PiP window has clean rounded corners.

## Steps

1. Reproduce both with one HDR stream in Safari. For each state (full screen, controls shown for 2 s and for 15 s, Control
   Center, PiP) note the layer list, the `SWEET EDR` klog lines, and the requested and applied nits.
2. A: compare the same moments with `nami.display.edr` 1 and 0. If the lead holds, the video changes brightness when the
   controls appear, and again at the release.
3. A: choose a fix. Candidates, all unproven: get CoreAnimation to dim the UI itself by answering its display EDR
   request (`SwapSetDisplayEdr`; the comment says the factor never arrives because "brightness control is not enabled");
   or take the headroom away while the video is composited, so that CoreAnimation draws it for the SDR panel. A longer
   or shorter hold only moves the jump.
4. B: compare HDR with SDR video, and UBWC scanout on with off. A frame capture of one PiP frame shows which draw makes the
   shade.
5. If A and B have separate causes, fix and check them separately. Split B off as its own task if it turns out to be big.

Follow the kext rules: `NamiFramebuffer.cpp` is in `QcomDisplayMDSS.kext`. Never change iOS preferences or Apple files.

## Done when

- **verified (driver):** requested and applied nits and the video gain are logged for each state in step 1, and stay
  consistent when the controls come and go.
- **human-verified:** the owner sees controls and video at a natural brightness, no jump, and clean PiP corners.
- SDR video, auto-brightness and the brightness slider behave as before.

## Stop and report if

- The panel would have to stay near maximum brightness for normal UI, or the phone gets hot in the HDR tests.
- The fix would need a change to an Apple file or preference.

## Result log
- 2026-12-27 22:25 DSP-23/claude [r27-sys04-6 (1E01442F)]: brief written from the owner's two observations of 2026-12-27; code lead for part A is read, not measured. Next: step 1, once SYS-04 is off the phone
