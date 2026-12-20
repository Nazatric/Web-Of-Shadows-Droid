#!/usr/bin/env python3
"""Analyze Spider-Man: Web of Shadows (Android) runtime logs.

Zero-dependency Python 3 tool for logs written under /storage/emulated/0/WOB/LOGS/:
- session summary: renderer, device, bindless slots, resolution switches, crash/signal hits
- 600-frame [perf] summary table
- worst [hitch-gpu] GPU spikes
- --compare old.log new.log side-by-side steady-state gameplay averages
- --self-test synthetic parser/output check
"""

from __future__ import annotations

import argparse
import re
import statistics
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Iterable, Optional

DEFAULT_LOG_DIR = Path("/storage/emulated/0/WOB/LOGS")
LOG_GLOB = "Spiderman Web Of Shadows_*.log"

# Log timestamp / header patterns.
TS_FULL_RE = re.compile(r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}(?:\.\d{1,3})?)")
TS_TIME_RE = re.compile(r"^(\d{4}-\d{2}-\d{2}) (\d{2}:\d{2}:\d{2})(?:\.\d+)?")
DEVICE_READY_RE = re.compile(
    r"\[gpu\]\s+(?P<backend>.+?)\s+on\s+(?P<device>.+?)\s+ready:\s*"
    r"swapchain\s+(?P<swapchain>\d+x\d+),\s*(?P<bindless>\d+)\s+bindless texture slots,\s*"
    r"msaa\s+(?P<msaa>\d+)x"
)
INITIAL_RENDER_RE = re.compile(
    r"\[gpu\]\s+internal render\s+(?P<res>\d+x\d+)\s+"
    r"\((?P<label>[^=]+?)\s*=\s*(?P<scale>[0-9.]+)x the guest's\s+(?P<guest>\d+x\d+)\),\s*"
    r"fitted to the window at present;\s*vsync\s+(?P<vsync>\w+),\s*fps cap\s+(?P<cap>\S+)"
)
LIVE_TARGET_RE = re.compile(
    r"\[gpu\]\s+live targets:\s+internal render\s+(?P<res>\d+x\d+)\s+"
    r"\(scale\s+(?P<scale>[0-9.]+)x\s*=\s*(?P<label>[^,]+),\s*"
    r"msaa\s+(?P<msaa>\d+),\s*epoch\s+(?P<epoch>\d+)\)"
)

# [perf] 600-frame wall summary fields.
WALL_RE = re.compile(r"\[perf\]\s+\d+\s+frames,\s+(?P<wall>[0-9.]+)\s+ms/frame wall")
CPU_DRAWS_RE = re.compile(r"\bdraw\s+[0-9.]+\s+\((?P<draws>\d+)\s+draws\b")
GPU_PREFIX_RE = re.compile(r"\| gpu\s+(?P<gpu>[0-9.]+)\s+ms/frame\s*:\s*(?P<body>.*)$")
RESOLVE_COUNTS_RE = re.compile(
    r"resolve\s+[0-9.]+\s+\(\d+;\s*(?P<copies>\d+)\s+copies,\s*"
    r"(?P<handed>\d+)\s+handed,\s*\d+\s+noop,\s*\d+\s+dead,\s*\d+\s+refresh,\s*"
    r"(?P<twin>\d+)\s+twin"
)
REGRET_RE = re.compile(r"\[copies:[^\]]*\bregret\s+(?P<regret>\d+)")
BARRIER_RE = re.compile(r"\bbarrier\s+(?P<calls>[0-9.]+)/(?P<resources>[0-9.]+)")

# GPU pass timing pairs (matches both the [perf] GPU breakdown and [hitch-gpu] lists).
PASS_NAME_PATTERN = (
    r"(?:full|small)\s+[0-9A-Za-z+_.@-]+"
    r"|resolve-hw|resolve-depth|resolve|broadcast|taa|present|upload|shadow|other"
)
PASS_PAIR_RE = re.compile(
    rf"(?<![A-Za-z0-9_@+-])(?P<name>{PASS_NAME_PATTERN})\s+"
    r"(?P<ms>\d+\.\d+)(?:\s*\((?P<draws>\d+)\s+draws?\))?"
)
BRACKET_RE = re.compile(r"\[[^\]]*\]")

# [hitch-gpu] single-frame spikes.
HITCH_RE = re.compile(
    r"\[hitch-gpu\]\s+frame\s+(?P<frame>\d+)\s+took\s+(?P<total>[0-9.]+)\s+ms\s+"
    r"on the GPU\s+\(average\s+(?P<average>[0-9.]+)\):\s*(?P<passes>.*)$"
)

