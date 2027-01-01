#!/usr/bin/env python3
"""Unit tests for AGT-16 Slice A4: ui_recover.py & namiview.py."""
from __future__ import annotations

import io
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

_AGENT_DIR = os.path.dirname(os.path.realpath(__file__))
if _AGENT_DIR not in sys.path:
    sys.path.insert(0, _AGENT_DIR)

from _pytest_compat import ensure_pf_sandbox, pytest, run_module  # noqa: E402

if __name__ == '__main__':
    ensure_pf_sandbox()

import namiview
import palock
import ui_recover


# --------------------------------------------------------------------------- Helpers
def _make_state(**overrides):
    base = {
        "host": "192.168.7.2",
        "link": "usb",
        "reachable": True,
        "uiprobe_ok": True,
        "owner_hold": {"active": False, "reason": "", "set_at": None, "by": ""},
        "uptime_ms": 600_000,
        "last_phys_touch_ms": 500_000,
        "last_phys_key_ms": 400_000,
        "phys_count": 5,
        "last_phys_touch_age_s": 100.0,
        "last_phys_key_age_s": 200.0,
        "display_power_state": "on",
        "passcode_state": "mode=0 pinned=0 stored=none(ignored) locked=0 fails=0",
        "passcode_locked": False,
        "power_external": 1,
        "ubwc_disp": 1,
        "ui": {
            "logical_w": 360,
            "logical_h": 780,
            "panel_w": 1080,
            "panel_h": 2340,
            "bundles": ["com.apple.springboard"],
            "foreground_bundle": "com.apple.springboard",
            "is_lock_screen": False,
            "is_passcode_pad": False,
            "is_modal_alert": False,
            "is_control_center": False,
            "is_notification_center": False,
            "has_secure_text_field": False,
            "target_count": 20,
            "moving_count": 0,
            "home_page_hint": "Page 1 of 2",
        },
        "foreground_bundle": "com.apple.springboard",
        "is_lock_screen": False,
        "is_passcode_pad": False,
        "is_modal_alert": False,
        "is_control_center": False,
        "is_notification_center": False,
        "has_secure_text_field": False,
        "target_count": 20,
        "moving_count": 0,
        "home_page_hint": "Page 1 of 2",
    }
    base.update(overrides)
    for k in (
        "foreground_bundle",
        "is_lock_screen",
        "is_passcode_pad",
        "is_modal_alert",
        "is_control_center",
        "is_notification_center",
        "has_secure_text_field",
        "target_count",
        "moving_count",
        "home_page_hint",
    ):
        if k in overrides:
            base["ui"][k] = overrides[k]
    return base


class FakeNamiViewdProc:
    """In-memory mock of `namiviewd --stdio` supporting SNAP [prev_hash] and QUIT."""

    def __init__(self, frames: list[tuple[str, bytes]]):
        self._frames = list(frames)
        self._idx = 0
        self.snaps: list[str] = []
        self.quit_called = False
        self.terminated = False
        self._closed = False
        r_in, w_in = os.pipe()
        r_out, w_out = os.pipe()
        self.stdin = os.fdopen(w_in, "wb", buffering=0)
        self.stdout = os.fdopen(r_out, "rb", buffering=0)
        self.stderr = io.BytesIO()
        self._r_in = os.fdopen(r_in, "rb", buffering=0)
        self._w_out = os.fdopen(w_out, "wb", buffering=0)
        self._t = threading.Thread(target=self._serve, daemon=True)
        self._t.start()

    def _serve(self):
        try:
            while True:
                line = self._r_in.readline()
                if not line:
                    break
                cmd = line.decode("utf-8").strip()
                if cmd == "QUIT":
                    self.quit_called = True
                    break
                if cmd.startswith("SNAP"):
                    parts = cmd.split()
                    prev = parts[1] if len(parts) > 1 else ""
                    self.snaps.append(prev)
                    fhash, payload = self._frames[min(self._idx, len(self._frames) - 1)]
                    if self._idx < len(self._frames) - 1:
                        self._idx += 1
                    if prev and prev == fhash:
                        self._w_out.write(f"UNCHANGED {fhash}\n".encode("ascii"))
                    else:
                        hdr = f"FRAME {fhash} 540 1170 {len(payload)}\n".encode("ascii")
                        self._w_out.write(hdr + payload)
                    self._w_out.flush()
        except OSError:
            pass
        finally:
            self._closed = True
            for s in (self._r_in, self._w_out):
                try:
                    s.close()
                except OSError:
                    pass

    def poll(self):
        return 0 if self._closed else None

    def wait(self, timeout=None):
        self._t.join(timeout=timeout)
        return 0

    def terminate(self):
        self.terminated = True
        self._closed = True
        try:
            self.stdin.close()
        except OSError:
            pass

    def kill(self):
        self.terminate()


