# Aggregate of the KaiT2en NixOS modules, imported as one. Enabling this gives
# you the `hardware.kait2en` (kernel drivers/cmdline/blacklist, plus the
# patched amdgpu `gpuRuntimePm`, Broadcom `wireless`, `thunderbolt` and `i915`
# drivers),
# `hardware.kait2en.firmware` (declarative Wi-Fi/Bluetooth firmware) and
# `hardware.kait2en.gpuControl` (model-exclusive GPU app) and
# `hardware.kait2en.zfs` (boot the KaiT2en kernel on the 7.2 series OpenZFS
# supports) options plus the
# `services.{t2-fan-control,t2-smc-control,t2-touchbar,t2-kbd-backlight,
# t2bce-audio-dsp,kait2en-suspend,kait2en-rtc-sync,t2-services,t2-ave,
# t2-touchid,t2-journal,t2-power-explorer,t2-power-tune,t2-zone-power,
# t2-force-click,t2-debug,t2-drop,t2-airshare,t2-sidecar,t2-truetone,
# t2-power-indicator,t2-dfr-creator}`
# options; each
# leaves itself disabled until you set its `enable = true`. The exception is
# `services.kait2en-utilities`, on by default under GNOME, which groups
# whichever of those GUI apps are enabled into one app-grid folder. (Under
# home-manager, prefer its `homeManagerModules.kait2en-utilities` counterpart,
# which sets the same dconf keys declaratively.)
{
  config,
  lib,
  pkgs,
  ...
}:

{
  imports = [
    ./kait2en-kernel
    ./kait2en-apfs-vek
    ./brcm-firmware
    ./t2-fan-control
    ./t2-smc-control
    ./t2-touchbar
    ./t2bce-audio-dsp
    ./kait2en-suspend
    ./kait2en-rtc-sync
    ./t2-services
    ./t2-power-explorer
    ./t2-power-tune
    ./t2-zone-power
    ./t2-force-click
    ./t2-gpu-control
    ./t2-kbd-backlight
    ./t2-debug
    ./t2-truetone
    ./t2-power-indicator
    ./t2-dfr-creator
    ./t2-sidecar
    ./t2-drop
    ./t2-airshare
    ./kait2en-utilities
    # Reachable but inert until `hardware.kait2en.zfs.enable`. It is the one
    # module here that needs something from outside the repo (a nixpkgs still
    # carrying linux_7_2, for the 7.2 base kernel OpenZFS supports); it takes
    # it through `hardware.kait2en.zfs.nixpkgs`, which this flake's
    # nixosModules set. See ./kait2en-zfs.
    ./kait2en-zfs
  ];

  # The KaiT2en GUI apps' CSS names the bundled JetBrains Mono, which upstream
  # installs alongside the wordmark (install-apps.sh `install_app_assets`).
  config = lib.mkIf config.hardware.kait2en.enable {
    fonts.packages = [ (pkgs.callPackage ../pkgs/kait2en-branding { }) ];
  };
}
