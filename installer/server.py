"""The installer's window: a page served to this computer only, and the API behind it.

  - Listens on 127.0.0.1, answers only requests addressed to it by that name, and changes nothing without the
    page's token: another website open in the same browser cannot use it.
  - Uses files where they are (the system's own file window, or a path); dropped files are copied in.
  - Runs one long job at a time (build, copy, install, ...) and reports it as it goes.
"""

from __future__ import annotations

import json
import os
import queue
import secrets
import shutil
import sys
import threading
import time
import urllib.parse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

from . import INSTALLER_DIR, InstallerError, REPO_ROOT, __version__
from . import default_data_dir, dialog, is_packaged, phone, platform_tools, releases, window
from .builder import BuildConfig, clean_work_dir, dir_size_bytes, payload_image, run_build
from .catalog import ACTIVE_DEVICE, DeviceProfile, add_device_pack, list_device_profiles, load_device_profile, remove_device_pack
from .device import (
    boot_checksum,
    boot_twrp_ram,
    flash_boot_image,
    flash_device,
    pack_from_phone,
    probe_device,
    pull_from_device,
    read_boot_image,
    restart_to_fastboot,
)
from .kexts import KextManager, phone_key
from .oss_pack import pack_oss_bundle
from .report import make_report
from .scanner import scan_inputs

WEB_DIR = INSTALLER_DIR / "web"
TYPES = {".js": "text/javascript; charset=utf-8", ".css": "text/css; charset=utf-8", ".svg": "image/svg+xml"}
CSP = ("default-src 'none'; img-src 'self'; style-src 'self'; script-src 'self'; connect-src 'self'; "
       "base-uri 'none'; form-action 'none'; frame-ancestors 'none'")


def _sanitize_relpath(raw: str) -> Path:
    """Sanitize a browser-provided relative upload path, preventing path traversal."""
    clean = raw.replace("\\", "/").strip().lstrip("/")
    parts = [p for p in clean.split("/") if p not in ("", ".")]
    if not parts or any(p == ".." or "\x00" in p for p in parts):
        raise InstallerError(f"Invalid upload filename: {raw!r}")
    return Path(*parts)


