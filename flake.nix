{
  description = "KaiT2en — Apple T2 Mac kernel modules and userspace apps, packaged for Nix";

  # CI (.forgejo/workflows/test.yaml) pushes everything `just test` builds to
  # this cache, so consumers and hardware smoke tests substitute the kernel
  # and modules instead of rebuilding them.
  nixConfig = {
    extra-substituters = [ "https://nix.channings.me" ];
    extra-trusted-public-keys = [ "garage:JZet/fsItH8cJ6SKLci1+BuMIQGDfZSa/8GxGpKcxss=" ];
  };

  inputs = {
    nixpkgs.url = "github:nixos/nixpkgs/nixos-unstable";

    # Held back for ZFS (nix/modules/kait2en-zfs): OpenZFS 2.4.4 supports
    # kernels up to 7.2, and nixpkgs removed linux_7_2 (end of life) on
    # 2026-11-06. This is the last nixos-unstable carrying it (7.2.13, the
    # final 7.2 release); only its base kernel is used. Pinned by rev so
    # `nix flake update` cannot move it past the removal. Drop it once
    # nixpkgs' zfs supports the series nix/pkgs/kernel selects.
    nixpkgs-zfs.url = "github:nixos/nixpkgs/1d060086d60cb76a40cf37109f979d88a5bd6396";

    flake-parts.url = "github:hercules-ci/flake-parts";
    flake-parts.inputs.nixpkgs-lib.follows = "nixpkgs";

    flake-compat.url = "git+https://git.lix.systems/lix-project/flake-compat";
    flake-compat.flake = false;

    treefmt-nix.url = "github:numtide/treefmt-nix";
    treefmt-nix.inputs.nixpkgs.follows = "nixpkgs";
  };

  outputs =
    inputs@{ flake-parts, nixpkgs, ... }:
    flake-parts.lib.mkFlake { inherit inputs; } (
      { config, ... }:
      let
        # Minimal per-profile NixOS systems used purely as build gates: does
        # the whole stack — patched kernel, every out-of-tree module, the app
        # packages, and the NixOS module wiring — still evaluate *and build*?
        # They are not installable systems (dummy root fs, no bootloader).
        # Wi-Fi/Bluetooth firmware is forced off: it is unfree and builds
        # inside a KVM VM, neither of which belongs in a CI gate.
        # `nix flake check` builds each toplevel via perSystem `checks` below.
        checkConfigurations =
          let
            mkCheckSystem =
              profile: extraModules:
              nixpkgs.lib.nixosSystem {
                system = "x86_64-linux";
                modules = extraModules ++ [
                  profile
                  kait2enOverlayPin
                  (
                    { lib, ... }:
                    {
                      fileSystems."/" = {
                        device = "/dev/disk/by-label/nixos";
                        fsType = "ext4";
                      };
                      boot.loader.grub.enable = false;
                      hardware.kait2en.firmware.enable = lib.mkForce false;
                      # A real install runs PipeWire; without it the t2bce-audio-dsp
                      # payload (patched PipeWire + WirePlumber + per-model DSP graphs)
                      # is inert and the gate would not build or cache it — the
                      # per-profile toplevels would even collapse to identical drvs.
                      services.pipewire.enable = true;
                      # Likewise NetworkManager: t2-services provisions the
                      # "Apple T2 Bridge" link-local profile through it.
                      networking.networkmanager.enable = true;
                      system.stateVersion = lib.versions.majorMinor lib.version;
                    }
                  )
                ];
              };
          in
          {
            check-macbookpro16-1 = mkCheckSystem ./nix/profiles/macbookpro16-1.nix [ ];
            check-macbookpro16-4 = mkCheckSystem ./nix/profiles/macbookpro16-4.nix [ ];
            check-macbookair9-1 = mkCheckSystem ./nix/profiles/macbookair9-1.nix [ ];
            # ZFS on the held-back 7.2 kernel (nix/modules/kait2en-zfs): every
            # out-of-tree module and patched driver built against that kernel.
            check-macbookair9-1-zfs = mkCheckSystem ./nix/profiles/macbookair9-1.nix [
              kait2enZfsPin
              {
                hardware.kait2en.zfs.enable = true;
                networking.hostId = "8425e349";
              }
            ];
            # The same on a hybrid profile, which leaves `gpuRuntimePm` on. ZFS
            # used to assert it off, because upstream rebased the series onto
            # 7.3; patches/runtime/gpu-runtime-pm/7.2 carries the four entries
            # that need it, so the dGPU keeps GMUX runtime PM here too. This
            # gates the composition; `gpu-runtime-pm-zfs` below gates the build.
            check-macbookpro16-1-zfs = mkCheckSystem ./nix/profiles/macbookpro16-1.nix [
              kait2enZfsPin
              {
                hardware.kait2en.zfs.enable = true;
                networking.hostId = "3f1c90d4";
              }
            ];
          };

        # nix/modules/kait2en-zfs is imported by the aggregate like every other
        # module, but it cannot reach the pinned nixpkgs-zfs input by itself: a
        # module imported by path sees no `inputs`. This hands the input over
        # through the option the module reads, and is mixed into the
        # nixosModules below (and into the ZFS build gate, which is built from
        # a profile path rather than from nixosModules.default).
        kait2enZfsPin = {
          hardware.kait2en.zfs.nixpkgs = inputs.nixpkgs-zfs;
        };

        # The same hand-over for the overlay. `hardware.kait2en.apfs.package`
        # defaults to `pkgs.linux-apfs-rw` and
        # `hardware.kait2en.apfs.dynamicVek.package` to `pkgs.kait2en.t2-apfs-vek`,
        # neither of which exists until the overlay is applied — and a module or
        # profile reached by path cannot apply it itself. `withOverlay` below
        # attaches this to exactly the three exports whose option defaults read
        # those attributes, so importing, say, `nixosModules.t2-fan-control`
        # into an unrelated system does not quietly shadow that system's
        # `pkgs.linux-apfs-rw`. Applying it twice (several of these imported
        # together, or a consumer who also adds `overlays.default` by hand) is a
        # no-op.
        kait2enOverlayPin = {
          nixpkgs.overlays = [ config.flake.overlays.default ];
        };
        withOverlay = module: {
          imports = [
            module
            kait2enOverlayPin
          ];
        };
      in
      {
        imports = [
          inputs.treefmt-nix.flakeModule
          # Builds `overlays.default` out of `perSystem.overlayAttrs` below,
          # which keeps the overlay next to the `packages` it mirrors instead of
          # in a second, hand-written copy.
          inputs.flake-parts.flakeModules.easyOverlay
        ];

        # T2 Macs are Intel x86_64 hardware, so every *package* here is
        # x86_64-linux only (guarded in `perSystem` below). The other systems
        # are listed purely so the tooling devShell — treefmt, just — resolves
        # on the machines this repo is edited from, which are typically not
        # the T2 Macs it targets.
        systems = [
          "x86_64-linux"
          "aarch64-linux"
          "aarch64-darwin"
          "x86_64-darwin"
        ];

        # System-independent outputs.
        flake = {
          # `kernelModulesFor kernel` builds every KaiT2en module against an
          # arbitrary kernel — this is what NixOS' boot.extraModulePackages wants,
          # e.g. `config.boot.kernelPackages.kernel`. Exposed per-system as
          # `lib.<system>.kernelModulesFor`.
          lib = nixpkgs.lib.genAttrs [ "x86_64-linux" ] (
            system:
            let
              pkgs = import nixpkgs { inherit system; };
            in
            {
              kernelModulesFor = kernel: pkgs.callPackage ./modules { inherit kernel; };

              # The KaiT2en kernel: the Fedora-matched base kernel (selected in
              # nix/pkgs/kernel — the single bump site) + the SPI-HID ABI patch
              # the out-of-tree T2 HID drivers compile against. Build the modules
              # against *this* (e.g. `kernelModulesFor kait2enKernel`).
              #
              # Applied directly (not via callPackage) so the result keeps the
              # *kernel's* own chainable `.override` — callPackage would wrap it
              # in makeOverridable, shadowing that with an override that only
              # takes `pkgs`, which breaks `pkgs.linuxPackagesFor` /
              # `boot.kernelPackages` (they call `kernel.override { features,
              # kernelPatches, randstructSeed }`).
              kait2enKernel = import ./nix/pkgs/kernel { inherit pkgs; };
            }
          );

          # NixOS modules for the userspace apps' system integration (systemd
          # units, udev rules, group memberships). Each module defaults its
          # package to `pkgs.callPackage ./apps/<name>/package.nix {}`; add this
          # flake's overlay (or set `services.<app>.package`) if you want a custom
          # build. `default` imports all of them; the per-app modules are
          # exposed too.
          nixosModules = {
            default = withOverlay {
              imports = [
                ./nix/modules
                kait2enZfsPin
              ];
            };
            # These two are the only modules whose option defaults read overlay
            # attributes (`pkgs.linux-apfs-rw`, `pkgs.kait2en.t2-apfs-vek`), so
            # they carry the overlay even when imported on their own.
            kait2en-kernel = withOverlay ./nix/modules/kait2en-kernel;
            kait2en-apfs-vek = withOverlay ./nix/modules/kait2en-apfs-vek;
            brcm-firmware = ./nix/modules/brcm-firmware;
            t2-fan-control = ./nix/modules/t2-fan-control;
            t2-smc-control = ./nix/modules/t2-smc-control;
            t2-touchbar = ./nix/modules/t2-touchbar;
            t2bce-audio-dsp = ./nix/modules/t2bce-audio-dsp;
            kait2en-suspend = ./nix/modules/kait2en-suspend;
            kait2en-rtc-sync = ./nix/modules/kait2en-rtc-sync;
            # Shared bridge-link integration + t2-ave + t2-touchid.
            t2-services = ./nix/modules/t2-services;
            t2-power-explorer = ./nix/modules/t2-power-explorer;
            t2-power-tune = ./nix/modules/t2-power-tune;
            t2-zone-power = ./nix/modules/t2-zone-power;
            t2-force-click = ./nix/modules/t2-force-click;
            t2-gpu-control = ./nix/modules/t2-gpu-control;
            t2-kbd-backlight = ./nix/modules/t2-kbd-backlight;
            t2-debug = ./nix/modules/t2-debug;
            t2-truetone = ./nix/modules/t2-truetone;
            t2-power-indicator = ./nix/modules/t2-power-indicator;
            t2-dfr-creator = ./nix/modules/t2-dfr-creator;
            t2-sidecar = ./nix/modules/t2-sidecar;
            t2-drop = ./nix/modules/t2-drop;
            t2-airshare = ./nix/modules/t2-airshare;
            kait2en-utilities = ./nix/modules/kait2en-utilities;
            kait2en-zfs = {
              imports = [
                ./nix/modules/kait2en-zfs
                kait2enZfsPin
              ];
            };
          };

          # Home-manager modules. `kait2en-utilities` is the declarative
          # counterpart of the NixOS module of the same name: GNOME keeps the
          # app-grid folders in the *user* dconf database, which home-manager
          # owns, so under home-manager the KaiT2en app folder is plain
          # `dconf.settings` instead of a login-time unit patching that
          # database. The two coexist (same keys, same folder ID); run it as a
          # NixOS-integrated home-manager and it follows the host's
          # `services.kait2en-utilities.apps` via `osConfig`.
          homeManagerModules = {
            default = ./nix/modules/kait2en-utilities/home-manager.nix;
            kait2en-utilities = ./nix/modules/kait2en-utilities/home-manager.nix;
          };

          # Per-device profiles: each imports the aggregate modules and switches
          # on that specific T2 Mac model's settings (currently the audio DSP
          # graph from t2bce-audio-dsp). Import the one matching your machine,
          # e.g. `imports = [ inputs.kait2en.nixosProfiles.macbookpro16-1 ];`.
          nixosProfiles = nixpkgs.lib.mapAttrs (_: withOverlay) {
            macbookpro16-1 = ./nix/profiles/macbookpro16-1.nix;
            macbookpro16-4 = ./nix/profiles/macbookpro16-4.nix;
            macbookair9-1 = ./nix/profiles/macbookair9-1.nix;
          };

          # The per-profile build-gate systems (see `checkConfigurations` above).
          nixosConfigurations = checkConfigurations;

          # `overlays.default` is not written here: flakeModules.easyOverlay
          # builds it from `perSystem.overlayAttrs` below.
        };

        # Per-system outputs (packages, checks, devShell, formatter).
        perSystem =
          {
            config,
            pkgs,
            final,
            lib,
            ...
          }:
          let
            # Everything below the devShell is T2 hardware: an x86_64-linux
            # kernel and modules built against it. On any other system those
            # attributes simply do not exist, so `nix flake check` and
            # `nix-shell` still work from a developer's Mac.
            onT2 = lib.optionalAttrs (pkgs.stdenv.hostPlatform.system == "x86_64-linux");
            # `callPackage` decorates its result with `override`/
            # `overrideDerivation`; strip them so only real packages surface.
            stripCallPackage =
              set:
              removeAttrs set [
                "override"
                "overrideDerivation"
              ];
            # The KaiT2en kernel: the Fedora-matched base kernel + the SPI-HID
            # ABI patch the out-of-tree T2 HID drivers compile against (see
            # nix/pkgs/kernel for the selection policy and single bump site).
            # Applied directly (not callPackage) so the kernel's own chainable
            # `.override` survives for linuxPackagesFor/boot.kernelPackages.
            kait2enKernel = import ./nix/pkgs/kernel { inherit pkgs; };
            # The same on the held-back 7.2 base kernel from nixpkgs-zfs, which
            # `hardware.kait2en.zfs` boots (nix/modules/kait2en-zfs).
            kait2enZfsKernel = import ./nix/pkgs/kernel {
              inherit pkgs;
              baseKernel = inputs.nixpkgs-zfs.legacyPackages.${pkgs.stdenv.hostPlatform.system}.linux_7_2;
            };
            # Modules built against the KaiT2en kernel, so each is buildable on
            # its own from the flake and the HID drivers find the SPI-HID
            # symbols.
            kernelModules = stripCallPackage (pkgs.callPackage ./modules { kernel = kait2enKernel; });
            apps = stripCallPackage (pkgs.callPackage ./apps { });
            audioUcmConf = pkgs.callPackage ./nix/pkgs/t2bce_audio-alsa-ucm-conf { };
            allPackages =
              kernelModules
              // apps
              // {
                inherit audioUcmConf;
                default = kait2enKernel;
                kernel = kait2enKernel;
                kernel-zfs = kait2enZfsKernel;
                gpu-runtime-pm = pkgs.callPackage ./nix/pkgs/gpu-runtime-pm { kernel = kait2enKernel; };
                gpu-runtime-pm-zfs = pkgs.callPackage ./nix/pkgs/gpu-runtime-pm { kernel = kait2enZfsKernel; };
                wireless = pkgs.callPackage ./nix/pkgs/wireless { kernel = kait2enKernel; };
                thunderbolt = pkgs.callPackage ./nix/pkgs/thunderbolt { kernel = kait2enKernel; };
                i915 = pkgs.callPackage ./nix/pkgs/i915 { kernel = kait2enKernel; };
                t2sep-zfs = (pkgs.callPackage ./modules { kernel = kait2enZfsKernel; }).t2sep;
                t2bce_audio-alsa-ucm-conf = audioUcmConf;
              };
          in
          {
            # The automatic Wi-Fi/Bluetooth firmware is deliberately *not* a
            # `packages` output: it is unfree, so listing it here would make
            # `nix flake check` fail without allowUnfree. Reach it instead through
            # the overlay (`pkgs.kait2en.brcm-firmware`) or the
            # `hardware.kait2en.firmware` NixOS module.
            packages = onT2 allPackages;

            # `overlays.default`, assembled by flakeModules.easyOverlay. Unlike
            # `packages` this is *not* guarded by `onT2`: the overlay has to
            # evaluate on every system in `systems`, and the attributes below
            # are lazy, so a Mac only trips over the x86_64-only ones if it
            # actually builds them.
            #
            # Everything here is built from `final`, not `pkgs` — easyOverlay
            # binds `pkgs` to the overlay's "prev" and `final` to its result, so
            # `final` is what composes with any other overlay the consumer has.
            #
            # Kernel *modules* need an explicit kernel, so they stay behind
            # `kait2en.kernelModulesFor` rather than becoming attributes;
            # `linux-apfs-rw` is the exception, because shadowing nixpkgs'
            # attribute of that name is the whole point of it.
            overlayAttrs = {
              kait2en = (final.callPackage ./apps { }) // {
                kernelModulesFor = kernel: final.callPackage ./modules { inherit kernel; };
                # The ALSA UCM2 tree carrying the Apple T2 split-channel profiles
                # (stock alsa-ucm-conf + our AppleT2 use cases); the t2bce-audio-dsp
                # NixOS module points ALSA_CONFIG_UCM2 at it.
                t2bce_audio-alsa-ucm-conf = final.callPackage ./nix/pkgs/t2bce_audio-alsa-ucm-conf { };
                # The Fedora-matched base kernel + the SPI-HID ABI patch the T2
                # HID modules need (see nix/pkgs/kernel for the selection policy).
                # Applied directly (not callPackage) so the kernel's own chainable
                # `.override` survives for linuxPackagesFor/boot.kernelPackages.
                kernel = import ./nix/pkgs/kernel { pkgs = final; };
                # Takes a macOS `version`, so `brcm-firmware` defaults to sonoma
                # and `brcm-firmwareFor` lets you pick another
                # (monterey/ventura/sonoma/tahoe).
                brcm-firmwareFor = version: final.callPackage ./nix/pkgs/brcm-firmware { inherit version; };
                brcm-firmware = final.callPackage ./nix/pkgs/brcm-firmware { version = "sonoma"; };
              };

              # nixpkgs' out-of-tree `apfs` module (upstream linux-apfs-rw) plus
              # the T2 inline-AES read patch, so the hardware-encrypted internal
              # macOS data volume mounts read-only. Identical in behaviour to
              # the stock driver unless mounted `-o t2vek=,t2base=`, which is
              # why it is exposed under the driver's own name instead of inside
              # `kait2en`: anything that wants APFS should get the variant that
              # can also read the encrypted volume. Defaults to the apfs of
              # `pkgs.linuxPackages`; `.override { apfs = <other kernel's apfs>; }`
              # rebinds it, which is what `hardware.kait2en.apfs.package` does.
              linux-apfs-rw = final.callPackage ./third-party/linux-apfs-rw/package.nix { };
            };

            # The complete build gate: every package (kernel included) plus the
            # per-profile NixOS toplevels. `nix flake check` therefore proves the
            # whole stack builds — this is the gate CI relies on. Keeping it
            # derived from `allPackages`/`checkConfigurations` means new packages
            # and profiles are gated automatically; nothing to remember.
            checks = onT2 (
              allPackages
              // lib.mapAttrs' (
                name: system: lib.nameValuePair "nixos-${name}" system.config.system.build.toplevel
              ) checkConfigurations
            );

            # Provides `formatter` and `checks.treefmt` (see treefmt.nix).
            treefmt = ./treefmt.nix;

            devShells.default = pkgs.mkShell {
              packages = [
                pkgs.just
                config.treefmt.build.wrapper
              ];
            };
          };
      }
    );
}