def _http_req(url: str, *, method: str = "GET", body: dict | None = None):
    data = json.dumps(body).encode("utf-8") if body is not None else None
    headers = {"Content-Type": "application/json"} if data is not None else {}
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=5) as resp:
            return resp.status, dict(resp.headers), resp.read()
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers), e.read()


# --------------------------------------------------------------------------- 1. owner-hold & ui-state parsing
def test_owner_hold_lifecycle(tmp_path, monkeypatch):
    monkeypatch.setenv("PF27", str(tmp_path))
    monkeypatch.setenv("PA_LOCK_DIR", str(tmp_path / "locks"))

    st0 = ui_recover.read_owner_hold()
    assert st0["active"] is False

    st1 = ui_recover.set_owner_hold(True, reason="replying to texts", by="owner/cli", now=1000.0)
    assert st1["active"] is True
    assert st1["reason"] == "replying to texts"
    assert os.path.isfile(tmp_path / "state" / "owner-hold.json")

    st2 = ui_recover.read_owner_hold(now=1012.5)
    assert st2["active"] is True
    assert st2["age_s"] == 12.5

    st3 = ui_recover.set_owner_hold(False)
    assert st3["active"] is False
    assert not os.path.exists(tmp_path / "state" / "owner-hold.json")


def test_parse_ui_state_batch_full_and_degraded(tmp_path, monkeypatch):
    monkeypatch.setenv("PF27", str(tmp_path))
    monkeypatch.setenv("PA_LOCK_DIR", str(tmp_path / "locks"))

    batch_phase_b = "\n".join([
        "SYSCTL nami.input.last_phys_touch_ms: 590000",
        "SYSCTL nami.input.last_phys_key_ms: 550000",
        "SYSCTL nami.input.phys_count: 14",
        "SYSCTL nami.input.now_ms: (none)",
        "SYSCTL nami.display.power_state: 1",
        "SYSCTL nami.sec.passcode_state: mode=1 pinned=0 stored=set locked=1 fails=0",
        "SYSCTL nami.power.external: 1",
        "SYSCTL nami.display.ubwc_disp: 1",
        "SYSCTL kern.boottime: 00000000000000000000000000000000",
        "EPOCH 1735430000",
        "@@UIPROBE",
        json.dumps({
            "logical_w": 360,
            "logical_h": 780,
            "panel_w": 1080,
            "panel_h": 2340,
            "bundles": ["com.apple.Preferences"],
            "foreground_bundle": "com.apple.Preferences",
            "is_lock_screen": False,
            "is_passcode_pad": False,
            "is_modal_alert": False,
            "is_control_center": False,
            "is_notification_center": False,
            "has_secure_text_field": True,
            "target_count": 12,
            "moving_count": 0,
            "home_page_hint": "",
            "uptime_ms": 600000,
        }),
    ])
    st = ui_recover.parse_ui_state_batch(batch_phase_b, host="192.168.7.2", link="usb")
    assert st["last_phys_touch_age_s"] == 10.0
    assert st["last_phys_key_age_s"] == 50.0
    assert st["phys_count"] == 14
    assert st["display_power_state"] == "on"
    assert st["passcode_locked"] is True
    assert st["foreground_bundle"] == "com.apple.Preferences"
    assert st["has_secure_text_field"] is True
    assert st["ui"]["logical_w"] == 360

    # Pre-Phase-B kernel: all new sysctls return (none) -> graceful degradation
    batch_pre_phase_b = "\n".join([
        "SYSCTL nami.input.last_phys_touch_ms: (none)",
        "SYSCTL nami.input.last_phys_key_ms: (none)",
        "SYSCTL nami.input.phys_count: (none)",
        "SYSCTL nami.input.now_ms: (none)",
        "SYSCTL nami.display.power_state: (none)",
        "SYSCTL nami.sec.passcode_state: mode=0 pinned=0 stored=none(ignored) locked=0",
        "SYSCTL nami.power.external: 1",
        "SYSCTL nami.display.ubwc_disp: 1",
        "EPOCH 1735430000",
        "@@UIPROBE",
        "{}",
    ])
    st_old = ui_recover.parse_ui_state_batch(batch_pre_phase_b, host="192.168.1.50", link="wifi")
    assert st_old["last_phys_touch_age_s"] is None
    assert st_old["last_phys_key_age_s"] is None
    assert st_old["display_power_state"] == "unknown"
    assert st_old["passcode_locked"] is False
    idle = ui_recover.evaluate_owner_idle(st_old, min_secs=30.0)
    assert idle["idle"] is True