class JobManager:
    """Single-flight async job coordinator with SSE event broadcasting."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self.running: bool = False
        self.job_kind: str = ""
        self.stage: str = "idle"
        self.percent: int = 0
        self.message: str = ""
        self.error: str = ""
        self.result: dict[str, Any] | None = None
        self.logs: list[str] = []
        self._subscribers: list[queue.Queue[dict[str, Any]]] = []
        self.left_at: float | None = None               # when the last window closed; None before the first one

    def abandoned(self, seconds: float) -> bool:
        """No window has been open for a while, and nothing is running."""
        with self._lock:
            return (not self.running and not self._subscribers and self.left_at is not None
                    and time.monotonic() - self.left_at > seconds)

    def snapshot(self) -> dict[str, Any]:
        with self._lock:
            return {
                "running": self.running,
                "job_kind": self.job_kind,
                "stage": self.stage,
                "percent": self.percent,
                "message": self.message,
                "error": self.error,
                "result": self.result,
                "logs": list(self.logs[-400:]),
            }

    def subscribe(self) -> queue.Queue[dict[str, Any]]:
        q: queue.Queue[dict[str, Any]] = queue.Queue(maxsize=500)
        with self._lock:
            self._subscribers.append(q)
        return q

    def unsubscribe(self, q: queue.Queue[dict[str, Any]]) -> None:
        with self._lock:
            if q in self._subscribers:
                self._subscribers.remove(q)
                self.left_at = time.monotonic()

    def _emit(self, ev: dict[str, Any]) -> None:
        with self._lock:
            subs = list(self._subscribers)
        for q in subs:
            try:
                q.put_nowait(ev)
            except queue.Full:
                pass

    def append_log(self, line: str) -> None:
        ts = time.strftime("%H:%M:%S")
        entry = f"[{ts}] {line}"
        with self._lock:
            self.logs.append(entry)
            if len(self.logs) > 2000:
                self.logs = self.logs[-1500:]
        self._emit({"type": "log", "line": entry})

    def set_stage(self, stage: str, percent: int, message: str) -> None:
        with self._lock:
            self.stage = stage
            self.percent = percent
            self.message = message
        self._emit({"type": "stage", "stage": stage, "percent": percent, "message": message})

    def start(self, kind: str, target_fn) -> None:
        with self._lock:
            if self.running:
                raise InstallerError(f"Another job ({self.job_kind}) is already running.")
            self.running = True
            self.job_kind = kind
            self.stage = "starting"
            self.percent = 0
            self.message = f"Starting {kind}..."
            self.error = ""
            self.result = None
            self.logs = []

        self._emit({"type": "start", "job_kind": kind})

        def _worker() -> None:
            try:
                res = target_fn(self.append_log, self.set_stage)
                with self._lock:
                    self.running = False
                    self.stage = "done"
                    self.percent = 100
                    self.result = res
                    self.message = f"{kind} finished successfully."
                self._emit({"type": "done", "job_kind": kind, "result": res})
            except Exception as e:
                err_msg = str(e) or type(e).__name__
                self.append_log(f"ERROR: {err_msg}")
                with self._lock:
                    self.running = False
                    self.stage = "error"
                    self.error = err_msg
                    self.message = f"{kind} failed."
                self._emit({"type": "error", "job_kind": kind, "error": err_msg})

        t = threading.Thread(target=_worker, name=f"ios27-job-{kind}", daemon=True)
        t.start()


class InstallerAppState:
    def __init__(
        self,
        inputs_dir: Path,
        output_dir: Path,
        work_dir: Path,
        repo_root: Path = REPO_ROOT,
        pf27_dir: Path | None = None,
        device: str | None = None,
    ) -> None:
        self.inputs_dir = inputs_dir
        self.output_dir = output_dir
        self.work_dir = work_dir
        self.repo_root = repo_root
        self.pf27_dir = pf27_dir
        self.extra_paths: list[Path] = []
        self.token: str = secrets.token_urlsafe(24)
        self.jobs = JobManager()
        self.inputs_dir.mkdir(parents=True, exist_ok=True)
        self.output_dir.mkdir(parents=True, exist_ok=True)
        self.work_dir.mkdir(parents=True, exist_ok=True)
        self._load_links()
        os.environ["NAMI_DEVICES_DIR"] = str(self.inputs_dir.parent / "devices")       # catalog.py and tools/mkadt.py read it
        self.profile = self._first_profile(device)      # the phone the user works on
        self.kexts = KextManager(self.inputs_dir.parent / "kexts", self.output_dir, repo_root)
        self._asked: dict[str, tuple[float, Any]] = {}  # what the internet said, and when
        self._checked: tuple[str, str] | None = None    # (phone, slot) whose boot image was compared since it came into TWRP

    # ---- the phone model

    @property
    def _phone_file(self) -> Path:
        return self.inputs_dir / ".installer-phone"

    def _first_profile(self, device: str | None) -> DeviceProfile:
        """The phone asked for, the one selected last time, or the default one."""
        try:
            last = self._phone_file.read_text(encoding="utf-8").strip()
        except (OSError, UnicodeDecodeError):
            last = ""
        code = device or (last if last in self.codenames() else ACTIVE_DEVICE.codename)
        try:
            return load_device_profile(code, self.repo_root / "devices")
        except FileNotFoundError:
            if device:
                raise InstallerError(f"NamiOS does not support the phone '{device}'.") from None
            return ACTIVE_DEVICE

    def codenames(self) -> list[str]:
        return list_device_profiles(self.repo_root / "devices")

    def devices(self) -> list[dict[str, Any]]:
        """Every phone NamiOS knows, the one it was made on first."""
        found = [load_device_profile(c, self.repo_root / "devices") for c in self.codenames()]
        return [{"codename": p.codename, "model": p.model, "status": p.status, "payload_partition": p.payload_partition,
                 "added": not (self.repo_root / "devices" / p.codename).is_dir(), "selected": p.codename == self.profile.codename} for p in sorted(found, key=lambda p: (p.status != "reference", p.model))]

    def select(self, codename: str) -> None:
        if codename not in self.codenames():
            raise InstallerError(f"NamiOS does not support the phone '{codename}'.")
        if self.jobs.running:
            raise InstallerError("Wait until the current task has finished.")
        self.profile = load_device_profile(codename, self.repo_root / "devices")
        try:
            self._phone_file.write_text(codename + "\n", encoding="utf-8")
        except OSError:
            pass

    def _codename(self, product: str) -> str:
        """The connected phone if NamiOS knows it, else the selected one."""
        return product if product in self.codenames() else self.profile.codename

    def release(self) -> dict[str, Any] | None:
        """The newest release for the phone; GitHub is asked at most every ten minutes. Releases fit every phone of a chip family."""
        return self._release_for(self.profile.codename)

    def _release_for(self, code: str) -> dict[str, Any] | None:
        return releases.pick_for(self._cached("releases", releases.recent), code, [c for c in self.codenames() if c != code])

    def _cached(self, key: str, ask, again: bool = False) -> Any:
        if again or key not in self._asked or time.monotonic() - self._asked[key][0] > 600:
            self._asked[key] = (time.monotonic(), ask())
        return self._asked[key][1]

    def community(self, again: bool = False) -> list[dict[str, Any]]:
        return self._cached("community", lambda: releases.community(self.repo_root), again)

    def library(self, check: bool = False) -> dict[str, Any]:
        """The kexts on this computer and those to be had, and the newest base kernel. Without internet: what is here."""
        error, rels = "", []
        try:
            rels = self._cached("releases", releases.recent, check)
        except (InstallerError, OSError, ValueError, KeyError) as exc:
            error = str(exc) if isinstance(exc, InstallerError) else "GitHub could not be reached."
        rel = self._release_for(self.profile.codename) if rels else None
        folder = self.inputs_dir / "NamiOS release"
        have = {p.name for p in folder.iterdir()} if folder.is_dir() else set()
        mine = next((r for r in rels if any(a["name"].startswith("namios-oss-") and a["name"] in have for a in r["assets"])), None)
        name = next((n for n in sorted(have, reverse=True) if n.startswith("namios-oss-")), "")
        return {
            "kexts": self.kexts.library({k["name"]: k for k in rel["kexts"]} if rel else {}, releases.kext_builds(rels), self.community(check)),
            "kernel": {"have": mine["tag_name"] if mine else name.removeprefix("namios-oss-").removesuffix(".tar.gz"),
                       "latest": rel and {k: rel[k] for k in ("tag", "date", "abi", "url")}},
            "folder": str(self.kexts.folder), "error": error, "checked": int(time.time() - (time.monotonic() - self._asked["releases"][0])) if rels else 0,
        }

    def get_kexts_for(self, codename: str, log, on_stage, names: list[str] | None = None) -> dict[str, Any]:
        """The kexts one phone uses, or the named ones, from the newest release that has them."""
        phones = self.kexts.phones()
        if codename not in phones:
            raise InstallerError("This phone is not supported.")
        mine = phones[codename]
        rel, wanted = self._release_for(codename), names or mine["kexts"]
        if rel is None:
            raise InstallerError("No release with kexts is available.")
        want = rel["files"]["kexts"]
        got = releases.fetch(want, self.kexts.folder / "downloads", log, lambda done, total: on_stage(
            "download", 100 * done // max(total, 1), "Downloading kexts"))
        added = self.kexts.add([got], only=wanted)
        have = {k.name for k in added}
        return {"added": [k.to_dict() for k in added], "device": codename, "model": mine["model"], "tag": rel["tag"], "not_there": [n for n in wanted if n not in have]}

    def device(self) -> dict[str, Any]:
        """The connected phone. In TWRP its boot image is compared once with the ones on this computer; that only reads."""
        st = probe_device(expected_device=self.profile.codename)
        known = st.product in self.codenames()
        if st.mode != "twrp":
            self._checked = None
        elif known and not self.jobs.running and self._checked != (st.serial, st.slot):
            if sha := boot_checksum(st):
                self.kexts.note(st.serial, st.product, st.slot, sha)
            self._checked = (st.serial, st.slot)
        key = phone_key(st.serial) if st.serial else ""
        return {**st.to_dict(), "known": known, "model": self.kexts.model(st.product) if known else "",
                "phone": key, "boot_sha256": self.kexts.seen().get(key, {}).get("sha256", "")}

    def seen(self, key: str = "") -> dict[str, Any] | None:
        """What is in the boot slot of this phone, or of the last one seen."""
        all_ = self.kexts.seen()
        got = all_.get(key) if key else max(all_.values(), key=lambda r: r["at"], default=None)
        return {**got, "path": str(self.kexts.with_checksum(got["sha256"]) or "")} if got else None

    def write_boot(self, image: Path, device: str, confirmed: bool, log, on_stage) -> dict[str, Any]:
        on_stage("flash", 30, "Flashing the boot image")
        done = flash_boot_image(image, device, confirmed, self.kexts.phone_dir, log=log)
        self.kexts.note(done["serial"], device, done["slot"], (self.kexts.facts(image) or {})["sha256"])
        return done

    def start_changed(self, image: Path, ids: list[str], keep: list[str], name: str, log, on_stage) -> dict[str, Any]:
        """Start an image with other kexts from memory, before it is saved."""
        on_stage("link", 20, "Creating the image")
        device = self.kexts.open(image).device or self.profile.codename
        made = self.kexts.try_out(image, ids, keep, name, log=log)
        try:
            on_stage("flash", 60, "Booting the image from RAM")
            return flash_device("ram-boot", boot_img=made, expected_device=device, log=log)
        except Exception:
            self.kexts.drop_trial()
            raise

    def get_release(self, log, on_stage) -> dict[str, Any]:
        """Download the newest release's files into the inputs folder, in place of an older one's."""
        rel = self.release()
        if rel is None:
            raise InstallerError(f"No release is available for the {self.profile.model}.")
        folder = self.inputs_dir / "NamiOS release"
        wanted = [rel["files"]["oss"], *([] if rel["kexts_in_oss"] else [rel["files"]["kexts"]])]
        total, before = sum(f["size"] for f in wanted), 0
        for f in wanted:
            releases.fetch(f, folder, log, lambda done, _t: on_stage(
                "download", 100 * (before + done) // total, f"Downloading {rel['tag']}"))
            before += f["size"]
        for old in folder.iterdir():
            if old.is_file() and old.name not in {f["name"] for f in wanted}:
                old.unlink()
        return {"tag": rel["tag"]}

    def add_paths(self, paths: list[Path]) -> None:
        for p in paths:
            p = p.expanduser().resolve()
            if not p.exists():
                raise InstallerError(f"{p} does not exist.")
            if p not in self.extra_paths:
                self.extra_paths.append(p)
        self._save_links()

    def kext_state(self, image: str = "", key: str = "", running: str = "") -> dict[str, Any]:
        """Everything the kext manager shows that needs no network. `running` is the image the phone runs, or "-" when it is not on this computer."""
        images = self.kexts.listed()
        seen = self.seen(key)
        mine = next((i for i in images if i["device"] == self.profile.codename), images[0] if images else None)
        chosen = image if image and Path(image).is_file() else mine["path"] if mine else ""
        on_phone = running or (seen["path"] if seen else "")
        trial = self.kexts.trial()
        return {
            "images": images, "backups": self.kexts.listed(self.kexts.phone_dir), "phones": self.kexts.phones(),
            "image": self.kexts.describe(Path(chosen)) if chosen else None, "seen": seen,
            "phone_image": self.kexts.describe(Path(on_phone)) if on_phone and Path(on_phone).is_file() else None,
            "trial": {"path": str(trial), "name": trial.stem} if trial else None,
            "files": [f.to_dict() for f in self.kexts.files()], "about": self.kexts.about(),
        }

    @property
    def _links_file(self) -> Path:
        return self.inputs_dir / ".installer-links.json"

    def _load_links(self) -> None:
        if self._links_file.is_file():
            try:
                raw = json.loads(self._links_file.read_text(encoding="utf-8"))
                self.extra_paths = [Path(p) for p in raw if isinstance(p, str) and Path(p).exists()]
            except Exception:
                self.extra_paths = []

    def _save_links(self) -> None:
        try:
            self._links_file.write_text(
                json.dumps([str(p) for p in self.extra_paths], indent=2) + "\n",
                encoding="utf-8",
            )
        except OSError:
            pass

    def last_build(self) -> dict[str, Any] | None:
        """The summary of the last build in the output folder, if it was for the selected phone."""
        try:
            got = json.loads((self.output_dir / "build-summary.json").read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return None
        return got if isinstance(got, dict) and got.get("device", ACTIVE_DEVICE.codename) == self.profile.codename else None

    def current_scan(self) -> dict[str, Any]:
        report = scan_inputs(
            input_dir=self.inputs_dir,
            extra_paths=self.extra_paths,
            repo_root=self.repo_root,
            pf27_dir=self.pf27_dir,
            work_dir=self.work_dir,
            device=self.profile,
        )
        report["payload_partition"] = self.profile.payload_partition
        report["devices"] = self.devices()
        report["paths"] = {
            "inputs_dir": str(self.inputs_dir),
            "output_dir": str(self.output_dir),
            "work_dir": str(self.work_dir),
            "extra_paths": [str(p) for p in self.extra_paths],
        }
        report["work_cache_bytes"] = dir_size_bytes(self.work_dir)
        report["last_build"] = self.last_build()
        report["installer_version"] = __version__
        report["file_window"] = dialog.available()
        report["platform_tools_terms"] = platform_tools.TERMS
        return report


def make_handler(state: InstallerAppState):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt: str, *args: object) -> None:
            # Keep terminal tidy; errors still surface via JSON / SSE
            pass

        def _send_json(self, payload: Any, status: int = HTTPStatus.OK) -> None:
            raw = json.dumps(payload).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(raw)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(raw)

        def _send_bytes(self, data: bytes, ctype: str, status: int = HTTPStatus.OK) -> None:
            self.send_response(status)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Security-Policy", CSP)
            self.send_header("X-Content-Type-Options", "nosniff")
            self.end_headers()
            self.wfile.write(data)

        def _addressed_to_us(self) -> bool:
            """Refuse a request that reached us under another name (a website whose name points at 127.0.0.1)."""
            host = urllib.parse.urlsplit("//" + self.headers.get("Host", "")).hostname or ""
            bound = str(self.server.server_address[0])
            if host in ("127.0.0.1", "localhost", "::1") or (bound not in ("127.0.0.1", "::1") and host == bound):
                return True
            self._send_json({"error": "Wrong address"}, HTTPStatus.FORBIDDEN)
            return False

        def _require_token(self) -> bool:
            got = self.headers.get("X-Installer-Token", "")
            if not secrets.compare_digest(got, state.token):
                self._send_json({"error": "Invalid or missing X-Installer-Token"}, HTTPStatus.FORBIDDEN)
                return False
            return True

        def _read_json_body(self) -> dict[str, Any]:
            length = int(self.headers.get("Content-Length", "0"))
            if length > 2 * 1024 * 1024:
                raise InstallerError("JSON payload too large")
            raw = self.rfile.read(length) if length > 0 else b"{}"
            return json.loads(raw.decode("utf-8"))

        def do_GET(self) -> None:
            if not self._addressed_to_us():
                return
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path
            try:
                self._get(path, urllib.parse.parse_qs(parsed.query))
            except (BrokenPipeError, ConnectionResetError):
                pass
            except InstallerError as e:
                self._send_json({"error": str(e)}, HTTPStatus.BAD_REQUEST)
            except Exception as e:
                self._send_json({"error": f"{type(e).__name__}: {e}"}, HTTPStatus.INTERNAL_SERVER_ERROR)

        def _get(self, path: str, query: dict[str, list[str]]) -> None:

            if path == "/" or path == "/index.html":
                html = (WEB_DIR / "index.html").read_text(encoding="utf-8")
                html = html.replace("__INSTALLER_TOKEN__", state.token).replace("__INSTALLER_VERSION__", __version__)
                self._send_bytes(html.encode("utf-8"), "text/html; charset=utf-8")
                return

            if path.startswith("/assets/"):
                rel = path[len("/assets/") :]
                if "/" in rel or "\\" in rel or ".." in rel:
                    self._send_json({"error": "Not found"}, HTTPStatus.NOT_FOUND)
                    return
                fp = WEB_DIR / rel
                if not fp.is_file():
                    self._send_json({"error": "Not found"}, HTTPStatus.NOT_FOUND)
                    return
                self._send_bytes(fp.read_bytes(), TYPES.get(fp.suffix, "application/octet-stream"))
                return

            if path == "/api/status":
                self._send_json(state.current_scan())
                return

            if path == "/api/device":
                self._send_json(state.device())
                return

            if path == "/api/devices":
                self._send_json({"devices": state.devices(), "selected": state.profile.codename})
                return

            if path == "/api/ping":
                self._send_json({"app": "NamiOS Installer", "version": __version__})
                return

            if path == "/api/release":
                self._send_json({"release": state.release(), "device": state.profile.codename, "model": state.profile.model})
                return

            if path == "/api/kexts":
                self._send_json(state.kext_state(*((query.get(k) or [""])[0] for k in ("image", "phone", "running"))))
                return

            if path == "/api/library":
                self._send_json(state.library(query.get("check") == ["1"]))
                return

            if path == "/api/community":
                self._send_json({"community": state.community()})
                return

            if path == "/api/phone":
                there = phone.ask()
                hit = state.kexts.find(there) if there.state == "ok" else None
                self._send_json({**there.to_dict(), "image": str(hit) if hit else None, "usb": there.state != "none" or phone.on_usb()})
                return

            if path == "/api/job":
                self._send_json(state.jobs.snapshot())
                return

            if path == "/api/events":
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "text/event-stream; charset=utf-8")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "keep-alive")
                self.end_headers()
                q = state.jobs.subscribe()
                try:
                    # Send initial snapshot
                    init_msg = f"data: {json.dumps({'type': 'snapshot', 'job': state.jobs.snapshot()})}\n\n"
                    self.wfile.write(init_msg.encode("utf-8"))
                    self.wfile.flush()
                    while True:
                        try:
                            ev = q.get(timeout=2.0)      # a closed window shows when the next write fails
                            chunk = f"data: {json.dumps(ev)}\n\n".encode("utf-8")
                            self.wfile.write(chunk)
                            self.wfile.flush()
                        except queue.Empty:
                            self.wfile.write(b": keepalive\n\n")
                            self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError, OSError):
                    pass
                finally:
                    state.jobs.unsubscribe(q)
                return

            self._send_json({"error": "Not found"}, HTTPStatus.NOT_FOUND)

        def do_POST(self) -> None:
            if not self._addressed_to_us() or not self._require_token():
                return
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path

            try:
                if path == "/api/upload":
                    qs = urllib.parse.parse_qs(parsed.query)
                    raw_name = (qs.get("filename") or [""])[0]
                    rel = _sanitize_relpath(raw_name)
                    for_kexts = qs.get("to") == ["kexts"]
                    into = (state.kexts.folder / "incoming" if for_kexts else state.inputs_dir).resolve()
                    dst = (into / rel).resolve()
                    if not str(dst).startswith(str(into) + os.sep):
                        raise InstallerError("Upload path escapes inputs directory.")
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    length = int(self.headers.get("Content-Length", "0"))
                    tmp = dst.with_name(dst.name + ".uploading")
                    received = 0
                    try:
                        with open(tmp, "wb") as out:
                            rem = length
                            while rem > 0:
                                buf = self.rfile.read(min(4 * 1024 * 1024, rem))
                                if not buf:
                                    break
                                out.write(buf)
                                received += len(buf)
                                rem -= len(buf)
                        if received != length:
                            raise InstallerError(f"Copying {dst.name} was interrupted. Try again.")
                        os.replace(tmp, dst)
                    except Exception:
                        tmp.unlink(missing_ok=True)
                        raise
                    if for_kexts:
                        try:
                            added = state.kexts.add([dst])
                        finally:
                            dst.unlink(missing_ok=True)
                        self._send_json({"ok": True, "added": [k.to_dict() for k in added]})
                        return
                    self._send_json(
                        {
                            "ok": True,
                            "saved_to": str(dst),
                            "bytes": received,
                            "scan": state.current_scan(),
                        }
                    )
                    return

                body = self._read_json_body()

                if path == "/api/device/select":
                    state.select(str(body.get("codename", "")))
                    self._send_json({"ok": True, "scan": state.current_scan()})
                    return

                if path == "/api/devices/add":
                    given = str(body.get("path", "")).strip().strip('"')
                    picked = [Path(given).expanduser()] if given else dialog.choose(folder=True, title="Choose a device pack")
                    if picked:
                        state.select(add_device_pack(picked[0]))
                    self._send_json({"ok": True, "added": bool(picked), "scan": state.current_scan()})
                    return

                if path == "/api/devices/create":
                    def create_pack(log, on_stage):
                        on_stage("read", 20, "Reading the phone's device tree")
                        return {"device": pack_from_phone(log)}

                    state.jobs.start("device-pack", create_pack)
                    self._send_json({"ok": True, "started": "device-pack"})
                    return

                if path == "/api/devices/remove":
                    code = str(body.get("codename", ""))
                    if state.jobs.running:
                        raise InstallerError("Wait until the current task has finished.")
                    remove_device_pack(code)
                    if state.profile.codename == code:
                        state.select(ACTIVE_DEVICE.codename)
                    self._send_json({"ok": True, "scan": state.current_scan()})
                    return

                if path == "/api/add-path":
                    raw_p = str(body.get("path", "")).strip().strip('"')
                    if not raw_p:
                        raise InstallerError("Path is empty.")
                    state.add_paths([Path(raw_p)])
                    self._send_json({"ok": True, "scan": state.current_scan()})
                    return

                if path == "/api/choose":
                    use = str(body.get("use", "inputs"))
                    picked = dialog.choose(folder=bool(body.get("folder")), title=str(body.get("title") or "Choose a file")[:80])
                    if use == "kexts":
                        self._send_json({"ok": True, "added": [k.to_dict() for k in state.kexts.add(picked)]})
                    elif use == "image":
                        self._send_json({"ok": True, "path": str(picked[0]) if picked else ""})
                    else:
                        state.add_paths(picked)
                        self._send_json({"ok": True, "scan": state.current_scan()})
                    return

                if path == "/api/show-folder":
                    window.show_folder({"inputs": state.inputs_dir, "kexts": state.kexts.folder}.get(str(body.get("which")), state.output_dir))
                    self._send_json({"ok": True})
                    return

                if path == "/api/release/get":
                    state.jobs.start("release", state.get_release)
                    self._send_json({"ok": True, "started": "release"})
                    return

                if path == "/api/platform-tools":
                    agreed = body.get("agreed") is True
                    state.jobs.start("platform-tools", lambda log, on_stage: {"folder": str(platform_tools.install(
                        agreed, log, lambda done, total: on_stage(
                            "download", 100 * done // max(total, 1), "Downloading adb and fastboot from Google")))})
                    self._send_json({"ok": True, "started": "platform-tools"})
                    return

                if path == "/api/kexts/add":
                    added = state.kexts.add([Path(str(body.get("path", "")).strip().strip('"')).expanduser()])
                    self._send_json({"ok": True, "added": [k.to_dict() for k in added]})
                    return

                if path == "/api/kexts/delete":
                    state.kexts.delete(str(body.get("id", "")))
                    self._send_json({"ok": True})
                    return

                if path == "/api/kexts/get":
                    name = str(body.get("community", ""))
                    if not name:
                        code, names = str(body.get("device", "")) or state.profile.codename, [str(n) for n in body.get("names") or []]
                        state.jobs.start("get-kexts", lambda log, on_stage: state.get_kexts_for(code, log, on_stage, names))
                        self._send_json({"ok": True, "started": "get-kexts"})
                        return
                    entry = next((k for k in state.community() if k["name"] == name), None)
                    if entry is None:
                        raise InstallerError(f"Community kext not found: {name}.")
                    dl = entry["download"]
                    host = urllib.parse.urlsplit(dl["url"]).hostname or ""
                    want = {"name": f"{name}.kext", "url": dl["url"], "sha256": dl["sha256"]}
                    hosts = releases.HOSTS if host == "github.com" else (host,)

                    def get_kexts(log, on_stage):
                        got = releases.fetch(want, state.kexts.folder / "downloads", log, lambda done, total: on_stage(
                            "download", 100 * done // max(total, 1), f"Downloading {want['name']}"), hosts=hosts)
                        added = state.kexts.add([got])
                        if [k.name for k in added] != [name]:
                            raise InstallerError(f"The download for {name} contains a different kext ({added[0].name}).")
                        return {"added": [k.to_dict() for k in added]}

                    state.jobs.start("get-kexts", get_kexts)
                    self._send_json({"ok": True, "started": "get-kexts"})
                    return

                if path in ("/api/kexts/save", "/api/kexts/try"):
                    ids, keep, name = body.get("files"), body.get("keep", []), str(body.get("name", ""))
                    if not all(isinstance(v, list) and all(isinstance(i, str) for i in v) for v in (ids, keep)):
                        raise InstallerError("No kexts selected.")
                    source = Path(str(body.get("image", "")))
                    if path.endswith("try"):
                        state.jobs.start("ram-boot", lambda log, on_stage: state.start_changed(source, ids, keep, name, log, on_stage))
                        self._send_json({"ok": True, "started": "ram-boot"})
                        return
                    saved = state.kexts.save(source, ids, log=state.jobs.append_log, keep=keep, name=name)
                    self._send_json({"ok": True, "image": saved})
                    return

                if path == "/api/kexts/copy":
                    self._send_json({"ok": True, "path": str(state.kexts.save_copy(Path(str(body.get("image", ""))), str(body.get("name", ""))))})
                    return

                if path == "/api/kexts/trial":
                    kept = str(state.kexts.keep_trial(str(body.get("name", "")))) if body.get("keep") is True else ""
                    if not kept:
                        state.kexts.drop_trial()
                    self._send_json({"ok": True, "path": kept})
                    return

                if path == "/api/phone/fastboot":
                    code = state._codename(probe_device(expected_device=state.profile.codename).product)

                    def to_fastboot(log, on_stage):
                        on_stage("restart", 40, "Rebooting the phone")
                        restart_to_fastboot(code, log)
                        return {}

                    state.jobs.start("to-fastboot", to_fastboot)
                    self._send_json({"ok": True, "started": "to-fastboot"})
                    return

                if path == "/api/kexts/read-phone":
                    def read_phone(log, on_stage):
                        on_stage("read", 20, "Reading the phone's boot image")
                        now = probe_device(expected_device=state.profile.codename)
                        got = read_boot_image(state.kexts.phone_dir, now.product or state.profile.codename, log=log)
                        try:
                            state.kexts.open(got)
                        except InstallerError as exc:
                            raise InstallerError(f"The boot slot does not contain NamiOS ({exc})") from exc
                        state.kexts.note(now.serial, now.product, now.slot, (state.kexts.facts(got) or {})["sha256"])
                        return {"path": str(got)}

                    state.jobs.start("read-phone", read_phone)
                    self._send_json({"ok": True, "started": "read-phone"})
                    return

                if path == "/api/kexts/start":
                    image = state.kexts.open(Path(str(body.get("image", ""))))
                    device = image.device or state.profile.codename
                    if body.get("write"):
                        confirmed = body.get("confirmed") is True
                        if image.path.parent == state.kexts.trial_dir.resolve():
                            raise InstallerError("Save the image first.")
                        state.jobs.start("write-boot", lambda log, on_stage: state.write_boot(image.path, device, confirmed, log, on_stage))
                    else:
                        state.jobs.start("ram-boot", lambda log, on_stage: (
                            on_stage("flash", 50, "Booting the image from RAM"),
                            flash_device("ram-boot", boot_img=image.path, expected_device=device, log=log))[1])
                    self._send_json({"ok": True, "started": "kexts"})
                    return

                if path == "/api/report":
                    twrp = next((s for s in state.current_scan()["slots"] if s["id"] == "twrp_img"), None)
                    recovery = Path(twrp["artifacts"][0]["path"]) if twrp and twrp["artifacts"] else None
                    screen = str(body.get("screen", ""))[:2000]
                    state.jobs.start("report", lambda log, on_stage: (
                        on_stage("report", 30, "Reading the phone's logs"),
                        make_report(recovery=recovery, screen=screen, log=log, device=state.profile.codename))[1])
                    self._send_json({"ok": True, "started": "report"})
                    return

                if path == "/api/remove-path":
                    raw_p = str(body.get("path", "")).strip()
                    p = Path(raw_p).expanduser().resolve()
                    state.extra_paths = [x for x in state.extra_paths if x.resolve() != p]
                    state._save_links()
                    # If file lives inside inputs_dir and caller requested delete, remove safely
                    if body.get("delete_in_inputs") and str(p).startswith(str(state.inputs_dir.resolve()) + os.sep):
                        if p.is_dir():
                            shutil.rmtree(p)
                        elif p.is_file() or p.is_symlink():
                            p.unlink()
                    self._send_json({"ok": True, "scan": state.current_scan()})
                    return

                if path == "/api/set-dirs":
                    if body.get("inputs_dir"):
                        d = Path(str(body["inputs_dir"])).expanduser().resolve()
                        d.mkdir(parents=True, exist_ok=True)
                        state.inputs_dir = d
                    if body.get("output_dir"):
                        d = Path(str(body["output_dir"])).expanduser().resolve()
                        d.mkdir(parents=True, exist_ok=True)
                        state.output_dir = state.kexts.output_dir = d
                    if body.get("work_dir"):
                        d = Path(str(body["work_dir"])).expanduser().resolve()
                        d.mkdir(parents=True, exist_ok=True)
                        state.work_dir = d
                    self._send_json({"ok": True, "scan": state.current_scan()})
                    return

                if path == "/api/save-ssh-key":
                    key_txt = str(body.get("key", "")).strip()
                    if not key_txt:
                        raise InstallerError("SSH public key is empty.")
                    dst = state.inputs_dir / "user-ssh-key.pub"
                    dst.write_text(key_txt + "\n", encoding="utf-8")
                    self._send_json({"ok": True, "scan": state.current_scan()})
                    return

                if path == "/api/clean-work":
                    if state.jobs.snapshot()["running"]:
                        raise InstallerError("Cannot clean work cache while a job is running.")
                    freed = clean_work_dir(state.work_dir)
                    self._send_json({"ok": True, "freed_bytes": freed, "scan": state.current_scan()})
                    return

                if path == "/api/build":
                    partition = str(body.get("partition", "userdata"))
                    if partition not in ("userdata", "ios27"):
                        raise InstallerError("Partition must be 'userdata' or 'ios27'.")
                    size_gb = int(body.get("apfs_size_gb", 36))
                    if not 20 <= size_gb <= 108:
                        raise InstallerError("APFS size must be between 20 and 108 GiB.")
                    extra_args_raw = str(body.get("extra_bootargs", "")).strip()
                    extra_args = extra_args_raw.split() if extra_args_raw else []
                    kexts_dir_raw = str(body.get("kexts_dir", "")).strip()
                    kexts_dir = Path(kexts_dir_raw).expanduser().resolve() if kexts_dir_raw else None
                    cfg = BuildConfig(
                        input_dir=state.inputs_dir,
                        output_dir=state.output_dir,
                        work_dir=state.work_dir,
                        device=state.profile.codename,
                        partition_name=partition,
                        apfs_size_gb=size_gb,
                        enable_touchid=bool(body.get("enable_touchid", True)),
                        make_twrp_zip=bool(body.get("make_twrp_zip", True)),
                        make_sparse_img=bool(body.get("make_sparse_img", False)),
                        keep_raw_apfs=bool(body.get("keep_raw_apfs", False)),
                        auto_clean=bool(body.get("auto_clean", True)),
                        gzip_level=int(body.get("gzip_level", 1)),
                        extra_bootargs=extra_args,
                        extra_input_paths=list(state.extra_paths),
                        kexts_dir=kexts_dir,
                        repo_root=state.repo_root,
                        pf27_dir=state.pf27_dir,
                    )
                    state.jobs.start("build", lambda log, on_stage: run_build(cfg, log=log, on_stage=on_stage))
                    self._send_json({"ok": True, "started": "build"})
                    return

                if path == "/api/pull-device":
                    code = state.profile.codename
                    dest = state.inputs_dir / f"{code}-pulled"
                    dry_run = bool(body.get("dry_run", False))
                    state.jobs.start(
                        "pull-device",
                        lambda log, on_stage: (
                            on_stage("pull", 20, "Copying firmware and calibration from the phone"),
                            pull_from_device(dest, log=log, dry_run=dry_run, expected_device=code),
                        )[1],
                    )
                    self._send_json({"ok": True, "started": "pull-device"})
                    return

                if path == "/api/boot-twrp":
                    scan = state.current_scan()
                    twrp_slot = next((s for s in scan["slots"] if s["id"] == "twrp_img"), None)
                    twrp_art = twrp_slot["artifacts"][0] if (twrp_slot and twrp_slot["artifacts"]) else None
                    if not twrp_art:
                        raise InstallerError("Add a TWRP image for this phone first.")
                    code, dry_run = state.profile.codename, bool(body.get("dry_run", False))
                    state.jobs.start(
                        "boot-twrp",
                        lambda log, on_stage: (
                            on_stage("boot-twrp", 50, "Booting TWRP..."),
                            boot_twrp_ram(Path(twrp_art["path"]), log=log, dry_run=dry_run, expected_device=code),
                            {"twrp_img": twrp_art["path"], "dry_run": dry_run},
                        )[2],
                    )
                    self._send_json({"ok": True, "started": "boot-twrp"})
                    return

                if path == "/api/flash":
                    mode = str(body.get("mode", "ram-boot"))
                    dry_run = bool(body.get("dry_run", False))
                    confirmed = bool(body.get("confirmed", False))
                    s = state.last_build()
                    if s is None:
                        raise InstallerError(f"There is no build for the {state.profile.model} in the output folder. Build it first.")
                    code = state.profile.codename
                    outs = s.get("outputs", {})
                    part = str(body.get("partition") or s.get("partition", "userdata"))
                    boot_img = Path(outs["boot_img"]["path"]) if "boot_img" in outs else None
                    rootfs_img = Path(outs["rootfs_img"]["path"]) if "rootfs_img" in outs else None
                    payload_img = payload_image(outs["boot_img"]) if "boot_img" in outs else None
                    twrp_zip = Path(outs["twrp_zip"]["path"]) if "twrp_zip" in outs else None
                    sparse_img = Path(outs["sparse_img"]["path"]) if "sparse_img" in outs else None

                    state.jobs.start(
                        f"flash:{mode}",
                        lambda log, on_stage: (
                            on_stage("flash", 30, f"Running flash mode '{mode}'..."),
                            flash_device(
                                mode=mode,
                                boot_img=boot_img,
                                rootfs_img=rootfs_img,
                                twrp_zip=twrp_zip,
                                sparse_img=sparse_img,
                                partition_name=part,
                                confirmed=confirmed,
                                dry_run=dry_run,
                                log=log,
                                expected_device=code,
                                payload_img=payload_img,
                            ),
                        )[1],
                    )
                    self._send_json({"ok": True, "started": f"flash:{mode}"})
                    return

                if path == "/api/pack-oss":
                    out_name = str(body.get("filename") or f"namios-oss-{time.strftime('%Y%m%d')}.tar.gz")
                    out_path = state.output_dir / Path(out_name).name
                    state.jobs.start(
                        "pack-oss",
                        lambda log, on_stage: (
                            on_stage("pack-oss", 25, "Packaging clean open-source release bundle..."),
                            pack_oss_bundle(out_path, repo_root=state.repo_root, pf27_dir=state.pf27_dir, log=log,
                                            metal_bundle=state.profile.metal_bundle),
                        )[1],
                    )
                    self._send_json({"ok": True, "started": "pack-oss"})
                    return

                self._send_json({"error": "Unknown API endpoint"}, HTTPStatus.NOT_FOUND)
            except InstallerError as e:
                self._send_json({"error": str(e)}, HTTPStatus.BAD_REQUEST)
            except Exception as e:
                self._send_json({"error": f"Server error: {e}"}, HTTPStatus.INTERNAL_SERVER_ERROR)

    return Handler


class _ReusableHTTPServer(ThreadingHTTPServer):
    # On Windows the option means something else: two programs could then share the port
    allow_reuse_address = sys.platform != "win32"


def create_server(
    host: str,
    port: int,
    inputs_dir: Path,
    output_dir: Path,
    work_dir: Path,
    repo_root: Path = REPO_ROOT,
    pf27_dir: Path | None = None,
    device: str | None = None,
) -> tuple[ThreadingHTTPServer, InstallerAppState]:
    state = InstallerAppState(
        inputs_dir=inputs_dir,
        output_dir=output_dir,
        work_dir=work_dir,
        repo_root=repo_root,
        pf27_dir=pf27_dir,
        device=device,
    )
    httpd = _ReusableHTTPServer((host, port), make_handler(state))
    httpd.daemon_threads = True
    return httpd, state


DEFAULT_PORT = 8766  # 8765 is used by sweetmon collector on localhost


def _running_already(port: int) -> bool:
    """Whether another copy of the installer has the port."""
    import http.client

    con = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    try:
        con.request("GET", "/api/ping")
        return json.loads(con.getresponse().read()).get("app") == "NamiOS Installer"
    except (OSError, ValueError, AttributeError, http.client.HTTPException):
        return False
    finally:
        con.close()


def serve_ui(
    host: str = "127.0.0.1",
    port: int = DEFAULT_PORT,
    inputs_dir: Path | None = None,
    output_dir: Path | None = None,
    work_dir: Path | None = None,
    open_browser: bool = True,
    pf27_dir: Path | None = None,
    quit_with_window: bool | None = None,
    device: str | None = None,
) -> None:
    """Serve the page until Ctrl+C or, in the packaged program, until its window is closed."""
    base = default_data_dir()
    if quit_with_window is None:
        quit_with_window = is_packaged() and open_browser
    if open_browser and port and _running_already(port):
        window.open_window(f"http://127.0.0.1:{port}/", base)
        return
    folders = {"inputs_dir": inputs_dir or (base / "inputs"), "output_dir": output_dir or (base / "out"),
               "work_dir": work_dir or (base / "work"), "pf27_dir": pf27_dir, "device": device}
    try:
        httpd, state = create_server(host=host, port=port, **folders)
    except OSError:                                     # another program has the port
        httpd, state = create_server(host=host, port=0, **folders)
    actual_host, actual_port = httpd.server_address[:2]
    url = f"http://{actual_host}:{actual_port}/"
    print(f"NamiOS Installer is open at {url}")
    print("Close its window to quit." if quit_with_window else "Press Ctrl+C to stop.")
    if open_browser:
        threading.Timer(0.3, window.open_window, (url, base)).start()

    def watch() -> None:
        while not state.jobs.abandoned(10):
            time.sleep(1)
        httpd.shutdown()

    if quit_with_window:
        threading.Thread(target=watch, daemon=True).start()
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nStopped.")
    finally:
        httpd.server_close()