# Crash / signal indicators (explicitly not matching benign "no crash" / OOM warning text).
CRASH_LEVEL_RE = re.compile(r"^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}\s+[EF]\s+")
CRASH_MARKER_RE = re.compile(
    r"\b(?:SIGSEGV|SIGABRT|SIGBUS|SIGILL|SIGFPE|SIGTRAP)\b"
    r"|\bfatal signal\b|\bunhandled exception\b|\bassertion failed\b"
    r"|\bterminate called\b|\bsegmentation fault\b",
    re.IGNORECASE,
)


@dataclass
class LiveTarget:
    resolution: str
    scale: str
    label: str
    msaa: int
    epoch: int


@dataclass
class SessionInfo:
    renderer: str = "Unknown"
    backend: Optional[str] = None
    device: Optional[str] = None
    swapchain: Optional[str] = None
    bindless: Optional[int] = None
    swapchain_msaa: Optional[int] = None
    initial_render: Optional[str] = None
    live_targets: list[LiveTarget] = field(default_factory=list)
    crash_hits: list[str] = field(default_factory=list)
    first_ts: Optional[str] = None
    last_ts: Optional[str] = None


@dataclass
class PerfRow:
    timestamp: str
    date: str
    wall_ms: float
    gpu_ms: Optional[float]
    draws: Optional[int]
    passes: dict[str, float]
    copies: Optional[int]
    handed: Optional[int]
    twin: Optional[int]
    regret: Optional[int]
    barrier_calls: Optional[float]
    barrier_resources: Optional[float]

    @property
    def est_fps(self) -> Optional[float]:
        return 1000.0 / self.wall_ms if self.wall_ms > 0 else None


@dataclass
class HitchSpike:
    frame: int
    total_ms: float
    average_ms: float
    passes: list[tuple[str, float]]


@dataclass
class LogAnalysis:
    path: Path
    session: SessionInfo
    perf: list[PerfRow]
    hitches: list[HitchSpike]


def parse_pass_list(body: str) -> list[tuple[str, float]]:
    """Extract (pass name, milliseconds) pairs from a GPU timing breakdown."""
    cleaned = BRACKET_RE.sub(" ", body)
    out: list[tuple[str, float]] = []
    for match in PASS_PAIR_RE.finditer(cleaned):
        name = re.sub(r"\s+", " ", match.group("name").strip())
        out.append((name, float(match.group("ms"))))
    return out


def is_crash_line(line: str) -> bool:
    low = line.lower()
    if "prevent native-res oom crash" in low or "no crash in the game's log" in low:
        return False
    if CRASH_LEVEL_RE.match(line):
        return True
    return bool(CRASH_MARKER_RE.search(line))


def parse_perf_line(line: str) -> Optional[PerfRow]:
    wall_match = WALL_RE.search(line)
    if not wall_match:
        return None
    wall_ms = float(wall_match.group("wall"))

    ts_match = TS_TIME_RE.match(line)
    if ts_match:
        date, timestamp = ts_match.group(1), ts_match.group(2)
    else:
        date, timestamp = "", "?"

    draws_match = CPU_DRAWS_RE.search(line)
    draws = int(draws_match.group("draws")) if draws_match else None

    gpu_ms: Optional[float] = None
    passes: dict[str, float] = {}
    gpu_match = GPU_PREFIX_RE.search(line)
    if gpu_match:
        gpu_ms = float(gpu_match.group("gpu"))
        gpu_body = gpu_match.group("body")
        draw_sum = 0
        saw_pass_draws = False
        for match in PASS_PAIR_RE.finditer(BRACKET_RE.sub(" ", gpu_body)):
            name = re.sub(r"\s+", " ", match.group("name").strip())
            passes[name] = passes.get(name, 0.0) + float(match.group("ms"))
            if match.group("draws") is not None:
                draw_sum += int(match.group("draws"))
                saw_pass_draws = True
        if draws is None and saw_pass_draws:
            draws = draw_sum

    copies = handed = twin = regret = None
    resolve_match = RESOLVE_COUNTS_RE.search(line)
    if resolve_match:
        copies = int(resolve_match.group("copies"))
        handed = int(resolve_match.group("handed"))
        twin = int(resolve_match.group("twin"))
    regret_match = REGRET_RE.search(line)
    if regret_match:
        regret = int(regret_match.group("regret"))
    elif copies == 0:
        regret = 0

    barrier_match = BARRIER_RE.search(line)
    barrier_calls = float(barrier_match.group("calls")) if barrier_match else None
    barrier_resources = float(barrier_match.group("resources")) if barrier_match else None

    return PerfRow(
        timestamp=timestamp,
        date=date,
        wall_ms=wall_ms,
        gpu_ms=gpu_ms,
        draws=draws,
        passes=passes,
        copies=copies,
        handed=handed,
        twin=twin,
        regret=regret,
        barrier_calls=barrier_calls,
        barrier_resources=barrier_resources,
    )


