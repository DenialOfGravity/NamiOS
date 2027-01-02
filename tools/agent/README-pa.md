# pa27 (`tools/agent/pa`)

The phone agent as a direct command. `pa27 help` lists everything, `pa27 help --brief` one line per command, `pa27 help ACTION`
one action; this file has the details that don't fit there. All scripts of the repo are listed in docs/tools.md.

    pa27 status | pa27 snap | pa27 selftest | pa27 kext-cycle <KEXT> | pa27 boot NAME --reboot
    pa27 ui-state | pa27 owner-idle | pa27 ui-recover | pa27 view | pa27 cleanup <ID> [--prune-builds]
    pa27 lab status | pa27 seed-check [--rebuild] | pa27 lease acquire <ID> --class perf|exclusive --wait 600
    pa27 locks | pa27 tasks | pa27 newtask <ID> <TITLE> | pa27 tidy | pa27 q ACTION ARGS
    pa27 sh CMD | pa27 put LOCAL REMOTE [MODE] [--kg NOTE] | pa27 get REMOTE LOCAL | pa27 klog [--tail N] [--grep RE]
    pa27 disp [on|off] | pa27 sleep | pa27 tap X Y | pa27 tap-ui QUERY | pa27 swipe X1 Y1 X2 Y2 | pa27 key N
    pa27 perf on|off | pa27 benchsum LABEL | pa27 handtrace start|stop | pa27 framecap NAME

- Same code as phone-agent.sh (loaded with PA_LIB=1). Resource-scoped locks (`tools/agent/palock.py`) isolate
  screen/perf/state/reboot operations so non-conflicting commands run in parallel.
- `pa27 kext-cycle [KEXT...] [--name r27-...] [--dirty] [--no-reboot] [--check CMD]`: preferred single-command driver
  edit-boot loop (auto-seeds unmodified siblings from the matching pack, builds via `build-device-kexts.py`, packs with
  the calling worktree's `REPO`/`MKPAYLOAD_DIR`, auto-reboots with `owner-idle` guard, and verifies `kern.uuid` +
  `nami.board.kexts`). Also auto-seeds siblings when running `pa27 kexts --only <KEXT>` on a fresh branch.
- `pa27 boot NAME [--reboot] [--force]`: RAM-boots `NAME` from fastboot; with `--reboot`, checks `owner-idle` and
  runs `to-fastboot` automatically when iOS is running.
- `pa27 selftest [--quick|--full] [--json] [SUBSYSTEM...]`: closed-loop on-device self-test (`namiselftest`: 1 kHz
  speaker->mic acoustic loopback, LRA->IMU accelerometer vibration, torch, camera, HW VideoToolbox H.264 encode->decode
  PSNR, NamiMetal offscreen gradient readback, display, storage, net, power, apps, kexts, plus `klog` panic/CRASH delta).
- `pa27 ui-state [--json]`, `pa27 owner-idle [--min-secs 30]`, `pa27 owner-hold [on|off|status]`, `pa27 ui-recover`:
  kernel physical-input timestamps (`nami.input.last_phys_*`, `nami.display.power_state`) + `uiprobe --state-json` guard
  and deterministic recovery to settled SpringBoard Home (refuses owner-active or passcode pad).
- `pa27 view [--port 8790] [--fps 5] [--once-shot OUT.jpg]`: on-demand interactive localhost web console (`namiviewd`
  over stdio, 0% idle phone CPU when closed, delta-hashed JPEG, auto-pauses when `perf.lock` is held).
- `pa27 cleanup <ID> [--prune-builds] [--force] [--dry-run]`: removes merged task worktrees (`~/wt27/<ID>` or
  `.t3/worktrees/ios27-redfin/*`), deletes merged branches, and clears `$PF27/builds/kexts/task_<ID>*`. With
  `--prune-builds`, also removes superseded `$PF27/builds/xnu/*<ID>*` build directories while automatically protecting
  any kernel referenced by `state/booted.json` or `state/flashed-boot.json` (by path and Mach-O `LC_UUID`).
- `pa27 seed-check [--ref HEAD] [--json] [--rebuild] [--dry-run]`: checks `$PF27/hmetal-cache-seed.key` against the
  current Mesa/shader compiler sources (`tools/agent/seed_check.py`); `--rebuild` compiles and packs a fresh seed cache
  using the matching `hm-seed` and pulled cache.
- `pa27 lab bootstrap|status|flush-learnings`: manages the local `$PF27/lab` git telemetry store (checkpoints, personal
  `$PF27/lab/state/redfin.toml`, and queued learnings before batched flush to `main`).
- `pa27 lease acquire <ID> --class screen|perf|exclusive [--ttl 180] [--wait 600]`: blocks in a single command across
  both conflicting leases and active `train.lock`/`perf.lock` flocks (prefer `--wait 600` over polling `pa27 holder`).
