#!/usr/bin/env python3
"""Summarise a Web of Shadows device log around the NEW GAME loading stall.

The port prints three diagnostic families while the loading screen is up (see
`docs/AI_HANDOFF.md` section 6b):

    wos: loading <ms> ms: state=.. sub=.. ... io_read+=.. cpu+=.. threads=..
    wos: load slots mgr=.. base=.. jobs=0:- .. 9:2 ..
    wos: jobs [job=0x.. st=2 vt=0x.. step=0x..] ..

This keeps the last few of each and prints the two guest addresses that matter - the job
vtable and its step function - so they can go straight into

    llvm-objdump -d --triple=powerpc-unknown-linux-gnu --start-address=<step> \\
        --stop-address=<step+0x400> "$PREFIX/tmp/wos.elf"

usage: analyze_load_log.py <log> [--tail N]
"""

from __future__ import annotations

import re
import sys

LOADING = re.compile(r"wos: loading (?P<ms>\d+) ms:")
JOBS_ENTRY = re.compile(r"job=0x(?P<job>[0-9A-Fa-f]{8}) st=(?P<st>\d+) vt=0x(?P<vt>[0-9A-Fa-f]{8}) "
                        r"step=0x(?P<step>[0-9A-Fa-f]{8})")
SLOT9 = re.compile(r"slot9\[job=0x(?P<job>[0-9A-Fa-f]{8}).*?vt=(?P<vt>[0-9A-Fa-f]{8}) "
                   r"step=(?P<step>[0-9A-Fa-f]{8}) w=(?P<w>[0-9A-Fa-f ]+)\]")


def field(line: str, key: str, default: str = "?") -> str:
    match = re.search(re.escape(key) + r"=?([^ ]*)", line)
    return match.group(1) if match else default


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__.strip().splitlines()[0], file=sys.stderr)
        return 2
    tail = int(argv[argv.index("--tail") + 1]) if "--tail" in argv else 3
    lines = open(argv[1], encoding="utf-8", errors="replace").read().splitlines()

    loading = [line for line in lines if LOADING.search(line)]
    slots = [line for line in lines if "wos: load slots" in line]
    jobs = [line for line in lines if "wos: jobs" in line]

    print(f"{len(lines)} log lines: {len(loading)} loading samples, "
          f"{len(slots)} slot dumps, {len(jobs)} job dumps")
    if not loading:
        print("no `wos: loading` line: the title never reached the loading screen in this log")
        return 1

    print("\nlast loading samples (newest last):")
    for line in loading[-tail:]:
        print(f"  {LOADING.search(line).group('ms'):>7} ms state={field(line, 'state')} "
              f"sub={field(line, 'sub')} world_ready={field(line, 'world_ready')} "
              f"busy_nodes={field(line, 'busy_nodes')} io_read+={field(line, 'io_read+')} "
              f"io_write+={field(line, 'io_write+')} cpu+={field(line, 'cpu+')}")

    if slots:
        print("\nlast slot dump:")
        for line in reversed(slots):
            hit = SLOT9.search(line)
            if not hit:
                continue
            state = re.search(r"9:(\d|-)", line)
            print(f"  entry 9 state: {state.group(1) if state else '?'}")
            print(f"  gate job     : job=0x{hit['job']} vt=0x{hit['vt']} step=0x{hit['step']}")
            print(f"  job words    : {hit['w'].strip()}")
            break
        else:
            print(f"  {slots[-1].split('wos: load slots ')[-1][:160]}")

    if jobs:
        print("\nlast job list:")
        for line in reversed(jobs):
            entries = list(JOBS_ENTRY.finditer(line))
            if entries:
                for entry in entries:
                    print(f"  job=0x{entry['job']} state={entry['st']} vt=0x{entry['vt']} "
                          f"step=0x{entry['step']}")
                break
        else:
            print(f"  {jobs[-1].split('wos: jobs')[-1][:160]}")

    stuck = [entry for line in lines for entry in JOBS_ENTRY.finditer(line)
             if entry["st"] != "4" and entry["step"] != "00000000"]
    if stuck:
        step = int(stuck[-1]["step"], 16)
        print("\nthe job that is not finishing (state != 4):")
        print(f"  job=0x{stuck[-1]['job']} vt=0x{stuck[-1]['vt']} step=0x{stuck[-1]['step']}")
        print("  llvm-objdump -d --triple=powerpc-unknown-linux-gnu \\\n"
              f"    --start-address={step:#x} --stop-address={step + 0x400:#x} \"$PREFIX/tmp/wos.elf\"")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
