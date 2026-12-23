#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""Every file that uses a switch of softbr_features.h or a size of softbr_memory.h must have included them by then, by
itself or through another header. Without that "#if SOFTBR_WITH_..." is silently off, and a build whose switches come
from the default values (PlatformIO) differs from one that gets them all from CMake."""
import os
import re
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
LL = os.path.join(ROOT, "third_party/softbr/br_ll")
OWN = ("softbr_features.h", "softbr_memory.h")
SKIP = ("/test", "/sim", "/tools", "/build", "/oi_sbc")


def code(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), f.read(), flags=re.S)
    return [re.sub(r"//.*", "", line) for line in text.split("\n")]


files = {}
for folder, _, names in os.walk(ROOT):
    if not any(s in folder[len(ROOT):] for s in SKIP):
        files.update({os.path.join(folder, n): code(os.path.join(folder, n))
                      for n in names if n.endswith((".c", ".cpp", ".h"))})
by_name = {}
for p in files:
    by_name.setdefault(os.path.basename(p), []).append(p)
sizes = {m.group(1) for line in files[os.path.join(LL, OWN[1])] for m in [re.match(r"#define (\w+)", line)] if m}
USE = re.compile(r"\b(SOFTBR_WITH_\w+|" + "|".join(sorted(sizes)) + r")\b")


def includes(lines):
    """(line number, name) of each include that is always there: a header guard's condition is not counted."""
    depth, guard = 0, None
    for n, line in enumerate(lines, 1):
        d = re.match(r"\s*#\s*(ifdef|ifndef|if|endif|define|include)\b\s*(.*)", line)
        if not d:
            continue
        if d.group(1) == "ifndef" and depth == 0 and guard is None:
            guard = d.group(2).strip()
            depth = 1
        elif d.group(1) == "define" and depth == 1 and guard and d.group(2).split()[:1] == [guard]:
            depth, guard = 0, ""
        elif d.group(1) in ("if", "ifdef", "ifndef"):
            depth += 1
        elif d.group(1) == "endif":
            depth = max(depth - 1, 0)
        elif d.group(1) == "include" and depth == 0 and (m := re.match(r'"([^"]+)"', d.group(2))):
            yield n, os.path.basename(m.group(1))


def gives(name, seen):
    """Does including `name` bring the switches in?"""
    if name in OWN:
        return True
    if name in seen:
        return False
    seen.add(name)
    return any(gives(inc, seen) for p in by_name.get(name, []) for _, inc in includes(files[p]))


bad = 0
for p, lines in sorted(files.items()):
    if os.path.basename(p) in OWN:
        continue
    there = min((n for n, inc in includes(lines) if gives(inc, set())), default=len(lines) + 1)
    for n, line in enumerate(lines[:there - 1], 1):
        use = USE.search(line)
        if use:
            print(f"{os.path.relpath(p, ROOT)}:{n}: {use.group(1)} before softbr_features.h is included")
            bad += 1
            break
print(f"switches: {len(files)} files, {bad} use one too early")
sys.exit(1 if bad else 0)
