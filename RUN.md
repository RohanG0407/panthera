# Running the DeathStarBench prefetcher study

How to build this fork's `main`, check it, and run the DeathStarBench prefetcher and cache-size study on
the Social Network, Hotel Reservation and Media Service traces: on one machine, or on TACC Vista.

Use this fork (https://github.com/RohanG0407/panthera), not Ampere's
(https://github.com/AmpereComputing/panthera). Ampere's version cannot read the TLB invalidations that the
traces record from other cores, has no `l2c.warm_l1_bits` (which keeps the L2's record of the L1s' lines
right during the offline warm-up), and its oracle prefetchers do not work on these traces. `main` has:

- `d630881`: TLB invalidations from other cores, `l2c.warm_l1_bits`, and simulator speed-ups.
- `6dd3a65`, `7a56d8e`: the oracle prefetchers skip wrong-path requests and find each request in the trace.
- `fb242e2`: the L1D oracle asks the L1D which lines it holds. Before it, it never prefetched a line again
  once the line had been filled.
- `0b7d259`: the L2 oracle with code (`include_code`) looks a code request up near the core. Before it, it
  could jump millions of instructions ahead, and crashed on some windows.
- `c34b2bd`: a two-core siryn system (`sys/siryn-two-core.cfg`). The study below uses one core.

## 1. Build

You need Linux with `sudo` (to install Nix), about 23 GB of disk for the checkout and build, and network
access to github.com and nixos.org. Install Nix once, with the multi-user installer, then open a new
terminal:

```bash
sh <(curl -L https://nixos.org/nix/install) --daemon
```

Clone and build `main`:

```bash
git clone https://github.com/RohanG0407/panthera.git
cd panthera
nix-shell --run 'make install JOBS=32'
```

Set `JOBS` to about 80% of `nproc`. The first `nix-shell` downloads the whole toolchain, which takes a while.
The build goes to `cmake-build-release/` and installs to `install/`: `install/bin/panthera` (the launcher),
`install/bin/amperesys` (the simulator), `install/bin/bobcat` (the branch-predictor-only simulator) and
`install/config/` (the configurations simulations read). `doc/user-guide/new-machine.md` has more on the
setup, and direnv if you want `make` to work without `nix-shell --run`.

## 2. Check the build

```bash
nix-shell --run 'make unit-test JOBS=32'
./cmake-build-release/src/ampere/core/test/core_unit --gtest_filter='*Oracle*'
```

The first ends with `100% tests passed, 0 tests failed out of 39` (about 2 minutes). The second runs the
oracle prefetcher tests and ends with `[  PASSED  ] 15 tests.`

Then one short simulation of the trace that ships with the repo:

```bash
./install/bin/panthera sim install/bin/amperesys -cfg install/config/model/sys/siryn.cfg \
    -sys.soc_0.core_0.instruction_stream_name src/ampere/core/test/dhrystone.is.xz \
    -sys.soc_0.core_0.gpc.max_instructions 200000
```

It takes under a minute and prints `Simulator measurement :  424,046 cycles,  200,001 instructions,  0.472
IPC`. `panthera` enters
the Nix environment itself, so it does not need `nix-shell`.

## 3. Get the traces

The traces are three packages, one a workload, on the lab's Panthera machine (beckham) in
`~/Documents/dsb-tracing/export/`:

```
socialp2-r33-traces.tar   12.5 GB   Social Network
hotelp2k-r88-traces.tar   15.4 GB   Hotel Reservation
mediap2k-r25-traces.tar   18.9 GB   Media Service
```

Each has a `.sha256` beside it. Unpack and check one:

```bash
sha256sum -c socialp2-r33-traces.tar.sha256
tar -xf socialp2-r33-traces.tar
cd socialp2-r33-traces && sha256sum --quiet -c SHA256SUMS
```

A package holds 80 windows: 40 snapshots of the workload running on a pool of two vCPUs, one window a
vCPU. `windows/vV-NNN/` holds vCPU V of snapshot NNN:

- `vcpuV_0.is.xz`: the instruction stream, 70M instructions: 20M of warm-up, then 50M measured.
- `vcpuV_0.ms.xz`: the memory stream of the 100M instructions before the window, which warms the L2 and the
  system cache before the simulation starts.
- `vcpuV_0.bpu_warmup.json.gz`: the branch predictor's state after those 100M instructions, made by bobcat
  from `vcpuV_0.bs.xz`, their branch stream.

Each package's `README.md` says how its traces were made, and `CLUSTER.md` how to run them on Vista.

## 4. Run one window

From the window's directory, with `PANTHERA` set to your `install/` (shown for vCPU 0; vCPU 1 uses
`vcpu1_0.*`):

```bash
PANTHERA=~/panthera/install
C=-sys.soc_0.core_0
M=$PANTHERA/config/model
cd socialp2-r33-traces/windows/v0-001
XZ_DEFAULTS=-T1 $PANTHERA/bin/panthera sim $PANTHERA/bin/amperesys -cfg $M/sys/siryn.cfg \
    $C.instruction_stream_name vcpu0_0.is.xz \
    $C.gpc.max_instructions 70010001 \
    $C.icf.cache.size 65536 $C.icf.cache.ways 16 \
    $C.lsu.l1d_cache.size 65536 $C.lsu.l1d_cache.ways 4 \
    '-~sys\.soc_0\.core_0\.l2c\.banks\.bank_[0-9]+\.size' 131072 \
    $C.lsu.prefetcher:override-cfg $M/core/lsu_prefetchers/none.cfg \
    $C.l2c.prefetcher:override-cfg $M/core/l2c_prefetchers/none.cfg \
    $C.l2c.warm_l1_bits true \
    $C.l2c.warm_l1i_sets 64 $C.l2c.warm_l1i_ways 16 \
    $C.l2c.warm_l1d_sets 256 $C.l2c.warm_l1d_ways 4 \
    -sys.soc_0.warmup_ms vcpu0_0.ms.xz $C.bpu.warmup_file vcpu0_0.bpu_warmup.json.gz \
    -- -i 10us @base.cfg +summarize --timeseries vcpu0_0.ts.csv --summary vcpu0_0.summary.csv \
    > vcpu0_0.sim.log 2>&1
```

That is `base`: no data prefetchers. The two `prefetcher:override-cfg` lines are what the configurations
below change. The run is single-threaded (1.1 to 1.4 cores with the trace decompression and the event
processor) and uses about 1 GB of memory. A window takes 3 to 7 hours on an Ampere Altra and 1 to 2 hours
on a Vista Grace node, so run windows side by side, up to about 80% of the cores.

`XZ_DEFAULTS=-T1` matters: without it, xz decompresses the stream ahead of the simulator on many threads
and holds up to the whole 3 GB of it in memory.

## 5. The configurations

The simulated core is AmpereOne's (the Siryn SoC, Furiosa core) in Panthera's one-core study setup
(`sys/siryn.cfg`): 3.0 GHz, 512 KB system cache, the core-study memory model. The run sets the L1I to
64 KB with 16 ways and the L2 to 1 MB (8 banks of 128 KB, 8 ways); the L1D is AmpereOne's 64 KB with 4
ways. As shipped, Furiosa has PCP at the L1D, BOP at the L2 (on data, instruction fetches and page-table
walks), and no L1I prefetcher.

Prefetcher configurations, as the arguments that replace the two `prefetcher:override-cfg` lines of
section 4 (`L1` is `$C.lsu.prefetcher:override-cfg`, `L2` is `$C.l2c.prefetcher:override-cfg`, paths under
`$M/core/`; `DO` is BOP on data only: `$C.l2c.prefetcher.prefetch_data_only true
$C.l2c.prefetcher.prefetch_fill_data_only true $C.l2c.prefetcher.bop_iside_spatial false`):

```
base      L1 lsu_prefetchers/none.cfg   L2 l2c_prefetchers/none.cfg     no data prefetchers
pf1       L2 l2c_prefetchers/none.cfg                                   PCP only
pf2d      L1 lsu_prefetchers/none.cfg   DO                              BOP only, data only
pf3       $C.l2c.prefetcher.prefetch_data_only false                    the core as it ships
pf3d      DO                                                            PCP and BOP, BOP data only
pf4d-l2   L1 lsu_prefetchers/none.cfg   $C.l2c.prefetcher:append-cfg l2c_prefetchers/bop_all.cfg   DO
                                                                        aggressive BOP only, data only
pf4d      $C.l2c.prefetcher:append-cfg l2c_prefetchers/bop_all.cfg   DO
                                                                        PCP and aggressive BOP
pf8r      L1 lsu_prefetchers/oracle.cfg L2 l2c_prefetchers/none.cfg     L1D oracle
pf9       L1 lsu_prefetchers/none.cfg   L2 l2c_prefetchers/oracle.cfg   L2 oracle, data
pf9p      L2 l2c_prefetchers/oracle.cfg                                 PCP and L2 oracle
pf89      L1 lsu_prefetchers/oracle.cfg L2 l2c_prefetchers/oracle.cfg   both oracles
pf10      L1 lsu_prefetchers/none.cfg   L2 l2c_prefetchers/oracle.cfg   $C.l2c.prefetcher.include_code true
                                                                        L2 oracle, code and data
```

"Aggressive BOP" is `bop_all.cfg`, from Ampere's `core/furiosa/aggressive.cfg` ("Aggressive config for
low core-count studies"): next-line, spatial and second-best-offset prefetches on top of BOP.

Cache-size sweep: `base`'s prefetcher arguments, with one cache changed in section 4's command. The L2's
record of the L1s (`warm_l1i_sets`, `warm_l1d_sets`) follows the L1: sets = size / 64 / ways.

```
config         L1I                L1D              L2                 change in section 4's command
base-l1i16     16 KB, 16 ways     64 KB            1 MB               icf.cache.size 16384, warm_l1i_sets 16
base-l1i32     32 KB, 16 ways     64 KB            1 MB               icf.cache.size 32768, warm_l1i_sets 32
base-l1i128    128 KB, 32 ways    64 KB            1 MB               icf.cache.size 131072, icf.cache.ways 32,
                                                                      warm_l1i_sets 64, warm_l1i_ways 32
base-l1d32     64 KB              32 KB, 4 ways    1 MB               l1d_cache.size 32768, warm_l1d_sets 128
base-l1d128    64 KB              128 KB, 4 ways   1 MB               l1d_cache.size 131072, warm_l1d_sets 512
base-l2-512k   64 KB              64 KB            512 KB, 8 ways     bank size 65536
base-l2-2m     64 KB              64 KB            2 MB, 8 ways       bank size 262144
base-l2-4m     64 KB              64 KB            4 MB, 8 ways       bank size 524288
```

The 128 KB L1I has 32 ways because a way bigger than a 4 KB page could hold one physical line in two sets,
which the L2's record of the L1I's lines does not allow: at 16 ways the simulation stops on an inclusion
check.

Each package's `cluster/run-window.sh` has every one of these as a case, and is the reference if this
list and it ever differ.

## 6. Run all of it on TACC Vista

Vista has no Nix, so the runs use a container image of the Panthera build. Make it on a machine with Nix,
from the `install/` of section 1 (with the package's `cluster/make-image.py`):

```bash
python3 socialp2-r33-traces/cluster/make-image.py ~/panthera/install panthera-COMMIT.oci.tar panthera:COMMIT
sha256sum panthera-COMMIT.oci.tar > panthera-COMMIT.oci.tar.sha256
```

where `COMMIT` is `git rev-parse --short HEAD` of the checkout. Each package's `cluster/settings.sh` names
the image it uses (`IMAGE` and `SIF`); the one beckham built for this study is `panthera-4040ffa.oci.tar`,
from `main` at `4040ffa` (later commits that change only documentation give the same simulator). Copy the
package tars and the image to `$WORK` on Vista, then follow each package's `CLUSTER.md`:
`setup.slurm` builds the Apptainer image and runs a short check against the runs made on beckham, and
`sims.slurm` runs the windows, one node per array task, all of a task's runs at once.

The whole study is 4,240 runs on 36 nodes, about 2 hours (Social Network's `base`, `pf1`, `pf2d`, `pf3d`,
`pf4d-l2`, `pf4d` and `pf9` have run already). From each package's `cluster/` directory:

```bash
# socialp2-r33-traces/cluster: 1,040 runs, 9 nodes
CONFIGS="pf89 pf10 pf8r pf9p pf3 base-l1i16 base-l1i32 base-l1i128 base-l1d32 base-l1d128 base-l2-512k base-l2-2m base-l2-4m" \
    sbatch -A YOUR_PROJECT --array=0-8 sims.slurm
# hotelp2k-r88-traces/cluster: 1,600 runs, 13 nodes
CONFIGS="pf89 pf10 pf8r pf9p pf9 pf3 pf3d pf4d pf4d-l2 pf2d pf1 base base-l1i16 base-l1i32 base-l1i128 base-l1d32 base-l1d128 base-l2-512k base-l2-2m base-l2-4m" \
    sbatch -A YOUR_PROJECT --array=0-12 sims.slurm
# mediap2k-r25-traces/cluster: 1,600 runs, 14 nodes
CONFIGS="pf89 pf10 pf8r pf9p pf9 pf3 pf3d pf4d pf4d-l2 pf2d pf1 base base-l1i16 base-l1i32 base-l1i128 base-l1d32 base-l1d128 base-l2-512k base-l2-2m base-l2-4m" \
    sbatch -A YOUR_PROJECT --array=0-13 sims.slurm
```

Run `qlimits` on a login node first: if you may not have 36 `gg` nodes at once, the rest wait in the queue.

## 7. What a run writes

In the window's directory (on Vista, `OUT/CONFIG/WINDOW/`):

- `vcpuV_0.summary.csv`: all of the simulator's counters (1,466) over the 50M measured instructions: core,
  PMU events, L1I, L1D, L2 and TLBs, both prefetchers, the system cache, memory and the top-down stall
  split.
- `vcpuV_0.ts.csv`: the same counters every 10 microseconds of simulated time.
- `vcpuV_0.sim.log`: the simulator's log, with the cycle count at every millionth instruction
  (`Heartbeat` lines) and the warm-up's statistics.

`cluster/collect.py OUT results.csv` collects a results directory into one row a run (instructions, IPC
overall and for user and kernel code, L1I, L1D and L2 misses and branch mispredicts per 1,000
instructions) and prints each configuration's speedup over `base`: the mean over the 40 window pairs of
base's CPI over the configuration's, minus 1, where a pair's CPI weights its two vCPUs by the instructions
each ran over the 40 snapshots, with a 95% interval of 1.96 standard errors.
