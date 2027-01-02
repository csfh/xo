#!/usr/bin/env python3
"""
Compares http.serve with the web servers of other languages.

Builds the servers of benchmarks/http/ into build/benchmarks/http/, checks that all of them
give the same answers, and then loads one after the other with benchmarks/http/load.c. The
server and the load tool get processor cores of their own. Linux only.
"""

from __future__ import annotations

import argparse
from collections.abc import Callable, Iterator
import contextlib
from dataclasses import dataclass
import http.client
import json
import os
from pathlib import Path
import platform
import shutil
import socket
import statistics
import subprocess
import sys
import time

import run


HTTP_ROOT = run.BENCH_ROOT / "http"
START_SECONDS = 15.0


@dataclass(frozen=True)
class Server:
    id: str
    label: str
    tool: str
    version_cmd: tuple[str, ...]
    build_cmd: Callable[[Path, Path], list[str]] | None  # of the compiler of Axon, and the output
    run_cmd: Callable[[Path], list[str]]  # of that output, without the port


def _source(name: str) -> str:
    return str(HTTP_ROOT / name)


def _c_build_cmd(name: str) -> Callable[[Path, Path], list[str]]:
    def _build(_axon_bin: Path, out: Path) -> list[str]:
        return [c_compiler(), "-O3", "-march=native", "-std=c23", "-Wall", "-Wextra", "-Werror",
                "-pthread", "-o", str(out), _source(name)]

    return _build


def _rust_build_cmd(_axon_bin: Path, out: Path) -> list[str]:
    return ["cargo", "build", "--release", "--locked", "--quiet",
            "--manifest-path", _source("Cargo.toml"), "--target-dir", str(out.parent / "cargo")]


SERVERS: tuple[Server, ...] = (
    Server(
        id="axon",
        label="Axon (http.serve)",
        tool="axon",
        version_cmd=("version",),
        build_cmd=lambda axon_bin, out: [str(axon_bin), "build", "--no-cache", "-o", str(out),
                                       _source("server.xo")],
        run_cmd=lambda out: [str(out)],
    ),
    Server(
        id="rust",
        label="Rust (axum)",
        tool="cargo",
        version_cmd=("rustc", "--version"),
        build_cmd=_rust_build_cmd,
        run_cmd=lambda out: [str(out.parent / "cargo" / "release" / "server")],
    ),
    Server(
        id="go",
        label="Go (net/http)",
        tool="go",
        version_cmd=("go", "version"),
        build_cmd=lambda _axon_bin, out: ["go", "build", "-o", str(out), _source("server.go")],
        run_cmd=lambda out: [str(out)],
    ),
    Server(
        id="bun",
        label="JS (Bun.serve)",
        tool="bun",
        version_cmd=("bun", "--version"),
        build_cmd=None,
        run_cmd=lambda _out: ["bun", "run", _source("server.bun.js")],
    ),
    Server(
        id="node",
        label="JS (node:http)",
        tool="node",
        version_cmd=("node", "--version"),
        build_cmd=None,
        run_cmd=lambda _out: ["node", _source("server.node.js")],
    ),
    Server(
        id="c",
        label="C (bare minimum)",
        tool="cc",
        version_cmd=(),
        build_cmd=_c_build_cmd("server.c"),
        run_cmd=lambda out: [str(out)],
    ),
)

SERVER_BY_ID: dict[str, Server] = {server.id: server for server in SERVERS}


@dataclass
class Sample:
    per_second: float
    half_us: float
    most_us: float  # 99% took at most this
    cpus: float  # that the server kept busy
    peak_rss_bytes: int


def c_compiler() -> str:
    chosen = os.environ.get("CC", "")
    if chosen:
        return chosen
    for name in ("clang", "gcc"):
        if shutil.which(name) is not None:
            return name
    raise RuntimeError("the load tool needs clang or gcc")


def is_available(server: Server, axon_bin: Path) -> bool:
    if server.tool == "axon":
        return axon_bin.is_file() and os.access(axon_bin, os.X_OK)
    return shutil.which(c_compiler() if server.tool == "cc" else server.tool) is not None


def version_of(server: Server, axon_bin: Path) -> str:
    cmd = {"axon": [str(axon_bin), *server.version_cmd], "cc": [c_compiler(), "--version"]}.get(
        server.tool, list(server.version_cmd)
    )
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, check=True).stdout
        return out.strip().splitlines()[0]
    except (OSError, subprocess.SubprocessError, IndexError):
        return "unknown"


def parse_cpu_list(text: str) -> set[int]:
    """The numbers in a list of the kernel, such as "0-3,8"."""
    cpus: set[int] = set()
    for part in text.strip().split(","):
        first, _, last = part.partition("-")
        cpus.update(range(int(first), int(last or first) + 1))
    return cpus