def parse_hitch_line(line: str) -> Optional[HitchSpike]:
    match = HITCH_RE.search(line)
    if not match:
        return None
    return HitchSpike(
        frame=int(match.group("frame")),
        total_ms=float(match.group("total")),
        average_ms=float(match.group("average")),
        passes=parse_pass_list(match.group("passes")),
    )


def analyze_log(path: Path) -> LogAnalysis:
    text = path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()

    session = SessionInfo()
    perf_rows: list[PerfRow] = []
    hitches: list[HitchSpike] = []
    saw_native_started = False
    saw_xenos_explicit = False
    saw_xenos_marker = False

    for line in lines:
        ts_match = TS_FULL_RE.match(line)
        if ts_match:
            ts = ts_match.group(1)
            if session.first_ts is None:
                session.first_ts = ts
            session.last_ts = ts

        if "native Plume Vulkan renderer started" in line or "native Plume device ready" in line:
            saw_native_started = True
        if "using emulated Xenos Vulkan" in line or "renderer setting is 'xenos" in line:
            saw_xenos_explicit = True
        if "rexgpu-xenos-vulkan" in line or "Xenos draw resolution" in line:
            saw_xenos_marker = True

        device_match = DEVICE_READY_RE.search(line)
        if device_match:
            session.backend = device_match.group("backend").strip()
            session.device = device_match.group("device").strip()
            session.swapchain = device_match.group("swapchain")
            session.bindless = int(device_match.group("bindless"))
            session.swapchain_msaa = int(device_match.group("msaa"))

        initial_match = INITIAL_RENDER_RE.search(line)
        if initial_match and session.initial_render is None:
            session.initial_render = (
                f"{initial_match.group('res')} "
                f"({initial_match.group('label').strip()} {initial_match.group('scale')}x; "
                f"vsync {initial_match.group('vsync')}, cap {initial_match.group('cap')})"
            )

        live_match = LIVE_TARGET_RE.search(line)
        if live_match:
            session.live_targets.append(
                LiveTarget(
                    resolution=live_match.group("res"),
                    scale=live_match.group("scale"),
                    label=live_match.group("label").strip(),
                    msaa=int(live_match.group("msaa")),
                    epoch=int(live_match.group("epoch")),
                )
            )

        if is_crash_line(line):
            session.crash_hits.append(line.strip())

        if "[perf]" in line and "ms/frame wall" in line:
            row = parse_perf_line(line)
            if row is not None:
                perf_rows.append(row)

        if "[hitch-gpu]" in line and " took " in line:
            hitch = parse_hitch_line(line)
            if hitch is not None:
                hitches.append(hitch)

    if saw_xenos_explicit:
        session.renderer = "Xenos"
    elif saw_native_started:
        session.renderer = "Native Plume"
    elif saw_xenos_marker:
        session.renderer = "Xenos"
    else:
        session.renderer = "Unknown"

    return LogAnalysis(path=path, session=session, perf=perf_rows, hitches=hitches)


def resolve_log_path(arg: str) -> Path:
    path = Path(arg).expanduser()
    if path.exists():
        if path.is_dir():
            return find_newest_log(path)
        return path
    if not path.is_absolute():
        in_default = DEFAULT_LOG_DIR / path
        if in_default.exists():
            return in_default
    raise FileNotFoundError(f"log file not found: {arg}")


def find_newest_log(log_dir: Path = DEFAULT_LOG_DIR) -> Path:
    if not log_dir.is_dir():
        raise FileNotFoundError(f"log directory not found: {log_dir}")
    candidates = list(log_dir.glob(LOG_GLOB))
    if not candidates:
        candidates = list(log_dir.glob("*.log"))
    if not candidates:
        raise FileNotFoundError(f"no .log files found in {log_dir}")
    return max(candidates, key=lambda p: (p.stat().st_mtime, p.name))


def wrap_items(prefix: str, items: list[str], width: int = 110) -> str:
    if not items:
        return prefix + "none"
    lines: list[str] = []
    current = prefix
    continuation = " " * len(prefix)
    for index, item in enumerate(items):
        chunk = item if index == 0 else f", {item}"
        if len(current) + len(chunk) > width and current.strip() != prefix.strip():
            lines.append(current)
            current = continuation + item
        else:
            current += chunk
    lines.append(current)
    return "\n".join(lines)


