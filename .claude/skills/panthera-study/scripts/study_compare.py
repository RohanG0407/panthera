#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause

"""
Compare the configurations of a rolled-up Panthera study against a baseline.

    study_compare.py ROLLUP_DIRECTORY [--base NAME] [--primary COLUMN]
                     [--metric COLUMN]... [--expect 'A>=B']...
                     [--tolerance PERCENT] [--top N] [--name NAME]

ROLLUP_DIRECTORY holds the `rollup.by_trace.csv`, `rollup.by_workload.csv`
and `rollup.by_suite.csv` that `panthera rollup` wrote. The script prints
every configuration's change against the baseline by suite, for the primary
metric (IPC unless --primary names another) and for each --metric added to
it. For the primary metric it also prints the workloads and traces that moved
the most and how the changes are distributed. It writes the full tables next
to the rollup as `compare.by_{suite,workload,trace}.csv`; --name replaces
`compare`, so that a second look at other counters does not overwrite the
first.

It refuses to compare configurations that did not finish the same traces: a
workload or suite number built from different traces per configuration is not
a comparison. Roll up the common traces instead (see `study_status.py
--common-traces`).

--expect states something the study must satisfy in the primary metric, such
as 'oracle>=baseline', and lists the workloads and traces that break it by
more than the tolerance. Use it for the sanity checks an experiment implies.
The script exits with 3 when an expectation is broken.

--list-metrics REGEX prints the matching column names and exits.

Needs only the Python standard library, so it runs outside the Nix shell.
"""

import argparse
import csv
import re
import statistics
import sys
from pathlib import Path

DEFAULT_METRIC = "sys.soc_0.core_0.ipc"
LEVELS = ["suite", "workload", "trace"]
EXPECT_RE = re.compile(r"^\s*(.+?)\s*(>=|<=)\s*(.+?)\s*$")


def read_rollup(directory: Path, level: str) -> list[dict]:
    path = directory / f"rollup.by_{level}.csv"
    if not path.is_file():
        sys.exit(f"{path} does not exist. Run `panthera rollup STUDY/study.json --outdir {directory}` first.")
    with open(path, newline="") as rollup_file:
        return list(csv.DictReader(rollup_file))


def number(text: str | None) -> float | None:
    try:
        value = float(text)
    except (TypeError, ValueError):
        return None
    return value if value == value else None  # drop NaN


def ratio(value: float | None, base: float | None) -> float | None:
    if value is None or base is None or base == 0:
        return None
    return value / base


def percent(change: float | None) -> str:
    return "n/a" if change is None else f"{(change - 1) * 100:+.2f}%"


def print_table(rows: list[list[str]], left_columns: int = 1) -> None:
    widths = [max(len(row[column]) for row in rows) for column in range(len(rows[0]))]
    for row in rows:
        cells = [
            cell.ljust(width) if index < left_columns else cell.rjust(width)
            for index, (cell, width) in enumerate(zip(row, widths))
        ]
        print("  " + "  ".join(cells).rstrip())


class Level:
    """One aggregation level of the rollup: a value per (row key, configuration, metric)."""

    def __init__(self, directory: Path, level: str, metrics: list[str], base: str | None = None):
        self.level = level
        self.rows = read_rollup(directory, level)
        if not self.rows:
            sys.exit(f"rollup.by_{level}.csv has no rows")
        missing = [metric for metric in metrics if metric not in self.rows[0]]
        if missing:
            sys.exit(f"rollup.by_{level}.csv has no column {missing[0]}. Find column names with --list-metrics REGEX.")
        # The baseline first, then the others by name: the rollup's own row order is arbitrary.
        names = sorted({row["configuration"] for row in self.rows})
        base = base or ("baseline" if "baseline" in names else names[0])
        if base not in names:
            sys.exit(f"The study has no configuration {base} (it has {', '.join(names)})")
        self.base = base
        self.configurations = [base] + [name for name in names if name != base]
        self.keys = list(dict.fromkeys(row[level] for row in self.rows))
        self.by_key = {(row[level], row["configuration"]): row for row in self.rows}

    def value(self, key: str, configuration: str, metric: str) -> float | None:
        row = self.by_key.get((key, configuration))
        return number(row[metric]) if row else None

    def attribute(self, key: str, name: str) -> str:
        return next((row.get(name, "") for row in self.rows if row[self.level] == key), "")

    def change(self, key: str, configuration: str, base: str, metric: str) -> float | None:
        return ratio(self.value(key, configuration, metric), self.value(key, base, metric))


