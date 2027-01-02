"""Shared by the graders: cut C out of the model's tree, compile it with stubs on the host, run it, report points."""
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

CC = '/home/bench/redfin27-build/toolchain/llvm/bin/clang'


class Review(Exception):
    """The code moved so far from the original that a person has to look at it."""


def function(text: str, name: str) -> str:
    """The definition of NAME, return type included, by matching braces."""
    m = re.search(rf'^(?:static |inline |__\w+ )*[\w \*]*\n?{re.escape(name)}\([^;{{]*\)\s*\{{', text, re.M)
    if not m:
        raise Review(f'{name}() not found')
    return text[m.start():match_brace(text, m.end() - 1)]


def match_brace(text: str, i: int) -> int:
    depth = 0
    for j in range(i, len(text)):
        depth += {'{': 1, '}': -1}.get(text[j], 0)
        if depth == 0:
            return j + 1
    raise Review('unbalanced braces')


def strip_comments(text: str) -> str:
    return re.sub(r'/\*.*?\*/', lambda m: '\n' * m.group(0).count('\n'), re.sub(r'(?m)//.*$', '', text), flags=re.S)


def compile_c(src: str, donor: str, exe: Path) -> None:
    """Compile SRC; names the model added at file scope (a new static, define or helper) are fetched from DONOR."""
    extra: list[str] = []
    for _ in range(12):
        c = exe.with_suffix('.c')
        c.write_text(src.replace('/*@EXTRA@*/', '\n'.join(reversed(extra))))
        r = subprocess.run([CC, '-w', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            '-ferror-limit=0', str(c), '-o', str(exe)], capture_output=True, text=True)
        if r.returncode == 0:
            return
        new = []
        for n in dict.fromkeys(re.findall(r"undeclared (?:identifier|function) '(\w+)'", r.stderr)):
            m = re.search(rf'^(?:static|#define)[^\n;{{]*\b{n}\b[^\n{{]*;?[^\n]*$', donor, re.M)
            if m and m.group(0).rstrip().endswith((';', '*/')) or m and m.group(0).startswith('#define'):
                new.append(m.group(0))
                continue
            try:
                new.append(function(donor, n))
            except Review:
                pass
        new = [n for n in new if n not in extra]
        if not new:
            raise Review('the cut-out code does not compile: ' + ' | '.join(re.findall(r'error: .*', r.stderr)[:4]))
        extra += new
    raise Review('too many new names')


def scenarios(src: str, donor: str, cases: dict[str, tuple[int, str]]) -> dict:
    out = {}
    with tempfile.TemporaryDirectory() as d:
        exe = Path(d) / 't'
        compile_c(src, donor, exe)
        for key, (pts, what) in cases.items():
            try:
                r = subprocess.run([str(exe), key], capture_output=True, text=True, timeout=10)
                ok, why = r.returncode == 0, (r.stdout + r.stderr[-300:]).strip()
            except subprocess.TimeoutExpired:
                ok, why = False, 'did not finish'
            out[key] = {'ok': ok, 'points': pts if ok else 0, 'of': pts, 'what': what, **({} if ok else {'why': why})}
    return out


def main(grade) -> None:
    work, base = Path(sys.argv[1]), Path(sys.argv[2])
    try:
        res = grade(work, base)
    except (Review, OSError) as e:
        res = {'review': {'ok': False, 'points': 0, 'of': 40, 'what': 'needs a person', 'why': str(e)}}
    print(json.dumps(res, indent=1))