def render_table(
    headers: list[str],
    rows: list[list[str]],
    right_align: list[bool],
) -> str:
    widths = [len(header) for header in headers]
    for row in rows:
        for index, cell in enumerate(row):
            widths[index] = max(widths[index], len(str(cell)))

    def format_row(cells: Iterable[str]) -> str:
        parts = []
        for index, cell in enumerate(cells):
            text = str(cell)
            parts.append(text.rjust(widths[index]) if right_align[index] else text.ljust(widths[index]))
        return "  ".join(parts).rstrip()

    lines = [format_row(headers), "  ".join("-" * width for width in widths)]
    lines.extend(format_row(row) for row in rows)
    return "\n".join(lines)


def fmt_opt(value: Optional[float], precision: int = 2) -> str:
    return "-" if value is None else f"{value:.{precision}f}"


def crash_summary(session: SessionInfo) -> str:
    if not session.crash_hits:
        return "none detected"
    first = re.sub(r"\s+", " ", session.crash_hits[0])
    if len(first) > 140:
        first = first[:137] + "..."
    extra = f" (+{len(session.crash_hits) - 1} more)" if len(session.crash_hits) > 1 else ""
    return f"{len(session.crash_hits)} hit(s): {first}{extra}"


def render_session(analysis: LogAnalysis) -> str:
    session = analysis.session
    lines = [f"Log: {analysis.path}"]
    if session.first_ts or session.last_ts:
        lines.append(f"Span: {session.first_ts or '?'} -> {session.last_ts or '?'}")
    lines.append(f"Renderer: {session.renderer}")
    lines.append(
        "Device: "
        f"{session.device or 'n/a'}"
        f" | Swapchain: {session.swapchain or 'n/a'}"
        f" | Bindless texture slots: {session.bindless if session.bindless is not None else 'n/a'}"
    )
    lines.append(f"Initial render: {session.initial_render or 'n/a'}")
    live_items = [
        f"e{target.epoch} {target.resolution}@{target.scale}x"
        + (f"/msaa{target.msaa}" if target.msaa != 1 else "")
        for target in session.live_targets
    ]
    lines.append(wrap_items(f"Live targets ({len(session.live_targets)}): ", live_items))
    lines.append(f"Crash/signal: {crash_summary(session)}")
    return "\n".join(lines)


def render_perf(analysis: LogAnalysis) -> str:
    rows = analysis.perf
    if not rows:
        return "600-Frame [perf] Summary\nNo 600-frame [perf] wall summary lines found."

    def pass_text(row: PerfRow, name: str) -> str:
        value = row.passes.get(name)
        return "-" if value is None else f"{value:.2f}"

    def copies_text(row: PerfRow) -> str:
        if None in (row.copies, row.handed, row.twin, row.regret):
            return "-"
        return f"{row.copies}/{row.handed}/{row.twin}/{row.regret}"

    def barrier_text(row: PerfRow) -> str:
        if row.barrier_calls is None or row.barrier_resources is None:
            return "-"
        return f"{row.barrier_calls:.1f}/{row.barrier_resources:.1f}"

    headers = [
        "Time",
        "Wall ms",
        "Est FPS",
        "GPU ms",
        "Draws",
        "full 16f+z@1x",
        "resolve",
        "small 16f",
        "full 8@1x",
        "other",
        "present",
        "Cop/Hnd/Twin/Rgt",
        "Barrier",
    ]
    right_align = [False] + [True] * (len(headers) - 1)
    table_rows: list[list[str]] = []
    for row in rows:
        table_rows.append(
            [
                row.timestamp,
                f"{row.wall_ms:.2f}",
                fmt_opt(row.est_fps, 1),
                fmt_opt(row.gpu_ms, 2),
                str(row.draws) if row.draws is not None else "-",
                pass_text(row, "full 16f+z@1x"),
                pass_text(row, "resolve"),
                pass_text(row, "small 16f"),
                pass_text(row, "full 8@1x"),
                pass_text(row, "other"),
                pass_text(row, "present"),
                copies_text(row),
                barrier_text(row),
            ]
        )

    lines = [
        f"600-Frame [perf] Summary ({len(rows)} windows)",
        render_table(headers, table_rows, right_align),
        "Columns: times in ms/frame; Est FPS = 1000 / wall ms; "
        "Cop/Hnd/Twin/Rgt = copies/handed/twin/regret per frame; "
        "Barrier = calls/resources per frame.",
    ]
    return "\n".join(lines)


