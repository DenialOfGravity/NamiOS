#!/usr/bin/env python3
"""namiview.py — On-demand, zero-idle-cost interactive localhost web console for NamiOS (AGT-16).

Usage:
  namiview.py [--host 127.0.0.1] [--port 8790] [--fps 5] [--width 540] [--quality 65]
  namiview.py --once-shot OUT.jpg [--width 540] [--quality 65]

Design invariants:
  - Pure Python stdlib (`http.server.ThreadingHTTPServer`), zero external dependencies.
  - Zero background phone daemon: spawns at most ONE persistent SSH `namiviewd --stdio`
    process ONLY while a browser tab is actively polling, and closes it automatically
    after 10 s of inactivity (0% phone CPU/GPU when tab is closed).
  - Benchmark-safe: checks `palock.is_locked_ex('perf')` before every capture and input;
    auto-pauses and reports `"paused_for_perf_lock": true` whenever `perf.lock` is held.
  - Wi-Fi-safe HID injection: taps, swipes, keys, wake, and UI Recover dispatch through
    `ui_recover.send_hid()` (UDP 5141 on USB `ue0`, `namictl hid` over SSH on Wi-Fi).
"""
from __future__ import annotations

import argparse
import collections
import http.server
import json
import os
import subprocess
import sys
import threading
import time
import urllib.parse
from typing import Any, Callable

_AGENT_DIR = os.path.dirname(os.path.realpath(__file__))
if _AGENT_DIR not in sys.path:
    sys.path.insert(0, _AGENT_DIR)

import palock
import ui_recover

PANEL_W = 1080
PANEL_H = 2340
DEFAULT_IDLE_CLOSE_S = 10.0
CA_REDRAW_BANNER = "CA Redraw View — for MDSS/UBWC hardware scanout bugs use UBWC=0 + pa27 shot --panel"


def _read_exact(stream, n: int) -> bytes:
    chunks: list[bytes] = []
    remaining = n
    while remaining > 0:
        chunk = stream.read(remaining)
        if not chunk:
            raise EOFError(f"short read from namiviewd ({n - remaining}/{n} bytes)")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


def parse_namiviewd_response(stream) -> tuple[str, str, int, int, bytes]:
    """Read one response from `namiviewd` stdout.

    Returns (kind, frame_hash, width, height, jpeg_bytes) where kind is 'UNCHANGED' or 'FRAME'.
    """
    hdr_bytes = stream.readline()
    if not hdr_bytes:
        raise EOFError("namiviewd closed stdout")
    hdr = hdr_bytes.decode("utf-8", errors="replace").strip()
    parts = hdr.split()
    if not parts:
        raise ValueError("empty namiviewd header")
    if parts[0] == "UNCHANGED" and len(parts) >= 2:
        return "UNCHANGED", parts[1], 0, 0, b""
    if parts[0] == "FRAME" and len(parts) >= 5:
        fhash = parts[1]
        w = int(parts[2])
        h = int(parts[3])
        blen = int(parts[4])
        if blen <= 0 or blen > 20 * 1024 * 1024:
            raise ValueError(f"invalid JPEG length {blen}")
        data = _read_exact(stream, blen)
        return "FRAME", fhash, w, h, data
    raise RuntimeError(f"namiviewd error: {hdr}")


