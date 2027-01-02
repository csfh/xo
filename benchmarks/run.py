#!/usr/bin/env python3
"""
Benchmark harness comparing Axon against C (GCC/Clang), Rust, Go, Bun, Node, and Python.

Builds compiled targets into build/benchmarks/, verifies byte-for-byte stdout parity
across every implementation, and measures wall-clock execution time via hyperfine
(--shell=none) or a built-in monotonic timer fallback.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, replace
import json
import math
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from typing import Callable


REPO_ROOT = Path(__file__).resolve().parent.parent
BENCH_ROOT = Path(__file__).resolve().parent
DEFAULT_BUILD_DIR = REPO_ROOT / "build" / "benchmarks"
DEFAULT_AXON_BIN = REPO_ROOT / "build" / "xo"


@dataclass(frozen=True)
class ImplSpec:
    id: str
    label: str
    ext: str
    tool: str
    compiled: bool
    version_cmd: tuple[str, ...]
    build_cmd: Callable[[Path, Path, Path], list[str]] | None
    run_cmd: Callable[[Path, Path, Path], list[str]]


def _axon_build_cmd(src: Path, out: Path, axon_bin: Path) -> list[str]:
    return [str(axon_bin), "build", "--no-cache", "-o", str(out), str(src)]


def _axon_run_cmd(src: Path, _out: Path, axon_bin: Path) -> list[str]:
    return [str(axon_bin), "run", str(src)]


def _c_build_cmd(cc: str, opt: str) -> Callable[[Path, Path, Path], list[str]]:
    def _build(src: Path, out: Path, _axon_bin: Path) -> list[str]:
        return [cc, opt, "-std=c23", "-Wall", "-Wextra", "-Werror", "-o", str(out), str(src)]

    return _build


def _rust_build_cmd(src: Path, out: Path, _axon_bin: Path) -> list[str]:
    return ["rustc", "-O", "-o", str(out), str(src)]


def _go_build_cmd(src: Path, out: Path, _axon_bin: Path) -> list[str]:
    return ["go", "build", "-o", str(out), str(src)]


def _bin_run_cmd(_src: Path, out: Path, _axon_bin: Path) -> list[str]:
    return [str(out)]


def _interp_run_cmd(*prefix: str) -> Callable[[Path, Path, Path], list[str]]:
    def _run(src: Path, _out: Path, _axon_bin: Path) -> list[str]:
        return [*prefix, str(src)]

    return _run


DEFAULT_IMPLS: tuple[ImplSpec, ...] = (
    ImplSpec(
        id="axon-aot",
        label="Axon (AOT -O2)",
        ext=".xo",
        tool="axon",
        compiled=True,
        version_cmd=("version",),
        build_cmd=_axon_build_cmd,
        run_cmd=_bin_run_cmd,
    ),
    ImplSpec(
        id="axon-run",
        label="Axon (JIT warm)",
        ext=".xo",
        tool="axon",
        compiled=False,
        version_cmd=("version",),
        build_cmd=None,
        run_cmd=_axon_run_cmd,
    ),
    ImplSpec(
        id="clang-o2",
        label="C (clang -O2)",
        ext=".c",
        tool="clang",
        compiled=True,
        version_cmd=("clang", "--version"),
        build_cmd=_c_build_cmd("clang", "-O2"),
        run_cmd=_bin_run_cmd,
    ),
    ImplSpec(
        id="clang-o3",
        label="C (clang -O3)",
        ext=".c",
        tool="clang",
        compiled=True,
        version_cmd=("clang", "--version"),
        build_cmd=_c_build_cmd("clang", "-O3"),
        run_cmd=_bin_run_cmd,
    ),
    ImplSpec(
        id="gcc-o2",
        label="C (gcc -O2)",
        ext=".c",
        tool="gcc",
        compiled=True,
        version_cmd=("gcc", "--version"),
        build_cmd=_c_build_cmd("gcc", "-O2"),
        run_cmd=_bin_run_cmd,
    ),
    ImplSpec(
        id="gcc-o3",
        label="C (gcc -O3)",
        ext=".c",
        tool="gcc",
        compiled=True,
        version_cmd=("gcc", "--version"),
        build_cmd=_c_build_cmd("gcc", "-O3"),
        run_cmd=_bin_run_cmd,
    ),
    ImplSpec(
        id="rust",
        label="Rust (rustc -O)",
        ext=".rs",
        tool="rustc",
        compiled=True,
        version_cmd=("rustc", "--version"),
        build_cmd=_rust_build_cmd,
        run_cmd=_bin_run_cmd,
    ),
    ImplSpec(
        id="go",
        label="Go (go build)",
        ext=".go",
        tool="go",
        compiled=True,
        version_cmd=("go", "version"),
        build_cmd=_go_build_cmd,
        run_cmd=_bin_run_cmd,
    ),
    ImplSpec(
        id="bun",
        label="JS (bun)",
        ext=".js",
        tool="bun",
        compiled=False,
        version_cmd=("bun", "--version"),
        build_cmd=None,
        run_cmd=_interp_run_cmd("bun", "run"),
    ),
    ImplSpec(
        id="node",
        label="JS (node)",
        ext=".js",
        tool="node",
        compiled=False,
        version_cmd=("node", "--version"),
        build_cmd=None,
        run_cmd=_interp_run_cmd("node"),
    ),
    ImplSpec(
        id="python",
        label="Python (python3)",
        ext=".py",
        tool="python3",
        compiled=False,
        version_cmd=("python3", "--version"),
        build_cmd=None,
        run_cmd=_interp_run_cmd("python3"),
    ),
)

def c_compiler_family(cc: str) -> str | None:
    """"clang" or "gcc" for what compiler `cc` is, or None for another one."""
    try:
        proc = subprocess.run(
            [cc, "-dM", "-E", "-x", "c", os.devnull], capture_output=True, text=True, check=True
        )
    except (OSError, subprocess.SubprocessError):
        return None
    macros = {line.split()[1] for line in proc.stdout.splitlines() if len(line.split()) > 1}
    if "__clang__" in macros:
        return "clang"
    return "gcc" if "__GNUC__" in macros else None


def with_c_compiler(impls: tuple[ImplSpec, ...], cc: str) -> tuple[ImplSpec, ...]:
    """The implementations, with `cc` in place of the plain `clang` or `gcc` that it is one of."""
    family = c_compiler_family(cc) if cc else None
    return tuple(
        replace(
            spec,
            tool=cc,
            version_cmd=(cc, "--version"),
            build_cmd=_c_build_cmd(cc, "-" + spec.id.split("-")[1].upper()),
        )
        if spec.tool == family
        else spec
        for spec in impls
    )


IMPLS = with_c_compiler(DEFAULT_IMPLS, os.environ.get("CC", ""))
IMPL_BY_ID: dict[str, ImplSpec] = {spec.id: spec for spec in IMPLS}


@dataclass
class BuildArtifact:
    spec: ImplSpec
    src: Path
    bin_path: Path | None
    run_cmd: list[str]
    compile_s: float | None
    binary_bytes: int | None
    stdout: str


@dataclass
class TimingResult:
    median_s: float
    mean_s: float
    stddev_s: float
    min_s: float
    max_s: float
    runs: int
    peak_rss_bytes: int | None = None
    instructions: int | None = None
    cpu_cycles: int | None = None
    branch_misses: int | None = None


def discover_benchmarks() -> list[str]:
    names: list[str] = []
    for entry in sorted(BENCH_ROOT.iterdir()):
        if entry.is_dir() and (entry / f"{entry.name}.xo").is_file():
            names.append(entry.name)
    return names


def parse_csv_arg(values: list[str] | None) -> list[str]:
    if not values:
        return []
    out: list[str] = []
    for item in values:
        for part in item.split(","):
            stripped = part.strip()
            if stripped and stripped not in out:
                out.append(stripped)
    return out


def tool_available(spec: ImplSpec, axon_bin: Path) -> bool:
    if spec.tool == "axon":
        return axon_bin.is_file() and os.access(axon_bin, os.X_OK)
    return shutil.which(spec.tool) is not None


def get_tool_version(spec: ImplSpec, axon_bin: Path) -> str:
    cmd = [str(axon_bin), *spec.version_cmd] if spec.tool == "axon" else list(spec.version_cmd)
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, check=True)
        first = (proc.stdout or proc.stderr).strip().splitlines()
        return first[0].strip() if first else "unknown"
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def get_cpu_model() -> str:
    cpuinfo = Path("/proc/cpuinfo")
    if cpuinfo.is_file():
        for line in cpuinfo.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.lower().startswith("model name"):
                parts = line.split(":", 1)
                if len(parts) == 2:
                    return parts[1].strip()
    return platform.processor() or platform.machine()


def run_env(cache_dir: Path) -> dict[str, str]:
    env = os.environ.copy()
    env["AXON_CACHE_DIR"] = str(cache_dir)
    return env


def build_and_verify(
    bench: str,
    specs: list[ImplSpec],
    axon_bin: Path,
    build_dir: Path,
    cache_dir: Path,
) -> list[BuildArtifact]:
    bench_dir = BENCH_ROOT / bench
    out_dir = build_dir / bench
    out_dir.mkdir(parents=True, exist_ok=True)
    env = run_env(cache_dir)

    artifacts: list[BuildArtifact] = []
    expected_stdout: str | None = None
    expected_from: str | None = None

    for spec in specs:
        src = bench_dir / f"{bench}{spec.ext}"
        if not src.is_file():
            raise RuntimeError(f"missing source file for {bench}/{spec.id}: {src}")

        bin_path: Path | None = None
        compile_s: float | None = None
        binary_bytes: int | None = None

        if spec.compiled and spec.build_cmd is not None:
            bin_path = out_dir / f"{bench}_{spec.id}"
            cmd = spec.build_cmd(src, bin_path, axon_bin)
            t0 = time.perf_counter_ns()
            proc = subprocess.run(cmd, capture_output=True, text=True, env=env)
            compile_s = (time.perf_counter_ns() - t0) / 1e9
            if proc.returncode != 0:
                detail = (proc.stderr or proc.stdout).strip()
                raise RuntimeError(
                    f"build failed for {bench}/{spec.id} ({' '.join(cmd)}):\n{detail}"
                )
            binary_bytes = bin_path.stat().st_size

        run_cmd = spec.run_cmd(src, bin_path or src, axon_bin)
        # Execute once for parity verification (also warms the axon-run cache).
        proc = subprocess.run(run_cmd, capture_output=True, text=True, env=env)
        if proc.returncode != 0:
            detail = (proc.stderr or proc.stdout).strip()
            raise RuntimeError(
                f"execution failed for {bench}/{spec.id} (exit {proc.returncode}):\n{detail}"
            )

        actual_stdout = proc.stdout
        if expected_stdout is None:
            expected_stdout = actual_stdout
            expected_from = spec.id
        elif actual_stdout != expected_stdout:
            raise RuntimeError(
                f"stdout mismatch for {bench}/{spec.id} vs {expected_from}:\n"
                f"  expected ({expected_from}): {expected_stdout!r}\n"
                f"  actual   ({spec.id}): {actual_stdout!r}"
            )

        artifacts.append(
            BuildArtifact(
                spec=spec,
                src=src,
                bin_path=bin_path,
                run_cmd=run_cmd,
                compile_s=compile_s,
                binary_bytes=binary_bytes,
                stdout=actual_stdout.strip(),
            )
        )

    return artifacts


def parse_hyperfine_json(data: dict[str, object]) -> TimingResult:
    results = data["results"]
    if not isinstance(results, list) or not results:
        raise RuntimeError("hyperfine JSON contained no results")
    r = results[0]
    if not isinstance(r, dict):
        raise RuntimeError("hyperfine JSON result entry is not an object")

    # Hyperfine 2.x schema (`schema_version >= 2` with `summary.time_wall_clock`).
    summary = r.get("summary")
    if isinstance(summary, dict) and isinstance(summary.get("time_wall_clock"), dict):
        wall = summary["time_wall_clock"]
        rss_entry = summary.get("memory_peak_resident")
        ins_entry = summary.get("instructions")
        cyc_entry = summary.get("cpu_cycles")
        bm_entry = summary.get("branch_misses")
        return TimingResult(
            median_s=float(wall["median"]),
            mean_s=float(wall["mean"]),
            stddev_s=float(wall["stddev"]) if wall.get("stddev") is not None else 0.0,
            min_s=float(wall["min"]),
            max_s=float(wall["max"]),
            runs=int(wall["count"]),
            peak_rss_bytes=int(round(float(rss_entry["median"])))
            if isinstance(rss_entry, dict) and rss_entry.get("median") is not None
            else None,
            instructions=int(round(float(ins_entry["median"])))
            if isinstance(ins_entry, dict) and ins_entry.get("median") is not None
            else None,
            cpu_cycles=int(round(float(cyc_entry["median"])))
            if isinstance(cyc_entry, dict) and cyc_entry.get("median") is not None
            else None,
            branch_misses=int(round(float(bm_entry["median"])))
            if isinstance(bm_entry, dict) and bm_entry.get("median") is not None
            else None,
        )

    # Hyperfine 1.x schema (`median`, `mean`, `stddev`, `min`, `max`, `times`).
    times = r.get("times")
    if not isinstance(times, list):
        raise RuntimeError("unrecognized hyperfine JSON schema")
    return TimingResult(
        median_s=float(r["median"]),
        mean_s=float(r["mean"]),
        stddev_s=float(r["stddev"]) if r.get("stddev") is not None else 0.0,
        min_s=float(r["min"]),
        max_s=float(r["max"]),
        runs=len(times),
    )


def measure_with_hyperfine(
    cmd: list[str],
    warmup: int,
    runs: int | None,
    min_runs: int,
    max_runs: int,
    env: dict[str, str],
) -> TimingResult:
    with tempfile.NamedTemporaryFile(suffix=".json", delete=False) as tmp:
        json_path = Path(tmp.name)
    try:
        hf_cmd = [
            "hyperfine",
            "--shell=none",
            "--style=none",
            f"--warmup={warmup}",
            f"--export-json={json_path}",
        ]
        if runs is not None:
            hf_cmd.append(f"--runs={runs}")
        else:
            hf_cmd.append(f"--min-runs={min_runs}")
            hf_cmd.append(f"--max-runs={max_runs}")
        hf_cmd.append(subprocess.list2cmdline(cmd) if os.name == "nt" else _join_hyperfine_cmd(cmd))

        proc = subprocess.run(hf_cmd, capture_output=True, text=True, env=env)
        if proc.returncode != 0:
            detail = (proc.stderr or proc.stdout).strip()
            raise RuntimeError(f"hyperfine failed for {cmd}: {detail}")

        data = json.loads(json_path.read_text(encoding="utf-8"))
        return parse_hyperfine_json(data)
    finally:
        json_path.unlink(missing_ok=True)


def _join_hyperfine_cmd(cmd: list[str]) -> str:
    # Under --shell=none, hyperfine splits command strings with shell-words rules.
    parts: list[str] = []
    for arg in cmd:
        if any(ch in arg for ch in (" ", "\t", '"', "'", "\\")):
            escaped = arg.replace("\\", "\\\\").replace('"', '\\"')
            parts.append(f'"{escaped}"')
        else:
            parts.append(arg)
    return " ".join(parts)


def measure_with_python(
    cmd: list[str],
    warmup: int,
    runs: int,
    env: dict[str, str],
) -> TimingResult:
    for _ in range(warmup):
        subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True, env=env)
    samples: list[float] = []
    for _ in range(runs):
        t0 = time.perf_counter_ns()
        subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True, env=env)
        samples.append((time.perf_counter_ns() - t0) / 1e9)
    return TimingResult(
        median_s=statistics.median(samples),
        mean_s=statistics.mean(samples),
        stddev_s=statistics.stdev(samples) if len(samples) > 1 else 0.0,
        min_s=min(samples),
        max_s=max(samples),
        runs=len(samples),
    )


def fmt_ms(seconds: float) -> str:
    ms = seconds * 1000.0
    if ms >= 1000.0:
        return f"{ms:,.1f} ms"
    if ms >= 100.0:
        return f"{ms:.1f} ms"
    return f"{ms:.2f} ms"


def fmt_ratio(value: float, baseline: float | None) -> str:
    if baseline is None or baseline <= 0.0:
        return "-"
    return f"{value / baseline:.2f}x"


def fmt_size(num_bytes: int | None) -> str:
    if num_bytes is None:
        return "-"
    if num_bytes >= 1024 * 1024:
        return f"{num_bytes / (1024 * 1024):.2f} MiB"
    return f"{num_bytes / 1024.0:.1f} KiB"


def print_benchmark_table(
    bench: str,
    rows: list[tuple[BuildArtifact, TimingResult]],
) -> None:
    by_id = {art.spec.id: res for art, res in rows}
    axon_med = by_id["axon-aot"].median_s if "axon-aot" in by_id else None
    clang_med = by_id["clang-o2"].median_s if "clang-o2" in by_id else None
    sorted_rows = sorted(rows, key=lambda pair: pair[1].median_s)

    output_preview = sorted_rows[0][0].stdout if sorted_rows else ""
    print(f"\n### {bench}")
    print(f"Output: `{output_preview}`\n")
    print(
        "| Implementation | Median | Mean ± σ | Min | vs axon-aot | vs clang-o2 | Peak RSS | Compile | Size |"
    )
    print(
        "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
    )
    for art, res in sorted_rows:
        mean_sigma = f"{fmt_ms(res.mean_s)} ± {fmt_ms(res.stddev_s)}"
        rss_col = fmt_size(res.peak_rss_bytes)
        compile_col = fmt_ms(art.compile_s) if art.compile_s is not None else "-"
        size_col = fmt_size(art.binary_bytes)
        print(
            f"| {art.spec.label} | {fmt_ms(res.median_s)} | {mean_sigma} | "
            f"{fmt_ms(res.min_s)} | {fmt_ratio(res.median_s, axon_med)} | "
            f"{fmt_ratio(res.median_s, clang_med)} | {rss_col} | {compile_col} | {size_col} |"
        )


def print_summary_table(
    all_results: dict[str, list[tuple[BuildArtifact, TimingResult]]],
    specs: list[ImplSpec],
) -> None:
    if len(all_results) < 2:
        return

    ratios_vs_axon: dict[str, list[float]] = {s.id: [] for s in specs}
    ratios_vs_clang: dict[str, list[float]] = {s.id: [] for s in specs}

    for rows in all_results.values():
        by_id = {art.spec.id: res.median_s for art, res in rows}
        axon_med = by_id.get("axon-aot")
        clang_med = by_id.get("clang-o2")
        for impl_id, med in by_id.items():
            if axon_med is not None and axon_med > 0:
                ratios_vs_axon[impl_id].append(med / axon_med)
            if clang_med is not None and clang_med > 0:
                ratios_vs_clang[impl_id].append(med / clang_med)

    def geomean(vals: list[float]) -> float | None:
        if not vals:
            return None
        return math.exp(sum(math.log(v) for v in vals) / len(vals))

    summary_rows: list[tuple[ImplSpec, float | None, float | None]] = []
    for spec in specs:
        gm_axon = geomean(ratios_vs_axon[spec.id])
        gm_clang = geomean(ratios_vs_clang[spec.id])
        if gm_axon is not None or gm_clang is not None:
            summary_rows.append((spec, gm_axon, gm_clang))

    summary_rows.sort(
        key=lambda item: item[2] if item[2] is not None else (item[1] if item[1] is not None else 1e9)
    )

    print("\n### Summary (geometric mean across benchmarks, lower is faster)\n")
    print("| Implementation | GeoMean vs axon-aot | GeoMean vs clang-o2 |")
    print("| --- | ---: | ---: |")
    for spec, gm_axon, gm_clang in summary_rows:
        col_axon = f"{gm_axon:.2f}x" if gm_axon is not None else "-"
        col_clang = f"{gm_clang:.2f}x" if gm_clang is not None else "-"
        print(f"| {spec.label} | {col_axon} | {col_clang} |")


def main(argv: list[str]) -> int:
    available_benches = discover_benchmarks()
    parser = argparse.ArgumentParser(
        description="Build, parity-check, and benchmark Axon against C, Rust, Go, JS, and Python."
    )
    parser.add_argument(
        "--bench",
        action="append",
        help=f"Benchmarks to run (comma-separated or repeatable). Available: {', '.join(available_benches)}",
    )
    parser.add_argument(
        "--impl",
        action="append",
        help=f"Implementations to run (comma-separated or repeatable). Available: {', '.join(IMPL_BY_ID)}",
    )
    parser.add_argument(
        "--axon",
        type=Path,
        default=DEFAULT_AXON_BIN,
        help=f"Path to the Axon compiler binary (default: {DEFAULT_AXON_BIN})",
    )
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=DEFAULT_BUILD_DIR,
        help=f"Directory for compiled benchmark artifacts (default: {DEFAULT_BUILD_DIR})",
    )
    parser.add_argument(
        "--warmup",
        type=int,
        default=2,
        help="Number of warmup runs per implementation (default: 2)",
    )
    parser.add_argument(
        "--runs",
        type=int,
        default=None,
        help="Exact number of timed runs per implementation (overrides --min-runs/--max-runs)",
    )
    parser.add_argument(
        "--min-runs",
        type=int,
        default=5,
        help="Minimum timed runs for hyperfine (default: 5)",
    )
    parser.add_argument(
        "--max-runs",
        type=int,
        default=10,
        help="Maximum timed runs for hyperfine (default: 10)",
    )
    parser.add_argument(
        "--check-only",
        action="store_true",
        help="Build and verify stdout parity without timing",
    )
    parser.add_argument(
        "--no-hyperfine",
        action="store_true",
        help="Use Python monotonic timer instead of hyperfine",
    )
    parser.add_argument(
        "--json",
        type=Path,
        default=None,
        help="Write structured benchmark results to a JSON file",
    )
    args = parser.parse_args(argv)

    if args.warmup < 0:
        print("error: --warmup must be >= 0", file=sys.stderr)
        return 2
    if args.runs is not None and args.runs < 1:
        print("error: --runs must be >= 1", file=sys.stderr)
        return 2
    if args.min_runs < 1 or args.max_runs < args.min_runs:
        print("error: require 1 <= --min-runs <= --max-runs", file=sys.stderr)
        return 2

    requested_benches = parse_csv_arg(args.bench)
    if requested_benches:
        unknown = [b for b in requested_benches if b not in available_benches]
        if unknown:
            print(
                f"error: unknown benchmark(s): {', '.join(unknown)} "
                f"(available: {', '.join(available_benches)})",
                file=sys.stderr,
            )
            return 2
        selected_benches = requested_benches
    else:
        selected_benches = available_benches

    if not selected_benches:
        print("error: no benchmarks discovered under benchmarks/", file=sys.stderr)
        return 1

    axon_bin = args.axon.resolve()
    requested_impls = parse_csv_arg(args.impl)
    selected_specs: list[ImplSpec] = []
    if requested_impls:
        unknown = [i for i in requested_impls if i not in IMPL_BY_ID]
        if unknown:
            print(
                f"error: unknown implementation(s): {', '.join(unknown)} "
                f"(available: {', '.join(IMPL_BY_ID)})",
                file=sys.stderr,
            )
            return 2
        for impl_id in requested_impls:
            spec = IMPL_BY_ID[impl_id]
            if not tool_available(spec, axon_bin):
                hint = " (run `make` first)" if spec.tool == "axon" else ""
                print(
                    f"error: required tool '{spec.tool}' for '{impl_id}' not found{hint}",
                    file=sys.stderr,
                )
                return 2
            selected_specs.append(spec)
    else:
        for spec in IMPLS:
            if tool_available(spec, axon_bin):
                selected_specs.append(spec)
            else:
                if spec.tool == "axon":
                    print(
                        f"error: the Axon compiler not found at {axon_bin} (run `make` first)",
                        file=sys.stderr,
                    )
                    return 2
                print(
                    f"warning: skipping '{spec.id}' because '{spec.tool}' is not on PATH",
                    file=sys.stderr,
                )

    use_hyperfine = (not args.no_hyperfine) and (shutil.which("hyperfine") is not None)
    build_dir = args.build_dir.resolve()
    cache_dir = build_dir / ".axon-cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    env = run_env(cache_dir)

    versions = {spec.id: get_tool_version(spec, axon_bin) for spec in selected_specs}
    timer_name = "hyperfine (--shell=none)" if use_hyperfine else "python perf_counter_ns"

    if not args.check_only:
        print("## Axon Benchmark Suite")
        print(f"- CPU: `{get_cpu_model()}`")
        print(f"- OS: `{platform.system()} {platform.release()} ({platform.machine()})`")
        print(f"- Timer: `{timer_name}` (warmup={args.warmup})")
        seen_tools: set[str] = set()
        tool_lines: list[str] = []
        for spec in selected_specs:
            if spec.tool not in seen_tools:
                seen_tools.add(spec.tool)
                tool_lines.append(f"`{spec.tool}`: {versions[spec.id]}")
        print(f"- Toolchains: {'; '.join(tool_lines)}")

    all_results: dict[str, list[tuple[BuildArtifact, TimingResult]]] = {}
    json_payload: dict[str, object] = {
        "cpu": get_cpu_model(),
        "os": f"{platform.system()} {platform.release()} ({platform.machine()})",
        "timer": timer_name,
        "toolchains": versions,
        "benchmarks": {},
    }
    json_benchmarks: dict[str, object] = {}

    for bench in selected_benches:
        try:
            artifacts = build_and_verify(bench, selected_specs, axon_bin, build_dir, cache_dir)
        except RuntimeError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 1

        if args.check_only:
            print(f"ok  {bench:<12} ({len(artifacts)} impls) -> {artifacts[0].stdout}")
            continue

        rows: list[tuple[BuildArtifact, TimingResult]] = []
        bench_json: dict[str, object] = {
            "output": artifacts[0].stdout,
            "implementations": {},
        }
        impl_map: dict[str, object] = {}

        for art in artifacts:
            if use_hyperfine:
                res = measure_with_hyperfine(
                    art.run_cmd,
                    warmup=args.warmup,
                    runs=args.runs,
                    min_runs=args.min_runs,
                    max_runs=args.max_runs,
                    env=env,
                )
            else:
                res = measure_with_python(
                    art.run_cmd,
                    warmup=args.warmup,
                    runs=args.runs if args.runs is not None else args.min_runs,
                    env=env,
                )
            rows.append((art, res))
            impl_map[art.spec.id] = {
                "label": art.spec.label,
                "median_s": res.median_s,
                "mean_s": res.mean_s,
                "stddev_s": res.stddev_s,
                "min_s": res.min_s,
                "max_s": res.max_s,
                "runs": res.runs,
                "peak_rss_bytes": res.peak_rss_bytes,
                "instructions": res.instructions,
                "cpu_cycles": res.cpu_cycles,
                "branch_misses": res.branch_misses,
                "compile_s": art.compile_s,
                "binary_bytes": art.binary_bytes,
            }

        bench_json["implementations"] = impl_map
        json_benchmarks[bench] = bench_json
        all_results[bench] = rows
        print_benchmark_table(bench, rows)

    if not args.check_only:
        print_summary_table(all_results, selected_specs)

    if args.json is not None:
        json_payload["benchmarks"] = json_benchmarks
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(json_payload, indent=2) + "\n", encoding="utf-8")
        print(f"\nWrote JSON results to {args.json}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