def render_hitches(analysis: LogAnalysis, top: int = 10) -> str:
    spikes = sorted(analysis.hitches, key=lambda spike: (-spike.total_ms, spike.frame))[:top]
    if not spikes:
        return "Worst [hitch-gpu] Spikes\nNo [hitch-gpu] spikes found."

    table_rows: list[list[str]] = []
    for rank, spike in enumerate(spikes, 1):
        top_passes = ", ".join(f"{name} {ms:.2f}" for name, ms in spike.passes[:3]) or "-"
        table_rows.append(
            [
                str(rank),
                str(spike.frame),
                f"{spike.total_ms:.2f}",
                f"{spike.average_ms:.2f}",
                top_passes,
            ]
        )
    headers = ["Rank", "Frame", "GPU ms", "Avg ms", "Top 3 passes (ms)"]
    right_align = [True, True, True, True, False]
    return "\n".join(
        [
            f"Worst [hitch-gpu] Spikes (top {len(spikes)} of {len(analysis.hitches)})",
            render_table(headers, table_rows, right_align),
        ]
    )


def render_analysis(analysis: LogAnalysis) -> str:
    return "\n\n".join(
        [
            render_session(analysis),
            render_perf(analysis),
            render_hitches(analysis),
        ]
    )


def select_gameplay_rows(rows: list[PerfRow], min_draws: int) -> tuple[list[PerfRow], bool]:
    selected = [row for row in rows if row.draws is not None and row.draws >= min_draws]
    if selected:
        return selected, True
    return rows, False


def average_of(values: Iterable[Optional[float]]) -> Optional[float]:
    present = [float(value) for value in values if value is not None]
    if not present:
        return None
    return statistics.fmean(present)


def avg_wall(rows: list[PerfRow]) -> Optional[float]:
    return average_of(row.wall_ms for row in rows)


def avg_fps(rows: list[PerfRow]) -> Optional[float]:
    wall = avg_wall(rows)
    return 1000.0 / wall if wall and wall > 0 else None


def avg_gpu(rows: list[PerfRow]) -> Optional[float]:
    return average_of(row.gpu_ms for row in rows)


def avg_draws(rows: list[PerfRow]) -> Optional[float]:
    return average_of(row.draws for row in rows)


def avg_pass(rows: list[PerfRow], name: str) -> Optional[float]:
    if not any(name in row.passes for row in rows):
        return None
    return statistics.fmean(row.passes.get(name, 0.0) for row in rows)


def avg_attr(rows: list[PerfRow], attr: str) -> Optional[float]:
    return average_of(getattr(row, attr) for row in rows)


def compare_metrics() -> list[tuple[str, Callable[[list[PerfRow]], Optional[float]], int]]:
    return [
        ("Wall ms/frame", avg_wall, 2),
        ("Estimated FPS", avg_fps, 1),
        ("GPU ms/frame", avg_gpu, 2),
        ("Draws/frame", avg_draws, 1),
        ("full 16f+z@1x (ms)", lambda rows: avg_pass(rows, "full 16f+z@1x"), 2),
        ("resolve (ms)", lambda rows: avg_pass(rows, "resolve"), 2),
        ("small 16f (ms)", lambda rows: avg_pass(rows, "small 16f"), 2),
        ("full 8@1x (ms)", lambda rows: avg_pass(rows, "full 8@1x"), 2),
        ("other (ms)", lambda rows: avg_pass(rows, "other"), 2),
        ("present (ms)", lambda rows: avg_pass(rows, "present"), 2),
        ("Copies/frame", lambda rows: avg_attr(rows, "copies"), 2),
        ("Handed/frame", lambda rows: avg_attr(rows, "handed"), 2),
        ("Twin/frame", lambda rows: avg_attr(rows, "twin"), 2),
        ("Regret/frame", lambda rows: avg_attr(rows, "regret"), 2),
        ("Barrier calls/frame", lambda rows: average_of(r.barrier_calls for r in rows), 2),
        ("Barrier resources/frame", lambda rows: average_of(r.barrier_resources for r in rows), 2),
    ]


def signed(value: float, precision: int) -> str:
    if abs(value) < 0.5 * 10 ** (-precision):
        value = 0.0
    return f"{value:+.{precision}f}"


