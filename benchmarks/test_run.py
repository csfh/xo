#!/usr/bin/env python3
"""Unit and smoke tests for benchmarks/run.py."""

from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock

import run as bench_run


class BenchmarkHarnessUnitTests(unittest.TestCase):
    def test_discover_benchmarks_and_sources(self) -> None:
        benches = bench_run.discover_benchmarks()
        self.assertEqual(benches, ["fib", "fib_iter", "maps", "quicksort", "radix", "sieve", "sort"])
        exts = sorted({spec.ext for spec in bench_run.IMPLS})
        for name in benches:
            for ext in exts:
                src = bench_run.BENCH_ROOT / name / f"{name}{ext}"
                self.assertTrue(src.is_file(), f"missing benchmark source: {src}")

    def test_parse_csv_arg_deduplicates_preserving_order(self) -> None:
        self.assertEqual(bench_run.parse_csv_arg(None), [])
        self.assertEqual(
            bench_run.parse_csv_arg(["fib, sieve", "sieve,quicksort", " , fib "]),
            ["fib", "sieve", "quicksort"],
        )

    def test_chosen_c_compiler_replaces_its_family(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp) / "cc-99"
            fake.write_text("#!/bin/sh\necho '#define __GNUC__ 4'\necho '#define __clang__ 1'\n")
            fake.chmod(0o755)
            impls = {spec.id: spec for spec in bench_run.with_c_compiler(bench_run.DEFAULT_IMPLS, str(fake))}
            self.assertEqual(impls["clang-o3"].tool, str(fake))
            self.assertEqual(impls["clang-o3"].version_cmd, (str(fake), "--version"))
            cmd = impls["clang-o3"].build_cmd(Path("a.c"), Path("a"), Path("xo"))
            self.assertEqual(cmd[:2], [str(fake), "-O3"])
            self.assertEqual(impls["gcc-o2"].tool, "gcc")
            self.assertEqual(bench_run.with_c_compiler(bench_run.IMPLS, ""), bench_run.IMPLS)

    def test_formatters(self) -> None:
        self.assertEqual(bench_run.fmt_ms(0.01234), "12.34 ms")
        self.assertEqual(bench_run.fmt_ms(0.1526), "152.6 ms")
        self.assertEqual(bench_run.fmt_ms(1.2345), "1,234.5 ms")
        self.assertEqual(bench_run.fmt_ratio(0.2, 0.1), "2.00x")
        self.assertEqual(bench_run.fmt_ratio(0.2, None), "-")
        self.assertEqual(bench_run.fmt_ratio(0.2, 0.0), "-")
        self.assertEqual(bench_run.fmt_size(None), "-")
        self.assertEqual(bench_run.fmt_size(16 * 1024), "16.0 KiB")
        self.assertEqual(bench_run.fmt_size(2 * 1024 * 1024), "2.00 MiB")

    def test_join_hyperfine_cmd_quotes_spaces_and_quotes(self) -> None:
        self.assertEqual(
            bench_run._join_hyperfine_cmd(["/usr/bin/xo", "run", "/tmp/my file.xo"]),
            '/usr/bin/xo run "/tmp/my file.xo"',
        )
        self.assertEqual(
            bench_run._join_hyperfine_cmd(["echo", 'a"b']),
            'echo "a\\"b"',
        )

    def test_parse_hyperfine_json_v2(self) -> None:
        payload = {
            "schema_version": 2,
            "results": [
                {
                    "command": "demo",
                    "summary": {
                        "time_wall_clock": {
                            "count": 5,
                            "mean": 0.021,
                            "stddev": 0.001,
                            "median": 0.020,
                            "min": 0.019,
                            "max": 0.023,
                        },
                        "memory_peak_resident": {"median": 4194304.0},
                        "instructions": {"median": 123456.4},
                        "cpu_cycles": {"median": 98765.6},
                        "branch_misses": {"median": 42.0},
                    },
                }
            ],
        }
        res = bench_run.parse_hyperfine_json(payload)
        self.assertAlmostEqual(res.median_s, 0.020)
        self.assertAlmostEqual(res.mean_s, 0.021)
        self.assertAlmostEqual(res.stddev_s, 0.001)
        self.assertAlmostEqual(res.min_s, 0.019)
        self.assertAlmostEqual(res.max_s, 0.023)
        self.assertEqual(res.runs, 5)
        self.assertEqual(res.peak_rss_bytes, 4194304)
        self.assertEqual(res.instructions, 123456)
        self.assertEqual(res.cpu_cycles, 98766)
        self.assertEqual(res.branch_misses, 42)

    def test_parse_hyperfine_json_v1(self) -> None:
        payload = {
            "results": [
                {
                    "command": "demo",
                    "mean": 0.015,
                    "stddev": None,
                    "median": 0.014,
                    "min": 0.013,
                    "max": 0.017,
                    "times": [0.013, 0.014, 0.017],
                }
            ]
        }
        res = bench_run.parse_hyperfine_json(payload)
        self.assertAlmostEqual(res.median_s, 0.014)
        self.assertAlmostEqual(res.stddev_s, 0.0)
        self.assertEqual(res.runs, 3)
        self.assertIsNone(res.peak_rss_bytes)

    def test_parse_hyperfine_json_rejects_malformed(self) -> None:
        with self.assertRaises(RuntimeError):
            bench_run.parse_hyperfine_json({"results": []})
        with self.assertRaises(RuntimeError):
            bench_run.parse_hyperfine_json({"results": [{"unexpected": 1}]})

    def test_cli_validation_errors(self) -> None:
        for bad_args in (
            ["--warmup", "-1"],
            ["--runs", "0"],
            ["--min-runs", "5", "--max-runs", "2"],
            ["--bench", "does_not_exist"],
            ["--impl", "does_not_exist"],
        ):
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                rc = bench_run.main(bad_args)
            self.assertEqual(rc, 2, f"expected exit 2 for {bad_args}, got {rc}")
            self.assertIn("error:", stderr.getvalue())

    def test_parity_mismatch_raises(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bench_dir = root / "toy"
            bench_dir.mkdir()
            (bench_dir / "toy.py").write_text("print('expected')\n", encoding="utf-8")
            (bench_dir / "toy.alt").write_text("print('wrong')\n", encoding="utf-8")

            spec_ok = bench_run.ImplSpec(
                id="py-ok",
                label="py ok",
                ext=".py",
                tool="python3",
                compiled=False,
                version_cmd=("python3", "--version"),
                build_cmd=None,
                run_cmd=bench_run._interp_run_cmd("python3"),
            )
            spec_bad = bench_run.ImplSpec(
                id="py-bad",
                label="py bad",
                ext=".alt",
                tool="python3",
                compiled=False,
                version_cmd=("python3", "--version"),
                build_cmd=None,
                run_cmd=bench_run._interp_run_cmd("python3"),
            )

            with mock.patch.object(bench_run, "BENCH_ROOT", root):
                with self.assertRaisesRegex(RuntimeError, "stdout mismatch"):
                    bench_run.build_and_verify(
                        "toy",
                        [spec_ok, spec_bad],
                        bench_run.DEFAULT_AXON_BIN,
                        root / "build",
                        root / "cache",
                    )

    def test_end_to_end_json_and_fallback_timer(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bench_dir = root / "toy"
            bench_dir.mkdir()
            (bench_dir / "toy.xo").write_text("", encoding="utf-8")
            (bench_dir / "toy.py").write_text("print('hello 42')\n", encoding="utf-8")
            out_json = root / "out.json"

            stdout = io.StringIO()
            with (
                mock.patch.object(bench_run, "BENCH_ROOT", root),
                contextlib.redirect_stdout(stdout),
            ):
                rc = bench_run.main(
                    [
                        "--bench",
                        "toy",
                        "--impl",
                        "python",
                        "--no-hyperfine",
                        "--warmup",
                        "0",
                        "--runs",
                        "2",
                        "--build-dir",
                        str(root / "build"),
                        "--json",
                        str(out_json),
                    ]
                )
            self.assertEqual(rc, 0)
            payload = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(payload["benchmarks"]["toy"]["output"], "hello 42")
            py_entry = payload["benchmarks"]["toy"]["implementations"]["python"]
            self.assertEqual(py_entry["runs"], 2)
            self.assertGreater(py_entry["median_s"], 0.0)


if __name__ == "__main__":
    unittest.main()
