#!/usr/bin/env python3
"""ui_recover.py — Host UI state inspection, owner-activity guard, and safe UI recovery (AGT-16).

Designed to be invoked standalone or wired into `pa27` as:
  pa27 owner-hold [on|off|status] [--reason TEXT] [--json]
  pa27 ui-state   [--json] [--host HOST]
  pa27 owner-idle [--min-secs 30] [--json] [--host HOST]
  pa27 ui-recover [--min-secs 30] [--force] [--json] [--host HOST]

Phase B kernel sysctl contract (gracefully degraded when absent on older kernels):
  - nami.input.last_phys_touch_ms : uint64 monotonic uptime ms at last physical touch (0 = never; <0 = never sentinel)
  - nami.input.last_phys_key_ms   : uint64 monotonic uptime ms at last physical key (0 = never; <0 = never sentinel)
  - nami.input.phys_count         : uint64 count of physical touch/key events since boot
  - nami.input.now_ms             : optional uint64 current monotonic uptime ms (else uiprobe uptime_ms / kern.boottime)
  - nami.display.power_state      : int (1=on, 0=off) or string ("on"/"off")
  - nami.input.inject             : optional RW string sysctl used by `namictl hid` (falls back to UDP 127.0.0.1:5141)
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import shlex
import socket
import struct
import subprocess
import sys
import time
import urllib.request
from typing import Any, Callable

_AGENT_DIR = os.path.dirname(os.path.realpath(__file__))
if _AGENT_DIR not in sys.path:
    sys.path.insert(0, _AGENT_DIR)

from pf_env import env_pf as _env_pf, get_pf as _get_pf, get_wifi_host as _get_wifi_host
import palock

USB_PHONE_HOST = "192.168.7.2"
POKE_PORT = 5141
EX_OWNER_ACTIVE = 75

UI_STATE_SYSCTLS = (
    "nami.input.last_phys_touch_ms",
    "nami.input.last_phys_key_ms",
    "nami.input.phys_count",
    "nami.input.now_ms",
    "nami.display.power_state",
    "nami.sec.passcode_state",
    "nami.power.external",
    "nami.display.ubwc_disp",
    "kern.boottime",
)

MODAL_DISMISS_LABELS = (
    "Cancel",
    "Not Now",
    "Dismiss",
    "Don't Allow",
    "Don\u2019t Allow",
    "Close",
    "OK",
)


def pf_dir() -> str:
    return _env_pf("PF27", "PF", "P") or _get_pf()


def owner_hold_path() -> str:
    return os.path.join(pf_dir(), "state", "owner-hold.json")


def _utc_iso(ts: float) -> str:
    return datetime.datetime.fromtimestamp(ts, tz=datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def read_owner_hold(path: str | None = None, *, now: float | None = None) -> dict[str, Any]:
    p = path or owner_hold_path()
    now_t = time.time() if now is None else now
    raw = palock.atomic_load_json(p, dict)
    if not isinstance(raw, dict) or not raw.get("active"):
        return {
            "active": False,
            "reason": "",
            "set_at": None,
            "set_at_iso": "",
            "by": "",
            "age_s": None,
            "path": p,
        }
    set_at = raw.get("set_at")
    age_s = round(max(0.0, now_t - float(set_at)), 1) if isinstance(set_at, (int, float)) else None
    return {
        "active": True,
        "reason": str(raw.get("reason") or "owner using phone"),
        "set_at": float(set_at) if isinstance(set_at, (int, float)) else None,
        "set_at_iso": str(raw.get("set_at_iso") or ""),
        "by": str(raw.get("by") or "owner"),
        "age_s": age_s,
        "path": p,
    }


def set_owner_hold(
    active: bool,
    reason: str = "",
    *,
    by: str | None = None,
    path: str | None = None,
    now: float | None = None,
) -> dict[str, Any]:
    p = path or owner_hold_path()
    now_t = time.time() if now is None else now
    with palock.broker_lock():
        if active:
            doc = {
                "active": True,
                "reason": (reason or "owner using phone").strip(),
                "set_at": now_t,
                "set_at_iso": _utc_iso(now_t),
                "by": by or os.environ.get("PA_ACTOR") or "owner",
            }
            palock.atomic_save_json(p, doc)
        else:
            try:
                os.unlink(p)
            except FileNotFoundError:
                pass
    return read_owner_hold(p, now=now_t)


def _discover_wifi_host() -> str:
    env_h = _get_wifi_host("")
    if env_h:
        return env_h
    try:
        with urllib.request.urlopen("http://127.0.0.1:8765/api/now", timeout=1.5) as resp:
            data = json.loads(resp.read().decode("utf-8", errors="replace"))
            w = ((data.get("link") or {}).get("wifi_host") or "").strip()
            if w:
                return w
    except Exception:
        pass
    return ""


def _ping_ok(host: str, timeout_s: int = 1) -> bool:
    if not host:
        return False
    try:
        r = subprocess.run(
            ["ping", "-c", "1", "-W", str(timeout_s), host],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=timeout_s + 1.5,
        )
        return r.returncode == 0
    except Exception:
        return False


def pick_phone_host(explicit_host: str | None = None) -> tuple[str, str]:
    """Return (host_ip, link_kind) where link_kind is 'usb' or 'wifi'."""
    if explicit_host:
        h = explicit_host.strip()
        return h, ("usb" if h == USB_PHONE_HOST else "wifi")

    link_pref = (os.environ.get("PA_LINK") or "auto").strip().lower()
    if link_pref == "usb":
        return USB_PHONE_HOST, "usb"
    if link_pref == "wifi":
        w = _discover_wifi_host()
        return (w or USB_PHONE_HOST), ("wifi" if w else "usb")

    if _ping_ok(USB_PHONE_HOST, timeout_s=1):
        return USB_PHONE_HOST, "usb"
    w = _discover_wifi_host()
    if w and _ping_ok(w, timeout_s=2):
        return w, "wifi"
    return USB_PHONE_HOST, "usb"


def ssh_base_cmd(host: str, *, connect_timeout: int = 5) -> list[str]:
    key = os.path.expanduser("~/.ssh/redfin-claude")
    cmd = ["ssh"]
    if os.path.isfile(key):
        cmd += ["-i", key]
    cmd += [
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", f"ConnectTimeout={connect_timeout}",
        "-o", "ServerAliveInterval=5",
        "-o", "ServerAliveCountMax=3",
        "-o", "TCPKeepAlive=yes",
        "-o", "LogLevel=ERROR",
        "-o", "BatchMode=yes",
        f"root@{host}",
    ]
    return cmd


def run_ssh(host: str, remote_cmd: str, *, timeout: float = 12.0) -> tuple[int, str, str]:
    try:
        r = subprocess.run(
            ssh_base_cmd(host) + [remote_cmd],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return 124, "", f"ssh timeout ({timeout}s)"
    except OSError as e:
        return 127, "", str(e)


def _format_udp_poke(cmd_args: list[str]) -> str:
    if not cmd_args:
        raise ValueError("empty HID command")
    sub = cmd_args[0]
    if sub == "disp":
        return "p disp" if len(cmd_args) == 1 else f"p disp {cmd_args[1]}"
    return " ".join(str(x) for x in cmd_args)


def send_udp_poke(host: str, payload: str, *, port: int = POKE_PORT) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.sendto((payload.rstrip("\n") + "\n").encode("utf-8"), (host, port))
    finally:
        sock.close()


def send_hid(
    host: str,
    link: str,
    cmd_args: list[str],
    *,
    ssh_runner: Callable[[str, str, float], tuple[int, str, str]] | None = None,
    udp_sender: Callable[[str, str], None] | None = None,
) -> tuple[bool, str]:
    """Send HID / display command. Uses UDP 5141 on USB ue0, falling back to SSH `namictl hid` on Wi-Fi."""
    payload = _format_udp_poke(cmd_args)
    if link == "usb" and host == USB_PHONE_HOST:
        try:
            if udp_sender is not None:
                udp_sender(host, payload)
            else:
                send_udp_poke(host, payload)
            return True, f"udp:{host}:{POKE_PORT} {payload}"
        except OSError:
            pass

    runner = ssh_runner or (lambda h, c, t: run_ssh(h, c, timeout=t))
    quoted = " ".join(shlex.quote(str(a)) for a in cmd_args)
    rc, out, err = runner(host, f"/var/local/bin/namictl hid {quoted}", 8.0)
    if rc == 0:
        return True, f"namictl-hid:{host} {out.strip() or payload}"
    return False, f"namictl-hid failed (rc={rc}): {(err or out).strip()}"


def _parse_int(val: str | None) -> int | None:
    if val is None:
        return None
    s = val.strip()
    if not s or s == "(none)":
        return None
    try:
        return int(s, 0)
    except ValueError:
        return None


def _parse_boottime_sec(hex_val: str | None) -> int | None:
    """Parse `sctl kern.boottime` opaque hex bytes (little-endian struct timeval)."""
    if not hex_val:
        return None
    s = hex_val.strip()
    if len(s) < 16 or not re.fullmatch(r"[0-9a-fA-F]+", s):
        return None
    try:
        raw = bytes.fromhex(s[:16])
        return struct.unpack("<q", raw)[0]
    except Exception:
        return None


def _parse_display_power(val: str | None) -> str:
    if val is None:
        return "unknown"
    s = val.strip().lower()
    if s in ("1", "on", "true", "awake"):
        return "on"
    if s in ("0", "off", "false", "asleep"):
        return "off"
    return "unknown"


def _parse_passcode_locked(val: str | None) -> bool:
    if not val:
        return False
    return bool(re.search(r"\blocked=1\b", val))


def compute_phys_age_s(
    raw_ms: int | None,
    *,
    phys_count: int | None = None,
    uptime_ms: int | None = None,
    now_epoch_ms: int | None = None,
) -> float | None:
    """Convert `nami.input.last_phys_{touch,key}_ms` into elapsed seconds, or None if unavailable/never."""
    if raw_ms is None:
        return None
    if raw_ms < 0:
        return None
    if phys_count == 0:
        return None
    if raw_ms == 0:
        return None
    if raw_ms > 1_000_000_000_000:
        if now_epoch_ms is None:
            now_epoch_ms = int(time.time() * 1000)
        return round(max(0.0, (now_epoch_ms - raw_ms) / 1000.0), 3)
    if uptime_ms is not None and uptime_ms > 0:
        return round(max(0.0, (uptime_ms - raw_ms) / 1000.0), 3)
    return round(raw_ms / 1000.0, 3)


def _default_ui_dict() -> dict[str, Any]:
    return {
        "logical_w": 375,
        "logical_h": 812,
        "panel_w": 1080,
        "panel_h": 2340,
        "bundles": [],
        "foreground_bundle": "",
        "is_lock_screen": False,
        "is_passcode_pad": False,
        "is_modal_alert": False,
        "is_control_center": False,
        "is_notification_center": False,
        "has_secure_text_field": False,
        "target_count": 0,
        "moving_count": 0,
        "home_page_hint": "",
    }


def build_ui_state_batch_cmd(*, sample_ms: int = 120) -> str:
    sysctls = " ".join(UI_STATE_SYSCTLS)
    return (
        f"for n in {sysctls}; do "
        "o=$(/var/local/bin/sctl \"$n\" 2>/dev/null) && printf 'SYSCTL %s\\n' \"$o\" || printf 'SYSCTL %s: (none)\\n' \"$n\"; "
        "done; "
        "printf 'EPOCH %s\\n' \"$(date +%s 2>/dev/null || echo 0)\"; "
        "printf '@@UIPROBE\\n'; "
        f"if [ -x /var/local/bin/uiprobe ]; then /var/local/bin/uiprobe --sample-ms {int(sample_ms)} --state-json 2>/dev/null || echo '{{}}'; else echo '{{}}'; fi"
    )


def parse_ui_state_batch(
    stdout: str,
    *,
    host: str = "",
    link: str = "",
    owner_hold: dict[str, Any] | None = None,
    reachable: bool = True,
    now_epoch_s: float | None = None,
) -> dict[str, Any]:
    raw_sysctls: dict[str, str | None] = {}
    phone_epoch_s: int | None = None
    ui_lines: list[str] = []
    in_ui = False

    for line in stdout.splitlines():
        if line.strip() == "@@UIPROBE":
            in_ui = True
            continue
        if in_ui:
            if line.strip():
                ui_lines.append(line.strip())
            continue
        if line.startswith("SYSCTL "):
            rest = line[7:]
            if ": " in rest:
                k, v = rest.split(": ", 1)
                v = v.strip()
                raw_sysctls[k.strip()] = None if v == "(none)" else v
        elif line.startswith("EPOCH "):
            phone_epoch_s = _parse_int(line[6:])

    ui = _default_ui_dict()
    uiprobe_ok = False
    for candidate in reversed(ui_lines):
        if candidate.startswith("{") and candidate.endswith("}"):
            try:
                parsed = json.loads(candidate)
                if isinstance(parsed, dict) and parsed:
                    ui.update(parsed)
                    uiprobe_ok = True
                    break
            except ValueError:
                continue

    last_touch_ms = _parse_int(raw_sysctls.get("nami.input.last_phys_touch_ms"))
    last_key_ms = _parse_int(raw_sysctls.get("nami.input.last_phys_key_ms"))
    phys_count = _parse_int(raw_sysctls.get("nami.input.phys_count"))
    now_ms_sysctl = _parse_int(raw_sysctls.get("nami.input.now_ms"))

    uptime_ms: int | None = now_ms_sysctl
    if uptime_ms is None and isinstance(ui.get("uptime_ms"), (int, float)) and ui["uptime_ms"] > 0:
        uptime_ms = int(ui["uptime_ms"])
    if uptime_ms is None:
        bt_s = _parse_boottime_sec(raw_sysctls.get("kern.boottime"))
        ref_s = phone_epoch_s if (phone_epoch_s and phone_epoch_s > 1_000_000_000) else (
            int(now_epoch_s) if now_epoch_s else int(time.time())
        )
        if bt_s is not None and ref_s >= bt_s:
            uptime_ms = (ref_s - bt_s) * 1000

    now_epoch_ms = int((now_epoch_s if now_epoch_s is not None else time.time()) * 1000)
    if phone_epoch_s and phone_epoch_s > 1_000_000_000:
        now_epoch_ms = phone_epoch_s * 1000

    touch_age_s = compute_phys_age_s(
        last_touch_ms,
        phys_count=phys_count,
        uptime_ms=uptime_ms,
        now_epoch_ms=now_epoch_ms,
    )
    key_age_s = compute_phys_age_s(
        last_key_ms,
        phys_count=phys_count,
        uptime_ms=uptime_ms,
        now_epoch_ms=now_epoch_ms,
    )

    disp_power = _parse_display_power(raw_sysctls.get("nami.display.power_state"))
    pc_raw = raw_sysctls.get("nami.sec.passcode_state")
    pc_locked = _parse_passcode_locked(pc_raw)
    pwr_ext = _parse_int(raw_sysctls.get("nami.power.external"))
    ubwc_disp = _parse_int(raw_sysctls.get("nami.display.ubwc_disp"))

    hold = owner_hold if owner_hold is not None else read_owner_hold()

    return {
        "host": host,
        "link": link,
        "reachable": reachable,
        "uiprobe_ok": uiprobe_ok,
        "owner_hold": hold,
        "uptime_ms": uptime_ms,
        "last_phys_touch_ms": last_touch_ms,
        "last_phys_key_ms": last_key_ms,
        "phys_count": phys_count,
        "last_phys_touch_age_s": touch_age_s,
        "last_phys_key_age_s": key_age_s,
        "display_power_state": disp_power,
        "passcode_state": pc_raw,
        "passcode_locked": pc_locked,
        "power_external": pwr_ext,
        "ubwc_disp": ubwc_disp,
        "sysctls": {
            "nami.input.last_phys_touch_ms": last_touch_ms,
            "nami.input.last_phys_key_ms": last_key_ms,
            "nami.input.phys_count": phys_count,
            "nami.display.power_state": raw_sysctls.get("nami.display.power_state"),
            "nami.sec.passcode_state": pc_raw,
            "nami.power.external": pwr_ext,
            "nami.display.ubwc_disp": ubwc_disp,
        },
        "ui": ui,
        "foreground_bundle": str(ui.get("foreground_bundle") or ""),
        "is_lock_screen": bool(ui.get("is_lock_screen")),
        "is_passcode_pad": bool(ui.get("is_passcode_pad")),
        "is_modal_alert": bool(ui.get("is_modal_alert")),
        "is_control_center": bool(ui.get("is_control_center")),
        "is_notification_center": bool(ui.get("is_notification_center")),
        "has_secure_text_field": bool(ui.get("has_secure_text_field")),
        "target_count": int(ui.get("target_count") or 0),
        "moving_count": int(ui.get("moving_count") or 0),
        "home_page_hint": str(ui.get("home_page_hint") or ""),
    }


def collect_ui_state(
    *,
    host: str | None = None,
    link: str | None = None,
    timeout: float = 12.0,
    sample_ms: int = 120,
    ssh_runner: Callable[[str, str, float], tuple[int, str, str]] | None = None,
    hold_path: str | None = None,
) -> dict[str, Any]:
    h, lnk = (host, link or ("usb" if host == USB_PHONE_HOST else "wifi")) if host else pick_phone_host()
    runner = ssh_runner or (lambda tgt, cmd, t: run_ssh(tgt, cmd, timeout=t))
    hold = read_owner_hold(hold_path)
    rc, out, err = runner(h, build_ui_state_batch_cmd(sample_ms=sample_ms), timeout)
    if rc != 0 and not out.strip():
        st = parse_ui_state_batch("", host=h, link=lnk, owner_hold=hold, reachable=False)
        st["error"] = (err or f"ssh failed (rc={rc})").strip()
        return st
    return parse_ui_state_batch(out, host=h, link=lnk, owner_hold=hold, reachable=True)


def evaluate_owner_idle(state: dict[str, Any], *, min_secs: float = 30.0) -> dict[str, Any]:
    """Evaluate whether it is safe for an agent to drive UI input without interrupting the owner."""
    reasons: list[str] = []
    hold = state.get("owner_hold") or {}
    if hold.get("active"):
        r = hold.get("reason") or "owner using phone"
        reasons.append(f"owner-hold active ({r})")

    t_age = state.get("last_phys_touch_age_s")
    if t_age is not None and t_age < min_secs:
        reasons.append(f"physical touch {t_age:.1f}s ago (< {min_secs:g}s)")

    k_age = state.get("last_phys_key_age_s")
    if k_age is not None and k_age < min_secs:
        reasons.append(f"physical key {k_age:.1f}s ago (< {min_secs:g}s)")

    ui = state.get("ui") or {}
    has_secure = bool(state.get("has_secure_text_field") or ui.get("has_secure_text_field"))
    if has_secure:
        reasons.append("secure text field visible")

    is_passcode = bool(state.get("is_passcode_pad") or ui.get("is_passcode_pad"))
    if is_passcode:
        reasons.append("passcode pad visible")

    idle = len(reasons) == 0
    return {
        "idle": idle,
        "status": "IDLE" if idle else "OWNER_ACTIVE",
        "reasons": reasons,
        "min_secs": min_secs,
        "last_phys_touch_age_s": t_age,
        "last_phys_key_age_s": k_age,
        "owner_hold": hold,
        "has_secure_text_field": has_secure,
        "is_passcode_pad": is_passcode,
    }


def _is_settled_home(state: dict[str, Any]) -> bool:
    return (
        state.get("foreground_bundle") == "com.apple.springboard"
        and int(state.get("moving_count", 0)) == 0
        and not state.get("is_lock_screen")
        and not state.get("is_passcode_pad")
        and not state.get("is_modal_alert")
        and not state.get("is_control_center")
        and not state.get("is_notification_center")
        and state.get("display_power_state") != "off"
    )


def _is_passcode_blocked(state: dict[str, Any]) -> list[str]:
    reasons: list[str] = []
    if state.get("is_passcode_pad"):
        reasons.append("passcode pad visible")
    if state.get("passcode_locked"):
        reasons.append("kernel passcode locked=1")
    return reasons


def recover_ui(
    *,
    host: str | None = None,
    link: str | None = None,
    min_secs: float = 30.0,
    force: bool = False,
    settle_timeout_s: float = 2.0,
    poll_interval_s: float = 0.3,
    state_fetcher: Callable[[], dict[str, Any]] | None = None,
    hid_sender: Callable[[list[str]], tuple[bool, str]] | None = None,
    ssh_runner: Callable[[str, str, float], tuple[int, str, str]] | None = None,
    wake_runner: Callable[[], tuple[bool, str]] | None = None,
    sleep_fn: Callable[[float], None] = time.sleep,
    time_fn: Callable[[], float] = time.monotonic,
    hold_path: str | None = None,
) -> tuple[int, dict[str, Any]]:
    """Safe UI recovery state machine returning to a settled SpringBoard home screen."""
    h, lnk = (host, link or ("usb" if host == USB_PHONE_HOST else "wifi")) if host else pick_phone_host()
    runner = ssh_runner or (lambda tgt, cmd, t: run_ssh(tgt, cmd, timeout=t))
    fetch = state_fetcher or (lambda: collect_ui_state(host=h, link=lnk, ssh_runner=runner, hold_path=hold_path))
    do_hid = hid_sender or (lambda args: send_hid(h, lnk, args, ssh_runner=runner))

    actions: list[str] = []
    state = fetch()
    if not state.get("reachable", True):
        return 1, {
            "ok": False,
            "status": "unreachable",
            "reasons": [state.get("error") or "phone unreachable"],
            "actions": actions,
            "state": state,
        }

    # 1) Owner-idle check (exit 75 unless --force)
    idle_info = evaluate_owner_idle(state, min_secs=min_secs)
    if not force and not idle_info["idle"]:
        return EX_OWNER_ACTIVE, {
            "ok": False,
            "status": "refused_owner_active",
            "reasons": idle_info["reasons"],
            "actions": actions,
            "owner_idle": idle_info,
            "state": state,
        }

    # 2) Passcode safety guard (always refused, even under --force)
    pc_reasons = _is_passcode_blocked(state)
    if pc_reasons:
        return 1, {
            "ok": False,
            "status": "refused_passcode_locked",
            "reasons": pc_reasons,
            "actions": actions,
            "state": state,
        }

    if _is_settled_home(state):
        return 0, {
            "ok": True,
            "status": "already_home",
            "actions": actions,
            "state": state,
        }

    # 3) Wake display if off (or unknown with 0 AX targets)
    need_wake = (
        state.get("display_power_state") == "off"
        or (state.get("display_power_state") == "unknown" and int(state.get("target_count", 0)) == 0)
    )
    if need_wake:
        if wake_runner is not None:
            ok, detail = wake_runner()
            actions.append(f"wake:{detail}" if ok else f"wake_failed:{detail}")
        else:
            do_hid(["key", "0", "100"])
            sleep_fn(0.8)
            do_hid(["swipe", "540", "2335", "540", "1500", "120"])
            sleep_fn(0.8)
            do_hid(["disp", "on"])
            sleep_fn(0.3)
            actions.append("wake_display")
        state = fetch()
        pc_reasons = _is_passcode_blocked(state)
        if pc_reasons:
            return 1, {
                "ok": False,
                "status": "refused_passcode_locked",
                "reasons": pc_reasons,
                "actions": actions,
                "state": state,
            }

    # 4) Dismiss Lock Screen (no passcode)
    if state.get("is_lock_screen"):
        do_hid(["swipe", "540", "2335", "540", "1100", "220"])
        actions.append("dismiss_lock_screen")
        sleep_fn(0.6)
        state = fetch()
        pc_reasons = _is_passcode_blocked(state)
        if pc_reasons:
            return 1, {
                "ok": False,
                "status": "refused_passcode_locked",
                "reasons": pc_reasons,
                "actions": actions,
                "state": state,
            }

    # 5) Dismiss modal alerts safely (prefer Cancel/Not Now/Dismiss/Don't Allow/OK via AX press)
    if state.get("is_modal_alert"):
        dismissed = False
        for lbl in MODAL_DISMISS_LABELS:
            rc, _, _ = runner(h, f"/var/local/bin/uiprobe --sample-ms 0 --find {shlex.quote(lbl)} --press", 5.0)
            if rc == 0:
                actions.append(f"dismiss_modal_alert:{lbl}")
                dismissed = True
                break
        if not dismissed:
            do_hid(["key", "3", "100"])
            actions.append("dismiss_modal_alert:home_key")
        sleep_fn(0.4)
        state = fetch()

    # 6) Dismiss Control Center / Notification Center
    if state.get("is_control_center") or state.get("is_notification_center"):
        do_hid(["swipe", "540", "2335", "540", "1300", "180"])
        actions.append("dismiss_cc_or_nc")
        sleep_fn(0.4)
        state = fetch()

    # 7) Send Home button (`key 3`, falling back to `namictl hid key 3 100` on Wi-Fi) and wait to settle
    if not _is_settled_home(state):
        ok, detail = do_hid(["key", "3", "100"])
        actions.append(f"home_key:{detail}" if ok else f"home_key_failed:{detail}")
        deadline = time_fn() + max(0.0, settle_timeout_s)
        while True:
            sleep_fn(min(poll_interval_s, max(0.05, deadline - time_fn())))
            state = fetch()
            pc_reasons = _is_passcode_blocked(state)
            if pc_reasons:
                return 1, {
                    "ok": False,
                    "status": "refused_passcode_locked",
                    "reasons": pc_reasons,
                    "actions": actions,
                    "state": state,
                }
            if _is_settled_home(state):
                break
            if time_fn() >= deadline:
                break

    settled = _is_settled_home(state)
    return (0 if settled else 1), {
        "ok": settled,
        "status": "recovered" if settled else "unsettled",
        "actions": actions,
        "state": state,
    }


# --------------------------------------------------------------------------- CLI
def _cmd_owner_hold(a: argparse.Namespace) -> int:
    action = a.action or "status"
    if action == "on":
        info = set_owner_hold(True, reason=a.reason or "owner using phone")
    elif action == "off":
        info = set_owner_hold(False)
    else:
        info = read_owner_hold()

    if a.json:
        print(json.dumps(info, separators=(",", ":")))
    else:
        if info["active"]:
            age = f" ({info['age_s']:.0f}s ago)" if info["age_s"] is not None else ""
            print(f"owner-hold: ON ({info['reason']}, by {info['by']}{age})")
        else:
            print("owner-hold: OFF")
    return 0


def _cmd_ui_state(a: argparse.Namespace) -> int:
    st = collect_ui_state(host=a.host, timeout=a.timeout)
    if a.json:
        print(json.dumps(st, separators=(",", ":")))
    else:
        if not st["reachable"]:
            print(f"ui-state: UNREACHABLE ({st['host']} via {st['link']}: {st.get('error', '')})")
            return 1
        flags = [
            name for name, key in (
                ("lock", "is_lock_screen"),
                ("passcode", "is_passcode_pad"),
                ("modal", "is_modal_alert"),
                ("cc", "is_control_center"),
                ("nc", "is_notification_center"),
                ("secure_text", "has_secure_text_field"),
            ) if st.get(key)
        ]
        t_str = f"{st['last_phys_touch_age_s']:.1f}s" if st["last_phys_touch_age_s"] is not None else "n/a"
        k_str = f"{st['last_phys_key_age_s']:.1f}s" if st["last_phys_key_age_s"] is not None else "n/a"
        hold_str = f"ON ({st['owner_hold']['reason']})" if st["owner_hold"]["active"] else "off"
        print(
            f"ui-state: fg={st['foreground_bundle'] or 'none'} disp={st['display_power_state']} "
            f"targets={st['target_count']} moving={st['moving_count']} flags={','.join(flags) or 'none'}"
        )
        print(
            f"  phys: touch_age={t_str} key_age={k_str} count={st['phys_count']} | "
            f"passcode_locked={int(st['passcode_locked'])} | owner-hold={hold_str} | "
            f"link={st['link']} ({st['host']})"
        )
    return 0 if st["reachable"] else 1


def _cmd_owner_idle(a: argparse.Namespace) -> int:
    st = collect_ui_state(host=a.host, timeout=a.timeout)
    res = evaluate_owner_idle(st, min_secs=a.min_secs)
    res["reachable"] = st["reachable"]
    if a.json:
        print(json.dumps(res, separators=(",", ":")))
    else:
        if res["idle"]:
            print("IDLE")
        else:
            print(f"OWNER_ACTIVE: {'; '.join(res['reasons'])}")
    return 0 if res["idle"] else 1


def _cmd_ui_recover(a: argparse.Namespace) -> int:
    rc, res = recover_ui(
        host=a.host,
        min_secs=a.min_secs,
        force=a.force,
        settle_timeout_s=a.settle_secs,
    )
    if a.json:
        print(json.dumps(res, separators=(",", ":")))
    else:
        st = res.get("state") or {}
        if res["ok"]:
            acts = ", ".join(res.get("actions") or []) or "none"
            print(
                f"ui-recover: {res['status']} (fg={st.get('foreground_bundle')}, "
                f"moving={st.get('moving_count')}, actions={acts})"
            )
        else:
            why = "; ".join(res.get("reasons") or []) or f"fg={st.get('foreground_bundle')} moving={st.get('moving_count')}"
            print(f"ui-recover: {res['status']} ({why})")
    return rc


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)

    p_hold = sp.add_parser("owner-hold", help="Set/clear/check $PF27/state/owner-hold.json")
    p_hold.add_argument("action", nargs="?", choices=["on", "off", "status"], default="status")
    p_hold.add_argument("--reason", default="", help="Reason text when enabling owner-hold")
    p_hold.add_argument("--json", action="store_true")
    p_hold.set_defaults(func=_cmd_owner_hold)

    p_state = sp.add_parser("ui-state", help="Fetch phone UI & physical-input state in one SSH batch")
    p_state.add_argument("--host", default=None)
    p_state.add_argument("--timeout", type=float, default=12.0)
    p_state.add_argument("--json", action="store_true")
    p_state.set_defaults(func=_cmd_ui_state)

    p_idle = sp.add_parser("owner-idle", help="Exit 0 (IDLE) if owner is not actively using the phone, else 1")
    p_idle.add_argument("--min-secs", type=float, default=30.0)
    p_idle.add_argument("--host", default=None)
    p_idle.add_argument("--timeout", type=float, default=12.0)
    p_idle.add_argument("--json", action="store_true")
    p_idle.set_defaults(func=_cmd_owner_idle)

    p_rec = sp.add_parser("ui-recover", help="Safely return phone to settled SpringBoard home screen")
    p_rec.add_argument("--min-secs", type=float, default=30.0)
    p_rec.add_argument("--force", action="store_true", help="Bypass owner-idle check (still refuses passcode lock)")
    p_rec.add_argument("--settle-secs", type=float, default=2.0)
    p_rec.add_argument("--host", default=None)
    p_rec.add_argument("--json", action="store_true")
    p_rec.set_defaults(func=_cmd_ui_recover)

    args = ap.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
