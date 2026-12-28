"""Show the installer's page: as a window of its own where Edge, Chrome or a relative is installed, else in the browser."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import webbrowser
from pathlib import Path

from . import InstallerError

_MAC = ("Google Chrome", "Microsoft Edge", "Brave Browser", "Chromium")
_LINUX = ("google-chrome-stable", "google-chrome", "microsoft-edge-stable", "microsoft-edge", "brave-browser", "chromium", "chromium-browser")
_WINDOWS = (r"Microsoft\Edge\Application\msedge.exe", r"Google\Chrome\Application\chrome.exe",
            r"BraveSoftware\Brave-Browser\Application\brave.exe")


def _browser() -> str | None:
    if sys.platform == "win32":
        roots = [os.environ.get(v) for v in ("ProgramFiles(x86)", "ProgramFiles", "LOCALAPPDATA")]
        found = [Path(r) / b for b in _WINDOWS for r in roots if r]
    elif sys.platform == "darwin":
        found = [root / f"{n}.app/Contents/MacOS/{n}" for n in _MAC for root in (Path("/Applications"), Path.home() / "Applications")]
    else:
        return next((p for n in _LINUX if (p := shutil.which(n))), None)
    return next((str(p) for p in found if p.is_file()), None)


def open_window(url: str, data_dir: Path) -> None:
    browser = _browser()
    if browser:
        try:                                            # its own profile: no tabs, extensions or history of the user's
            subprocess.Popen([browser, f"--app={url}", f"--user-data-dir={data_dir / 'window'}", "--window-size=1180,860",
                              "--no-first-run", "--no-default-browser-check", "--disable-sync"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            return
        except OSError:
            pass
    webbrowser.open(url)


def show_folder(folder: Path) -> None:
    """Open a folder in the system's file manager."""
    folder.mkdir(parents=True, exist_ok=True)
    try:
        if sys.platform == "win32":
            import ctypes

            # Windows opens what a background program starts behind the other windows. After (empty) input of its own a
            # program may hand on the right to come to the front.
            user32 = ctypes.windll.user32               # type: ignore[attr-defined]
            size = 40 if ctypes.sizeof(ctypes.c_void_p) == 8 else 28
            user32.SendInput(1, ctypes.create_string_buffer(size), size)
            user32.AllowSetForegroundWindow(-1)
            os.startfile(folder)                        # type: ignore[attr-defined]
            return
        target, env = str(folder), dict(os.environ)
        tool = "open" if sys.platform == "darwin" else "xdg-open"
        if "WSL_DISTRO_NAME" in env and shutil.which("explorer.exe"):
            tool, target = "explorer.exe", subprocess.run(["wslpath", "-w", target], capture_output=True, text=True).stdout.strip()
        if "LD_LIBRARY_PATH_ORIG" in env:               # the packaged program's own libraries are not for others
            env["LD_LIBRARY_PATH"] = env["LD_LIBRARY_PATH_ORIG"]
        elif getattr(sys, "frozen", False):
            env.pop("LD_LIBRARY_PATH", None)
        subprocess.Popen([tool, target], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError as exc:
        raise InstallerError(f"No file manager could be opened. The folder is {folder}") from exc