- **Transport & crash attribution hardening:** SSH commands use keepalives (`ServerAliveInterval=5`,
  `ServerAliveCountMax=3`, `TCPKeepAlive=yes`) so wedged links fail in ~15 s instead of hanging; `pa-cap.py` never
  leaves 0-byte `logs/pa-out/` files; `slot-check` retries once after 2 s on `usbipd` re-enumeration timeouts;
  `lastlog.sh` prefixes UFS persistent logs with `[PREVIOUS BOOT — NOT CURRENT RUNNING KERNEL ...]` compared against
  `state/booted.json`; `pa27 klog` reports `[boot <img/uuid>]` and separates `CRASH` counts from `ReportCrashService spawns`.
- **Disk-space guards:** `pa27 snap` warns when Windows `C:` (`/mnt/c`) has < 30 GiB free (WSL `ext4.vhdx` exhaustion
  risk), and `pa27 kext-cycle` / `mkimage.py` / `build.sh` warn < 30 GiB and refuse < 12 GiB (`PA_IGNORE_DISK_LOW=1`).
- `pa27 put` = `state put --temp`: recorded test install (.st-new, sha check, old -> .st-prev once, mv), managed roots
  only. `pa27 revert file:PATH` undoes it, `pa27 keep KEY` promotes it into `$PF27/lab/state/redfin.toml` (auto-committed
  in `$PF27/lab`). `pa27 state ...` = state.py.
- `pa27 shot --panel`: reads staged MDP/DPU layers directly, resolving Display SMMU IOVAs (`< 0x80000000`) via
  `apps_smmu` page tables and decoding semi-planar `NV12`/`NV21` VIG layers into BGRA (`tools/agent/mdp-layers.py`).
- **Deprecated commands (kept for backwards compatibility only):**
  - `pa27 cycle`: **retired in SYS-75** (monolithic full-XNU builds removed; use `pa27 kext-cycle <KEXT>` for driver/kext work or `pa27 boot NAME --reboot` for base-kernel images).
  - `pa27 fallback`: **retired in SYS-10** (SweetMetal2 and the dispatcher were removed; NamiMetal is the only driver).
  - `pa27 lock`: **retired in HK-05** (use automatic resource locks, `pa27 run --class ...`, or `pa27 lease acquire`).
- Locks (`HK-05`, `tools/agent/palock.py`, `/tmp/pa-locks/`): ordered resource-scoped `flock`s (`train`, `perf`,
  `screen`, `state`, `daemon-<name>`, `pmem-klog`, plus crash-safe `want-train`/`want-perf` barriers). `pa27 start TASK`
  registers a concurrent session (`pa27 start TASK --host-only` registers without blocking on an active exclusive phone
  lease; `pa27 start TASK --exclusive` or `pa27 lease acquire` for temporary exclusive control);
  `pa27 run --class ... -- CMD` holds a resource lock across multi-step sequences; `pa27 overlay`, `pa27 train`, and `pa27 test`
  let multiple agents deploy overlays/trains and capture partitioned test outputs simultaneously.
- Journal and checked boots (phonelog.py): `pa27 log`, `pa27 note`, `pa27 flashed`; `pa27 boot`/`cycle` verify the kernel by
  kern.uuid, the agent re-checks whenever iOS reappears, `pa27 snap` prints the result first. See `pa27 help start`.
- Installed as `~/bin/pa27` (symlink to `tools/agent/pa` in `~/ios27-redfin`, which stays on `main`). Runs natively inside WSL/Linux (`PA_MAX_LINES` output cap applies automatically when stdout is non-TTY and not piped/redirected).
- `pa27 awake on|off|status`: keep the phone running during tests (no AP system sleep). Needed on battery, where a
  sleeping phone's frozen programs look like lost writes or hangs; on the cable the kernel stays awake by itself since
  PWR-20. Hold a lease; `off` when done. Sleep tests on the cable: `nami.sched.sleep_on_ac` (tasks/PWR-20.md).
- `pa27 wake` (final 2026-11-19): no input within 15 s of a backboardd start (its pid's line in the hm starts file;
  PA_WAKE_BBD_QUIET=N changes it), since an early touch leaves SpringBoard hanging the screen; after the wake it checks
  nami.display.fb_frames moves within 3 s of a no-op swipe (an idle screen draws nothing), else one real power off/on (key 0, pause, key 0) and checks again;
  "WAKE FAILED: frames still not moving" = the screen is stuck.
- `pa27 shot` reads through /var/local/bin/pmemsnap when it is installed (re-reads the black runs a ~1 s /dev/pmem read
  of a slot redrawn every frame produces; PA_SHOT_PLAIN=1 = the plain file-server read).
