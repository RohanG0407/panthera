# Running the DeathStarBench prefetcher study

How to build this fork's `main`, run it on the DeathStarBench traces (Social Network, Hotel Reservation,
Media Service), and the configurations the study runs.

Use this fork, not Ampere's https://github.com/AmpereComputing/panthera: Ampere's cannot read the traces'
TLB invalidations from other cores, has no `l2c.warm_l1_bits`, and its oracle prefetchers do not work on
these traces.

## 1. Build

You need Linux, `sudo` once (to install Nix) and about 23 GB of disk. Install Nix, then open a new terminal:

```bash
sh <(curl -L https://nixos.org/nix/install) --daemon
```

Clone and build:

```bash
git clone https://github.com/RohanG0407/panthera.git
cd panthera
nix-shell --run 'make install JOBS=32'      # JOBS: about 80% of nproc
```

The first `nix-shell` downloads the toolchain, which takes a while. The build installs to `install/`.

## 2. Check the build

```bash
nix-shell --run 'make unit-test JOBS=32'
./install/bin/panthera sim install/bin/amperesys -cfg install/config/model/sys/siryn.cfg \
    -sys.soc_0.core_0.instruction_stream_name src/ampere/core/test/dhrystone.is.xz \
    -sys.soc_0.core_0.gpc.max_instructions 200000
```

The tests end with `100% tests passed, 0 tests failed out of 39`. The simulation takes under a minute and
prints `Simulator measurement :  424,046 cycles,  200,001 instructions,  0.472 IPC`.

## 3. Get the traces

The trace packages are on the lab's Panthera machine (beckham), in `~/Documents/dsb-tracing/export/`:
`socialp2-r33-traces.tar` (12.5 GB), `hotelp2k-r88-traces.tar` (15.4 GB) and `mediap2k-r25-traces.tar`
(18.9 GB), each with a `.sha256`. Check and unpack one:

```bash
sha256sum -c socialp2-r33-traces.tar.sha256 && tar -xf socialp2-r33-traces.tar
```

A package has 80 windows: 40 snapshots of the workload on a pool of two vCPUs, one window a vCPU. Each
window is simulated on its own, on one core: a snapshot's two windows are two separate runs, put together
only when the speedups are worked out (section 6). So the simulation leaves out what the two cores did to
each other, sharing the system cache and memory bandwidth; each run has them to itself.
`windows/vV-NNN/` holds vCPU V of snapshot NNN: the instruction stream `vcpuV_0.is.xz` (20M instructions
of warm-up, then 50M measured), the memory stream `vcpuV_0.ms.xz` and branch predictor state
`vcpuV_0.bpu_warmup.json.gz` that warm the caches and predictor first.

## 4. Run one window

From the window's directory (shown for vCPU 0; vCPU 1 uses `vcpu1_0.*`), this runs `base`:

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

A run takes 3 to 7 hours on one core and about 1 GB of memory, so run many windows side by side, up to
about 80% of the cores. Keep `XZ_DEFAULTS=-T1`: without it xz decompresses ahead on many threads and can
hold the whole 3 GB stream in memory. For a quick test, `$C.gpc.max_instructions 1000000` runs the
warm-up and the first 1M measured instructions (about 30 minutes).

It writes `vcpu0_0.summary.csv` (all 1,466 counters over the 50M measured instructions), `vcpu0_0.ts.csv`
(the same every 10 microseconds) and `vcpu0_0.sim.log`.

## 5. The configurations

The core is AmpereOne's (Siryn SoC, Furiosa core) in Panthera's one-core study setup, `sys/siryn.cfg`. The
run sets the L1I to 64 KB with 16 ways and the L2 to 1 MB (8 banks, 8 ways); the L1D is 64 KB with 4
ways. As shipped, Furiosa has PCP at the L1D, BOP at the L2 (on data, instruction fetches and page-table
walks) and no L1I prefetcher.

**Prefetchers.** Each configuration replaces the two `prefetcher:override-cfg` lines of section 4 with
these arguments (`L1` is `$C.lsu.prefetcher:override-cfg`, `L2` is `$C.l2c.prefetcher:override-cfg`,
paths under `$M/core/`). `DO` is BOP on data only: `$C.l2c.prefetcher.prefetch_data_only true
$C.l2c.prefetcher.prefetch_fill_data_only true $C.l2c.prefetcher.bop_iside_spatial false`.

```
base      L1 lsu_prefetchers/none.cfg   L2 l2c_prefetchers/none.cfg     no data prefetchers
pf1       L2 l2c_prefetchers/none.cfg                                   PCP only
pf2d      L1 lsu_prefetchers/none.cfg   DO                              BOP only, data only
pf3       $C.l2c.prefetcher.prefetch_data_only false                    the core as it ships
pf3d      DO                                                            PCP and BOP, data only
pf4d-l2   L1 lsu_prefetchers/none.cfg   $C.l2c.prefetcher:append-cfg l2c_prefetchers/bop_all.cfg   DO
                                                                        aggressive BOP only
pf4d      $C.l2c.prefetcher:append-cfg l2c_prefetchers/bop_all.cfg   DO
                                                                        PCP and aggressive BOP
pf8r      L1 lsu_prefetchers/oracle.cfg L2 l2c_prefetchers/none.cfg     L1D oracle
pf9       L1 lsu_prefetchers/none.cfg   L2 l2c_prefetchers/oracle.cfg   L2 oracle, data
pf9p      L2 l2c_prefetchers/oracle.cfg                                 PCP and L2 oracle
pf89      L1 lsu_prefetchers/oracle.cfg L2 l2c_prefetchers/oracle.cfg   both oracles
pf10      L1 lsu_prefetchers/none.cfg   L2 l2c_prefetchers/oracle.cfg   $C.l2c.prefetcher.include_code true
                                                                        L2 oracle, code and data
```

