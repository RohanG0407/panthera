---
name: panthera-study
description: Run a Panthera experiment end to end - compare simulator configurations or builds across traces and report what changed. Use this whenever the user wants to evaluate, measure, sweep or ablate a parameter, config or code change on workloads (Perf Check 500, the study list, their own traces), asks how a running study is going ("how many jobs are done", "is it done", "what failed"), wants results, speedups or IPC deltas from finished jobs, or asks which workloads gain or regress, even if they never say "study" or "cheetah". Covers defining the variants, picking traces, validating, launching on a machine without Slurm, monitoring, rolling up, comparing against a baseline, and finding outliers.
---

# Panthera study

A study runs every selected trace under every configuration, one simulation
(a "job") per pair, into `STUDY/<configuration>/<trace>.*`. The loop is:
pick traces, define the variants, validate, launch, monitor, roll up,
compare, then look at the outliers.

Studies are run from the directory that holds the study directory, not from
the checkout, so set two absolute paths first:

```bash
P=/abs/path/to/checkout/install/bin/panthera
SK=/abs/path/to/checkout/.claude/skills/panthera-study/scripts
```

The scripts in `$SK` need only `python3`, not the Nix shell.

## Three things that silently invalidate a result

1. **Jobs run the install, not the source tree.** Binaries, `.cfg` files and
   study files are read from an install directory. An edit has no effect
   until `make install`, and `make install` puts whatever is in the working
   tree, committed or not, into `install/`. `install/bin/amperesys --version`
   prints what the install was built from (commit, branch, and `DIRTY` for
   uncommitted changes); put that in the report. Do not reinstall into an
   install that a running study uses (`pgrep -a amperesys`): the jobs that
   start afterwards would run a different build than the ones before.
2. **Configurations compare only over the same traces.** While a study is
   running, or after some jobs fail, each configuration has finished a
   different set. Workload and suite numbers built from different traces are
   not a comparison. Step 6 handles this; do not skip it.
3. **A variant that does not load fails every one of its jobs.** Validate
   before launching (step 3). It takes about a minute.

Simulated results do not depend on host load or CPU placement: the same build
and configuration give the same numbers to the last digit. Load only changes
how long the study takes, so size it for throughput.

## 1. Choose the traces

| | Perf Check 500 | Study list |
|---|---|---|
| Trace list | `ampere_snippets/perf_check_500.json` | `ampere_traces/2024-study_list.json` |
| Measured per job | 20,000 instructions (10,000 to 30,000) | 10M instructions after warmup |
| Time per job | about 10 s | 25 to 55 min |
| Memory per job | about 0.2 GB | about 1.7 GB |
| Disk per job | about 15 MB (it saves an event stream) | under 1 MB |
| Study file to start from | `rtl_snippets_study.py` | `prefetch_headroom_study.py` (several configurations) or `core_study.py` |
| Core | Rogue only: pass `--soc rogue` | Domino, set in the study file |

Study files are in `install/config/cheetah/python/`. If you do not know where
the trace lists are on this machine, search for those two file names before
asking. `doc/user-guide/new-machine.md` has the download steps.

Perf Check 500 snippets are too short to support a performance claim. Single
snippets swing by a few percent from window effects alone. Use them to prove
that a variant runs and to see the direction of an effect. Conclusions come
from the study list. Its 4,332 traces times N configurations is days of CPU
time, so narrow it first:

```bash
$P tracing.filter_study_list --input-list LIST.json --output-list SUBSET.json \
    --match suite --include '^(CloudInfra|WebServices)$'
```

- `--match workload|trace|suite` picks the field the `--include`/`--exclude`
  patterns apply to. Perf Check 500 workload names carry a category prefix,
  such as `Graphs/gap-bc`, so do not anchor those with `^gap-bc`.
- `--workload-weights-sum 0.5` keeps each workload's heaviest traces up to
  half of its weight and rescales their weights to sum to 1 again.
  `--min-weight 0.05` drops light traces.
- Write `SUBSET.json` into the same directory as `LIST.json`. Trace paths in
  a list are relative to the list's own directory.

**The trace set fixes the core, so check the question still fits.** If the
user asks about a value "going from 6 to 8", look up what that parameter is
on the core this study will run (step 2). Rogue retires 4 uops per cycle and
Domino 6, so "6 to 8" on Perf Check 500 is not a comparison against a shipped
configuration. Say so, and either set the reference value explicitly or move
to the trace set whose core matches.

## 2. Define the variants

Copy the study file to start from (anywhere; a study file does not have to be
installed) and edit its `configurations` list. Each entry is one
configuration. For a study-list file:

```python
configurations = [
    {"configuration": "baseline", "more_core_args": []},
    {
        "configuration": "retire-8",                     # also the output directory
        "more_core_args": ["-sys.soc_0.core_0.gpc.uop_retire_width", "8"],
    },
    {
        "configuration": "no-prefetch",
        "more_core_args": [
            "-sys.soc_0.core_0:append-cfg", "{panthera_root}/config/model/core/pv/all_prefetchers_disabled.cfg",
        ],
    },
    {
        "configuration": "my-change",
        "panthera_root": "/abs/path/to/worktree/install",  # a different build
        "more_core_args": [],
    },
]
```

In `rtl_snippets_study.py` keep what the template's entry already has in
every entry you add: `"max_instructions": "{end_instructions}"` and the
`pv/base.cfg` argument at the start of `more_core_args`.

- `more_core_args` are plain simulator arguments. Look a parameter up on the
  config the study loads, which is `sys/<soc>.cfg` for the study list and
  `sys/<soc>-core-rtl.cfg` for the snippets. The value is on the line after
  the name:

  ```bash
  install/bin/amperesys -cfg install/config/model/sys/rogue-core-rtl.cfg -h | grep -A1 uop_retire_width
  ```

  `scope:append-cfg FILE` and `scope:override-cfg FILE` load a config file
  onto a scope; the syntax is in `doc/user-guide/parameters.md`.
- Name the reference configuration `baseline` when it is the unmodified
  core; the compare script uses it by default. When the reference is itself
  a modified core, give it a name that says so and pass `--base NAME` in
  step 6.
- **Comparing code changes:** build each version into its own install (a git
  worktree with its own `make install`) and point a configuration at it with
  `panthera_root`. One install cannot hold two builds, and rebuilding it
  between runs is how results get mixed up.
- Keep the edited file with the study's results. If it is worth keeping for
  good, add it to `src/ampere/config/cheetah/python/` and register it in
  `src/ampere/config/test/CMakeLists.txt` like its neighbours.

## 3. Validate and create the study

Run from the directory that should hold the study directory:

```bash
$P study STUDY_FILE.py --workloads /abs/path/SUBSET.json --name NAME \
    --run parallel --dryrun --validate 20000 --run-validate serial
    # Perf Check 500: add --soc rogue
```

`--validate 20000` runs one job of 20,000 instructions per configuration and
stops with the failing logs (under `NAME/_validate/`) if a configuration does
not load. `--dryrun` then writes the job files without running them. The
flags are not optional here:

- `--workloads` must be an absolute path. A relative one is resolved from
  inside the study directory and every trace is reported missing.
- `--run parallel` without `--dryrun`, and `--run-validate parallel`, end
  each job by copying its outputs to Ampere's Slurm cluster. Anywhere else
  that marks every job failed.
- Perf Check 500 needs `--soc rogue`. Its cache preloads do not fit the other
  cores: most tests fail on `domino` and all of them on `siryn` and `nebula`.

`$P study STUDY_FILE.py --help` lists the file's own options (`$P study -h`
does not). To confirm a variant took effect, look for its arguments in
`NAME/<configuration>/<trace>.json`.

To add a configuration to an existing study later, add it to the file and run
the same command with `--extend`. Only the new jobs are created, and the
earlier results stay.

## 4. Size and launch

The machines are shared. Check what is free now, not what was free earlier:

```bash
nproc; uptime; free -g; ps -eo comm | sort | uniq -c | sort -rn | head
```

A job is the simulator piped into the event processor plus decompression,
about 1.3 CPUs. Run `min((0.8 * nproc - 1-minute load) / 1.3, available GB /
GB per job)` jobs at a time, with the memory from the table in step 1, and
check that the disk has room for jobs times disk per job. Other batch work
(simulations, compiles) only slows the study down. If a server under a load
generator is running (`wrk`, `memtier`, `mutilate` and the like), someone is
measuring latency there: ask before taking the cores.

A study outlives the session, so start it in tmux:

```bash
tmux new-session -d -s NAME -c "$PWD" \
    "$P cheetah.local NAME --jobs N --workloads /abs/path/SUBSET.json 2>&1 | tee NAME.local.log"
```

- `--workloads` runs each workload's heaviest trace first, so a study that is
  stopped early still covers every workload.
- `--jobs` defaults to three quarters of all CPUs whatever else is running,
  so always pass it.
- `--numa-node N` keeps the jobs on one NUMA node.

Running the same command again continues the study: finished jobs are
skipped, failed and killed ones run again. Check that the first jobs get
going (step 5) before leaving it. If the tmux session is gone straight away,
the runner died at startup and `NAME.local.log` says why.

## 5. Monitor

```bash
python3 $SK/study_status.py NAME
```

It prints, per configuration, the jobs that are finished, running, failed,
stopped (killed before finishing) and pending, the failures grouped by their
first error line with an example log, the median job time, and the time left
at the current number of running jobs. `--list failed` prints the logs of
the jobs in a state.

