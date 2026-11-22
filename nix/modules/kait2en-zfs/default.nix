# NixOS module for running ZFS on a T2 Mac: boots the KaiT2en kernel on the
# newest series OpenZFS supports, and enables ZFS.
#
# OpenZFS 2.4.4 (nixpkgs' `zfs`) supports kernels up to 7.2, so its kernel
# module is marked broken on the 7.3 series the KaiT2en kernel follows, and
# nixpkgs dropped linux_7_2 (end of life) on 2026-11-06. The flake's
# `nixpkgs-zfs` input pins the last nixos-unstable that still carries it
# (7.2.13, the final 7.2 release). Only the *base kernel* comes from there: it
# gets the same KaiT2en patches (nix/pkgs/kernel), and the kernelPackages set,
# ZFS (kernel module and userspace) and every KaiT2en out-of-tree module are
# built by the system's own nixpkgs. Both nixpkgs carry the same gcc (16.2.0),
# so the kernel and the modules agree on the toolchain.
#
# Part of the aggregate `nixosModules.default`, so `hardware.kait2en.zfs.enable`
# is reachable without importing anything extra. It still needs the pinned
# input, which it cannot reach by itself: a module imported by path has no view
# of the flake's `inputs`. So the input arrives through the
# {option}`hardware.kait2en.zfs.nixpkgs` option instead of being closed over at
# import time, and the flake sets it on both `nixosModules.default` and
# `nixosModules.kait2en-zfs`. Importing this module costs nothing while
# `enable` is false — the kernel and package set below are option defaults, so
# they are never forced. Hosts still set `networking.hostId`.
#
# Path-importers (a config built from `nixosProfiles.*`, or
# `imports = [ ./nix/modules ]`) reach the option but not the pin, so the
# option falls back to resolving `nixpkgs-zfs` straight out of flake.lock.
# Turning ZFS on therefore works the same either way, and the lock stays the
# single source of truth for the rev.
#
# Overriding the option still wins, which is what a downstream flake wants: it
# hands over its own already-fetched `inputs.nixpkgs-zfs` instead of letting
# the fallback fetch one.
#
# Setting `hardware.kait2en.zfs.enable` is the only thing a host must do.
# Everything else about the pin is internal.
#
# The pin is passed as the whole flake input rather than a bare kernel because
# `nixosModules` is a system-independent output: only this module knows the
# system, via `pkgs.stdenv.hostPlatform.system`.
#
# This option is the *only* reason the module is not a plain path import. Drop
# it when the pin goes (see the last paragraph).
#
# `hardware.kait2en.gpuRuntimePm` works here too: upstream rebased the
# gpu-runtime-pm series onto 7.3, and the four entries that do not apply to
# 7.2.13 carry rebases in patches/runtime/gpu-runtime-pm/7.2. So a hybrid
# MacBook Pro keeps GMUX runtime PM (the dGPU still reaches D3cold) on ZFS.
#
# Drop this module, its input and its check system once nixpkgs' `zfs`
# supports the series nix/pkgs/kernel selects.
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.hardware.kait2en.zfs;

  # The pin, resolved from flake.lock when nothing handed one over. A module
  # imported by path cannot see the flake's `inputs`, so without this a profile
  # import would have to thread `nixpkgs-zfs` through by hand just to turn ZFS
  # on. Reading the lock keeps one source of truth: `nix flake update` moves
  # this with it, and there is no second rev to drift.
  #
  # `narHash` is the hash of the unpacked tree, which is exactly what
  # fetchTarball's `sha256` wants, so this resolves to the very store path the
  # flake input already has — no download, and legal under pure evaluation
  # because the hash is fixed. Forced only when ZFS is enabled *and* no pin was
  # given; flake consumers set the option, so they never reach it.
  lockedZfsNixpkgs =
    let
      locked = (builtins.fromJSON (builtins.readFile ../../../flake.lock)).nodes.nixpkgs-zfs.locked;
    in
    import (builtins.fetchTarball {
      url = "https://github.com/${locked.owner}/${locked.repo}/archive/${locked.rev}.tar.gz";
      sha256 = locked.narHash;
    }) { inherit (pkgs.stdenv.hostPlatform) system; };

  pkgsZfs =
    if cfg.nixpkgs == null then
      lockedZfsNixpkgs
    else
      cfg.nixpkgs.legacyPackages.${pkgs.stdenv.hostPlatform.system};

  # Applied directly, like the default kernel in nix/modules/kait2en-kernel, so
  # the kernel's own `.override` survives `linuxPackagesFor`.
  kernel = import ../../pkgs/kernel {
    inherit pkgs;
    baseKernel = pkgsZfs.linux_7_2;
  };
in
{
  options.hardware.kait2en.zfs = {
    enable = lib.mkEnableOption ''
      ZFS on the KaiT2en kernel: boot it on the 7.2 series (from the flake's
      nixpkgs-zfs input), which OpenZFS supports, instead of 7.3, and enable
      ZFS'';

    nixpkgs = lib.mkOption {
      type = lib.types.raw;
      default = null;
      defaultText = lib.literalExpression "null (the nixpkgs-zfs rev recorded in this flake's flake.lock)";
      example = lib.literalExpression "inputs.nixpkgs-zfs";
      description = ''
        The nixpkgs flake to take the 7.2 base kernel from — the flake's pinned
        `nixpkgs-zfs` input, the last nixos-unstable carrying `linux_7_2`.
        Only `legacyPackages.<system>.linux_7_2` is read from it; everything
        else, including ZFS itself and the KaiT2en modules, comes from the
        system's own nixpkgs.

        You should not need to set this. Importing this flake's
        `nixosModules.default` or `nixosModules.kait2en-zfs` sets it to the
        input; importing by path instead falls back to the rev recorded in
        flake.lock, which is the same tree. Set it only to point the 7.2 base
        kernel at a different nixpkgs. Read only when
        {option}`hardware.kait2en.zfs.enable` is true.
      '';
    };

    kernelPackages = lib.mkOption {
      type = lib.types.raw;
      default = pkgs.linuxPackagesFor kernel;
      defaultText = lib.literalExpression "pkgs.linuxPackagesFor (the KaiT2en kernel on nixpkgs-zfs' linux_7_2)";
      description = ''
        The kernelPackages set ZFS and the KaiT2en modules build against. Set
        as {option}`hardware.kait2en.kernelPackages`.
      '';
    };
  };

  config = lib.mkIf cfg.enable {
    hardware.kait2en.kernelPackages = cfg.kernelPackages;
    boot.supportedFilesystems.zfs = lib.mkDefault true;
  };
}
