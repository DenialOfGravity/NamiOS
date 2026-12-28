#!/usr/bin/env python3
"""Rules for the links between driver kexts (SYS-62), used by layer-audit.py and build-device-kexts.py.

Driver kexts talk to each other through versioned interfaces in core/. The one exception: a kext may call a
platform kext (`platform = true` in its kext.toml, stamped into the .kext's metadata flags) directly and one way.

  link        a direct link to a kext that is not a platform kext. Today's links are listed in
              tools/layer-audit.allow as `link FROM TO`; the list may only shrink.
  loop        two or more kexts need each other through links that are not listed
  undeclared  a built .kext imports from a kext its kext.toml `depends` does not name
  unused      `depends` names a kext the built .kext imports nothing from

`declared` maps a kext name to the set of names in its `depends`; `imports` maps it to {peer: [symbols]} as read
from the .kext files. No kext or symbol name is written here.
"""
from __future__ import annotations

import os

ALLOW = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'layer-audit.allow')


def read_allowed_links(path: str = ALLOW) -> set[tuple[str, str]]:
    out: set[tuple[str, str]] = set()
    if not os.path.exists(path):
        return out
    with open(path, encoding='utf-8') as fh:
        for line in fh:
            tok = line.split('#')[0].split()
            if len(tok) >= 3 and tok[0] == 'link':
                out.add((tok[1], tok[2]))
    return out


def find_loops(graph: dict[str, set[str]]) -> list[list[str]]:
    """One cycle per strongly connected group of two or more (or a kext that depends on itself)."""
    index: dict[str, int] = {}
    low: dict[str, int] = {}
    stack: list[str] = []
    on_stack: set[str] = set()
    groups: list[set[str]] = []

    def visit(n: str) -> None:
        index[n] = low[n] = len(index)
        stack.append(n)
        on_stack.add(n)
        for m in sorted(graph.get(n, ())):
            if m not in index:
                visit(m)
                low[n] = min(low[n], low[m])
            elif m in on_stack:
                low[n] = min(low[n], index[m])
        if low[n] == index[n]:
            group = set()
            while True:
                m = stack.pop()
                on_stack.discard(m)
                group.add(m)
                if m == n:
                    break
            if len(group) > 1 or n in graph.get(n, ()):
                groups.append(group)

    for n in sorted(graph):
        if n not in index:
            visit(n)

    loops = []
    for group in groups:
        start = min(group)
        # shortest way from start back to itself inside the group
        queue: list[list[str]] = [[start]]
        seen: set[str] = set()
        while queue:
            path = queue.pop(0)
            for m in sorted(graph.get(path[-1], ())):
                if m == start:
                    loops.append(path + [start])
                    queue.clear()
                    break
                if m in group and m not in seen:
                    seen.add(m)
                    queue.append(path + [m])
    return loops


def links_and_loops(edges: dict[str, set[str]], platform: set[str],
                    allowed: set[tuple[str, str]]) -> tuple[set[tuple[str, str]], list[list[str]]]:
    """(links that do not point to a platform kext, loops made of links that are not listed)."""
    links = {(a, b) for a, to in edges.items() for b in to if b not in platform}
    rest = {a: {b for b in to if (a, b) not in allowed} for a, to in edges.items()}
    return links, find_loops(rest)


def link_errors(declared: dict[str, set[str]], platform: set[str], allowed: set[tuple[str, str]]) -> list[str]:
    """Source-only check of `depends`: new links, loops, and listed links that are gone."""
    links, loops = links_and_loops(declared, platform, allowed)
    errors = [f"link {a} -> {b}: kexts may only depend on a platform kext; use an interface in core/"
              for a, b in sorted(links - allowed)]
    errors += [f"dependency loop: {' -> '.join(loop)}" for loop in loops]
    errors += [f"link {a} -> {b} is listed in tools/layer-audit.allow but no longer exists: remove the line "
               "(the list may only shrink)"
               for a, b in sorted(allowed) if a in declared and b not in declared[a]]
    return errors


def peer_imports(parsed, kernel_exported=frozenset()) -> dict[str, dict[str, list[str]]]:
    """What each parsed .kext imports from the other ones. The base kernel comes first, as in the linker.

    The keys are the defining kext, or "A|B" for a symbol several define (C++ inline copies): one declared
    dependency among them is enough.
    """
    owners: dict[str, set[str]] = {}
    for k in parsed:
        for s in k.symbols:
            if s.is_ext and s.name and (s.is_defined or s.is_common):
                owners.setdefault(s.name, set()).add(k.meta_name)
    out: dict[str, dict[str, list[str]]] = {}
    for k in parsed:
        mine = {s.name for s in k.symbols if s.is_ext and s.name and (s.is_defined or s.is_common)}
        got: dict[str, list[str]] = {}
        for s in k.symbols:
            if not (s.is_undef and s.name) or s.name in mine or s.name in kernel_exported or s.name not in owners:
                continue
            got.setdefault("|".join(sorted(owners[s.name])), []).append(s.name)
        out[k.meta_name] = {peer: sorted(set(syms)) for peer, syms in got.items()}
    return out


def import_errors(imports: dict[str, dict[str, list[str]]], declared: dict[str, set[str]],
                  platform: set[str], allowed: set[tuple[str, str]]) -> list[str]:
    """Checks of the built .kext files against `depends` (an entry of `declared` per kext)."""
    present = set(imports)
    errors: list[str] = []
    edges: dict[str, set[str]] = {}
    for name in sorted(imports):
        deps = declared.get(name, set())
        used: set[str] = set()
        for key, syms in sorted(imports[name].items()):
            owners = key.split('|')
            hit = [o for o in owners if o in deps]
            if hit:
                used.update(hit)
            else:
                errors.append(f"undeclared: {name} imports {', '.join(syms[:4])}"
                              f"{f' (+{len(syms) - 4} more)' if len(syms) > 4 else ''} from {' or '.join(owners)}, "
                              "which its `depends` does not name")
            edges.setdefault(name, set()).update(hit or owners[:1])
        for dep in sorted(deps - used):
            if dep in present:
                errors.append(f"unused: {name} depends on {dep} but imports nothing from it")
    links, loops = links_and_loops(edges, platform, allowed)
    errors += [f"link {a} -> {b}: the built kext imports from a kext that is not a platform kext"
               for a, b in sorted(links - allowed)]
    errors += [f"dependency loop in the built kexts: {' -> '.join(loop)}" for loop in loops]
    return errors
