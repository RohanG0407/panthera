#!/usr/bin/env bash
# Copyright (c) 2026 Ampere Computing. All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause
#
# End-to-end verification of KVM (or non-icount MTTCG) -> TCG -icount 0
# snapshot handoff with Panthera's libinstruction_tracer.so and is_validate.
#
# Usage:
#   kvm-tcg-handoff-test.sh \
#       --qemu /path/to/qemu-system-aarch64 \
#       --kernel /path/to/Image \
#       --rootfs /path/to/rootfs.qcow2 \
#       --plugin /path/to/libinstruction_tracer.so \
#       --is-validate /path/to/is_validate \
#       [--mode auto|kvm|mttcg] \
#       [--tcg-cpu neoverse-n1] \
#       [--smp 2] \
#       [--mem 1G] \
#       [--workdir /tmp/kvm-tcg-handoff-test]

set -euo pipefail

QEMU=""
QEMU_IMG=""
KERNEL=""
ROOTFS=""
PLUGIN=""
IS_VALIDATE=""
MODE="auto"
TCG_CPU="neoverse-n1"
SMP=2
MEM="1G"
WORKDIR="/tmp/kvm-tcg-handoff-test"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --qemu)        QEMU="$2"; shift 2 ;;
        --qemu-img)    QEMU_IMG="$2"; shift 2 ;;
        --kernel)      KERNEL="$2"; shift 2 ;;
        --rootfs)      ROOTFS="$2"; shift 2 ;;
        --plugin)      PLUGIN="$2"; shift 2 ;;
        --is-validate) IS_VALIDATE="$2"; shift 2 ;;
        --mode)        MODE="$2"; shift 2 ;;
        --tcg-cpu)     TCG_CPU="$2"; shift 2 ;;
        --smp)         SMP="$2"; shift 2 ;;
        --mem)         MEM="$2"; shift 2 ;;
        --workdir)     WORKDIR="$2"; shift 2 ;;
        -h|--help)
            sed -n '2,22p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 2
            ;;
    esac
done

for req in QEMU KERNEL ROOTFS PLUGIN IS_VALIDATE; do
    if [[ -z "${!req}" ]]; then
        echo "Missing required argument for $req (see --help)" >&2
        exit 2
    fi
done

if [[ -z "$QEMU_IMG" ]]; then
    if [[ -x "$(dirname "$QEMU")/qemu-img" ]]; then
        QEMU_IMG="$(dirname "$QEMU")/qemu-img"
    else
        QEMU_IMG="$(command -v qemu-img)"
    fi
fi

if [[ "$MODE" == "auto" ]]; then
    if [[ -r /dev/kvm && -w /dev/kvm ]]; then
        MODE="kvm"
    else
        echo "Note: /dev/kvm is not rw-accessible for $(id -un); falling back to --mode mttcg." >&2
        echo "      Grant access with: sudo usermod -aG kvm \$USER  (then re-login or run: newgrp kvm)" >&2
        MODE="mttcg"
    fi
fi

if [[ "$MODE" == "kvm" && ( ! -r /dev/kvm || ! -w /dev/kvm ) ]]; then
    echo "Error: --mode kvm requested but /dev/kvm is not readable/writable by $(id -un)." >&2
    echo "       Run: sudo usermod -aG kvm \$USER  (then re-login or run: newgrp kvm)" >&2
    exit 1
fi

ROOTFS_REAL="$(readlink -f "$ROOTFS")"
rm -rf "$WORKDIR"
mkdir -p "$WORKDIR"
DISK="$WORKDIR/disk.qcow2"
"$QEMU_IMG" create -q -f qcow2 -b "$ROOTFS_REAL" -F qcow2 "$DISK"

echo "=== Phase 1: Boot and save snapshot under mode=$MODE (SMP=$SMP, MEM=$MEM) ==="
python3 - "$QEMU" "$KERNEL" "$DISK" "$WORKDIR" "$MODE" "$TCG_CPU" "$SMP" "$MEM" << 'PYEOF'
import os, socket, subprocess, sys, time

qemu, kernel, disk, workdir, mode, tcg_cpu, smp, mem = sys.argv[1:9]
mon_sock = os.path.join(workdir, "mon.sock")
save_log = os.path.join(workdir, "save.log")

