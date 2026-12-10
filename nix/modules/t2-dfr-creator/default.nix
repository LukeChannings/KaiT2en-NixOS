# NixOS module for t2-dfr-creator.
#
# Mirrors apps/t2-dfr-creator/install.sh, which only copies the Python app,
# its launcher, the .desktop file and the icon into /usr/local: no unit, no
# polkit policy, no udev rule, no D-Bus name and no helper. So the module
# installs the package and lists it in the KaiT2en app folder.
#
# It is a companion of kait2en-touchbar: the icons it writes are read by the
# daemon's personal keys (upstream 13c451e), and its "Restart Touch Bar"
# button runs `systemctl --user restart kait2en-touchbar`, the user unit
# services.t2-touchbar defines. Upstream's updater (kait2en-update
# `optional.rs`) offers it only where there is a Touch Bar; the profiles turn
# it on in exactly those models.
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.services.t2-dfr-creator;
in
{
  options.services.t2-dfr-creator = {
    enable = lib.mkEnableOption "T2 DFR Creator, the Touch Bar personal-key icon maker";

    package = lib.mkOption {
      type = lib.types.package;
      default = pkgs.callPackage ../../../apps/t2-dfr-creator/package.nix { };
      defaultText = lib.literalExpression "pkgs.callPackage ../../../apps/t2-dfr-creator/package.nix { }";
      description = "The t2-dfr-creator package.";
    };
  };

  config = lib.mkIf cfg.enable {
    warnings = lib.optional (!config.services.t2-touchbar.enable) ''
      services.t2-dfr-creator makes icons for kait2en-touchbar's personal keys,
      but services.t2-touchbar is off: nothing will draw them.
    '';

    environment.systemPackages = [ cfg.package ];
    services.kait2en-utilities.apps = [ "org.t2dfrcreator.gtk.desktop" ];
  };
}