- `pa27 snap [--drift]` reads the sysctls listed in pa-snap.sysctls and shows temp overrides + the last state diff counts
  against `$PF27/lab/state/redfin.toml`. Metal driver status reports `metal: all on hm` (`NamiMetal` is the only driver).

## pa27 session: free-form UI session recorder + slow-moment finder (2026-11-17)

    pa27 session NAME [SECS=180] [--chunk 15] [--shots 3] [--pull auto|live|end] [--no-analyse] [--no-lock] [--no-rotate]
    pa27 session-stop                                   (or Ctrl-C in the session's terminal)
    python3 tools/agent/session-analyse.py DIR [--gap-ms 50] [--resp-ms 100] [--launch-ms 600] [--worst 15]

- Run it in a WSL terminal (it lasts SECS + pull + analysis). Wake the phone yourself
  first: the session injects nothing, never wakes/sleeps the display, restarts nothing. It holds the phone lock and
  refuses while a cycle or another sweettrace runs. Use the phone between "RECORDING STARTED" and "STOPPED".
- Trace (tools/agent/pa-session.sh writes a small dash script to /var/tmp/pa-sess-NAME/; session.log and
  manifest.json "trace_mode" say which mode ran):
  - rotate (the phone's sweettrace says "rotate" in `sweettrace -V`, sweettrace 2 from branch ws-tools-sweettrace-rotate):
    ONE `sweettrace -t SECS -s CHUNK` for the whole session: one kdebug session, a new file every CHUNK s, no gap at all
    (file N ends at the time stamp where N+1 starts; the analyser reads them as one trace).
  - chunks (older sweettrace, or --no-rotate): one sweettrace per chunk; chunk N+1 is retried from 1 s before chunk N
    ends (absolute phone clock) and gets kdebug when N releases it, before N writes its file. The first loop (hands1,
    2026-11-17) lost 0.97-2.02 s per boundary: it counted 1 s sleeps whose process starts added ~70-140 ms each
    under trace load, so it started the next chunk after the previous one had ended ("tries 0" every time). Gaps are
    listed in manifest.json "gaps_ms".
  Same classes as pa27 trace (0x21/0xa6, 0x31), -m 8M events, ~9-22 MB/s (hands1: ~20 MB/s while busy). --pull auto = keep everything on the
  phone and pull after the stop when /private/var has room (no ssh copies during the session), else pull + delete each
  chunk while the next records. Pull ~30 MB/s (~60 s for 180 s).
- Screenshots: every --shots s the `pa27 shot` path (64 bytes of VIG0 registers, fb-shot.py --where, the scanout surface
  from /dev/pmem; read-only) -> shots/NNN.png + .thumb.jpg; PC times in shots.tsv, mapped to trace time through the
  ssh clock probe and each chunk's wall clock. UBWC-compressed scanout (xnu 1111 path) gives no image ("ubwc" rows).
- Kernel log: the sweetmon copy (logs/mon/klog-*.txt) cut to the window; the ring (`klog`) if sweetmon isn't running.
- Output logs/sessions/NAME-MMDD-HHMMSS/: chunks/, shots/, klog.txt, manifest.json, chain.log, session.log, then
  report.txt, session.json, report.html (frame-interval timeline per 30 s with finger-down bands, slow moments,
  thumbnails; worst-15 and gesture tables).
- Analysis: ~1.4 s per 100 MB of trace (180 s session ~25-35 s, ~1 GB RAM). Also works on one pa27 trace folder
  (writes to its session/ subfolder; --klog FILE for the boot's klog; a klog of another boot is detected and dropped).
- Reading the report: worst list = frame gaps > 50 ms inside a running animation (or while the finger drags) and
  touch -> first frame > 100 ms from a still screen (a tap with no frame while down counts from the up) and launches
  (the gesture right before the klog exec: up -> the first frame after the app's first CONTENT commit, a >= 4 KB
  layer tree; plus "ready", an ESTIMATE of launch -> interactable: the first 500 ms after that frame with the app's
  main thread >= 85 % idle and no >= 2 KB commit) > 600 ms, each with one cause + evidence (app main thread on CPU per cluster /
  runnable / blocked + wakers, commits, backboardd display thread, GPU busy and frame GPU ms, SwapWait, shader builds,
  CPU load, GOV/THERMAL, CRASH/exec). "app idle until a timer fired" and low-rate app animations (commits every 2+
  vsyncs: Apple's 20-30 fps fades) are listed separately and not counted; so are frame gaps across a trace gap
  (between chunk files: no data) and idle gaps (render server + app idle, no app commits, big cores < 30 %, the app
  not blocked on another thread: nothing was animating). Gaps that end with a new touch > 100 ms into them are
  skipped (that touch's response is measured instead).

## 2026-11-20: TWRP shell actions (venus agent)
`pa27 twrp-sh CMD` (adb shell, timeout TWRP_SH_TIMEOUT s, default 120), `pa27 twrp-push LOCAL /tmp/...` (push only under
/tmp/), `pa27 twrp-get REMOTE LOCAL` (exec-out cat). For read-only diagnostics in a RAM-booted TWRP: never mount
userdata/metadata, never wipe/format/decrypt, never write a partition. Backups: phone-agent.sh.pre-twrpsh, pa.pre-twrpsh.

`pa27 twrp-hfs info | list PATH... | get PATH...` (FS-07) reads the iOS 16 root (HFS+ on `userdata`) without mounting it:
`list` writes names, sizes and modes, `get` a tar, both to `$P/ios16` (mode 700: may hold personal data and Apple files,
never commit). The device is opened read-only; it stops if `userdata` is mounted or not the expected partition, and
compares SHA-256 with the phone. Files compressed with decmpfs are listed (`z`) but not copied. The journal is not
replayed: after an unclean shutdown the newest changes may be missing. Reader: `tools/hfsx.c`, usable on any HFS+ image.


## 2026-11-26: low-context output (backup: pa.pre-ctx)
- **Output cap**: when pa's stdout goes straight back to a non-interactive caller (not a TTY, pipe, or file redirect), output over
  PA_MAX_LINES (200) is cut to head 100 + tail 100, lines to 300 chars, and saved in full to logs/pa-out/ACT-*.txt (path
  printed). Pipes and redirects in scripts are never cut (the cap compares pa's stdout with `$PPID`'s stdout).
  PA_FULL=1 turns it off; PA_CAP=1 forces it on. `help`, `session` are exempt. Implementation: tools/agent/pa-cap.py.
- **pa27 digest klog|FILE [--last S] [--after RE] [--grep RE] [--lines N] [--max N]** (tools/agent/logdigest.py): any
  log in ~30 lines: lines that differ only in numbers grouped with counts and time span, important ones first
  (counter-style "failed 0" doesn't count), most repeated, newest one-offs, then the path. [ts] logs are time-sorted
  (the klog ring is dumped wrapped), so "last N" really is the newest.
- **pa27 klog** gained --last S, --after RE, --max N, --digest; its tail/grep output is now time-sorted.
- **pa27 oslog PROC SECS [--grep RE] [--raw] [--debug]**: bounded (≤60 s) unified log -> logs/oslog/PROC-*.txt, digested.
- **pa27 help --brief**: ~28 lines (one per pa27 command + agent action names). **pa27 snap --short**: ~8 lines.

## 2026-11-26: fastboot crash dumps & managed NETLOG (`pa27 crashdump`)
- **`pa27 crashdump [LABEL] [--twrp] [--stay-twrp]`** (alias `pa27 crash`): saves a timestamped bundle under
  `logs/crashes/LABEL-YYYYMMDD-HHMMSS/` with `summary.txt`, `meta.json`, `fastboot-vars.txt` (when in fastboot),
  flushed kernel `netlog.txt` + `netlog-stall.txt`, sweetmon `mon-klog.txt` / `mon-now.json` / `mon-metrics.jsonl`,
  `live-tail.txt`, and `boot-readme.txt` / `boot.cmdline` / `temp-overrides.json`. Compares the newest kernel uptime
  across all log sources and highlights panic/stall/WDT/watchdog lines.
  - **`--twrp`**: when the phone is in fastboot, RAM-boots TWRP (`twrp-3.7.0_11-0-redfin.img`), pulls and decodes the
    UFS persistent console log (`sweetlog`, last 1025 blocks of `userdata`) and any `/sys/fs/pstore` files **before**
    booting iOS overwrites them, then returns to fastboot (unless `--stay-twrp`).
  - **`pa27 crashdump list [N]`** and **`pa27 crashdump show [NAME|latest]`** browse saved dumps.
- **Automatic capture on fastboot drop**: `phone-agent.sh` `auto_usb()` tracks when iOS is up and automatically saves a
  crash dump (`auto-fastboot-*`) if the phone unexpectedly drops into fastboot (ignoring planned `to-fastboot` and
  `cycle` reboots; set `PA_AUTO_CRASHDUMP_TWRP=1` to include automatic TWRP rescue). `cycle_job()` also saves a crash
  dump if a kernel resets into fastboot during boot.
- **Managed `netlog-rx.py` (`pa27 netlog-start|stop|status`)**: `phone-agent.sh` now starts and monitors
  `tools/agent/netlog-rx.py` (UDP 6666, 50 ms kernel NETLOG + polled stall dumps) alongside `sweetmon` and `live`, and
  `netlog-rx.py` now flushes buffered partial lines after 0.5 s of silence or on `SIGUSR1` so final crash lines are not
  held in memory. Backups: `pa.pre-crashdump`, `phone-agent.sh.pre-crashdump`, `netlog-rx.py.pre-crashdump`.