def check_same_traces(traces: Level) -> None:
    finished = {configuration: set() for configuration in traces.configurations}
    for key, configuration in traces.by_key:
        finished[configuration].add(key)
    common = set.intersection(*finished.values())
    if all(len(names) == len(common) for names in finished.values()):
        return
    print("The configurations did not finish the same traces, so their workload and suite numbers do not compare:")
    for configuration, names in finished.items():
        print(
            f"  {configuration}: {len(names)} traces, {len(names) - len(common)} of them missing from another configuration"
        )
    print(f"{len(common)} traces are in every configuration. Roll those up and compare again:")
    print("  study_status.py STUDY --common-traces STUDY/common-traces.json")
    print("  panthera rollup STUDY/study.json --formula FORMULA --study-list STUDY/common-traces.json --outdir OUTDIR")
    sys.exit(2)


def write_csv(directory: Path, name: str, data: Level, metrics: list[str], base: str) -> Path:
    path = directory / f"{name}.by_{data.level}.csv"
    extra = {"suite": [], "workload": ["suite", "weight"], "trace": ["workload", "suite", "weight"]}[data.level]
    others = [configuration for configuration in data.configurations if configuration != base]
    header = [data.level] + extra
    for metric in metrics:
        header += [f"{metric}:{configuration}" for configuration in data.configurations]
        header += [f"{metric}:{configuration}/{base}" for configuration in others]
    with open(path, "w", newline="") as compare_file:
        writer = csv.writer(compare_file)
        writer.writerow(header)
        for key in data.keys:
            row = [key] + [data.attribute(key, name) for name in extra]
            for metric in metrics:
                row += [data.value(key, configuration, metric) for configuration in data.configurations]
                row += [data.change(key, configuration, base, metric) for configuration in others]
            writer.writerow(["" if cell is None else cell for cell in row])
    return path


def print_suites(suites: Level, metrics: list[str], base: str) -> None:
    others = [configuration for configuration in suites.configurations if configuration != base]
    for metric in metrics:
        print(f"\n{metric} by suite (change against {base})")
        rows = [["suite", base] + others]
        for key in suites.keys:
            base_value = suites.value(key, base, metric)
            row = [key, "n/a" if base_value is None else f"{base_value:.4g}"]
            row += [percent(suites.change(key, configuration, base, metric)) for configuration in others]
            rows.append(row)
        print_table(rows)


def print_movers(data: Level, metric: str, base: str, top: int) -> None:
    """The rows whose metric moved the most against the baseline, in both directions."""
    for configuration in data.configurations:
        if configuration == base:
            continue
        changes = [(data.change(key, configuration, base, metric), key) for key in data.keys]
        changes = sorted((change, key) for change, key in changes if change is not None)
        if not changes:
            continue
        values = [change for change, _key in changes]
        print(
            f"\n{configuration} against {base}, {metric} by {data.level}: {len(changes)} {data.level}s, "
            f"min {percent(values[0])}, median {percent(statistics.median(values))}, max {percent(values[-1])}"
        )
        shown = changes if len(changes) <= 2 * top else changes[:top] + [(None, "...")] + changes[-top:]
        rows = [[data.level, base, configuration, "change"] + (["weight"] if data.level != "suite" else [])]
        for change, key in shown:
            if change is None:
                rows.append(["..."] + [""] * (len(rows[0]) - 1))
                continue
            row = [
                key,
                f"{data.value(key, base, metric):.4g}",
                f"{data.value(key, configuration, metric):.4g}",
                percent(change),
            ]
            if data.level != "suite":
                weight = number(data.attribute(key, "weight"))
                row.append("" if weight is None else f"{weight:.3f}")
            rows.append(row)
        print_table(rows)


def parse_expectation(expectation: str, configurations: list[str]) -> tuple[str, str]:
    """The (higher, lower) configurations of an expectation written as 'A>=B' or 'A<=B'."""
    match = EXPECT_RE.match(expectation)
    if not match:
        sys.exit(f"Cannot read --expect '{expectation}'. Write it as 'A>=B' or 'A<=B', with configuration names.")
    left, operator, right = match.groups()
    for name in (left, right):
        if name not in configurations:
            sys.exit(
                f"--expect '{expectation}': the study has no configuration {name} (it has {', '.join(configurations)})"
            )
    return (left, right) if operator == ">=" else (right, left)


