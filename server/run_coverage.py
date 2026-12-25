#!/usr/bin/env python3
"""Run Besprited/server test & chaos suites with multi-process branch coverage.

Instruments both top-level test runs and spawned child Python processes
(documents.py, managed.py, lua_runner.py, recover.py) via COVERAGE_PROCESS_START.
"""

import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("worker", help="Path to besprited-document-server executable")
    parser.add_argument("--out-dir", help="Optional directory to write lcov/json coverage artifacts")
    parser.add_argument("--include-chaos", action="store_true", default=True, help="Run test_chaos.py (default: true)")
    parser.add_argument("--no-chaos", dest="include_chaos", action="store_false")
    parser.add_argument("--chaos-seed", type=int, default=42)
    parser.add_argument("--chaos-rounds", type=int, default=40)
    parser.add_argument("--no-html", action="store_true")
    args = parser.parse_args()

    worker = str(Path(args.worker).resolve())
    with tempfile.TemporaryDirectory(prefix="besprited-pycov-") as tmp:
        tmp_path = Path(tmp)
        cov_file = tmp_path / ".coverage"
        rc_path = tmp_path / ".coveragerc"
        rc_path.write_text(
            f"[run]\n"
            f"branch = True\n"
            f"parallel = True\n"
            f"data_file = {cov_file}\n"
            f"source =\n"
            f"    {HERE}\n"
            f"omit =\n"
            f"    {HERE}/test_*.py\n"
            f"    {HERE}/run_coverage.py\n"
        )
        shim_dir = tmp_path / "shim"
        shim_dir.mkdir()
        (shim_dir / "sitecustomize.py").write_text(
            "import coverage\n"
            "coverage.process_startup()\n"
        )

        env = os.environ.copy()
        env["COVERAGE_PROCESS_START"] = str(rc_path)
        env["COVERAGE_FILE"] = str(cov_file)
        existing_py = env.get("PYTHONPATH", "")
        env["PYTHONPATH"] = f"{shim_dir}:{HERE}" + (f":{existing_py}" if existing_py else "")

        sys.path.insert(0, str(HERE))
        from managed import blank

        fixtures = {}
        for name in ("a", "b", "c", "d", "e"):
            p = tmp_path / f"{name}.aseprite"
            p.write_bytes(blank(64, 64))
            fixtures[name] = str(p)

        runs = [
            ("test_lua.py", [worker]),
            ("test_import.py", [worker]),
            ("test_indexed.py", [worker]),
            ("test_structure.py", [worker]),
            ("test_inspection.py", [worker]),
            ("test_documents.py", [worker, fixtures["a"]]),
            ("test_protocol.py", [worker, fixtures["b"]]),
            ("test_recovery.py", [worker, fixtures["c"]]),
            ("test_backup.py", [worker, fixtures["d"], fixtures["e"]]),
        ]
        if args.include_chaos and (HERE / "test_chaos.py").exists():
            runs.append(
                (
                    "test_chaos.py",
                    [worker, "--seed", str(args.chaos_seed), "--rounds", str(args.chaos_rounds)],
                )
            )

        for script, script_args in runs:
            cmd = [
                sys.executable,
                "-m",
                "coverage",
                "run",
                f"--rcfile={rc_path}",
                str(HERE / script),
                *script_args,
            ]
            print(f"==> {script}", flush=True)
            subprocess.run(cmd, env=env, check=True)

        subprocess.run(
            [sys.executable, "-m", "coverage", "combine", f"--rcfile={rc_path}", str(tmp_path)],
            env=env,
            check=True,
        )
        subprocess.run(
            [sys.executable, "-m", "coverage", "report", f"--rcfile={rc_path}", "--show-missing"],
            env=env,
            check=True,
        )
        if args.out_dir:
            out_dir = Path(args.out_dir).resolve()
            out_dir.mkdir(parents=True, exist_ok=True)
            subprocess.run(
                [sys.executable, "-m", "coverage", "lcov", f"--rcfile={rc_path}", "-o", str(out_dir / "server.lcov")],
                env=env,
                check=True,
            )
            subprocess.run(
                [sys.executable, "-m", "coverage", "json", f"--rcfile={rc_path}", "-o", str(out_dir / "server.json")],
                env=env,
                check=True,
            )
            print(f"Wrote {out_dir / 'server.lcov'} and {out_dir / 'server.json'}")


if __name__ == "__main__":
    main()
