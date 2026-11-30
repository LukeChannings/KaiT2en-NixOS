# Per-device KaiT2en NixOS profiles.
#
# Unlike the modules under ../modules (which expose generic options left
# disabled until you opt in), a profile encodes the concrete configuration for
# one specific T2 Mac model: which audio DSP graph to load, and any other
# model-specific quirks. Import the one that matches your machine and it turns
# on the right pieces with the right settings.
#
# The model ids mirror upstream's dsp/profiles/<profile> tree (dsp/config/models.json):
#
#   - macbookpro16-1  → MacBookPro16,1 (audio DSP model "16_1")
#   - macbookpro16-4  → MacBookPro16,4 (audio DSP model "16_4")
#   - macbookair9-1   → MacBookAir9,1  (audio DSP model "9_1")
#
# This file is the model-agnostic baseline those profiles share — it imports
# the aggregate KaiT2en modules (../modules) and sets what every T2 Mac wants
# regardless of model. It deliberately enables nothing model-specific (no audio
# DSP — importing every model's graph at once would be contradictory), so do
# not import it directly: pick a concrete profile (e.g. ./macbookpro16-1.nix).
{
  config,
  lib,
  pkgs,
  ...
}:

{
  imports = [ ../modules ];

  # This file does NOT apply the KaiT2en overlay, although it depends on it
  # (`pkgs.kait2en`, `pkgs.linux-apfs-rw`): a profile is handed to the module
  # system as a bare path and so cannot reach `inputs`. flake.nix attaches the
  # overlay to every `nixosProfiles` export instead — the same hand-over as the
  # ZFS nixpkgs pin. Importing this path directly, outside the flake, therefore
  # needs `nixpkgs.overlays = [ inputs.kait2en.overlays.default ];` as well.

  # The T2 bridge (05ac:8233) is a CDC-NCM link; cdc_mbim can claim the
  # interface ahead of cdc_ncm and break the bridgeOS services that t2-services
  # reaches over it.
  boot.blacklistedKernelModules = [ "cdc_mbim" ];

  # Shared bridge-link integration (NM "Apple T2 Bridge" link-local profile +
  # suspend hook runner), and the bridgeOS services upstream installs on every
  # T2 Mac: AVE (t2remote) and the Touch ID bridge for fprintd.
  services.t2-services.enable = lib.mkDefault true;
  services.t2-services.manageNetworkProfile = lib.mkDefault false;
  # According to https://discussions.apple.com/thread/7763102,
  # the T2 network bridge uses the same MAC address on all T2 Macs.
  networking.networkmanager.unmanaged = [ "mac:ac:de:48:00:11:22" ];

  systemd.network.links."10-t2-ncm" = {
    matchConfig.MACAddress = "ac:de:48:00:11:22";
    linkConfig.Name = "t2ncm";
  };

  systemd.services.t2-ncm-link = {
    description = "Bring up the T2 bridge link";
    bindsTo = [ "sys-subsystem-net-devices-t2ncm.device" ];
    after = [ "sys-subsystem-net-devices-t2ncm.device" ];
    wantedBy = [ "sys-subsystem-net-devices-t2ncm.device" ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
      ExecStart = "${pkgs.iproute2}/bin/ip link set dev t2ncm up";
    };
  };

  # APFS userspace tools (mkapfs, apfsck). Kernel-independent — they work on
  # the raw block device / an image — so they are useful for inspecting the
  # macOS container even without the filesystem driver loaded.
  #
  # The matching kernel driver is `hardware.kait2en.apfs` (enabled by default
  # below the 7.3 series — i.e. under `hardware.kait2en.zfs`, which pins 7.2 —
  # and asserted off on 7.3, where apfs 0.3.21+ fails modpost: 7.3 dropped the
  # unused `bool excl` arg from `inode_operations.create` while apfs still
  # defines `apfs_create()` with it). Its package defaults to `pkgs.linux-apfs-rw`,
  # which the KaiT2en overlay makes the **T2 inline-AES** variant
  # (third-party/linux-apfs-rw): byte-identical to upstream unless mounted
  # `-o t2vek=<wrapped VEK>,t2base=<part first-LBA>`, in which case it reads the
  # hardware-encrypted internal macOS *data* volume read-only through the patched
  # nvme's inline-crypto READ (the kernel counterpart of the patched apfs-fuse;
  # see third-party/linux-apfs-rw/KAIT2EN.md).
  # See the `loadModules` description in ../modules/kait2en-kernel for the rest
  # of the APFS story.
  environment.systemPackages = [ pkgs.apfsprogs ];

  # T2 ANS2 inline-AES crypto read: teaches nvme a
  # read-only ioctl (NVME_IOCTL_CRYPTO_IO) that attaches a 64-byte wrapped key
  # to a standard NVMe READ so the ANS2 controller unwraps + AES-XTS-decrypts
  # inline -- the hardware path macOS/apfs.efi use for APFS here. Delivered as
  # the out-of-tree `t2-nvme` module (modules/t2-nvme), NOT boot.kernelPatches:
  # it rebuilds only the two nvme .ko (fast) instead of the whole kernel, and
  # installs them into lib/modules/<ver>/updates so they override the in-tree
  # nvme / nvme-core in both modprobe and the initrd. It is part of the default
  # hardware.kait2en module set, so nothing extra is needed here. If a build or
  # boot regresses, roll back to the previous generation. To disable, drop
  # t2-nvme from hardware.kait2en.modulePackages. See modules/t2-nvme/README.md.

  # linux-firmware blobs: amdgpu (Navi) on the dGPU models, plus assorted
  # platform firmware. hardware.kait2en.firmware only covers Wi-Fi/Bluetooth.
  hardware.enableRedistributableFirmware = lib.mkDefault true;

  # install-apps.sh: T2 TrueTone on every Mac with the ambient light sensor
  # (all of these models) that runs GNOME Shell. It stays off until a user
  # starts it in the app.
  services.t2-truetone.enable = lib.mkDefault config.services.desktopManager.gnome.enable;

  # Enable Thunderbolt management
  services.hardware.bolt.enable = lib.mkDefault true;

  # t2bce-audio-dsp's payload (per-model filter-chain graphs + UCM) loads into
  # PipeWire/WirePlumber; without PipeWire the DSP is inert and the internal
  # speakers/mics stay raw. rtkit gives PipeWire its realtime scheduling.
  services.pipewire = {
    enable = lib.mkDefault true;
    alsa.enable = lib.mkDefault true;
    pulse.enable = lib.mkDefault true;
  };
  security.rtkit.enable = lib.mkDefault true;

  services.upower = {
    enable = lib.mkDefault true;
    criticalPowerAction = "PowerOff";
    percentageLow = 20;
    percentageCritical = 10;
    percentageAction = 5;
  };

  boot.plymouth.enable = lib.mkDefault true;
  boot.plymouth.theme = lib.mkDefault "spinner";
  boot.kernelParams = [
    # Reserve a 64 KiB region at a FIXED LOW address for t2sep's OOL DMA
    # buffers, and point t2sep at it with `ool_phys=0x50000000` (see
    # modules/t2sep/README.md). It must be SEP-reachable: the SEP's MDMA engine
    # DMAs to the raw physical address and panics (:SEPD/MDMA:) on anything above
    # its ~16 GiB reach, so we pin a low address rather than let the allocator
    # choose -- `reserve_mem=` can't pin an address and its top-down placement
    # landed at ~18 GiB on this 16 GiB machine and crashed the SEP.
    # 0x50000000 (1.25 GiB) sits inside a large System-RAM span on scrap
    # (0x40400000-0x67503fff, verified via the e820 map), clear of the kernel
    # (low) and initrd (high); t2sep refuses the region if it still overlaps
    # usable RAM, so a wrong address fails safe instead of corrupting memory.
    # Passive when t2sep is not loaded: the 64 KiB just stays out of the pool.
    "memmap=64K$0x50000000"

    "quiet"
    "splash"
    "udev.log_level=3"
    "rd.udev.log_level=3"
    "rd.systemd.show_status=auto"
  ];
}