When the user asks "is it done" or "how many are done", run it and report
the table's totals, the failures, and the estimate. To be told when it
finishes, wait on the tmux session instead of re-running the script in a
loop:

```bash
until ! tmux has-session -t NAME 2>/dev/null; do sleep 60; done
```

Read one example log per failure group before retrying. Causes seen so far:

| First error line | Cause |
|---|---|
| `interrupted, exiting` | The run was killed. Re-running `cheetah.local` restarts these. |
| `override-cfg did not override any config-scope` | The config file targets a module this core does not have (for example the prefetcher-disable files on Siryn). |
| `Not all parameters were matched` | A parameter name does not exist on this core. Check it with `amperesys ... -h`. |
| `Unexpectedly evicted valid line during L2C preload` | Perf Check 500 on a core other than Rogue. |

## 6. Roll up and compare

A study does not have to be complete: compare whatever is finished in every
configuration.

```bash
python3 $SK/study_status.py NAME --common-traces NAME/common-traces.json
$P rollup NAME/study.json --formula "$(dirname $P)/../config/rollup/rollup_formula.py" \
    --study-list NAME/common-traces.json --outdir NAME
python3 $SK/study_compare.py NAME --expect 'A>=B'
```

- The first command writes the list of traces that every configuration
  finished. `--study-list` restricts the rollup to them. `study_compare.py`
  refuses a rollup whose configurations cover different traces.
- Always pass `--outdir`; the default is a directory named after the study
  under the current directory, which is rarely the study directory. The
  rollup's many "not in dataframe, using 0" warnings are harmless.
- The rollup writes `rollup.by_trace.csv`, `rollup.by_workload.csv` (traces
  combined by weight) and `rollup.by_suite.csv` (geometric mean of the
  workloads). The compare script prints the change against the baseline by
  suite, the workloads and traces that moved most in each direction, and
  writes `compare.by_{suite,workload,trace}.csv` with every row.
- The primary metric is IPC, `sys.soc_0.core_0.ipc`. `--metric COLUMN`
  (repeatable) adds columns next to it; `--primary COLUMN` replaces it for
  the rankings and `--expect`. Find column names with `--list-metrics REGEX`,
  for example `--list-metrics 'mpki$'`.
- On the study list, a workload's `weight` column is the share of its weight
  held by the traces that were compared. Below 1, the workload's number is
  provisional; the script counts how many are. On Perf Check 500 every trace
  weighs 1, so the column is just the number of traces.

**State what must be true and check it.** Most experiments imply an ordering:
an oracle cannot lose to the thing it idealizes, a larger structure should
not hurt, an identical build must match exactly (`--tolerance 0`). Pass each
as `--expect 'A>=B'`. The script checks it per workload and per trace and
exits with 3 when it breaks. How to read a break depends on the trace set:

- On the study list, a break beyond the default 0.5% is usually a modelling
  bug or a variant that is not doing what its name says. It is worth more
  attention than the headline number.
- On Perf Check 500, a 20,000-instruction window moves by a few percent when
  a handful of branch flushes land differently. Use `--tolerance 3`, and
  treat a single-trace break as real only when it is large or the workload
  breaks too.

## 7. Report

Lead with the answer to the question the user asked, then the evidence:

- What was compared: the configurations in one line each, the build each ran
  (`amperesys --version`), the trace set, and how many traces and workloads
  the numbers cover out of how many were launched.
- If the reference is not the shipped configuration of that core, or the
  question assumed a value the core does not have, say it before the numbers.
- The suite table, then the workloads that moved most, both directions.
- Broken expectations and failed jobs, with the example log. Never fold these
  into a footnote.
- Where the files are: the study directory and the `compare.*.csv` files.

Say plainly when a number is provisional (a partial study, a Perf Check 500
run, a workload with low weight coverage).

## 8. Look into an outlier

Start with what the study already wrote, before re-running anything:

- `NAME/<configuration>/<trace>.summary.csv` has about 1,500 counters per
  job, and they are all in the rollup. See what moved along with IPC (cache
  misses, mispredicts, flushes, stalls, prefetch counts) with
  `study_compare.py NAME --name outlier --metric COLUMN ...`. `--name` keeps
  this pass from overwriting the `compare.*.csv` files of the report.
- `NAME/<configuration>/<trace>.ts.csv.gz` is the same counters sampled at
  intervals through the run (every 30,000 instructions on the study list). It
  shows whether the gap is uniform or one phase.
- `NAME/<configuration>/<trace>.json` holds the job's exact command lines
  under `cmds`. Run the simulator one by hand to reproduce a single job, and
  capture an event stream for a window of it as
  `doc/user-guide/debugging.md` describes (`+capture`, `--start`, `--stop`).
  `doc/analysis/catscan.md` and `doc/analysis/events-tracing.md` cover the
  viewers.