def render_compare(
    old: LogAnalysis,
    new: LogAnalysis,
    min_draws: int = 100,
) -> str:
    old_rows, old_filtered = select_gameplay_rows(old.perf, min_draws)
    new_rows, new_filtered = select_gameplay_rows(new.perf, min_draws)
    if not old_rows or not new_rows:
        return "No 600-frame [perf] rows available for comparison."

    filter_text = (
        f"draws/frame >= {min_draws}"
        if old_filtered and new_filtered
        else f"draws/frame >= {min_draws} where available (fallback to all windows for low-draw logs)"
    )
    lines = [
        f"Before/After Compare: {old.path.name} -> {new.path.name}",
        f"Filter: {filter_text}",
        (
            f"Old: {old.path} | {old.session.renderer} | {old.session.device or 'n/a'} | "
            f"bindless {old.session.bindless if old.session.bindless is not None else 'n/a'} | "
            f"windows {len(old_rows)}/{len(old.perf)}"
        ),
        (
            f"New: {new.path} | {new.session.renderer} | {new.session.device or 'n/a'} | "
            f"bindless {new.session.bindless if new.session.bindless is not None else 'n/a'} | "
            f"windows {len(new_rows)}/{len(new.perf)}"
        ),
        "",
    ]

    headers = ["Metric", "Old", "New", "Delta", "Delta %"]
    right_align = [False, True, True, True, True]
    table_rows: list[list[str]] = []
    for label, fn, precision in compare_metrics():
        old_value = fn(old_rows)
        new_value = fn(new_rows)
        old_text = fmt_opt(old_value, precision)
        new_text = fmt_opt(new_value, precision)
        if old_value is None or new_value is None:
            delta_text = "-"
            pct_text = "-"
        else:
            delta = new_value - old_value
            delta_text = signed(delta, precision)
            if abs(old_value) > 1e-12:
                pct_text = f"{delta / old_value * 100.0:+.1f}%"
            else:
                pct_text = "-"
        table_rows.append([label, old_text, new_text, delta_text, pct_text])

    lines.append(render_table(headers, table_rows, right_align))
    lines.append("")
    lines.append("Delta = New - Old; negative ms/copy/regret deltas are faster/lighter.")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Self-test


def _make_perf_line(
    ts: str,
    wall_ms: float,
    draws: int,
    gpu_ms: float,
    passes: dict[str, float],
    copies: int,
    handed: int,
    twin: int,
    regret: int,
    barrier_calls: float,
    barrier_res: float,
) -> str:
    pass_text = " ".join(f"{name} {value:.2f} ({draws} draws)" for name, value in passes.items())
    copy_bracket = (
        f" [copies: depth 3 partial 0 mirror 0 meta 0 regret {regret} other 0]"
        if copies > 0 or regret > 0
        else ""
    )
    return (
        f"{ts}.000 I gpu        t1 [perf] 600 frames, {wall_ms:.2f} ms/frame wall "
        f"(p50 16.00 p95 20.00 p99 25.00 max 40.00) | cpu ms/frame: capture 0.10 wait 1.00 "
        f"idle 0.00 draw 1.00 ({draws} draws, 0 noop; setup 0.10 tgt 0.02 psolk 0.00 "
        f"(0 memo, 0 hot) streams 0.05 [vtxcopy 0.00] const 0.10 [float 0.02 bind 0.08, "
        f"10 file hits, 0 mask-fast, 0 mask-miss] rec 0.05 [state 0.02 vbind 0.01]; "
        f"idx 0.01 outside) resolve 0.05 (1; {copies} copies, {handed} handed, 0 noop, "
        f"0 dead, 0 refresh, {twin} twin, 0.0 alias deferred, 0.00 alias copied; "
        f"mirror 0.01 fb 0.00 bind 0.00 alias 0.00 msaa 0.00) upload 0.02 (10) "
        f"link 0.00 (0) pso 0.00 (0) | guest d3d 0.05 (10 calls) winmiss 0 (@0x0) | "
        f"idxcache hit 10 miss 0 evict 0 vtxcache hit 10 miss 0 vram 10/0 | "
        f"hostbind/f vb 1.0/2.0 (1s 2.0) ib 1.0/2.0 fb reuse 2.0 tgtmemo 1.0 "
        f"(miss g0 w0 s0) sorted 0/0 tex hit 1.0/2.0 pso/vp/sc/st 1.0 (hit 1.0)/1.0/1.0/0.0 "
        f"barrier {barrier_calls:.1f}/{barrier_res:.1f} | present acquire 0.10 blit 0.80 "
        f"submit 0.50 fence 0.02 house 0.05 pace 1.00 | KB/frame vtx 1 idx 1 const 1 | "
        f"gpu {gpu_ms:.2f} ms/frame: {pass_text}{copy_bracket}"
    )


def _make_log_text(header_lines: list[str], perf_lines: list[str], hitch_lines: list[str]) -> str:
    return "\n".join(header_lines + perf_lines + hitch_lines) + "\n"


