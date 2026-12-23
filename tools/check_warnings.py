#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
"""Fails when a build log has a compiler warning in a file of this repository.

    check_warnings.py <repository> <project>/build <build log>
"""
import os, re, sys

repo = os.path.realpath(sys.argv[1])
build_dir = os.path.realpath(sys.argv[2])
ex_dir = os.path.dirname(build_dir)
ansi = re.compile(r"\x1b\[[0-9;]*m")
rx = re.compile(r"^(.+?):\d+(?::\d+)?:\s*warning:\s*(.*)$")
hits = []
with open(sys.argv[3], encoding="utf-8", errors="replace") as f:
    for raw in f:
        line = ansi.sub("", raw).rstrip("\r\n")
        m = rx.match(line)
        if not m:
            continue
        p = m.group(1)
        if os.path.isabs(p):
            cand = os.path.realpath(p)
        else:
            cand = os.path.realpath(os.path.join(build_dir, p))
            if not os.path.exists(cand):
                for base in (ex_dir, repo):
                    alt = os.path.realpath(os.path.join(base, p))
                    if os.path.exists(alt):
                        cand = alt
                        break
        in_repo = cand == repo or cand.startswith(repo + os.sep)
        in_build = cand == build_dir or cand.startswith(build_dir + os.sep)
        if in_repo and not in_build:
            hits.append(line)
if hits:
    print("Compiler warnings in repository files:", file=sys.stderr)
    for h in hits:
        print("  " + h, file=sys.stderr)
    sys.exit(1)