# --------------------------------------------------------------------------- 2. owner-idle refusals
def test_owner_idle_refusals():
    # Clean idle state
    assert ui_recover.evaluate_owner_idle(_make_state(), min_secs=30)["idle"] is True

    # Recent physical touch
    r_touch = ui_recover.evaluate_owner_idle(_make_state(last_phys_touch_age_s=5.2), min_secs=30)
    assert r_touch["idle"] is False
    assert r_touch["status"] == "OWNER_ACTIVE"
    assert any("physical touch" in x for x in r_touch["reasons"])

    # Recent physical key
    r_key = ui_recover.evaluate_owner_idle(_make_state(last_phys_key_age_s=12.0), min_secs=30)
    assert r_key["idle"] is False
    assert any("physical key" in x for x in r_key["reasons"])

    # Secure text field visible
    r_sec = ui_recover.evaluate_owner_idle(_make_state(has_secure_text_field=True), min_secs=30)
    assert r_sec["idle"] is False
    assert any("secure text field" in x for x in r_sec["reasons"])

    # Passcode pad visible
    r_pc = ui_recover.evaluate_owner_idle(_make_state(is_passcode_pad=True), min_secs=30)
    assert r_pc["idle"] is False
    assert any("passcode pad" in x for x in r_pc["reasons"])

    # Owner hold active
    r_hold = ui_recover.evaluate_owner_idle(
        _make_state(owner_hold={"active": True, "reason": "testing camera"}), min_secs=30
    )
    assert r_hold["idle"] is False
    assert any("owner-hold" in x and "testing camera" in x for x in r_hold["reasons"])


# --------------------------------------------------------------------------- 3. ui-recover state machine
def test_ui_recover_refuses_owner_active_with_exit_75():
    hid_calls = []
    rc, res = ui_recover.recover_ui(
        host="192.168.7.2",
        link="usb",
        min_secs=30,
        force=False,
        state_fetcher=lambda: _make_state(last_phys_touch_age_s=4.0, foreground_bundle="com.apple.mobilesafari"),
        hid_sender=lambda args: (hid_calls.append(args) or True, "ok"),
        sleep_fn=lambda _: None,
    )
    assert rc == 75
    assert res["status"] == "refused_owner_active"
    assert hid_calls == []