def cores_of(cpus: set[int]) -> list[set[int]]:
    """Which of these share a processor core."""
    cores: list[set[int]] = []
    left = set(cpus)
    while left:
        cpu = min(left)
        path = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list")
        try:
            core = parse_cpu_list(path.read_text(encoding="ascii")) & left | {cpu}
        except (OSError, ValueError):
            core = {cpu}
        cores.append(core)
        left -= core
    return cores


def split_cores(cores: list[set[int]], for_server: int | None) -> tuple[set[int], set[int]]:
    """The processors of the server, by default a quarter of the cores, and of the load tool."""
    count = for_server if for_server is not None else max(1, len(cores) // 4)
    if count >= len(cores):
        raise RuntimeError(
            f"the server cannot have {count} of {len(cores)} cores, as the load tool needs some"
        )
    return set().union(*cores[:count]), set().union(*cores[count:])


def build(cmd: list[str], env: dict[str, str]) -> None:
    proc = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"build failed ({' '.join(cmd)}):\n{(proc.stderr or proc.stdout).strip()}")


def free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


@contextlib.contextmanager
def running(
    server: Server, out: Path, cpus: set[int]
) -> Iterator[tuple[subprocess.Popen[bytes], int]]:
    """Starts a server, and gives it and its port once it accepts connections."""
    port = free_port()
    proc = subprocess.Popen(
        [*server.run_cmd(out), str(port)],
        stdout=subprocess.DEVNULL,
        preexec_fn=lambda: os.sched_setaffinity(0, cpus),
    )
    try:
        deadline = time.monotonic() + START_SECONDS
        while True:
            if proc.poll() is not None:
                raise RuntimeError(f"{server.id} ended with {proc.returncode} instead of serving")
            try:
                socket.create_connection(("127.0.0.1", port), 1).close()
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise RuntimeError(f"{server.id} does not listen at port {port}") from None
                time.sleep(0.02)
        yield proc, port
    finally:
        proc.kill()
        proc.wait()


def check_answers(server: Server, port: int) -> None:
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        for path, status, body in (("/hello", 200, b'{"hello":"world"}'), ("/other", 404, None)):
            conn.request("GET", path)
            reply = conn.getresponse()
            got = reply.read()
            kind = reply.getheader("Content-Type", "")
            if reply.status != status or (body is not None and got != body):
                raise RuntimeError(f"{server.id} answers {path} with {reply.status} {got!r}")
            if body is not None and not kind.startswith("application/json"):
                raise RuntimeError(f"{server.id} says that {path} is {kind!r}")
            for name in ("Content-Length", "Date") if body is not None else ():
                if reply.getheader(name) is None:
                    raise RuntimeError(f"{server.id} leaves out {name} for {path}")
    finally:
        conn.close()


def cpu_seconds(pid: int) -> float:
    fields = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8").rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def peak_rss_bytes(pid: int) -> int:
    for line in Path(f"/proc/{pid}/status").read_text(encoding="utf-8").splitlines():
        if line.startswith("VmHWM:"):
            return int(line.split()[1]) * 1024
    return 0


def measure(
    server: Server, out: Path, load: Path, conns: int, seconds: float,
    server_cpus: set[int], load_cpus: set[int],
) -> Sample:
    with running(server, out, server_cpus) as (proc, port):
        threads = min(conns, len(load_cpus))
        began = time.monotonic()
        cpu = cpu_seconds(proc.pid)
        done = subprocess.run(
            [str(load), str(port), str(conns), str(threads), str(seconds)],
            capture_output=True,
            text=True,
            preexec_fn=lambda: os.sched_setaffinity(0, load_cpus),
        )
        if done.returncode != 0:
            raise RuntimeError(f"{server.id}: {done.stderr.strip()}")
        cpus = (cpu_seconds(proc.pid) - cpu) / (time.monotonic() - began)
        per_second, half_us, most_us = map(float, done.stdout.split())
        return Sample(per_second, half_us, most_us, cpus, peak_rss_bytes(proc.pid))


