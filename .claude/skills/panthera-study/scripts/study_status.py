#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause

"""
Report how far a Panthera study has got.

    study_status.py STUDY_DIRECTORY [--common-traces LIST] [--list STATE]

Reads the study's jobs from study.json and each job's log, and prints per configuration
how many jobs are finished, running, failed, stopped or pending, the failure
messages grouped by cause, and an estimate of the time left.

A job is "finished" by the same rule `panthera cheetah.local` uses to decide
what to skip, so "not finished" here is exactly what a re-run would start.
"running" means a live `run_job` process exists for the job. "stopped" means
the log neither finished nor reported an error and no process is running it
(the job was killed).

--common-traces writes a trace list holding only the traces that are finished
in every configuration, for `panthera rollup --study-list`. A comparison
between configurations is only valid over that common set.

Needs only the Python standard library, so it runs outside the Nix shell.
"""

import argparse
import json
import os
import re
import statistics
import sys
from collections import Counter, defaultdict
from pathlib import Path

# The rules of panthera.cheetah.logfile.LogFile, which cheetah.local uses. They are repeated here
# because importing panthera.cheetah needs the Nix Python environment.
ERROR_RE = re.compile(r"^((Command )?Error.*)|^(Fatal.*)", re.I)
STARTED_RE = re.compile(r"Info:( .*?:)? End of elaboration. Starting simulation.")
STOPPED_RE = re.compile(r".*Simulation stopped by user.*|^Simulation complete: stopped by event stream processor.*")
SUCCESS_RE = re.compile(r".*All commands exited successfully.*")
WALL_RE = re.compile(r".*completed +: .* in [\d,]+ cpu sec \(([\d,]+) wall sec\)")

STATES = ["finished", "running", "failed", "stopped", "pending"]


def read_study(study_directory: Path) -> tuple[list[str], Path | None]:
    """Job files of the study, relative to the study directory, and the trace list it was created from."""
    with open(study_directory / "study.json") as study_file:
        commands = json.load(study_file)["cmd_pool"]
    # The command pool holds every job of the study. The job list file does not: after
    # `panthera study --extend` or `--rerun` it names only the jobs that run added.
    jobs = [os.path.normpath(os.path.join(command["directory"], command["name"] + ".json")) for command in commands]
    workloads = next(
        (command["meta"]["workloads"] for command in commands if command.get("meta", {}).get("workloads")), None
    )
    return jobs, Path(workloads) if workloads else None


def running_jobs(study_directory: Path) -> set[str]:
    """Job files that a live `run_job` process of this study is working on."""
    running = set()
    for process in Path("/proc").iterdir():
        if not process.name.isdigit():
            continue
        try:
            arguments = (process / "cmdline").read_bytes().decode(errors="ignore").split("\0")
            if "run_job" not in arguments and "panthera.run_job" not in arguments:
                continue
            cwd = Path(os.readlink(process / "cwd"))
        except OSError:
            # The process exited, or it belongs to another user.
            continue
        if cwd != study_directory and study_directory not in cwd.parents:
            continue
        running.update(argument for argument in arguments if argument.endswith(".json"))
    return running


def parse_log(log_path: Path) -> dict:
    """State of one job's log: whether it finished, its first error, its wall time."""
    result = {"exists": log_path.is_file(), "finished": False, "error": None, "wall_seconds": 0}
    if not result["exists"]:
        return result
    started = stopped = successful_exit = False
    with open(log_path, errors="ignore") as log_file:
        for line in log_file:
            if result["error"] is None and ERROR_RE.match(line):
                result["error"] = line.strip()
            if STARTED_RE.match(line):
                started = True
            elif STOPPED_RE.match(line):
                stopped = True
            elif SUCCESS_RE.match(line):
                successful_exit = True
            wall = WALL_RE.match(line)
            if wall:
                # A job can run several commands (branch-predictor warmup, then the simulation).
                result["wall_seconds"] += int(wall.group(1).replace(",", ""))
    result["finished"] = started == stopped and successful_exit and result["error"] is None
    return result


def classify(log: dict, is_running: bool) -> str:
    if is_running:
        return "running"
    if log["finished"]:
        return "finished"
    if not log["exists"]:
        return "pending"
    return "failed" if log["error"] else "stopped"