def test_ui_recover_refuses_passcode_even_with_force():
    for override in ({"is_passcode_pad": True}, {"passcode_locked": True}):
        hid_calls = []
        rc, res = ui_recover.recover_ui(
            host="192.168.7.2",
            link="usb",
            force=True,
            state_fetcher=lambda o=override: _make_state(**o),
            hid_sender=lambda args: (hid_calls.append(args) or True, "ok"),
            sleep_fn=lambda _: None,
        )
        assert rc == 1
        assert res["status"] == "refused_passcode_locked"
        assert hid_calls == []


def test_ui_recover_full_flow_wake_alert_cc_home_settle():
    # Sequence: asleep -> awake with modal alert -> control center -> moving SpringBoard -> settled SpringBoard
    states = iter([
        _make_state(display_power_state="off", target_count=0, foreground_bundle=""),
        _make_state(display_power_state="on", foreground_bundle="com.apple.Preferences", is_modal_alert=True),
        _make_state(display_power_state="on", foreground_bundle="com.apple.Preferences", is_control_center=True),
        _make_state(display_power_state="on", foreground_bundle="com.apple.Preferences", is_control_center=False),
        _make_state(display_power_state="on", foreground_bundle="com.apple.springboard", moving_count=3),
        _make_state(display_power_state="on", foreground_bundle="com.apple.springboard", moving_count=0),
    ])
    hid_calls = []
    ssh_cmds = []
    clock = [0.0]

    def fake_sleep(s):
        clock[0] += s

    def fake_ssh(h, cmd, t):
        ssh_cmds.append(cmd)
        if "--find Cancel --press" in cmd:
            return 0, "pressed Cancel", ""
        return 1, "", "not found"

    rc, res = ui_recover.recover_ui(
        host="192.168.1.99",
        link="wifi",
        state_fetcher=lambda: next(states),
        hid_sender=lambda args: (hid_calls.append(args) or True, "namictl-hid"),
        ssh_runner=fake_ssh,
        sleep_fn=fake_sleep,
        time_fn=lambda: clock[0],
    )
    assert rc == 0
    assert res["ok"] is True
    assert res["status"] == "recovered"
    assert ["key", "0", "100"] in hid_calls
    assert ["disp", "on"] in hid_calls
    assert ["key", "3", "100"] in hid_calls
    assert any("--find Cancel --press" in c for c in ssh_cmds)


def test_ui_recover_aborts_if_wake_reveals_passcode():
    states = iter([
        _make_state(display_power_state="off", target_count=0, foreground_bundle=""),
        _make_state(display_power_state="on", is_lock_screen=True, is_passcode_pad=True),
    ])
    hid_calls = []
    rc, res = ui_recover.recover_ui(
        host="192.168.7.2",
        link="usb",
        state_fetcher=lambda: next(states),
        hid_sender=lambda args: (hid_calls.append(args) or True, "ok"),
        sleep_fn=lambda _: None,
    )
    assert rc == 1
    assert res["status"] == "refused_passcode_locked"
    # Should never send Home or unlock swipe after seeing passcode pad
    assert ["key", "3", "100"] not in hid_calls


def test_send_hid_wifi_uses_namictl_hid():
    ssh_cmds = []
    udp_calls = []

    def fake_ssh(h, cmd, t):
        ssh_cmds.append((h, cmd))
        return 0, "hid udp: key 3 100", ""

    ok, detail = ui_recover.send_hid(
        "192.168.1.42",
        "wifi",
        ["key", "3", "100"],
        ssh_runner=fake_ssh,
        udp_sender=lambda h, p: udp_calls.append((h, p)),
    )
    assert ok is True
    assert udp_calls == []
    assert ssh_cmds == [("192.168.1.42", "/var/local/bin/namictl hid key 3 100")]
    assert "namictl-hid" in detail


