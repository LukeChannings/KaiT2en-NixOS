# NixOS module for kait2en-touchbar (apps/t2-touchbar), the T2 Touch Bar
# daemon that replaced react-drm upstream.
#
# Reproduces apps/t2-touchbar/install.sh + Makefile declaratively:
#
#   1. udev rules (integration/udev/99-zz-kait2en-touchbar.rules): put the
#      Touch Bar DRM card + digitizer on their own `seat-touchbar` seat, grant
#      the `kait2en-touchbar` group the panel, backlight, uinput, the internal
#      keyboard's Fn event node and the haptic actuator's `play` parameter, and
#      pull in the attach service when 05ac:8302 appears in configuration 1.
#      Shipped by the package with /bin/chgrp|chmod rewritten to coreutils.
#   2. the `kait2en-touchbar` system group + membership for {option}`users`
#      (install.sh `prepare_device_access`).
#   3. kait2en-touchbar-attach.service (system, mirrors
#      integration/systemd/system/kait2en-touchbar-attach.service): a root
#      oneshot running `kait2en-touchbar --attach` to switch the panel to its
#      display configuration. Upstream's
#      `ExecCondition=systemctl --global is-enabled kait2en-touchbar.service`
#      is dropped: here the attach unit only exists when the daemon is enabled.
#   4. kait2en-touchbar.service (user, mirrors
#      integration/systemd/user/kait2en-touchbar.service), the daemon itself,
#      with upstream's sandboxing kept verbatim.
#   5. /etc/kait2en/touchbar.toml, the system default config (users override it
#      with $XDG_CONFIG_HOME/kait2en-touchbar/config.toml).
#   6. kait2en-touchbar-session@.service (system) +
#      kait2en-touchbar-panel.service (user) + the polkit rule, all from
#      upstream b0acfa7: the panel is switched per *session* now, not at boot.
#
# Upstream b0acfa7 moved the switch out of boot. Before it, the attach unit
# was enabled on multi-user.target and the panel went to DRM configuration 2
# for everyone, so a TTY or the GDM greeter faced a black Touch Bar. Now the
# user daemon pulls in a per-session chain: kait2en-touchbar-panel.service
# (user, `ConditionGroup=kait2en-touchbar`) starts and stops
# kait2en-touchbar-session@$UID.service (system), which attaches on start and
# detaches on stop, and dies with `user@$UID.service` so a logout always hands
# the panel back to the firmware row. The user unit may call `systemctl
# start/stop` on that one system unit because of the polkit rule, which is
# the reason the rule exists. The attach unit stays, but only as the
# udev-triggered path for boot and resume, gated on a session already being
# active -- hence it is no longer `wantedBy` anything (upstream dropped its
# `[Install]` section and install.sh now *disables* it).
#
# The keyboard backlight idle timeout moved to its own daemon
# (services.t2-kbd-backlight, upstream 7f497a1), and `activity_backlight`
# became `activity_escape`. The daemon refuses unknown keys; install.sh
# `migrate_config` renames the key in the user's config.toml, which a NixOS
# module cannot do: a user override still carrying `activity_backlight` must
# be renamed by hand.
#
# install.sh also disables tiny-dfr / react-drm; on NixOS the equivalent is an
# assertion against nixpkgs' tiny-dfr module.
{
  config,
  lib,
  pkgs,
  ...
}:

let
  cfg = config.services.t2-touchbar;