def run_self_test() -> int:
    try:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)

            common_header = [
                "2026-12-19 10:00:00.000 I core       t1 wos: boot 100 ms  native Plume device ready",
                "2026-12-19 10:00:00.010 I gpu        t1 [gpu] Vulkan on Test GPU ready: "
                "swapchain 1920x1080, 12288 bindless texture slots, msaa 1x on the full-frame "
                "surfaces (bc=0 astc=0 etc2=1)",
                "2026-12-19 10:00:00.020 I gpu        t1 [gpu] internal render 2400x1080 "
                "(native = 1.500x the guest's 1280x720), fitted to the window at present; "
                "vsync off, fps cap 60",
                "2026-12-19 10:00:00.030 I gpu        t1 [gpu] live targets: internal render "
                "1600x720 (scale 1.000x = native, msaa 1, epoch 1)",
                "2026-12-19 10:00:00.040 I gpu        t1 [gpu] live targets: internal render "
                "2400x1080 (scale 1.500x = native, msaa 1, epoch 2)",
            ]
            common_passes = {
                "full 16f+z@1x": 10.0,
                "resolve": 2.0,
                "small 16f": 1.0,
                "full 8@1x": 0.5,
                "other": 1.0,
                "present": 1.5,
            }
            menu_perf = _make_perf_line(
                "2026-12-19 10:00:10", 16.0, 20, 6.0, common_passes, 0, 1, 0, 0, 2.0, 2.0
            )
            old_perf_1 = _make_perf_line(
                "2026-12-19 10:00:20", 26.0, 1500, 25.0, common_passes, 28, 11, 11, 25, 2.2, 2.4
            )
            old_perf_2 = _make_perf_line(
                "2026-12-19 10:00:30", 30.0, 1800, 27.0, common_passes, 28, 11, 11, 25, 2.2, 2.4
            )
            old_hitch_1 = (
                "2026-12-19 10:00:25.000 W gpu t1 [hitch-gpu] frame 100 took 50.00 ms on the GPU "
                "(average 10.00): full 16f+z@1x 30.00 resolve 8.00 other 6.00 present 4.00 upload 2.00"
            )
            old_hitch_2 = (
                "2026-12-19 10:00:26.000 W gpu t1 [hitch-gpu] frame 90 took 80.00 ms on the GPU "
                "(average 12.00): full 16f+z@1x 55.00 resolve 10.00 small 16f 5.00 present 4.00"
            )
            old_log = tmp_dir / "old.log"
            old_log.write_text(
                _make_log_text(
                    common_header,
                    [menu_perf, old_perf_1, old_perf_2],
                    [old_hitch_1, old_hitch_2],
                ),
                encoding="utf-8",
            )

            new_perf_1 = _make_perf_line(
                "2026-12-20 11:00:20", 20.0, 1600, 18.0, common_passes, 0, 40, 0, 0, 2.0, 2.2
            )
            new_perf_2 = _make_perf_line(
                "2026-12-20 11:00:30", 22.0, 1700, 20.0, common_passes, 0, 40, 0, 0, 2.0, 2.2
            )
            new_log = tmp_dir / "new.log"
            new_log.write_text(
                _make_log_text(common_header, [menu_perf, new_perf_1, new_perf_2], []),
                encoding="utf-8",
            )

            old_analysis = analyze_log(old_log)
            assert old_analysis.session.renderer == "Native Plume"
            assert old_analysis.session.bindless == 12288
            assert old_analysis.session.swapchain == "1920x1080"
            assert old_analysis.session.device == "Test GPU"
            assert "2400x1080" in (old_analysis.session.initial_render or "")
            assert "1.500x" in (old_analysis.session.initial_render or "")
            assert len(old_analysis.session.live_targets) == 2
            assert old_analysis.session.live_targets[-1].epoch == 2
            assert old_analysis.session.crash_hits == []
            assert len(old_analysis.perf) == 3

            gameplay, filtered = select_gameplay_rows(old_analysis.perf, 100)
            assert filtered and len(gameplay) == 2
            assert avg_wall(gameplay) == 28.0
            assert avg_gpu(gameplay) == 26.0
            row = old_analysis.perf[1]
            assert row.passes["full 16f+z@1x"] == 10.0
            assert row.copies == 28 and row.handed == 11 and row.twin == 11 and row.regret == 25
            assert row.barrier_calls == 2.2 and row.barrier_resources == 2.4
            assert row.est_fps is not None and abs(row.est_fps - 1000.0 / 26.0) < 1e-9

            assert len(old_analysis.hitches) == 2
            hitch_table = render_hitches(old_analysis)
            assert "frame 90" not in hitch_table  # table shows frame numbers only in column
            assert "80.00" in hitch_table and "55.00" in hitch_table
            assert hitch_table.index("80.00") < hitch_table.index("50.00")
            top = sorted(old_analysis.hitches, key=lambda s: -s.total_ms)[0]
            assert top.frame == 90
            assert top.passes[0] == ("full 16f+z@1x", 55.0)
            assert [name for name, _ in top.passes[:3]] == ["full 16f+z@1x", "resolve", "small 16f"]

            new_analysis = analyze_log(new_log)
            gameplay_new, _ = select_gameplay_rows(new_analysis.perf, 100)
            assert avg_wall(gameplay_new) == 21.0
            compare_text = render_compare(old_analysis, new_analysis, min_draws=100)
            assert "windows 2/3" in compare_text
            assert "-7.00" in compare_text
            assert "-25.0%" in compare_text
            assert "28.00" in compare_text and "0.00" in compare_text
            assert "Old:" in compare_text and "New:" in compare_text

            # Single-log rendering must include the header, perf columns, and hitch table.
            rendered = render_analysis(old_analysis)
            for needle in (
                "Renderer: Native Plume",
                "Bindless texture slots: 12288",
                "Live targets (2):",
                "Crash/signal: none detected",
                "600-Frame [perf] Summary (3 windows)",
                "Cop/Hnd/Twin/Rgt",
                "full 16f+z@1x",
                "Worst [hitch-gpu] Spikes",
            ):
                assert needle in rendered, f"missing {needle!r}"

            # Xenos detection, n/a handling, and crash/signal detection.
            xenos_text = "\n".join(
                [
                    "2026-12-17 15:13:16.178 I core t2 module 'rexgpu-xenos-vulkan' loaded from libx.so",
                    "2026-12-17 15:13:16.812 W gpu t2 Clamping Xenos draw resolution scale from 3x3 "
                    "to 1x1 to prevent native-res OOM crash",
                    "2026-12-17 15:13:20.000 I core t2 received SIGSEGV at 0xdeadbeef",
                ]
            )
            xenos_log = tmp_dir / "xenos_crash.log"
            xenos_log.write_text(xenos_text + "\n", encoding="utf-8")
            xenos_analysis = analyze_log(xenos_log)
            assert xenos_analysis.session.renderer == "Xenos"
            assert xenos_analysis.session.bindless is None
            assert xenos_analysis.session.initial_render is None
            assert len(xenos_analysis.session.crash_hits) == 1
            assert "SIGSEGV" in crash_summary(xenos_analysis.session)
            xenos_render = render_analysis(xenos_analysis)
            assert "Renderer: Xenos" in xenos_render
            assert "Bindless texture slots: n/a" in xenos_render
            assert "No 600-frame [perf] wall summary lines found." in xenos_render
            assert "No [hitch-gpu] spikes found." in xenos_render

        print(
            "Self-test passed: header/live targets, [perf] parsing, pass/barrier/copy fields, "
            "hitch ranking, compare deltas, Xenos fallback, crash/signal detection."
        )
        return 0
    except Exception as exc:  # noqa: BLE001 - self-test should report any failure
        print(f"Self-test FAILED: {exc}", file=sys.stderr)
        return 1