# --------------------------------------------------------------------------- 4. namiview.py HTTP & perf.lock auto-pause
def test_namiview_http_endpoints_delta_skip_hold_and_perf_lock(tmp_path, monkeypatch):
    monkeypatch.setenv("PF27", str(tmp_path))
    monkeypatch.setenv("PA_LOCK_DIR", str(tmp_path / "locks"))
    monkeypatch.setenv("PA_BRIDGE_LEGACY_LOCKS", "0")

    fake_jpeg_1 = b"\xff\xd8\xff\xe0FAKEJPEG1\xff\xd9"
    fake_jpeg_2 = b"\xff\xd8\xff\xe0FAKEJPEG2\xff\xd9"
    procs: list[FakeNamiViewdProc] = []
    hid_log: list[tuple[str, str, list[str]]] = []

    def proc_factory(host, w, q):
        p = FakeNamiViewdProc([
            ("1111222233334444", fake_jpeg_1),
            ("1111222233334444", fake_jpeg_1),  # unchanged -> delta skip
            ("aaaa5555bbbb6666", fake_jpeg_2),
        ])
        procs.append(p)
        return p

    ctrl = namiview.NamiViewController(
        phone_host="192.168.7.2",
        fps=15.0,
        idle_close_s=1.0,
        proc_factory=proc_factory,
        hid_sender=lambda h, l, args: (hid_log.append((h, l, args)) or True, "ok"),
        state_fetcher=lambda h, l: _make_state(foreground_bundle="com.apple.springboard"),
        hold_path=str(tmp_path / "state" / "owner-hold.json"),
    )
    srv = namiview.create_server("127.0.0.1", 0, ctrl)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    base = f"http://127.0.0.1:{port}"

    try:
        # Zero idle cost: no namiviewd subprocess spawned until a frame is requested
        assert len(procs) == 0
        code, _, raw = _http_req(f"{base}/")
        assert code == 200
        html = raw.decode("utf-8")
        assert "CA Redraw View" in html
        assert "Owner Using Phone (Hold Agents)" in html
        assert len(procs) == 0

        # Status before streaming
        code, _, raw = _http_req(f"{base}/api/status")
        assert code == 200
        st = json.loads(raw)
        assert st["paused_for_perf_lock"] is False
        assert st["stream_active"] is False

        # First frame spawns exactly 1 namiviewd --stdio subprocess
        code, hdrs, body = _http_req(f"{base}/api/frame")
        assert code == 200
        assert body == fake_jpeg_1
        assert hdrs.get("X-NamiView-Hash") == "1111222233334444"
        assert len(procs) == 1

        # Wait past min_interval (1/15s) and poll with prev hash -> 304 Not Modified (delta skip!)
        time.sleep(0.08)
        code, hdrs, body = _http_req(f"{base}/api/frame?prev=1111222233334444")
        assert code == 304
        assert hdrs.get("X-NamiView-Delta-Skip") == "1"
        assert len(procs) == 1

        code, _, raw = _http_req(f"{base}/api/status")
        st = json.loads(raw)
        assert st["delta_skips"] >= 1
        assert st["delta_skip_pct"] > 0

        # Toggle owner-hold via /api/hold
        code, _, raw = _http_req(f"{base}/api/hold", method="POST", body={"active": True, "reason": "manual check"})
        assert code == 200
        assert json.loads(raw)["owner_hold"]["active"] is True
        assert ui_recover.read_owner_hold(str(tmp_path / "state" / "owner-hold.json"))["active"] is True

        code, _, raw = _http_req(f"{base}/api/hold", method="POST", body={"active": False})
        assert code == 200
        assert json.loads(raw)["owner_hold"]["active"] is False

        # Input tap & key & config FPS
        code, _, raw = _http_req(f"{base}/api/input", method="POST", body={"action": "tap", "x": 540, "y": 1170})
        assert code == 200
        assert ("192.168.7.2", "usb", ["tap", "540", "1170"]) in hid_log

        code, _, raw = _http_req(f"{base}/api/config", method="POST", body={"fps": 10})
        assert code == 200
        assert json.loads(raw)["target_fps"] == 10.0

        # Real palock perf.lock held EX -> auto-pause!
        with palock.acquire("perf", task="BENCH-TEST", wait_s=5.0, label="fpsbench"):
            code, _, raw = _http_req(f"{base}/api/status")
            assert code == 200
            st = json.loads(raw)
            assert st["paused_for_perf_lock"] is True
            assert st["stream_active"] is False

            snaps_before = len(procs[-1].snaps)
            code, hdrs, _ = _http_req(f"{base}/api/frame")
            assert code == 204
            assert hdrs.get("X-NamiView-Paused") == "1"
            assert len(procs[-1].snaps) == snaps_before

            # Input also refused while perf.lock held (423 Locked)
            code, _, raw = _http_req(f"{base}/api/input", method="POST", body={"action": "tap", "x": 100, "y": 200})
            assert code == 423
            assert json.loads(raw)["error"] == "paused_for_perf_lock"

        # After perf.lock released -> resumes cleanly
        code, _, raw = _http_req(f"{base}/api/status")
        assert json.loads(raw)["paused_for_perf_lock"] is False
        time.sleep(0.12)
        code, _, body = _http_req(f"{base}/api/frame")
        assert code == 200
        assert body == fake_jpeg_1

        # Idle auto-close after idle_close_s (1.0s) with no viewer polls
        time.sleep(1.35)
        assert ctrl.is_stream_active() is False
        assert procs[-1].quit_called is True
    finally:
        srv.shutdown()
        srv.server_close()
        ctrl.close()