common = [
    qemu,
    "-M", "virt,gic-version=3,its=off",
    "-smp", smp,
    "-m", mem,
    "-nographic",
    "-nic", "none",
    "-kernel", kernel,
    "-append", "console=ttyAMA0 root=/dev/vda rw init=/bin/sh",
    "-drive", f"if=none,file={disk},id=hd0,format=qcow2",
    "-device", "virtio-blk-pci,drive=hd0",
    "-monitor", f"unix:{mon_sock},server=on,wait=off",
]
if mode == "kvm":
    accel_args = ["-cpu", "host,kvm-steal-time=off", "-accel", "kvm"]
else:
    accel_args = ["-cpu", tcg_cpu, "-accel", "tcg,thread=multi"]

def hmp_cmd(sock, cmd):
    sock.sendall((cmd + "\n").encode())
    buf = b""
    while not buf.endswith(b"(qemu) "):
        chunk = sock.recv(4096)
        if not chunk:
            break
        buf += chunk
    return buf.decode(errors="replace")

with open(save_log, "wb") as lf:
    p = subprocess.Popen(common[:1] + accel_args + common[1:],
                         stdin=subprocess.PIPE, stdout=lf, stderr=subprocess.STDOUT)
    booted = False
    for _ in range(300):
        if p.poll() is not None:
            break
        if b"Run /bin/sh" in open(save_log, "rb").read():
            booted = True
            break
        time.sleep(0.1)
    if not booted:
        p.kill()
        print("Guest failed to boot; save.log:", file=sys.stderr)
        print(open(save_log, "rb").read().decode(errors="replace"), file=sys.stderr)
        sys.exit(1)

    time.sleep(0.3)
    p.stdin.write(b"mount -t proc proc /proc; sleep 2; i=0; while true; do i=$((i+1)); echo TICK_$i=$(cat /proc/uptime); done\n")
    p.stdin.flush()
    for _ in range(150):
        if b"TICK_5=" in open(save_log, "rb").read():
            break
        time.sleep(0.1)

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(60)
    s.connect(mon_sock)
    buf = b""
    while not buf.endswith(b"(qemu) "):
        buf += s.recv(4096)
    hmp_cmd(s, "savevm warm")
    print(hmp_cmd(s, "info snapshots").strip())
    s.sendall(b"quit\n")
    time.sleep(0.2)
    s.close()
    p.wait(timeout=15)
PYEOF

echo "=== Phase 2: Restore into TCG -icount 0 -singlestep + libinstruction_tracer.so ==="
cp "$DISK" "$WORKDIR/disk-restore.qcow2"
"$QEMU" \
    -M virt,gic-version=3,its=off \
    -cpu "$TCG_CPU" \
    -accel tcg -icount 0 -singlestep \
    -smp "$SMP" -m "$MEM" \
    -nographic -nic none \
    -kernel "$KERNEL" \
    -append "console=ttyAMA0 root=/dev/vda rw init=/bin/sh" \
    -drive "if=none,file=$WORKDIR/disk-restore.qcow2,id=hd0,format=qcow2" \
    -device virtio-blk-pci,drive=hd0 \
    -loadvm warm \
    -semihosting-config enable=on,userspace=on \
    -d plugin -D "$WORKDIR/plugin.log" \
    -plugin "$PLUGIN,profile-el1=true,instrument-all=true,trace-vcpu=0,start-tracing-after-instructions=100000,stop-tracing-after-measuring-instructions=200000,max-traces=1,trace-filename-base=$WORKDIR/handoff_trace" \
    < /dev/null > "$WORKDIR/restore.log" 2>&1

echo "--- restore.log (first 20 lines) ---"
head -n 20 "$WORKDIR/restore.log"
echo "--- plugin.log ---"
cat "$WORKDIR/plugin.log"

TRACE_FILE="$(ls "$WORKDIR"/handoff_trace_0.is* | head -n 1)"
echo "=== Phase 3: Validate $TRACE_FILE with is_validate ==="
"$IS_VALIDATE" "$TRACE_FILE"
echo "SUCCESS: $MODE -> TCG -icount 0 handoff + trace + is_validate passed! ($TRACE_FILE)"