class NamiViewController:
    """Manages on-demand `namiviewd --stdio` lifecycle, delta cache, perf.lock guard, and HID dispatch."""

    def __init__(
        self,
        *,
        phone_host: str | None = None,
        fps: float = 5.0,
        width: int = 540,
        quality: int = 65,
        idle_close_s: float = DEFAULT_IDLE_CLOSE_S,
        perf_lock_checker: Callable[[], bool] | None = None,
        perf_lock_owner_fn: Callable[[], str] | None = None,
        proc_factory: Callable[[str, int, int], Any] | None = None,
        hid_sender: Callable[[str, str, list[str]], tuple[bool, str]] | None = None,
        state_fetcher: Callable[[str, str], dict[str, Any]] | None = None,
        recover_fn: Callable[[str, str], tuple[int, dict[str, Any]]] | None = None,
        hold_path: str | None = None,
        time_fn: Callable[[], float] = time.monotonic,
    ) -> None:
        self._explicit_phone_host = phone_host
        self.phone_host, self.link = (
            (phone_host, "usb" if phone_host == ui_recover.USB_PHONE_HOST else "wifi")
            if phone_host
            else (ui_recover.USB_PHONE_HOST, "usb")
        )
        self._host_resolved_at = 0.0 if phone_host is None else time_fn()
        self.target_fps = max(1.0, min(15.0, float(fps)))
        self.width = max(64, min(1440, int(width)))
        self.quality = max(10, min(100, int(quality)))
        self.idle_close_s = max(0.5, float(idle_close_s))

        self._perf_lock_checker = perf_lock_checker or (lambda: palock.is_locked_ex("perf"))
        self._perf_lock_owner_fn = perf_lock_owner_fn or (lambda: palock.read_owner("perf"))
        self._proc_factory = proc_factory or self._default_proc_factory
        self._hid_sender = hid_sender or (lambda h, l, args: ui_recover.send_hid(h, l, args))
        self._state_fetcher = state_fetcher or (
            lambda h, l: ui_recover.collect_ui_state(host=h, link=l, timeout=6.0, sample_ms=0, hold_path=hold_path)
        )
        self._recover_fn = recover_fn or (
            lambda h, l: ui_recover.recover_ui(host=h, link=l, force=True, hold_path=hold_path)
        )
        self._hold_path = hold_path
        self._time = time_fn

        self._lock = threading.Lock()
        self._proc: Any = None
        self._last_activity = 0.0
        self._last_snap_at = 0.0
        self._last_jpeg: bytes = b""
        self._last_hash: str = ""
        self._frame_w = self.width
        self._frame_h = int(round(self.width * PANEL_H / PANEL_W))
        self._total_snaps = 0
        self._delta_skips = 0
        self._snap_times: collections.deque[float] = collections.deque(maxlen=24)
        self._last_error = ""

        self._ui_cache: dict[str, Any] = {}
        self._ui_cache_at = 0.0
        self._ui_refreshing = False
        self._closed = False
        self._watchdog = threading.Thread(target=self._watchdog_loop, name="namiview-idle", daemon=True)
        self._watchdog.start()

    def _default_proc_factory(self, host: str, width: int, quality: int):
        cmd = ui_recover.ssh_base_cmd(host, connect_timeout=5) + [
            f"/var/local/bin/namiviewd --stdio --width {width} --quality {quality}"
        ]
        return subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )

    def _refresh_host_locked(self) -> tuple[str, str]:
        now = self._time()
        if self._explicit_phone_host is None and (now - self._host_resolved_at > 15.0 or self._host_resolved_at == 0.0):
            self.phone_host, self.link = ui_recover.pick_phone_host()
            self._host_resolved_at = now
        return self.phone_host, self.link

    def _close_proc_locked(self) -> None:
        proc = self._proc
        self._proc = None
        if proc is None:
            return
        try:
            if proc.stdin:
                try:
                    proc.stdin.write(b"QUIT\n")
                    proc.stdin.flush()
                except Exception:
                    pass
                try:
                    proc.stdin.close()
                except Exception:
                    pass
            try:
                proc.wait(timeout=1.5)
            except Exception:
                proc.terminate()
                try:
                    proc.wait(timeout=1.0)
                except Exception:
                    proc.kill()
        finally:
            for stream in (getattr(proc, "stdout", None), getattr(proc, "stderr", None)):
                if stream:
                    try:
                        stream.close()
                    except Exception:
                        pass

    def close(self) -> None:
        with self._lock:
            self._closed = True
            self._close_proc_locked()

    def _watchdog_loop(self) -> None:
        while True:
            time.sleep(min(0.5, self.idle_close_s / 4.0))
            with self._lock:
                if self._closed:
                    return
                if self._proc is None:
                    continue
                idle_for = self._time() - self._last_activity
                if idle_for >= self.idle_close_s or self._perf_lock_checker():
                    self._close_proc_locked()

    def is_stream_active(self) -> bool:
        with self._lock:
            return self._proc is not None and self._proc.poll() is None

    def set_fps(self, fps: float) -> float:
        with self._lock:
            self.target_fps = max(1.0, min(15.0, float(fps)))
            return self.target_fps

    def _ensure_proc_locked(self):
        if self._proc is not None and self._proc.poll() is None:
            return self._proc
        self._close_proc_locked()
        host, _ = self._refresh_host_locked()
        self._proc = self._proc_factory(host, self.width, self.quality)
        return self._proc

    def grab_frame(self, client_prev_hash: str = "") -> dict[str, Any]:
        """Grab/serve a frame on demand. Respects perf.lock and target FPS rate limiting."""
        if self._perf_lock_checker():
            with self._lock:
                self._close_proc_locked()
            return {
                "paused": True,
                "unchanged": False,
                "hash": self._last_hash,
                "width": self._frame_w,
                "height": self._frame_h,
                "jpeg": b"",
                "error": "",
            }

        with self._lock:
            now = self._time()
            self._last_activity = now
            min_interval = 1.0 / max(1.0, self.target_fps)

            # Reuse fresh cached frame when multiple clients poll faster than target_fps.
            if self._last_jpeg and (now - self._last_snap_at) < (min_interval * 0.85):
                unchanged = bool(client_prev_hash and client_prev_hash == self._last_hash)
                return {
                    "paused": False,
                    "unchanged": unchanged,
                    "hash": self._last_hash,
                    "width": self._frame_w,
                    "height": self._frame_h,
                    "jpeg": b"" if unchanged else self._last_jpeg,
                    "error": self._last_error,
                }

            try:
                proc = self._ensure_proc_locked()
                req = f"SNAP {self._last_hash}\n" if self._last_hash else "SNAP\n"
                proc.stdin.write(req.encode("ascii"))
                proc.stdin.flush()
                kind, fhash, w, h, data = parse_namiviewd_response(proc.stdout)
                t_done = self._time()
                self._last_snap_at = t_done
                self._total_snaps += 1
                self._snap_times.append(t_done)
                self._last_error = ""

                if kind == "UNCHANGED":
                    self._delta_skips += 1
                    self._last_hash = fhash
                else:
                    self._last_hash = fhash
                    self._frame_w = w
                    self._frame_h = h
                    self._last_jpeg = data

                unchanged = bool(client_prev_hash and client_prev_hash == self._last_hash and self._last_jpeg)
                return {
                    "paused": False,
                    "unchanged": unchanged,
                    "hash": self._last_hash,
                    "width": self._frame_w,
                    "height": self._frame_h,
                    "jpeg": b"" if unchanged else self._last_jpeg,
                    "error": "",
                }
            except Exception as e:
                self._last_error = str(e)
                self._close_proc_locked()
                return {
                    "paused": False,
                    "unchanged": False,
                    "hash": self._last_hash,
                    "width": self._frame_w,
                    "height": self._frame_h,
                    "jpeg": b"",
                    "error": self._last_error,
                }

    def _maybe_refresh_ui_async(self, paused: bool) -> None:
        if paused:
            return
        with self._lock:
            now = self._time()
            # Only refresh UI state if a viewer has been active recently and cache is >4 s old.
            if self._last_activity == 0.0 or (now - self._last_activity) > self.idle_close_s:
                return
            if self._ui_refreshing or (now - self._ui_cache_at) < 4.0:
                return
            self._ui_refreshing = True
            host, link = self._refresh_host_locked()

        def _worker():
            try:
                st = self._state_fetcher(host, link)
                with self._lock:
                    self._ui_cache = st
                    self._ui_cache_at = self._time()
            except Exception:
                pass
            finally:
                with self._lock:
                    self._ui_refreshing = False

        threading.Thread(target=_worker, name="namiview-uistate", daemon=True).start()

    def _measured_fps_locked(self) -> float:
        if len(self._snap_times) < 2:
            return 0.0
        span = self._snap_times[-1] - self._snap_times[0]
        if span <= 0.01:
            return 0.0
        # Zero out if stale > 3 s.
        if (self._time() - self._snap_times[-1]) > 3.0:
            return 0.0
        return round((len(self._snap_times) - 1) / span, 1)

    def get_status(self) -> dict[str, Any]:
        paused = bool(self._perf_lock_checker())
        owner = self._perf_lock_owner_fn() if paused else ""
        hold = ui_recover.read_owner_hold(self._hold_path)
        self._maybe_refresh_ui_async(paused)

        with self._lock:
            if paused:
                self._close_proc_locked()
            total = self._total_snaps
            skips = self._delta_skips
            skip_pct = round((100.0 * skips / total), 1) if total > 0 else 0.0
            stream_active = self._proc is not None and self._proc.poll() is None
            ui_cached = dict(self._ui_cache)
            return {
                "paused_for_perf_lock": paused,
                "perf_lock_owner": owner,
                "stream_active": stream_active,
                "fps": self._measured_fps_locked(),
                "target_fps": self.target_fps,
                "width": self.width,
                "quality": self.quality,
                "frame_width": self._frame_w,
                "frame_height": self._frame_h,
                "frame_hash": self._last_hash,
                "total_snaps": total,
                "delta_skips": skips,
                "delta_skip_pct": skip_pct,
                "link": self.link,
                "link_label": "USB ue0" if self.link == "usb" else "Wi-Fi",
                "phone_host": self.phone_host,
                "owner_hold": hold,
                "foreground_bundle": ui_cached.get("foreground_bundle", ""),
                "display_power_state": ui_cached.get("display_power_state", "unknown"),
                "is_lock_screen": bool(ui_cached.get("is_lock_screen")),
                "is_passcode_pad": bool(ui_cached.get("is_passcode_pad")),
                "is_modal_alert": bool(ui_cached.get("is_modal_alert")),
                "is_control_center": bool(ui_cached.get("is_control_center")),
                "banner": CA_REDRAW_BANNER,
                "last_error": self._last_error,
            }

    def handle_input(self, body: dict[str, Any]) -> tuple[int, dict[str, Any]]:
        if self._perf_lock_checker():
            return 423, {"ok": False, "error": "paused_for_perf_lock"}
        action = str(body.get("action") or "").strip().lower()
        with self._lock:
            self._last_activity = self._time()
            host, link = self._refresh_host_locked()

        if action == "tap":
            x = max(0, min(PANEL_W - 1, int(round(float(body["x"])))))
            y = max(0, min(PANEL_H - 1, int(round(float(body["y"])))))
            ok, detail = self._hid_sender(host, link, ["tap", str(x), str(y)])
            return (200 if ok else 502), {"ok": ok, "detail": detail, "action": "tap", "x": x, "y": y}

        if action == "swipe":
            x1 = max(0, min(PANEL_W - 1, int(round(float(body["x1"])))))
            y1 = max(0, min(PANEL_H - 1, int(round(float(body["y1"])))))
            x2 = max(0, min(PANEL_W - 1, int(round(float(body["x2"])))))
            y2 = max(0, min(PANEL_H - 1, int(round(float(body["y2"])))))
            ms = max(50, min(5000, int(round(float(body.get("ms", 250))))))
            ok, detail = self._hid_sender(host, link, ["swipe", str(x1), str(y1), str(x2), str(y2), str(ms)])
            return (200 if ok else 502), {"ok": ok, "detail": detail, "action": "swipe"}

        if action == "key":
            k = int(body["key"])
            if k < 0 or k > 3:
                return 400, {"ok": False, "error": "key must be 0..3"}
            ms = max(20, min(5000, int(body.get("ms", 120))))
            ok, detail = self._hid_sender(host, link, ["key", str(k), str(ms)])
            return (200 if ok else 502), {"ok": ok, "detail": detail, "action": "key", "key": k}

        if action == "disp":
            state = str(body.get("state") or "").strip().lower()
            args = ["disp"] if not state else ["disp", state]
            if state not in ("", "on", "off"):
                return 400, {"ok": False, "error": "disp state must be on|off"}
            ok, detail = self._hid_sender(host, link, args)
            return (200 if ok else 502), {"ok": ok, "detail": detail, "action": "disp"}

        if action == "wake":
            ok1, d1 = self._hid_sender(host, link, ["key", "0", "100"])
            time.sleep(0.4)
            ok2, d2 = self._hid_sender(host, link, ["swipe", "540", "2335", "540", "1500", "120"])
            ok3, d3 = self._hid_sender(host, link, ["disp", "on"])
            ok = ok1 or ok2 or ok3
            return (200 if ok else 502), {"ok": ok, "detail": "; ".join([d1, d2, d3]), "action": "wake"}

        if action == "recover":
            rc, res = self._recover_fn(host, link)
            return (200 if rc == 0 else 409), res

        return 400, {"ok": False, "error": f"unknown action: {action}"}

    def handle_hold(self, body: dict[str, Any]) -> tuple[int, dict[str, Any]]:
        cur = ui_recover.read_owner_hold(self._hold_path)
        if "active" in body:
            target = bool(body["active"])
        else:
            target = not cur["active"]
        reason = str(body.get("reason") or "owner using phone (namiview)")
        info = ui_recover.set_owner_hold(target, reason=reason, by="owner/namiview", path=self._hold_path)
        return 200, {"ok": True, "owner_hold": info}


