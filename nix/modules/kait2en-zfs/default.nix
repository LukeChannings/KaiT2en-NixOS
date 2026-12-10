# NixOS module for running ZFS on a T2 Mac: one switch, and the single place
# that decides which kernel ZFS runs on.
#
# Right now that decision is "the same kernel as everything else". OpenZFS
# 2.4.5 supports kernels up to 7.3 (`kernelMaxSupportedMajorMinor` in nixpkgs'
# zfs/2_4.nix), which is the series nix/pkgs/kernel selects, so this module
# only turns ZFS on and asserts that the two still agree. Hosts set
# {option}`hardware.kait2en.zfs.enable` and their own `networking.hostId`;
# nothing else.
#
# It is deliberately thin rather than absent. KaiT2en's kernel follows Fedora
# stable, and OpenZFS periodically lags that: from the 2026-11-15 sync until
# OpenZFS 2.4.5 arrived three weeks later, the kernel was on 7.3 while OpenZFS
# 2.4.4 still capped at 7.2, and
# `hardware.kait2en.zfs` held ZFS hosts on a 7.2 base kernel from a rev-pinned
# `nixpkgs-zfs` input (added in f303a96). Keeping the option means that
# hold-back can come back *here*, under the name hosts already configure,
# instead of every ZFS host editing its own kernel wiring each time the two
# projects drift apart.
#
# Reinstating a hold-back, when the assertion below fires:
#
#   * pin a `nixpkgs-zfs` input by rev to the last nixos-unstable carrying the
#     newest series OpenZFS supports, and hand it to this module through an
#     option — a module imported by path sees no flake `inputs`, which is why
#     the old version took `hardware.kait2en.zfs.nixpkgs` and fell back to
#     reading the rev out of flake.lock;
#   * pass that series' kernel to nix/pkgs/kernel as `baseKernel` (the
#     parameter exists for exactly this) and set
#     {option}`hardware.kait2en.kernelPackages` from it under `cfg.enable`, so
#     ZFS, the out-of-tree KaiT2en modules and the runtime driver series are
#     all built against the held-back kernel;
#   * rebase whichever gpu-runtime-pm patches no longer apply into
#     `patches/runtime/gpu-runtime-pm/<major>.<minor>`, which
#     nix/pkgs/gpu-runtime-pm resolves by kernel version;
#   * re-add the gates those two steps need: a `kernel-zfs` package, so the
#     held-back kernel is built and cached, and a hybrid-profile ZFS check
#     system alongside `check-macbookair9-1-zfs`, which composes the rebases.
#
# `git show f303a96` is the worked example, and skills/sync-upstream step 7
# carries the short version.
{
  config,
  lib,
  ...
}:

let
  cfg = config.hardware.kait2en.zfs;
in
{
  options.hardware.kait2en.zfs = {
    enable = lib.mkEnableOption ''
      ZFS on the KaiT2en kernel. Turns on `boot.supportedFilesystems.zfs` and
      asserts that nixpkgs' OpenZFS supports the kernel this host boots — the
      KaiT2en kernel follows Fedora stable, which OpenZFS sometimes lags, and
      this is where such a lag is absorbed. You still need `networking.hostId`'';
  };

  config = lib.mkMerge [
    (lib.mkIf cfg.enable {
      boot.supportedFilesystems.zfs = lib.mkDefault true;
    })

    # Not under `cfg.enable`: the kernel/OpenZFS mismatch is a property of the
    # host booting ZFS at all, however it was turned on. `boot.zfs.enabled` is
    # the NixOS zfs module's own read-only "ZFS is in this system" flag, so a
    # host that sets `boot.supportedFilesystems.zfs` by hand is covered too.
    #
    # Without this, a kernel bump past OpenZFS' ceiling fails as a bare
    # "Package 'zfs-kernel-<v>-<kernel>' is marked as broken", which says
    # nothing about which of the two to move. `meta.broken` is safe to read —
    # only forcing the derivation's outPath throws — so the assertion gets to
    # speak first. `boot.zfs.modulePackage` is the module package NixOS
    # actually selected, so this follows `boot.zfs.package = pkgs.zfs_unstable`
    # too.
    (lib.mkIf config.boot.zfs.enabled {
      assertions = [
        {
          assertion = !config.boot.zfs.modulePackage.meta.broken;
          # Written as one source line because an assertion message is
          # printed verbatim: a wrapped Nix string wraps in the error too,
          # mid-version-number.
          message = ''
            OpenZFS ${config.boot.zfs.package.version} does not support the kernel this host boots (${config.boot.kernelPackages.kernel.version}): nixpkgs marks ${config.boot.zfs.modulePackage.name} broken.

            Hold the KaiT2en kernel back to the newest series OpenZFS supports
            rather than dropping ZFS — nix/modules/kait2en-zfs documents where
            the hold-back goes, and skills/sync-upstream step 7 covers it as
            part of a kernel bump.
          '';
        }
      ];
    })
  ];
}