Aggressive BOP (`bop_all.cfg`, from Ampere's `core/furiosa/aggressive.cfg`) adds next-line, spatial and
second-best-offset prefetches to BOP. The oracles read the coming accesses from the trace. pf9p and pf89
understate the L2 oracle: it prefetches only when a demand request reaches the L2, and an L1D prefetcher in
front leaves it fewer of those.

**Cache-size sweep, no prefetchers.** `base` with one cache changed in section 4's command. The L2's record
of the L1s follows the L1: `warm_l1i_sets` or `warm_l1d_sets` = size / 64 / ways.

```
base-l1i16     L1I 16 KB, 16 ways     icf.cache.size 16384, warm_l1i_sets 16
base-l1i32     L1I 32 KB, 16 ways     icf.cache.size 32768, warm_l1i_sets 32
base-l1i128    L1I 128 KB, 32 ways    icf.cache.size 131072, icf.cache.ways 32, warm_l1i_sets 64, warm_l1i_ways 32
base-l1d32     L1D 32 KB, 4 ways      lsu.l1d_cache.size 32768, warm_l1d_sets 128
base-l1d128    L1D 128 KB, 4 ways     lsu.l1d_cache.size 131072, warm_l1d_sets 512
base-l2-512k   L2 512 KB, 8 ways      bank size 65536
base-l2-2m     L2 2 MB, 8 ways        bank size 262144
base-l2-4m     L2 4 MB, 8 ways        bank size 524288
```

The 128 KB L1I has 32 ways because at 16 a way would be 8 KB, and a way bigger than a 4 KB page can hold
one physical line in two sets, which the simulator does not allow (it stops on an inclusion check).

## 6. The statistics

Every run collects all of the simulator's counters, so nothing has to be turned on:

- `vcpuV_0.summary.csv`: one row, 1,466 counters over the 50M measured instructions: the core, PMU events,
  the L1I, L1D, L2 and TLBs, both prefetchers, the system cache, memory, and the top-down split of issue
  slots.
- `vcpuV_0.ts.csv`: the same counters every 10 microseconds of simulated time.
- `vcpuV_0.sim.log`: the cycle count at every millionth instruction (`Heartbeat` lines) and the warm-up's
  statistics.

The study reports these, from `summary.csv`. Counter names are given without their `sys.soc_0.core_0.`
prefix, and "/1K" is per 1,000 committed instructions (`gpc.instruction_commit`):

```
statistic                          counters
IPC                                gpc.instruction_commit / gpc.cycle
IPC of user and of kernel code     gpc.instruction_commit_measurement_EL0 / gpc.cycle_measurement_EL0, and _EL1
kernel share of instructions       ..._measurement_EL1 over EL0 + EL1
L1I misses /1K                     pmu.l1i_cache_refill
L1D misses /1K, demand loads       pmu.l1d_cache_lmiss_rd
L1D refills /1K, with prefetches   pmu.l1d_cache_refill_rd + pmu.l1d_cache_refill_prfm
L2 code misses /1K                 pmu.l2i_cache_lmiss
L2 data misses /1K, demand         pmu.l2d_cache_lmiss_rd
L2 refills /1K                     pmu.l2d_cache_refill
branch mispredicts /1K             pmu.br_mis_pred_retired
DRAM reads /1K                     pmu.bus_access_rd (the core's reads past its L2, prefetches included)
L2 bank conflicts /1K              l2c.needed_banks_busy
L1D prefetches /1K                 lsu.prefetcher.launch
  share used, share late (PCP)     lsu.prefetcher.pcp.demand_hit_cacheline, .pcp.demand_hit_ofb, over .pcp.fill
L2 prefetches /1K                  l2c.prefetcher.launch
  share used                       l2c.prefetcher.hit over l2c.prefetcher.fill
oracle requests it could not place l2c.prefetcher.context_unknown (or lsu.) over .trigger
top-down shares of issue slots    tda.l1.backend, tda.l2.backend_memory, tda.l2.backend_core,
                                   tda.l2.frontend_latency (from Panthera's rollup, below)
```

The top-down shares are not columns of `summary.csv`: Panthera's rollup works them out from it, into
`rollup.by_trace.csv` in the current directory:

```bash
$PANTHERA/bin/panthera rollup --summary-csv vcpu0_0.summary.csv --formula $PANTHERA/config/rollup/rollup_formula.py
```

Speedup of a configuration over `base` is worked out per window pair: a snapshot's two windows make a pair,
and a pair's CPI weights each vCPU's CPI by the instructions that vCPU ran over the 40 snapshots
(`snapshot/insn_count.txt` in the package). The speedup is the mean over the 40 pairs of base's pair CPI
over the configuration's, minus 1, with a 95% interval of 1.96 standard errors. "Misses removed per 100
prefetches" is base's misses minus the configuration's, per 100 prefetches launched.
