#!/usr/bin/env python3
"""pa-cap.py FILE MAX: pa's output cap. Everything goes to FILE; stdout gets at most MAX lines (head + tail, lines
cut to 300 chars) and the path when anything was cut. The head streams live. FILE is never created on empty input
and is removed when nothing was cut."""
import collections
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
from pf_env import get_pf as _get_pf


def _unlink_quiet(path: str) -> None:
    try:
        os.unlink(path)
    except OSError:
        pass


def cap_stream(stdin, stdout, path: str, mx: int) -> None:
    shown = path.replace(_get_pf().rstrip('/') + '/', '')
    head_n = mx // 2
    tail = collections.deque(maxlen=max(0, mx - head_n))
    n = 0
    cut_width = False
    f = None
    keep_file = False
    broken_pipe = False

    def _emit(text: str, *, flush: bool = False) -> bool:
        nonlocal broken_pipe
        if broken_pipe:
            return False
        try:
            stdout.write(text + '\n')
            if flush:
                stdout.flush()
            return True
        except BrokenPipeError:
            broken_pipe = True
            return False

    try:
        for line in stdin:
            if f is None:
                parent = os.path.dirname(path)
                if parent:
                    os.makedirs(parent, exist_ok=True)
                f = open(path, 'w', encoding='utf-8', errors='replace')
            f.write(line)
            n += 1
            s = line.rstrip('\n')
            if len(s) > 300:
                s = s[:300] + ' …'
                cut_width = True
            if n <= head_n:
                if not _emit(s, flush=True):
                    break
            else:
                tail.append(s)

        if f is not None:
            f.flush()
            f.close()
            f = None

        if n == 0:
            keep_file = False
        elif n <= mx:
            for s in tail:
                if not _emit(s):
                    break
            if cut_width and not broken_pipe:
                keep_file = True
                _emit(f'[pa: long lines cut to 300 chars; full output: {shown}]')
            else:
                keep_file = False
        else:
            keep_file = not broken_pipe
            if not broken_pipe:
                _emit(
                    f'[pa: {n - head_n - len(tail)} of {n} lines cut; full output: {shown} '
                    f'(read it with: pa digest {shown}  or  PA_FULL=1 pa ...)]'
                )
                for s in tail:
                    if not _emit(s):
                        break

        if not broken_pipe:
            try:
                stdout.flush()
            except BrokenPipeError:
                broken_pipe = True
    finally:
        if f is not None:
            try:
                f.flush()
            except OSError:
                pass
            try:
                f.close()
            except OSError:
                pass
        if not keep_file or n == 0:
            _unlink_quiet(path)
        else:
            try:
                if os.path.getsize(path) == 0:
                    _unlink_quiet(path)
            except OSError:
                pass
        if broken_pipe:
            try:
                devnull = os.open(os.devnull, os.O_WRONLY)
                os.dup2(devnull, stdout.fileno())
                os.close(devnull)
            except (OSError, AttributeError, ValueError):
                pass


def main(argv=None) -> int:
    args = sys.argv[1:] if argv is None else list(argv)
    path, mx = args[0], int(args[1])
    if hasattr(sys.stdin, 'reconfigure'):
        try:
            sys.stdin.reconfigure(errors='replace')
        except Exception:
            pass
    cap_stream(sys.stdin, sys.stdout, path, mx)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
