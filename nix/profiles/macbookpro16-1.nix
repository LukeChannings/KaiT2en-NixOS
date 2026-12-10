# KaiT2en profile for the MacBookPro16,1 (T2, 2019 16" MacBook Pro).
#
# Turns on everything upstream's installer sets up on this machine: the
# out-of-tree T2 kernel drivers, Wi-Fi/Bluetooth firmware, the suspend/resume
# and RTC fixes, the T2 bridge services (AVE, Touch ID), the Touch Bar daemon,
# the fan/SMC/power/Force Click apps, hybrid graphics (the gpu-runtime-pm
# amdgpu + t2-hybrid-gpu-control) and this model's audio DSP profile
# ("16_1"). Import it from your host config:
#
#   imports = [ inputs.kait2en.nixosProfiles.macbookpro16-1 ];
#
# Notes:
#   * hardware.kait2en.firmware is unfree and builds inside a VM — set
#     nixpkgs.config.allowUnfree = true (or allowlist "brcm-firmware") and have
#     KVM available, or set hardware.kait2en.firmware.enable = false if you copy
#     the Broadcom blobs in by hand instead.
#   * Touch ID: log into macOS once after a T2 power loss so the SEP unlocks,
#     then bind your finger with `fprintd-enroll` (or set
#     services.t2-touchid.bindUser = "<you>"; to bind automatically).
#   * The Touch Bar needs your user in the kait2en-touchbar group:
#     services.t2-touchbar.users = [ "<you>" ];
{ lib, pkgs, ... }:

{
  imports = [ ./default.nix ];

  hardware.kait2en = {
    enable = lib.mkDefault true;
    firmware.enable = lib.mkDefault true;
    # install-wireless.sh: the patched Broadcom drivers on every T2 Mac (all
    # have Broadcom WLAN); they also carry the AWDL interface for t2-drop.
    wireless.enable = lib.mkDefault true;
    # install-thunderbolt.sh: the patched thunderbolt driver on T2 Macs with a
    # Titan Ridge or Ice Lake NHI; this one has a Titan Ridge controller.
    thunderbolt.enable = lib.mkDefault true;
    # install-i915.sh: the patched i915 on MacBooks with an Intel GPU.
    i915.enable = lib.mkDefault true;
    # Generic installer branch. Upstream used to leave ASPM to the firmware
    # here (the Navi 14 dropped off the bus under load) and dropped that
    # exclusion with the board-matched UCLK patch of the gpu-runtime-pm series
    # (c5760b1).
    amdgpuAspm = lib.mkDefault true;
    pcieAspm = "force";
    # install-apps.sh: t2-hybrid-gpu-control on this model, on top of the
    # gpu-runtime-pm amdgpu (GMUX runtime PM, Navi 14 UCLK cap).
    gpuRuntimePm.enable = lib.mkDefault true;
    gpuControl.mode = lib.mkDefault "hybrid";
    gpuControl.hybridAtBoot = lib.mkDefault true;
  };

  services.t2-touchbar.enable = lib.mkDefault true;
  # install-apps.sh / kait2en-update: the icon maker for the Touch Bar's
  # personal keys, offered wherever there is a Touch Bar.
  services.t2-dfr-creator.enable = lib.mkDefault true;
  services.kait2en-suspend.enable = lib.mkDefault true;
  services.kait2en-rtc-sync.enable = lib.mkDefault true;
  services.t2-ave.enable = lib.mkDefault true;
  services.t2-touchid.enable = lib.mkDefault true;
  services.t2-fan-control.enable = lib.mkDefault true;
  services.t2-smc-control.enable = lib.mkDefault true;
  services.t2-power-explorer.enable = lib.mkDefault true;
  services.t2-power-tune.enable = lib.mkDefault true;
  services.t2-zone-power.enable = lib.mkDefault true;
  services.t2-force-click.enable = lib.mkDefault true;

  services.t2-journal.enable = lib.mkDefault true;
  services.t2-airshare.enable = lib.mkDefault true;
  # install-apps.sh: on every T2 Mac. D-Bus activated, inert until used; its
  # AWDL interface comes from hardware.kait2en.wireless above.
  services.t2-drop.enable = lib.mkDefault true;
  services.t2-debug.enable = lib.mkDefault true;
  # install-apps.sh: every model with a keyboard backlight. Took over the idle
  # timeout from the Touch Bar daemon upstream.
  services.t2-kbd-backlight.enable = lib.mkDefault true;

  services.t2bce-audio-dsp = {
    enable = lib.mkDefault true;
    model = "16_1";
  };

  # Hybrid-graphics boot plumbing (dGPU runtime PM + iGPU-primary udev rules,
  # switcheroo) comes from gpuControl.mode = "hybrid" above — see
  # ../modules/t2-gpu-control.

  # VA-API video decode on the iGPU that scans out: without the iHD driver
  # browsers fall back to CPU software decode. Deliberately not routing decode
  # to the dGPU — that would defeat the hybrid runtime PM.
  hardware.graphics = {
    enable = lib.mkDefault true;
    enable32Bit = lib.mkDefault true;
    extraPackages = with pkgs; [
      intel-media-driver
      libva-vdpau-driver
      intel-compute-runtime
    ];
    extraPackages32 = with pkgs.pkgsi686Linux; [
      intel-media-driver
    ];
  };
  # Pin libva to iHD so it doesn't probe (and fail on) other backends.
  environment.sessionVariables.LIBVA_DRIVER_NAME = lib.mkDefault "iHD";

  # ── Clear stuck BD PROCHOT ──────────────────────────────────────────
  # The i9-9880H ships with bidirectional PROCHOT enabled (MSR_POWER_CTL 0x1FC
  # bit0) and an external agent (VRM/dGPU/T2) leaves the PROCHOT line asserted
  # even when the package is cool, pinning every core to its 800 MHz floor.
  # Clearing bit0 frees the cores to turbo; real thermal throttling (TCC, the
  # other PROCHOT source) still works. The MSR resets across suspend, so the
  # unit binds to sleep.target: ExecStart clears at boot, ExecStop re-clears on
  # every resume when sleep.target deactivates.
  boot.kernelModules = [ "msr" ];
  systemd.services.kait2en-clear-bd-prochot =
    let
      clearProchot = pkgs.writeShellScript "clear-bd-prochot" ''
        v=$(${pkgs.msr-tools}/bin/rdmsr -p0 0x1FC)
        ${pkgs.msr-tools}/bin/wrmsr -a 0x1FC $(( 0x$v & ~1 ))
      '';
    in
    {
      description = "Clear stuck BD PROCHOT (MSR_POWER_CTL 0x1FC bit0)";
      wantedBy = [
        "multi-user.target"
        "sleep.target"
      ];
      before = [ "sleep.target" ];
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
        ExecStart = clearProchot;
        ExecStop = clearProchot;
      };
    };
}