INDEX_HTML = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>NamiView — Pixel 5 Live Console</title>
<style>
  :root {
    --bg: #0e1116;
    --panel: #161b22;
    --border: #2a313c;
    --text: #e6edf3;
    --muted: #8b949e;
    --accent: #388bfd;
    --ok: #2ea043;
    --warn: #d29922;
    --danger: #da3633;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 12px;
    background: var(--bg); color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, monospace;
    font-size: 13px;
  }
  .banner {
    background: #1c2430; border: 1px solid #304766; border-radius: 8px;
    padding: 8px 12px; margin-bottom: 10px; color: #b9d4ff; font-size: 12px;
  }
  .layout {
    display: flex; flex-wrap: wrap; gap: 14px; align-items: flex-start; justify-content: center;
  }
  .stage-wrap {
    position: relative;
    width: min(390px, calc(100vw - 28px));
    aspect-ratio: 1080 / 2340;
    background: #05070a;
    border: 2px solid var(--border);
    border-radius: 26px;
    overflow: hidden;
    user-select: none;
    touch-action: none;
    box-shadow: 0 10px 30px rgba(0,0,0,0.55);
  }
  #screen {
    width: 100%; height: 100%; display: block; object-fit: contain; pointer-events: none;
  }
  #overlay-canvas {
    position: absolute; inset: 0; width: 100%; height: 100%; pointer-events: none;
  }
  .pause-overlay {
    position: absolute; inset: 0; display: none; align-items: center; justify-content: center;
    background: rgba(14, 17, 22, 0.78); text-align: center; padding: 20px;
    font-weight: 600; color: #f2cc60;
  }
  .pause-overlay.show { display: flex; }
  .side {
    flex: 1 1 280px; max-width: 380px; display: flex; flex-direction: column; gap: 10px;
  }
  .card {
    background: var(--panel); border: 1px solid var(--border); border-radius: 10px; padding: 12px;
  }
  .hold-btn {
    width: 100%; padding: 12px 14px; border-radius: 8px; border: 1px solid #3c4654;
    background: #21262d; color: var(--text); font-weight: 700; font-size: 14px;
    cursor: pointer; transition: background 0.15s, border-color 0.15s;
  }
  .hold-btn.active {
    background: var(--danger); border-color: #ff7b72; color: #fff;
  }
  .hold-sub { margin-top: 6px; font-size: 11px; color: var(--muted); }
  .badges { display: flex; flex-wrap: wrap; gap: 6px; margin-top: 8px; }
  .badge {
    background: #0d1117; border: 1px solid var(--border); border-radius: 999px;
    padding: 3px 9px; font-size: 11px; color: var(--text);
  }
  .badge.ok { border-color: var(--ok); color: #7ee787; }
  .badge.warn { border-color: var(--warn); color: #f2cc60; }
  .badge.err { border-color: var(--danger); color: #ffa198; }
  .btn-grid {
    display: grid; grid-template-columns: repeat(3, 1fr); gap: 8px; margin-top: 8px;
  }
  button.hw {
    background: #21262d; color: var(--text); border: 1px solid var(--border);
    border-radius: 7px; padding: 9px 6px; font-weight: 600; cursor: pointer;
  }
  button.hw:hover { background: #30363d; border-color: var(--accent); }
  button.hw:active { transform: scale(0.97); }
  .row { display: flex; align-items: center; justify-content: space-between; gap: 8px; margin-top: 10px; }
  select {
    background: #0d1117; color: var(--text); border: 1px solid var(--border);
    border-radius: 6px; padding: 5px 8px;
  }
  .log { font-size: 11px; color: var(--muted); min-height: 18px; margin-top: 6px; word-break: break-word; }
</style>
</head>
<body>
  <div class="banner" id="banner">CA Redraw View — for MDSS/UBWC hardware scanout bugs use UBWC=0 + pa27 shot --panel</div>
  <div class="layout">
    <div class="stage-wrap" id="stage" title="Click to tap, drag to swipe (1080x2340)">
      <img id="screen" alt="Phone Screen">
      <canvas id="overlay-canvas"></canvas>
      <div class="pause-overlay" id="pause-overlay">
        <div>
          <div style="font-size:15px;margin-bottom:6px;">Paused for Benchmark (perf.lock)</div>
          <div id="pause-owner" style="font-size:11px;color:#c9d1d9;"></div>
        </div>
      </div>
    </div>
    <div class="side">
      <div class="card">
        <button id="hold-btn" class="hold-btn">Owner Using Phone (Hold Agents)</button>
        <div class="hold-sub" id="hold-sub">When active, sets owner-hold.json so agents pause UI actions.</div>
      </div>
      <div class="card">
        <div style="font-weight:700;">Live Status</div>
        <div class="badges">
          <span class="badge" id="b-fg">fg: —</span>
          <span class="badge" id="b-fps">0.0 fps</span>
          <span class="badge" id="b-link">link: —</span>
          <span class="badge" id="b-skip">delta-skip: 0%</span>
          <span class="badge" id="b-stream">idle</span>
        </div>
        <div class="log" id="action-log">Ready (click = tap, drag = swipe)</div>
      </div>
      <div class="card">
        <div style="font-weight:700;">Hardware &amp; Recovery Controls</div>
        <div class="btn-grid">
          <button class="hw" onclick="sendKey(0)">Power</button>
          <button class="hw" onclick="sendAction('wake')">Wake</button>
          <button class="hw" onclick="sendKey(3)">Home</button>
          <button class="hw" onclick="sendKey(1)">Vol+</button>
          <button class="hw" onclick="sendKey(2)">Vol-</button>
          <button class="hw" onclick="sendAction('recover')">UI Recover</button>
        </div>
        <div class="row">
          <label for="fps-sel">Stream FPS</label>
          <select id="fps-sel" onchange="changeFps(this.value)">
            <option value="1">1 FPS</option>
            <option value="5" selected>5 FPS</option>
            <option value="10">10 FPS</option>
          </select>
        </div>
      </div>
    </div>
  </div>
<script>
const PANEL_W = 1080, PANEL_H = 2340;
const stage = document.getElementById('stage');
const img = document.getElementById('screen');
const canvas = document.getElementById('overlay-canvas');
const ctx = canvas.getContext('2d');
const holdBtn = document.getElementById('hold-btn');
const holdSub = document.getElementById('hold-sub');
const pauseOverlay = document.getElementById('pause-overlay');
const pauseOwner = document.getElementById('pause-owner');
const actionLog = document.getElementById('action-log');

let prevHash = '';
let targetFps = 5;
let holdActive = false;
let objUrl = null;
let dragStart = null;
let dragCur = null;
let ripples = [];

function logMsg(msg) { actionLog.textContent = msg; }

function resizeCanvas() {
  const r = stage.getBoundingClientRect();
  canvas.width = Math.max(1, Math.round(r.width));
  canvas.height = Math.max(1, Math.round(r.height));
}
window.addEventListener('resize', resizeCanvas);
resizeCanvas();

function toPanelCoords(ev) {
  const r = stage.getBoundingClientRect();
  const nx = Math.max(0, Math.min(1, (ev.clientX - r.left) / r.width));
  const ny = Math.max(0, Math.min(1, (ev.clientY - r.top) / r.height));
  return {
    px: Math.round(nx * (PANEL_W - 1)),
    py: Math.round(ny * (PANEL_H - 1)),
    cx: nx * canvas.width,
    cy: ny * canvas.height
  };
}

function addRipple(cx, cy, color = '#58a6ff') {
  ripples.push({ cx, cy, t0: performance.now(), color });
}

function drawOverlay() {
  ctx.clearRect(0, 0, canvas.width, canvas.height);
  const now = performance.now();
  ripples = ripples.filter(rp => now - rp.t0 < 450);
  for (const rp of ripples) {
    const p = (now - rp.t0) / 450;
    ctx.beginPath();
    ctx.arc(rp.cx, rp.cy, 8 + p * 26, 0, Math.PI * 2);
    ctx.strokeStyle = rp.color;
    ctx.globalAlpha = 1 - p;
    ctx.lineWidth = 3;
    ctx.stroke();
    ctx.globalAlpha = 1;
  }
  if (dragStart && dragCur) {
    ctx.beginPath();
    ctx.moveTo(dragStart.cx, dragStart.cy);
    ctx.lineTo(dragCur.cx, dragCur.cy);
    ctx.strokeStyle = '#79c0ff';
    ctx.lineWidth = 4;
    ctx.lineCap = 'round';
    ctx.stroke();
  }
  requestAnimationFrame(drawOverlay);
}
requestAnimationFrame(drawOverlay);

stage.addEventListener('pointerdown', ev => {
  stage.setPointerCapture(ev.pointerId);
  const pt = toPanelCoords(ev);
  dragStart = { ...pt, t: performance.now() };
  dragCur = pt;
  addRipple(pt.cx, pt.cy);
});
stage.addEventListener('pointermove', ev => {
  if (!dragStart) return;
  dragCur = toPanelCoords(ev);
});
stage.addEventListener('pointerup', async ev => {
  if (!dragStart) return;
  const end = toPanelCoords(ev);
  const start = dragStart;
  dragStart = null;
  dragCur = null;
  const dist = Math.hypot(end.px - start.px, end.py - start.py);
  if (dist < 16) {
    addRipple(end.cx, end.cy, '#7ee787');
    logMsg(`tap (${end.px}, ${end.py})`);
    await postJson('/api/input', { action: 'tap', x: end.px, y: end.py });
  } else {
    const ms = Math.max(80, Math.min(1200, Math.round(performance.now() - start.t)));
    addRipple(end.cx, end.cy, '#f2cc60');
    logMsg(`swipe (${start.px},${start.py}) -> (${end.px},${end.py}) ${ms}ms`);
    await postJson('/api/input', {
      action: 'swipe', x1: start.px, y1: start.py, x2: end.px, y2: end.py, ms
    });
  }
});

async function postJson(url, payload) {
  try {
    const resp = await fetch(url, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(payload)
    });
    const data = await resp.json();
    if (!resp.ok) logMsg(`error (${resp.status}): ${data.error || data.status || 'failed'}`);
    return data;
  } catch (e) {
    logMsg('request failed: ' + e);
    return null;
  }
}

async function sendKey(k) {
  const names = ['Power', 'Vol+', 'Vol-', 'Home'];
  logMsg(`key ${names[k] || k}`);
  await postJson('/api/input', { action: 'key', key: k, ms: 120 });
}

async function sendAction(act) {
  logMsg(`${act}...`);
  const res = await postJson('/api/input', { action: act });
  if (res) logMsg(`${act}: ${res.status || (res.ok ? 'ok' : res.error || 'failed')}`);
}

async function changeFps(val) {
  targetFps = Math.max(1, Math.min(15, parseInt(val, 10) || 5));
  await postJson('/api/config', { fps: targetFps });
}

holdBtn.addEventListener('click', async () => {
  const res = await postJson('/api/hold', { active: !holdActive, reason: 'owner using phone (namiview)' });
  if (res && res.owner_hold) applyHoldUi(res.owner_hold);
});

function applyHoldUi(hold) {
  holdActive = Boolean(hold && hold.active);
  holdBtn.classList.toggle('active', holdActive);
  holdBtn.textContent = holdActive ? 'OWNER HOLD ACTIVE — Click to Release' : 'Owner Using Phone (Hold Agents)';
  holdSub.textContent = holdActive
    ? `Locked (${hold.reason || 'owner using phone'}) — agents paused via owner-hold.json`
    : 'When active, sets owner-hold.json so agents pause UI actions.';
}

async function pollFrame() {
  if (!document.hidden) {
    try {
      const q = prevHash ? `?prev=${encodeURIComponent(prevHash)}` : '';
      const resp = await fetch('/api/frame' + q, { cache: 'no-store' });
      if (resp.status === 200) {
        const h = resp.headers.get('X-NamiView-Hash') || '';
        const blob = await resp.blob();
        if (blob.size > 0) {
          const nextUrl = URL.createObjectURL(blob);
          img.src = nextUrl;
          if (objUrl) URL.revokeObjectURL(objUrl);
          objUrl = nextUrl;
          if (h) prevHash = h;
        }
      } else if (resp.status === 304) {
        const h = resp.headers.get('X-NamiView-Hash') || '';
        if (h) prevHash = h;
      }
    } catch (_) {}
  }
  const delay = Math.max(90, Math.round(1000 / Math.max(1, targetFps)));
  setTimeout(pollFrame, document.hidden ? 1000 : delay);
}

async function pollStatus() {
  if (!document.hidden) {
    try {
      const resp = await fetch('/api/status', { cache: 'no-store' });
      if (resp.ok) {
        const st = await resp.json();
        document.getElementById('banner').textContent = st.banner || '';
        document.getElementById('b-fg').textContent = 'fg: ' + (st.foreground_bundle || '—');
        document.getElementById('b-fps').textContent = `${Number(st.fps || 0).toFixed(1)} fps`;
        document.getElementById('b-link').textContent = `${st.link_label || st.link} (${st.phone_host})`;
        document.getElementById('b-skip').textContent = `delta-skip: ${Number(st.delta_skip_pct || 0).toFixed(0)}%`;
        const bStream = document.getElementById('b-stream');
        if (st.paused_for_perf_lock) {
          bStream.textContent = 'paused (perf.lock)';
          bStream.className = 'badge warn';
        } else if (st.last_error) {
          bStream.textContent = 'err';
          bStream.className = 'badge err';
        } else if (st.stream_active) {
          bStream.textContent = 'streaming';
          bStream.className = 'badge ok';
        } else {
          bStream.textContent = 'idle';
          bStream.className = 'badge';
        }
        pauseOverlay.classList.toggle('show', Boolean(st.paused_for_perf_lock));
        pauseOwner.textContent = st.perf_lock_owner || '';
        if (st.owner_hold) applyHoldUi(st.owner_hold);
        const sel = document.getElementById('fps-sel');
        if ([1, 5, 10].includes(Math.round(st.target_fps))) {
          sel.value = String(Math.round(st.target_fps));
          targetFps = Math.round(st.target_fps);
        }
      }
    } catch (_) {}
  }
  setTimeout(pollStatus, 1000);
}

pollFrame();
pollStatus();
</script>
</body>
</html>
"""


def make_handler(controller: NamiViewController):
    class NamiViewHandler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, format: str, *args: Any) -> None:
            # Keep terminal output quiet unless NAMIVIEW_DEBUG=1.
            if os.environ.get("NAMIVIEW_DEBUG") == "1":
                super().log_message(format, *args)

        def _send_bytes(
            self,
            status: int,
            body: bytes,
            content_type: str,
            extra_headers: dict[str, str] | None = None,
        ) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()
            if body:
                self.wfile.write(body)

        def _send_json(self, status: int, obj: dict[str, Any]) -> None:
            raw = json.dumps(obj, separators=(",", ":")).encode("utf-8")
            self._send_bytes(status, raw, "application/json; charset=utf-8")

        def _read_json_body(self) -> dict[str, Any]:
            n = int(self.headers.get("Content-Length") or "0")
            if n <= 0:
                return {}
            if n > 65536:
                raise ValueError("request body too large")
            raw = self.rfile.read(n)
            parsed = json.loads(raw.decode("utf-8"))
            return parsed if isinstance(parsed, dict) else {}

        def do_GET(self) -> None:
            u = urllib.parse.urlsplit(self.path)
            if u.path in ("/", "/index.html"):
                self._send_bytes(200, INDEX_HTML.encode("utf-8"), "text/html; charset=utf-8")
                return

            if u.path == "/api/status":
                self._send_json(200, controller.get_status())
                return

            if u.path == "/api/frame":
                qs = urllib.parse.parse_qs(u.query)
                prev = (qs.get("prev") or [""])[0].strip()
                res = controller.grab_frame(client_prev_hash=prev)
                if res["paused"]:
                    self._send_bytes(
                        204,
                        b"",
                        "application/octet-stream",
                        {"X-NamiView-Paused": "1"},
                    )
                    return
                if res["unchanged"]:
                    self._send_bytes(
                        304,
                        b"",
                        "image/jpeg",
                        {
                            "ETag": f"\"{res['hash']}\"",
                            "X-NamiView-Hash": res["hash"],
                            "X-NamiView-Delta-Skip": "1",
                        },
                    )
                    return
                if res["error"] and not res["jpeg"]:
                    self._send_json(503, {"ok": False, "error": res["error"]})
                    return
                self._send_bytes(
                    200,
                    res["jpeg"],
                    "image/jpeg",
                    {
                        "ETag": f"\"{res['hash']}\"",
                        "X-NamiView-Hash": res["hash"],
                        "X-NamiView-Width": str(res["width"]),
                        "X-NamiView-Height": str(res["height"]),
                    },
                )
                return

            self._send_json(404, {"ok": False, "error": "not found"})

        def do_POST(self) -> None:
            u = urllib.parse.urlsplit(self.path)
            try:
                body = self._read_json_body()
            except Exception as e:
                self._send_json(400, {"ok": False, "error": f"bad json: {e}"})
                return

            if u.path == "/api/input":
                status, obj = controller.handle_input(body)
                self._send_json(status, obj)
                return

            if u.path == "/api/hold":
                status, obj = controller.handle_hold(body)
                self._send_json(status, obj)
                return

            if u.path == "/api/config":
                if "fps" in body:
                    fps = controller.set_fps(float(body["fps"]))
                    self._send_json(200, {"ok": True, "target_fps": fps})
                    return
                self._send_json(400, {"ok": False, "error": "missing fps"})
                return

            self._send_json(404, {"ok": False, "error": "not found"})

    return NamiViewHandler


def create_server(
    host: str,
    port: int,
    controller: NamiViewController,
) -> http.server.ThreadingHTTPServer:
    class _Server(http.server.ThreadingHTTPServer):
        allow_reuse_address = True
        daemon_threads = True

    return _Server((host, port), make_handler(controller))


def run_once_shot(
    out_path: str,
    *,
    phone_host: str | None = None,
    width: int = 540,
    quality: int = 65,
    perf_lock_checker: Callable[[], bool] | None = None,
    proc_factory: Callable[[str, int, int], Any] | None = None,
) -> int:
    checker = perf_lock_checker or (lambda: palock.is_locked_ex("perf"))
    if checker():
        print("namiview: paused_for_perf_lock (perf.lock is held by a benchmark)", file=sys.stderr)
        return 75

    host, link = (
        (phone_host, "usb" if phone_host == ui_recover.USB_PHONE_HOST else "wifi")
        if phone_host
        else ui_recover.pick_phone_host()
    )
    if proc_factory is not None:
        proc = proc_factory(host, width, quality)
    else:
        cmd = ui_recover.ssh_base_cmd(host, connect_timeout=5) + [
            f"/var/local/bin/namiviewd --once --width {int(width)} --quality {int(quality)}"
        ]
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)

    try:
        kind, fhash, w, h, data = parse_namiviewd_response(proc.stdout)
        proc.wait(timeout=5.0)
    except Exception as e:
        try:
            proc.kill()
        except Exception:
            pass
        print(f"namiview --once-shot failed ({host}/{link}): {e}", file=sys.stderr)
        return 1

    if kind != "FRAME" or not data:
        print(f"namiview --once-shot: unexpected response {kind}", file=sys.stderr)
        return 1

    parent = os.path.dirname(os.path.abspath(out_path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    tmp = f"{out_path}.tmp.{os.getpid()}"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, out_path)
    print(f"{out_path} ({w}x{h}, {len(data)} bytes, hash={fhash}, via {link} {host})")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default="127.0.0.1", help="HTTP bind address (default 127.0.0.1)")
    ap.add_argument("--port", type=int, default=8790, help="HTTP port (default 8790)")
    ap.add_argument("--fps", type=float, default=5.0, help="Initial target FPS (1..15, default 5)")
    ap.add_argument("--width", type=int, default=540, help="Stream JPEG width in pixels (default 540)")
    ap.add_argument("--quality", type=int, default=65, help="JPEG quality 10..100 (default 65)")
    ap.add_argument("--once-shot", default="", metavar="OUT.jpg", help="Capture one JPEG and exit")
    ap.add_argument("--phone-host", default=None, help="Override phone IP (default auto USB/Wi-Fi)")
    ap.add_argument("--idle-close-secs", type=float, default=DEFAULT_IDLE_CLOSE_S)
    args = ap.parse_args(argv)

    if args.once_shot:
        return run_once_shot(
            args.once_shot,
            phone_host=args.phone_host,
            width=args.width,
            quality=args.quality,
        )

    ctrl = NamiViewController(
        phone_host=args.phone_host,
        fps=args.fps,
        width=args.width,
        quality=args.quality,
        idle_close_s=args.idle_close_secs,
    )
    srv = create_server(args.host, args.port, ctrl)
    actual_port = srv.server_address[1]
    print(f"namiview: http://{args.host}:{actual_port}/ (idle-close {ctrl.idle_close_s:g}s, zero phone load when closed)")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()
        ctrl.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