def error_cause(error: str) -> str:
    """The error message without the parts that differ from job to job."""
    cause = re.sub(r"\b\d\d:\d\d:\d\d\b ?", "", error)
    cause = re.sub(r"/\S+/", ".../", cause)
    return cause[:140]


def format_duration(seconds: float) -> str:
    if seconds < 90:
        return f"{seconds:.0f} s"
    if seconds < 5400:
        return f"{seconds / 60:.0f} min"
    return f"{seconds / 3600:.1f} h"


def print_table(rows: list[list[str]]) -> None:
    widths = [max(len(row[column]) for row in rows) for column in range(len(rows[0]))]
    for row in rows:
        print(
            "  ".join(
                cell.ljust(width) if index == 0 else cell.rjust(width)
                for index, (cell, width) in enumerate(zip(row, widths))
            )
        )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("study_directory", type=Path, help="study directory created by `panthera study`")
    parser.add_argument(
        "--common-traces",
        type=Path,
        metavar="LIST",
        help="write a trace list of the traces finished in every configuration, for `panthera rollup --study-list`",
    )
    parser.add_argument(
        "--list",
        choices=STATES,
        metavar="STATE",
        help=f"print the logs of the jobs in this state ({', '.join(STATES)})",
    )
    args = parser.parse_args(argv)

    study_directory = args.study_directory.resolve()
    jobs, workloads = read_study(study_directory)
    running = running_jobs(study_directory)

    states = {}
    logs = {}
    for job in jobs:
        logs[job] = parse_log((study_directory / job).with_suffix(".log"))
        states[job] = classify(logs[job], job in running)

    if args.list:
        for job in jobs:
            if states[job] == args.list:
                print(Path(job).with_suffix(".log"))
        return 0

    configurations = list(dict.fromkeys(str(Path(job).parent) for job in jobs))
    counts = {configuration: Counter() for configuration in configurations}
    finished_in = defaultdict(set)
    traces = set()
    for job in jobs:
        configuration, trace = str(Path(job).parent), Path(job).stem
        counts[configuration][states[job]] += 1
        traces.add(trace)
        if states[job] == "finished":
            finished_in[trace].add(configuration)
    common = sorted(trace for trace in traces if len(finished_in[trace]) == len(configurations))

    print(f"{study_directory.name}: {len(jobs)} jobs, {len(configurations)} configurations, {len(traces)} traces")
    print()
    rows = [["configuration"] + STATES]
    rows += [
        [configuration] + [str(counts[configuration][state]) for state in STATES] for configuration in configurations
    ]
    if len(configurations) > 1:
        rows.append(
            ["total"] + [str(sum(counts[configuration][state] for configuration in configurations)) for state in STATES]
        )
    print_table(rows)
    print()
    print(f"Traces finished in every configuration: {len(common)} of {len(traces)}")

    wall_times = [logs[job]["wall_seconds"] for job in jobs if states[job] == "finished" and logs[job]["wall_seconds"]]
    remaining = sum(1 for job in jobs if states[job] != "finished")
    if wall_times:
        median = statistics.median(wall_times)
        print(f"Median time of a finished job: {format_duration(median)} ({len(wall_times)} jobs)")
        if remaining and running:
            estimate = remaining * median / len(running)
            print(
                f"Estimated time left: {format_duration(estimate)}, for {remaining} unfinished jobs at {len(running)} running at a time"
            )
    if remaining and not running:
        print("No job of this study is running. `panthera cheetah.local` continues it from where it stopped.")

    causes = Counter()
    example = {}
    for job in jobs:
        if states[job] == "failed":
            cause = error_cause(logs[job]["error"])
            causes[cause] += 1
            example.setdefault(cause, Path(job).with_suffix(".log"))
    if causes:
        print()
        print("Failures by first error line:")
        for cause, count in causes.most_common():
            print(f"  {count:5d}  {cause}")
            print(f"         for example {example[cause]}")

    if args.common_traces:
        if workloads is None or not workloads.is_file():
            print(
                f"Cannot write {args.common_traces}: the study's trace list, {workloads}, is missing", file=sys.stderr
            )
            return 1
        with open(workloads) as workloads_file:
            subset = [trace for trace in json.load(workloads_file) if trace["name"] in set(common)]
        with open(args.common_traces, "w") as common_file:
            json.dump(subset, common_file, indent=1)
            common_file.write("\n")
        print()
        print(f"Wrote the {len(subset)} common traces to {args.common_traces}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