def test_namiview_once_shot_and_perf_lock(tmp_path, monkeypatch):
    monkeypatch.setenv("PF27", str(tmp_path))
    monkeypatch.setenv("PA_LOCK_DIR", str(tmp_path / "locks"))
    monkeypatch.setenv("PA_BRIDGE_LEGACY_LOCKS", "0")

    jpeg = b"\xff\xd8\xff\xe0ONCESHOT\xff\xd9"

    class OneShotProc:
        def __init__(self):
            hdr = f"FRAME deadbeef00001111 540 1170 {len(jpeg)}\n".encode("ascii")
            self.stdout = io.BytesIO(hdr + jpeg)
            self.stderr = io.BytesIO()

        def wait(self, timeout=None):
            return 0

        def kill(self):
            pass

    out_jpg = tmp_path / "shot.jpg"
    rc = namiview.run_once_shot(
        str(out_jpg),
        phone_host="192.168.7.2",
        proc_factory=lambda h, w, q: OneShotProc(),
    )
    assert rc == 0
    assert out_jpg.read_bytes() == jpeg

    with palock.acquire("perf", task="BENCH-TEST", wait_s=5.0, label="trace"):
        rc_paused = namiview.run_once_shot(
            str(tmp_path / "blocked.jpg"),
            phone_host="192.168.7.2",
            proc_factory=lambda h, w, q: OneShotProc(),
        )
        assert rc_paused == 75
        assert not (tmp_path / "blocked.jpg").exists()


def test_cli_owner_hold_subprocess(tmp_path):
    env = {
        **os.environ,
        "PF27": str(tmp_path),
        "PA_LOCK_DIR": str(tmp_path / "locks"),
    }
    r_on = subprocess.run(
        [sys.executable, os.path.join(_AGENT_DIR, "ui_recover.py"), "owner-hold", "on", "--reason", "hand test", "--json"],
        env=env,
        capture_output=True,
        text=True,
        check=True,
    )
    assert json.loads(r_on.stdout)["active"] is True

    r_off = subprocess.run(
        [sys.executable, os.path.join(_AGENT_DIR, "ui_recover.py"), "owner-hold", "off", "--json"],
        env=env,
        capture_output=True,
        text=True,
        check=True,
    )
    assert json.loads(r_off.stdout)["active"] is False


if __name__ == '__main__':
    sys.exit(run_module(globals()))