in
{
  options.services.t2-touchbar = {
    enable = lib.mkEnableOption "the kait2en-touchbar T2 Touch Bar daemon (udev rules, attach service, user service)";

    package = lib.mkOption {
      type = lib.types.package;
      default = pkgs.callPackage ../../../apps/t2-touchbar/package.nix { };
      defaultText = lib.literalExpression "pkgs.callPackage ../../../apps/t2-touchbar/package.nix { }";
      description = "The kait2en-touchbar package.";
    };

    enableUserService = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = ''
        Whether to define the `kait2en-touchbar` systemd *user* service, started
        with the graphical session. Disable to run the daemon yourself while
        keeping the udev rules, group and attach service.
      '';
    };

    users = lib.mkOption {
      type = lib.types.listOf lib.types.str;
      default = [ ];
      example = lib.literalExpression ''[ "alice" ]'';
      description = ''
        Users to add to the `kait2en-touchbar` group, which the udev rules grant
        the Touch Bar panel, backlight, uinput and Fn key access. The desktop
        user must be in it (log out/in or reboot after the first switch).
      '';
    };
  };

  config = lib.mkIf cfg.enable {
    assertions = [
      {
        assertion = !(config.hardware.apple.touchBar.enable or false);
        message = ''
          services.t2-touchbar and hardware.apple.touchBar (tiny-dfr) both drive
          the Touch Bar; enable only one (upstream's installer disables tiny-dfr).
        '';
      }
    ];

    services.udev.packages = [ cfg.package ];

    # The session chain below is only authorised by the polkit rule, so the
    # panel never switches without polkit running.
    security.polkit.enable = true;

    # Touch Bar key injection needs /dev/uinput.
    boot.kernelModules = [ "uinput" ];

    users.groups.kait2en-touchbar = { };
    users.users = lib.genAttrs cfg.users (_: {
      extraGroups = [ "kait2en-touchbar" ];
    });

    environment.etc."kait2en/touchbar.toml".source =
      "${cfg.package}/share/kait2en-touchbar/touchbar.toml";

    # integration/polkit/50-kait2en-touchbar.rules verbatim: it names only unit
    # names and the group, so nothing needs rewriting for the store. It is what
    # lets the unprivileged panel unit start/stop the session unit below.
    environment.etc."polkit-1/rules.d/50-kait2en-touchbar.rules".source =
      ../../../apps/t2-touchbar/integration/polkit/50-kait2en-touchbar.rules;

    # Pulled in by the udev rule (SYSTEMD_WANTS) when 05ac:8302 shows up in
    # configuration 1, at boot and after resume. Deliberately not `wantedBy`
    # anything: since upstream b0acfa7 the panel is only switched while a
    # graphical session of a group member is running the daemon, which the
    # ExecCondition checks -- otherwise TTY and GDM keep the firmware row.
    systemd.services.kait2en-touchbar-attach = {
      description = "Attach the Apple T2 Touch Bar display interface";
      serviceConfig = {
        Type = "oneshot";
        # Upstream also has `systemctl --global is-enabled
        # kait2en-touchbar.service` here, which we drop as before: the unit
        # only exists when the daemon is enabled. The glob is passed to
        # systemctl as a unit pattern, not expanded by a shell.
        ExecCondition = "${config.systemd.package}/bin/systemctl is-active --quiet kait2en-touchbar-session@*.service";
        ExecStart = "${lib.getExe cfg.package} --attach";
        TimeoutStartSec = 60;
        Restart = "on-failure";
        RestartSec = 5;
      };
    };

    # mirrors integration/systemd/system/kait2en-touchbar-session@.service.
    # The instance is the UID; PartOf/Requisite on the user manager means a
    # logout stops it, and ExecStop hands the panel back to the firmware row.
    systemd.services."kait2en-touchbar-session@" = {
      description = "Switch the Apple T2 Touch Bar to the display for user %i";
      unitConfig = {
        Requisite = "user@%i.service";
        PartOf = "user@%i.service";
      };
      after = [ "user@%i.service" ];
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
        ExecStart = "${lib.getExe cfg.package} --attach";
        ExecStop = "${lib.getExe cfg.package} --detach";
        TimeoutStartSec = 60;
      };
    };

    # mirrors integration/systemd/user/kait2en-touchbar-panel.service. It sits
    # outside the daemon's sandbox because a sandboxed user unit can only run
    # one process, and it is the thing the polkit rule authorises.
    systemd.user.services.kait2en-touchbar-panel = lib.mkIf cfg.enableUserService {
      description = "T2 Touch Bar display for this session";
      unitConfig = {
        ConditionGroup = "kait2en-touchbar";
        StopWhenUnneeded = true;
      };
      serviceConfig = {
        Type = "oneshot";
        RemainAfterExit = true;
        ExecStart = "${config.systemd.package}/bin/systemctl start --no-ask-password kait2en-touchbar-session@%U.service";
        ExecStop = "${config.systemd.package}/bin/systemctl stop --no-ask-password kait2en-touchbar-session@%U.service";
        TimeoutStartSec = 90;
      };
    };

    systemd.user.services.kait2en-touchbar = lib.mkIf cfg.enableUserService {
      description = "T2 Touch Bar";
      after = [
        "graphical-session.target"
        "kait2en-touchbar-panel.service"
      ];
      requires = [ "kait2en-touchbar-panel.service" ];
      partOf = [ "graphical-session.target" ];
      wantedBy = [ "graphical-session.target" ];
      # `wpctl` for the volume level (systemd-run, for custom keys, is on the
      # default unit PATH).
      path = [ config.services.pipewire.wireplumber.package ];
      unitConfig = {
        # GDM and users outside the group keep the native Touch Bar.
        ConditionGroup = "kait2en-touchbar";
        StartLimitIntervalSec = 30;
        StartLimitBurst = 5;
      };
      serviceConfig = {
        Type = "simple";
        ExecStart = lib.getExe cfg.package;
        Restart = "on-failure";
        RestartSec = 2;

        NoNewPrivileges = true;
        ProtectSystem = "strict";
        ProtectHome = false;
        PrivateTmp = true;
        PrivateIPC = true;
        ProtectKernelTunables = true;
        ReadWritePaths = [
          "-/sys/class/backlight/t2tb_backlight/brightness"
          "-/sys/class/backlight/appletb_backlight/brightness"
          "-/sys/module/t2_trackpad_actuator/parameters/play"
        ];
        ProtectKernelModules = true;
        ProtectKernelLogs = true;
        ProtectControlGroups = true;
        RestrictAddressFamilies = [
          "AF_UNIX"
          "AF_NETLINK"
        ];
        RestrictNamespaces = true;
        RestrictSUIDSGID = true;
      };
    };
  };
}