def median_of(samples: list[Sample]) -> Sample:
    """The sample with the median of the requests per second, the lower one of two."""
    return sorted(samples, key=lambda s: s.per_second)[(len(samples) - 1) // 2]


def compare_to(per_second: float, axon: float | None) -> str:
    if axon is None:
        return "-"
    return f"{per_second / axon:.2f}x"


def print_table(results: dict[str, list[Sample]]) -> None:
    middle = {id: median_of(samples) for id, samples in results.items()}
    axon = middle["axon"].per_second if "axon" in middle else None
    print("\n| Server | Requests/s | vs Axon | Half took | 99% took | Busy CPUs | Peak RSS | All rounds |")
    print("| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |")
    for id, s in sorted(middle.items(), key=lambda item: -item[1].per_second):
        rounds = ", ".join(f"{one.per_second / 1000:,.0f}k" for one in results[id])
        print(
            f"| {SERVER_BY_ID[id].label} | {s.per_second:,.0f} | {compare_to(s.per_second, axon)} | "
            f"{s.half_us:,.0f} µs | {s.most_us:,.0f} µs | {s.cpus:.1f} | "
            f"{run.fmt_size(s.peak_rss_bytes)} | {rounds} |"
        )


def select_servers(names: list[str], axon_bin: Path) -> list[Server]:
    unknown = [name for name in names if name not in SERVER_BY_ID]
    if unknown:
        raise RuntimeError(
            f"unknown server(s): {', '.join(unknown)} (available: {', '.join(SERVER_BY_ID)})"
        )
    selected: list[Server] = []
    for server in [SERVER_BY_ID[name] for name in names] or SERVERS:
        if is_available(server, axon_bin):
            selected.append(server)
        elif names or server.tool == "axon":
            hint = f" at {axon_bin} (run `make` first)" if server.tool == "axon" else ""
            raise RuntimeError(f"'{server.tool}' for '{server.id}' not found{hint}")
        else:
            print(f"warning: skipping '{server.id}', as there is no '{server.tool}'", file=sys.stderr)
    return selected


def run_all(args: argparse.Namespace) -> None:
    axon_bin = args.axon.resolve()
    servers = select_servers(run.parse_csv_arg(args.server), axon_bin)
    cores = cores_of(os.sched_getaffinity(0))
    server_cpus, load_cpus = split_cores(cores, args.server_cores)
    out_dir = args.build_dir.resolve() / "http"
    out_dir.mkdir(parents=True, exist_ok=True)

    # Axon builds for the processor at hand, so C and Rust may do that, too.
    env = {**run.run_env(out_dir / ".axon-cache"), "RUSTFLAGS": "-C target-cpu=native"}
    load = out_dir / "load"
    build(_c_build_cmd("load.c")(axon_bin, load), env)
    outs = {server.id: out_dir / f"server_{server.id}" for server in servers}
    for server in servers:
        if server.build_cmd is not None:
            build(server.build_cmd(axon_bin, outs[server.id]), env)
        with running(server, outs[server.id], server_cpus) as (_, port):
            check_answers(server, port)
        if args.check_only:
            print(f"ok  {server.id}")
    if args.check_only:
        return

    versions = {server.id: version_of(server, axon_bin) for server in servers}
    print("## HTTP servers")
    print(f"- CPU: `{run.get_cpu_model()}`, {len(server_cpus)} threads for the server, "
          f"{len(load_cpus)} for the load tool")
    print(f"- OS: `{platform.system()} {platform.release()} ({platform.machine()})`")
    print(f"- Load: {args.connections} connections, {args.rounds} rounds of {args.seconds:g} s, "
          "the median counts")
    print(f"- Toolchains: {'; '.join(f'`{id}`: {version}' for id, version in versions.items())}")

    # Each round goes through all servers, so that what else happens hits all of them.
    results: dict[str, list[Sample]] = {server.id: [] for server in servers}
    for _ in range(args.rounds):
        for server in servers:
            results[server.id].append(
                measure(server, outs[server.id], load, args.connections, args.seconds,
                        server_cpus, load_cpus)
            )
    print_table(results)

    if args.json is not None:
        payload = {
            "cpu": run.get_cpu_model(),
            "server_cpus": sorted(server_cpus),
            "load_cpus": sorted(load_cpus),
            "connections": args.connections,
            "seconds": args.seconds,
            "toolchains": versions,
            "servers": {id: [vars(s) for s in samples] for id, samples in results.items()},
        }
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"\nWrote JSON results to {args.json}")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Compare http.serve with other web servers.")
    parser.add_argument(
        "--server",
        action="append",
        help=f"Servers to run (comma-separated or repeatable). Available: {', '.join(SERVER_BY_ID)}",
    )
    parser.add_argument("--connections", type=int, default=96, help="Open connections (default: 96)")
    parser.add_argument("--seconds", type=float, default=2.0, help="Length of a round (default: 2)")
    parser.add_argument("--rounds", type=int, default=3, help="Rounds for each server (default: 3)")
    parser.add_argument(
        "--server-cores",
        type=int,
        default=None,
        help="Processor cores for the server (default: a quarter). The load tool has the others.",
    )
    parser.add_argument("--axon", type=Path, default=run.DEFAULT_AXON_BIN, help="Path to the axon compiler")
    parser.add_argument(
        "--build-dir", type=Path, default=run.DEFAULT_BUILD_DIR, help="Directory for what is built"
    )
    parser.add_argument(
        "--check-only", action="store_true", help="Only build and compare the answers"
    )
    parser.add_argument("--json", type=Path, default=None, help="Write all results to a JSON file")
    args = parser.parse_args(argv)

    if args.connections < 1 or args.seconds <= 0 or args.rounds < 1:
        print("error: --connections, --seconds and --rounds must be positive", file=sys.stderr)
        return 2
    if args.server_cores is not None and args.server_cores < 1:
        print("error: --server-cores must be >= 1", file=sys.stderr)
        return 2
    try:
        run_all(args)
    except RuntimeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
