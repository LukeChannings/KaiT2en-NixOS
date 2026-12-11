# Dynamic, per-boot APFS volume-encryption-key (VEK) refresh for the T2
# inline-AES mount.
#
# The T2 ANS2 engine decrypts the internal macOS APFS data volume with a
# SEP-wrapped VEK (bridgeOS op 0x41). That wrapped VEK is **session-bound**: the
# SEP re-wraps it to the current boot's session and it **rotates every boot**, so
# a stored key is useless (and feeding the kernel a stale/cold key makes the ANS2
# return garbage that the self-validating apfs driver parses into a kernel
# panic). This module mints a **fresh** VEK on each boot, **pre-flight-validates**
# it in userspace (Fletcher64 of the catalog root), and publishes it to a tmpfs
# file the mount reads — and it **aborts early, cleanly, when the SEP is not warm
# (ep7 down)**, so a cold boot simply does not mount (no panic).
#
# The whole chain lives in `t2-apfs-vek vek-refresh` (apps/t2-apfs-vek):
# warm-gate (read ep7 from t2sep sysfs, NO SEP op) -> read-only container walk
# for the current catalog-root paddr -> ONE op 0x41 -> Fletcher64 pre-flight ->
# publish 0600.
# This module just wires it as a oneshot unit; the gated mount is left to the
# host (point its `t2vekfile=` at `out` and order it After+ConditionPathExists
# this service). See hosts using it for the mount side.
{
  config,
  lib,
  pkgs,
  ...
}:
let
  cfg = config.hardware.kait2en.apfs.dynamicVek;
in
{
  options.hardware.kait2en.apfs.dynamicVek = {
    enable = lib.mkEnableOption ''
      per-boot dynamic refresh of the SEP-wrapped APFS volume key: a oneshot
      `apfs-t2-vek.service` that warm-gates on ep7, mints a fresh VEK
      (op 0x41), Fletcher-pre-flights it, and publishes it to a tmpfs file —
      skipping cleanly (no mount, no panic) when the SEP is cold
    '';

    package = lib.mkOption {
      type = lib.types.package;
      default = pkgs.kait2en.t2-apfs-vek;
      defaultText = lib.literalExpression "pkgs.kait2en.t2-apfs-vek";
      description = ''
        The package providing the `vek-refresh` subcommand (invoked as
        `''${meta.mainProgram} vek-refresh`). Defaults to the in-repo
        `t2-apfs-vek` app via the KaiT2en overlay. Any flag-compatible
        implementation can be substituted.
      '';
    };

    record = lib.mkOption {
      type = lib.types.path;
      description = ''
        Path to the volume's `KB_TAG_VOLUME_KEY` record (the ~430-byte op-0x41
        input). This is a SEP-SEALED blob — useless without the owner's warm SEP
        — so it is safe to store in the clear (no sops needed). Capture it once
        with the offline keybag-extraction tooling (a one-time provisioning
        step; see apps/t2-apfs-vek/README.md § provisioning).
      '';
    };

    volumeUuid = lib.mkOption {
      type = lib.types.str;
      example = "16b88c92-1639-4ac8-8572-b7eaa7551924";
      description = ''
        The APFS data-volume UUID. `vek-refresh` walks the container (read-only,
        no SEP op) each boot to find this volume's current catalog-root paddr for
        the Fletcher pre-flight (the root relocates whenever macOS writes).
      '';
    };

    t2base = lib.mkOption {
      type = lib.types.int;
      default = 76806;
      description = "The APFS container partition's first namespace LBA (4 KiB LBAs).";
    };

    nvme = lib.mkOption {
      type = lib.types.str;
      default = "/dev/nvme0n1";
      description = "The NVMe namespace device (the patched t2-nvme exposes the inline-crypto READ here).";
    };

    out = lib.mkOption {
      type = lib.types.str;
      default = "/run/apfs-t2/vek";
      description = ''
        tmpfs path the fresh 64-byte wrapped VEK is published to (0600, root).
        Point the apfs-t2 mount's `t2vekfile=` here and gate it with
        `ConditionPathExists=''${out}`. On tmpfs it dies on reboot, so it can
        never go stale.
      '';
    };

    device = lib.mkOption {
      type = lib.types.str;
      default = "/dev/t2sep";
      description = "The SEP host-mailbox device (op 0x41 goes over ep7 here).";
    };
  };

  config = lib.mkIf cfg.enable {
    # Root-only tmpfs home for the session key. /run is already tmpfs.
    systemd.tmpfiles.rules = [ "d ${builtins.dirOf cfg.out} 0700 root root -" ];

    systemd.services.apfs-t2-vek = {
      description = "Refresh the per-boot SEP-wrapped APFS VEK (warm-gated, pre-flight-validated)";
      # The warm gate reads t2sep's cached ep7 capabilities, so t2sep must be
      # loaded (register_ool=1 probe_capabilities=1 — the profiles set this).
      wants = [ "dev-t2sep.device" ];
      after = [ "dev-t2sep.device" ];
      # Not WantedBy any target: the mount pulls it in (Requires+After). Running
      # it is harmless anyway (cold -> clean skip), but keep it demand-driven.
      unitConfig.ConditionPathExists = cfg.device;
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
        # One op 0x41 per start; STOP (nonzero) on any SEP/pre-flight error so the
        # gated mount never sees a bad key. Cold ep7 -> t2-apfs-vek exits 0 writing
        # nothing (clean skip). Success with a published key -> mount may proceed.
        ExecStart = ''
          ${lib.getExe cfg.package} vek-refresh \
            --record @${cfg.record} \
            --volume-uuid ${cfg.volumeUuid} \
            --t2base ${toString cfg.t2base} \
            --nvme ${cfg.nvme} \
            --device ${cfg.device} \
            --out ${cfg.out} \
            --commit
        '';
        # On stop/restart, drop the key so nothing stale lingers within a boot.
        ExecStop = "${pkgs.coreutils}/bin/rm -f ${cfg.out}";
      };
    };
  };
}
