# Copyright (c) 2023-2026 Ampere Computing. All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause

{ pkgs }:
let
  version = "39724d94fbdba2200df959955fd49aec2b9e730b";

  # Keep the checkout as a fixed-output derivation so Nix can share it between
  # concurrent Slurm jobs rather than fetching QEMU and its submodules per job.
  src = pkgs.stable.fetchgit {
    url = "https://github.com/AmpereComputing/tracing-qemu.git";
    rev = version;
    hash = "sha256-HjdoA8Hf44ZKcQbJvmv2cZ4CM/K/6TS5MEppIXZwET0=";
    fetchSubmodules = true;
  };
in {
  qemu = pkgs.stable.qemu.overrideAttrs (old: {
    inherit src;

    # Only for readability, should be kept in sync with the verison that
    # is used for the "src"
    version = "8.0.0";

    # Omit upstream nixpkgs patches (for 9.1.3) and apply Panthera's
    # KVM/non-icount -> TCG icount snapshot handoff patches for 8.0.0.
    patches = [
      ./patches/0001-icount-initialize-timers-state-when-loading-non-icou.patch
      ./patches/0002-target-arm-support-loading-AArch64-KVM-CPU-snapshots.patch
      ./patches/0003-hw-intc-arm_gicv3-sync-SGI-edge-config-and-CPU-IRQ-l.patch
    ];

    configureFlags = old.configureFlags ++ [
      "--target-list=aarch64-softmmu,aarch64-linux-user"
      "--enable-slirp"
      "--enable-plugins"
      "--disable-docs"
    ] ++ pkgs.stable.lib.optionals pkgs.stable.stdenv.isLinux [
      "--enable-kvm"
    ];
  });
}