def check_expectation(left: str, right: str, levels: list[Level], metric: str, tolerance: float, top: int) -> bool:
    held = True
    for data in levels:
        changes = sorted(
            (data.change(key, left, right, metric), key)
            for key in data.keys
            if data.change(key, left, right, metric) is not None
        )
        broken = [(change, key) for change, key in changes if change < 1 - tolerance / 100]
        if not broken:
            print(
                f"\nExpectation {left} >= {right} holds for all {len(changes)} {data.level}s (tolerance {tolerance}%)"
            )
            continue
        held = False
        print(
            f"\nEXPECTATION BROKEN: {left} >= {right} fails for {len(broken)} of {len(changes)} {data.level}s by more than {tolerance}%"
        )
        rows = [[data.level, right, left, "change"]]
        for change, key in broken[:top]:
            rows.append(
                [key, f"{data.value(key, right, metric):.4g}", f"{data.value(key, left, metric):.4g}", percent(change)]
            )
        print_table(rows)
        if len(broken) > top:
            print(f"  ... and {len(broken) - top} more, in the by_{data.level} CSV file")
    return held


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("rollup_directory", type=Path, help="directory holding the rollup.by_*.csv files")
    parser.add_argument(
        "--base", help="baseline configuration (default: `baseline` if the study has one, else the first by name)"
    )
    parser.add_argument(
        "--primary",
        default=DEFAULT_METRIC,
        metavar="COLUMN",
        help=f"rollup column that the rankings and --expect use (default: {DEFAULT_METRIC})",
    )
    parser.add_argument(
        "--metric",
        action="append",
        default=[],
        metavar="COLUMN",
        help="another rollup column to compare, in addition to the primary one; repeat for more",
    )
    parser.add_argument(
        "--expect",
        action="append",
        default=[],
        metavar="'A>=B'",
        help="configuration A must not be below B in the primary metric",
    )
    parser.add_argument(
        "--tolerance", type=float, default=0.5, metavar="PERCENT", help="how far --expect may be missed (default: 0.5)"
    )
    parser.add_argument(
        "--top", type=int, default=10, metavar="N", help="rows to print at each end of a ranking (default: 10)"
    )
    parser.add_argument("--name", default="compare", help="write NAME.by_{suite,workload,trace}.csv (default: compare)")
    parser.add_argument("--list-metrics", metavar="REGEX", help="print the rollup columns matching REGEX and exit")
    args = parser.parse_args(argv)

    directory = args.rollup_directory
    if args.list_metrics:
        pattern = re.compile(args.list_metrics)
        columns = read_rollup(directory, "trace")[0].keys()
        print("\n".join(column for column in columns if pattern.search(column) and "/" not in column))
        return 0

    metrics = [args.primary] + [metric for metric in args.metric if metric != args.primary]
    traces = Level(directory, "trace", metrics, args.base)
    check_same_traces(traces)
    base = traces.base
    workloads = Level(directory, "workload", metrics, base)
    suites = Level(directory, "suite", metrics, base)
    if len(traces.configurations) < 2:
        sys.exit(f"The study has one configuration, {base}, so there is nothing to compare")
    expectations = [parse_expectation(expectation, traces.configurations) for expectation in args.expect]

    print(
        f"{len(traces.configurations)} configurations ({', '.join(traces.configurations)}), baseline {base}: "
        f"{len(traces.keys)} traces, {len(workloads.keys)} workloads, {len(suites.keys)} suites"
    )
    # A workload's weight is the sum of its compared traces' weights. On a trace list whose weights
    # add up to 1 per workload that is the share of the workload that was compared. Lists with one
    # unit of weight per trace (Perf Check 500) have no such reading.
    weights = [number(workloads.attribute(key, "weight")) or 0 for key in workloads.keys]
    partial = [weight for weight in weights if weight < 0.99]
    if partial and max(weights) < 1.01:
        print(
            f"{len(partial)} of {len(workloads.keys)} workloads are covered by traces holding less than 99% of their weight, "
            "so their numbers are provisional (see the weight column)"
        )

    print_suites(suites, metrics, base)
    print_movers(workloads, metrics[0], base, args.top)
    print_movers(traces, metrics[0], base, args.top)

    held = all(
        [
            check_expectation(left, right, [workloads, traces], metrics[0], args.tolerance, args.top)
            for left, right in expectations
        ]
    )

    print()
    for data in (suites, workloads, traces):
        print(f"Wrote {write_csv(directory, args.name, data, metrics, base)}")
    return 0 if held else 3


if __name__ == "__main__":
    sys.exit(main())