# ---------------------------------------------------------------------------
# CLI


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Analyze Spider-Man: Web of Shadows Android logs (standard library only)."
    )
    parser.add_argument(
        "log",
        nargs="?",
        help="Log file or directory (default: newest .log in /storage/emulated/0/WOB/LOGS)",
    )
    parser.add_argument(
        "--compare",
        nargs=2,
        metavar=("OLD_LOG", "NEW_LOG"),
        help="Compare steady-state gameplay averages between two builds",
    )
    parser.add_argument(
        "--min-draws",
        type=int,
        default=100,
        help="Minimum draws/frame for gameplay rows in --compare (default: 100)",
    )
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Run synthetic parser/output self-test and exit",
    )
    return parser


def main(argv: Optional[list[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    if args.self_test:
        return run_self_test()

    if args.compare:
        if args.log:
            parser.error("a positional log path cannot be combined with --compare")
        try:
            old_path = resolve_log_path(args.compare[0])
            new_path = resolve_log_path(args.compare[1])
        except FileNotFoundError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2
        old_analysis = analyze_log(old_path)
        new_analysis = analyze_log(new_path)
        if not old_analysis.perf or not new_analysis.perf:
            missing = old_path if not old_analysis.perf else new_path
            print(
                f"error: no 600-frame [perf] rows found in {missing}",
                file=sys.stderr,
            )
            return 2
        print(render_compare(old_analysis, new_analysis, min_draws=args.min_draws))
        return 0

    try:
        log_path = resolve_log_path(args.log) if args.log else find_newest_log()
    except FileNotFoundError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    analysis = analyze_log(log_path)
    print(render_analysis(analysis))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
