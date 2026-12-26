"""Report a Pion run of the five Seep suites, including an interrupted run."""

import argparse
import json
from pathlib import Path


PACKAGES = ("seep_p2p", "seep_blind_host", "seep_runtime", "seep_node", "seep_fs_host")


def read_events(path):
    if not path.exists():
        return []
    with path.open(encoding="utf-8") as source:
        # A runner can stop the writer in the middle of its last record.
        return [json.loads(line) for line in source if line.endswith("\n")]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("events", type=Path)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    events = read_events(args.events)
    start = next((row for row in events if row["event"] == "run_start"), {})
    summary = next((row for row in events if row["event"] == "summary"), {})
    finished = [row for row in events if row["event"] == "unit_done"]
    completed_units = {row["unit"] for row in finished}
    pending = [
        row for row in events
        if row["event"] == "unit_start" and row["unit"] not in completed_units
    ]

    passed = {}
    failed = {}
    for package in PACKAGES:
        rows = [row for row in finished if row["pkg"] == package]
        passed[package] = sum(row["passed"] for row in rows)
        failed[package] = sum(row["failed"] for row in rows)
        if not args.check:
            run_ms = sum(row["duration_ms"] for row in rows)
            print(f"{package}: {passed[package]} passed, {failed[package]} failed, "
                  f"{run_ms}ms summed completed test time")

    if args.check:
        total = sum(passed.values())
        if (
            set(start.get("packages", [])) != set(PACKAGES)
            or not all(passed.values())
            or any(failed.values())
            or pending
            or summary.get("ok") is not True
            or summary.get("failed") != 0
            or summary.get("total") != total
            or summary.get("passed") != total
        ):
            raise SystemExit("Expected a complete passing run of all five Seep packages")
        return

    if start:
        print(f"Build: {start['build_ms']}ms")
    else:
        print("No test execution start was recorded.")
    if summary:
        print(f"Test execution wall time: {summary['run_ms']}ms")
    else:
        print("No final test summary was recorded.")
    for row in pending:
        print(f"Unfinished: {row['pkg']}::{', '.join(row['tests'])} "
              f"(started at Unix time {row['ts_ms']}ms)")

    if finished:
        print("Slowest completed tests:")
        for row in sorted(finished, key=lambda row: row["duration_ms"], reverse=True)[:10]:
            print(f"{row['duration_ms']}ms {row['pkg']}::{', '.join(row['tests'])}")


if __name__ == "__main__":
    main()
