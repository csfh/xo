#!/usr/bin/env python3
"""Unit tests for benchmarks/run_http.py."""

from __future__ import annotations

import contextlib
import io
import os
import unittest
from unittest import mock

import run_http


def sample(per_second: float) -> run_http.Sample:
    return run_http.Sample(per_second, 10.0, 20.0, 1.5, 4 * 1024 * 1024)


class HttpBenchmarkTests(unittest.TestCase):
    def test_c_compiler_honors_cc(self) -> None:
        with mock.patch.dict(os.environ, {"CC": "clang-99"}):
            self.assertEqual(run_http.c_compiler(), "clang-99")
        with mock.patch.dict(os.environ, {"CC": ""}), mock.patch("shutil.which", lambda n: n):
            self.assertEqual(run_http.c_compiler(), "clang")

    def test_parse_cpu_list(self) -> None:
        self.assertEqual(run_http.parse_cpu_list("8,24\n"), {8, 24})
        self.assertEqual(run_http.parse_cpu_list("0-3,8"), {0, 1, 2, 3, 8})

    def test_cores_of_keeps_to_the_given(self) -> None:
        cores = run_http.cores_of({0})
        self.assertEqual(cores, [{0}])

    def test_split_cores(self) -> None:
        cores = [{i, i + 8} for i in range(8)]
        server, load = run_http.split_cores(cores, None)
        self.assertEqual(server, {0, 8, 1, 9})
        self.assertEqual(server | load, set(range(16)))
        self.assertFalse(server & load)
        self.assertEqual(run_http.split_cores(cores[:2], None), ({0, 8}, {1, 9}))
        for too_many in (8, 9):
            with self.assertRaises(RuntimeError):
                run_http.split_cores(cores, too_many)
        with self.assertRaises(RuntimeError):
            run_http.split_cores(cores[:1], None)

    def test_median_of(self) -> None:
        self.assertEqual(run_http.median_of([sample(3), sample(1), sample(2)]).per_second, 2)
        self.assertEqual(run_http.median_of([sample(2), sample(1)]).per_second, 1)

    def test_table_has_the_fastest_first(self) -> None:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            run_http.print_table({"go": [sample(1000)], "axon": [sample(2000), sample(4000)]})
        rows = out.getvalue().strip().splitlines()[2:]
        self.assertEqual(
            rows[0],
            "| Axon (http.serve) | 2,000 | 1.00x | 10 µs | 20 µs | 1.5 | 4.00 MiB | 2k, 4k |",
        )
        self.assertTrue(rows[1].startswith("| Go (net/http) | 1,000 | 0.50x |"))

    def test_sources_exist(self) -> None:
        for name in ("server.xo", "server.rs", "Cargo.toml", "Cargo.lock", "server.go",
                     "server.bun.js", "server.node.js", "server.c", "load.c"):
            self.assertTrue((run_http.HTTP_ROOT / name).is_file(), name)

    def test_cli_errors(self) -> None:
        for args, code in (
            (["--connections", "0"], 2),
            (["--rounds", "0"], 2),
            (["--server-cores", "0"], 2),
            (["--server", "nobody"], 1),
        ):
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                self.assertEqual(run_http.main(args), code, args)
            self.assertIn("error:", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
