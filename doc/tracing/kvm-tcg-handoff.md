# KVM / Non-icount to TCG `-icount` Snapshot Handoff

On an ARM64 Linux host, booting a full OS image, loading datasets, and warming up
a workload under `-accel tcg -icount 0` can take tens of minutes to hours. With
Panthera's patched `tracing-qemu` (QEMU 8.0.0), you can boot, load, warm up, and
`savevm` at native speed under `-accel kvm` (or multi-threaded `-accel tcg,thread=multi`),
and then restore that snapshot into `-accel tcg -icount 0 -singlestep` with
`libinstruction_tracer.so` for instruction trace capture.

## Required Machine & CPU Options

Both the **save** (KVM or MTTCG) and **restore** (TCG `-icount 0`) runs must use
a compatible machine and device topology:

| Option | KVM Save | TCG `-icount` Restore | Why |
|---|---|---|---|
| Machine | `-M virt,gic-version=3,its=off` | `-M virt,gic-version=3,its=off` | `gic-version=3` matches modern ARM64 hosts (GICv3). **`its=off` is required** for KVM→TCG because KVM's in-kernel ITS and QEMU TCG's emulated ITS use incompatible IMPDEF in-RAM table formats (8-byte vs 16-byte entries); with `its=off`, PCI devices use standard GICv3 SPIs. |
| CPU | `-cpu host,kvm-steal-time=off` | `-cpu neoverse-n1` (match host ISA) | **`kvm-steal-time=off` is required** because KVM's default `kvm-steal-time=on` creates an extra `"pvtime"` RAMBlock that does not exist under TCG. Choose a TCG `-cpu` matching the host CPU's ISA features (e.g., `neoverse-n1` on Ampere Altra / Altra Max, or `max` with matching feature flags). |
| Accelerator | `-accel kvm` (or `-accel tcg,thread=multi`) | `-accel tcg -icount 0 -singlestep` | Native speed or MTTCG for warmup; deterministic single-threaded icount TCG for `libinstruction_tracer.so`. |
| Memory / SMP / Drives / Devices | Identical | Identical | Same `-m`, `-smp`, `-kernel`, `-append`, `-drive`, `-device`, `-nic`. |

> **Note on `CNTFRQ_EL0`:** You do **not** need to manually pass `cntfrq=...` on
> the TCG restore command line. During KVM→TCG handoff, QEMU automatically reads
> the guest's `CNTFRQ_EL0` saved by KVM (e.g., 25 MHz on Ampere Altra vs TCG's
> 62.5 MHz default), adjusts TCG's `gt_cntfrq_hz` and `gt_timer` scales to match,
> and aligns `CNTVOFF_EL2` across all SMP vCPUs so `CNTVCT_EL0` continues smoothly
> without a clock jump.

## Example Workflow

### 1. Boot, Warm Up, and Save Snapshot under KVM

Ensure your user has read/write access to `/dev/kvm` (e.g.,
`sudo usermod -aG kvm "$USER"` followed by a new login shell or `newgrp kvm`).

```bash
qemu-system-aarch64 \
    -M virt,gic-version=3,its=off \
    -cpu host,kvm-steal-time=off \
    -accel kvm \
    -smp 4 -m 8G \
    -nographic -nic none \
    -kernel "$KERNEL" \
    -append "console=ttyAMA0 root=/dev/vda rw" \
    -drive "if=none,file=warm.qcow2,id=hd0,format=qcow2" \
    -device virtio-blk-pci,drive=hd0 \
    -monitor unix:monitor.sock,server=on,wait=off
```

Once the workload reaches the desired warmup point, save a snapshot over HMP:

```text
(qemu) savevm warm
(qemu) quit
```

### 2. Restore into TCG `-icount 0 -singlestep` with `libinstruction_tracer.so`

```bash
qemu-system-aarch64 \
    -M virt,gic-version=3,its=off \
    -cpu neoverse-n1 \
    -accel tcg -icount 0 -singlestep \
    -smp 4 -m 8G \
    -nographic -nic none \
    -kernel "$KERNEL" \
    -append "console=ttyAMA0 root=/dev/vda rw" \
    -drive "if=none,file=warm.qcow2,id=hd0,format=qcow2" \
    -device virtio-blk-pci,drive=hd0 \
    -loadvm warm \
    -semihosting-config enable=on,userspace=on \
    -d plugin -D plugin.log \
    -plugin "$PANTHERA_INSTALL/lib/libinstruction_tracer.so,profile-el1=true,instrument-all=true,trace-vcpu=0,start-tracing-after-instructions=1000000,stop-tracing-after-measuring-instructions=10000000,max-traces=1,trace-filename-base=trace"
```

When restoring a KVM snapshot into TCG, QEMU logs:

```text
qemu-system-aarch64: warning: KVM->TCG handoff: loaded KVM CPU snapshot into TCG (skipped N KVM-only cpregs, vtime=..., vcval=...)
qemu-system-aarch64: warning: KVM->TCG handoff: adjusted TCG cntfrq from 62500000 Hz to 25000000 Hz (period 40 ns)
```

Validate the resulting instruction stream with `is_validate`:

```bash
"$PANTHERA_INSTALL/bin/is_validate" trace_0.is.xz
```

## Verification Script

A standalone end-to-end verification script is provided at
`src/ampere/tracing_tools/scripts/kvm-tcg-handoff-test.sh`. It automatically
uses `-accel kvm` when `/dev/kvm` is accessible (or falls back to
`-accel tcg,thread=multi` when `--mode mttcg` is passed), saves a snapshot,
restores it into `-accel tcg -icount 0 -singlestep` with
`libinstruction_tracer.so`, and validates the output with `is_validate`.

## What the QEMU Patches Fix

The patches in `nix/pkgs/qemu/patches/` address all QEMU 8.0 ARM64
incompatibilities between non-icount / KVM snapshots and TCG `-icount` restore:

1. **`0001-icount-initialize-timers-state-when-loading-non-icou.patch`**
   (`softmmu/cpu-timers.c`, `softmmu/icount.c`):
   - Initializes `vm_clock_warp_start = -1` in fixed-shift `-icount` mode.
   - When `timer/icount` is absent from the incoming snapshot, seeds
     `qemu_icount_bias = cpu_clock_offset` and `qemu_icount = 0` so
     `QEMU_CLOCK_VIRTUAL` continues smoothly instead of jumping backwards to `0`
     and stalling guest timers.
2. **`0002-target-arm-support-loading-AArch64-KVM-CPU-snapshots.patch`**
   (`target/arm/kvm-consts.h`, `target/arm/internals.h`, `target/arm/helper.c`,
   `target/arm/machine.c`):
   - Dynamically sizes `cpreg_vmstate_indexes`/`cpreg_vmstate_values` on load
     instead of rejecting KVM snapshots with more cpregs than TCG's list.
   - Detects incoming AArch64 KVM snapshots (via `KVM_REG_ARM_FW`,
     `KVM_REG_ARM_DEMUX`, or `KVM_REG_ARM_TIMER_CVAL`), skips KVM-only cpregs,
     and warns rather than failing on RO/impdef cpreg readback differences
     (preserving strict validation for normal TCG→TCG and KVM→KVM migrations).
   - Unswaps Linux KVM UAPI's swapped `KVM_REG_ARM_TIMER_CVAL` (`3,3,14,0,2`)
     and `KVM_REG_ARM_TIMER_CNT` (`3,3,14,3,2`) encodings.
   - Aligns TCG's `gt_cntfrq_hz` and `gt_timer` scale to the saved `CNTFRQ_EL0`,
     synchronizes `CNTVOFF_EL2` across SMP vCPUs from `kvm_vtime`, re-arms TCG
     `gt_timer`s, and syncs `cs->halted` from `PSCI_OFF`.
3. **`0003-hw-intc-arm_gicv3-sync-SGI-edge-config-and-CPU-IRQ-l.patch`**
   (`include/hw/intc/arm_gicv3_common.h`, `hw/intc/arm_gicv3.c`):
   - Restores SGI edge-trigger bits (`0xffff`) that `kvm_arm_gicv3_get()` leaves
     cleared.
   - Performs a one-shot `gicv3_full_update()` on the first `vm_start()` after
     load so pending GICv3 interrupts assert CPU IRQ/FIQ lines once all CPUs
     finish `post_load` (compensating for KVM migrating `irq_line_state == 0`).

## Known Caveats

- **Host CPU feature parity:** The guest kernel discovers CPU features and
  applies errata/alternatives during KVM boot (`-cpu host`). Pick a TCG `-cpu`
  that supports the same ISA features the guest actually uses (for example,
  `-cpu neoverse-n1` on Ampere Altra / Altra Max; disable SVE/PAuth on KVM via
  `-cpu host,kvm-steal-time=off,sve=off,pauth=off` if targeting a TCG CPU
  without them).
- **PMU differences:** Host KVM exposes real PMU events whereas TCG's PMU
  supports a smaller subset (`PMCEID0`/`PMCEID1`). Warnings on `PMCEID0`/`PMCR`
  during restore are benign; pass `pmu=off` to both KVM and TCG if the guest
  does not need PMU counters.
- **GICv3 ITS:** Keep `its=off` on both sides as noted above.
- **KVM steal time:** Keep `kvm-steal-time=off` on the KVM save run so no
  `"pvtime"` RAMBlock is created.
