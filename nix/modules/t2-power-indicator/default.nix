# NixOS module for t2-power-indicator.
#
# Mirrors apps/t2-power-indicator (Makefile `install`), which ships a GNOME
# Shell extension and nothing else: no unit, no polkit policy, no udev rule,
# no D-Bus name and no privileged helper. So there is almost nothing for a
# module to do beyond putting the package in the system profile, where GNOME
# Shell picks the extension up from share/gnome-shell/extensions — the same
# route as t2-truetone's kait2en-autobrightness@kait2en.
#
# The one thing it does add is *enabling* the extension, which on Fedora is
# install-vornehm.sh's job (`gnome-extensions enable`). The Vornehm theme
# itself is not consumed here, so without this the extension would ship
# installed-but-off and a user would have to know its UUID. A gsettings
# override is the system-wide equivalent: it seeds `enabled-extensions`
# as a *default*, so a user who turns the extension off in the Extensions app
# writes their own value and keeps it.
#
# **Opt-in**, unlike the other per-app modules the profiles turn on: upstream
# installs it only when a user accepts the optional Vornehm prompt, and it
# adds a permanent item to everyone's top bar. It also reads the SMC through
# the t2smc hwmon device, so it needs `hardware.kait2en.kernel` and shows
# nothing without it (the extension logs and stays out of the panel rather
# than failing).
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.services.t2-power-indicator;
  uuid = cfg.package.extensionUuid;
in
{
  options.services.t2-power-indicator = {
    enable = lib.mkEnableOption ''
      the T2 Power Indicator GNOME Shell extension, which shows the SMC's
      total system power (the PSTR key) in the top bar'';

    package = lib.mkOption {
      type = lib.types.package;
      default = pkgs.callPackage ../../../apps/t2-power-indicator/package.nix { };
      defaultText = lib.literalExpression "pkgs.callPackage ../../../apps/t2-power-indicator/package.nix { }";
      description = "The t2-power-indicator package.";
    };
  };

  config = lib.mkIf cfg.enable {
    warnings =
      lib.optional (!(config.services.desktopManager.gnome.enable or false)) ''
        services.t2-power-indicator is a GNOME Shell extension and does
        nothing on other desktops.
      ''
      ++ lib.optional (!config.hardware.kait2en.enable) ''
        services.t2-power-indicator reads the SMC through the t2smc hwmon
        device, which hardware.kait2en.enable provides. Without it the
        extension finds no PSTR channel and stays out of the top bar.
      '';

    environment.systemPackages = [ cfg.package ];

    # Seed the extension as enabled for new sessions. Only meaningful under
    # GNOME, and only a default: the Extensions app's toggle overrides it.
    services.desktopManager.gnome = lib.mkIf (config.services.desktopManager.gnome.enable or false) {
      extraGSettingsOverrides = ''
        [org.gnome.shell]
        enabled-extensions=['${uuid}']
      '';
      extraGSettingsOverridePackages = [ pkgs.gnome-shell ];
    };
  };
}
