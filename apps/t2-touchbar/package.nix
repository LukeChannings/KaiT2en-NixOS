# kait2en-touchbar (apps/t2-touchbar): the dark-first T2 Touch Bar daemon,
# which replaced react-drm upstream. A Rust DRM/libinput client that renders
# the bar on the Touch Bar's own DRM card, plus a root `--attach` mode that
# switches the 05ac:8302 USB device to its display configuration.
#
# Upstream's Makefile installs the binary, the systemd user/system units, the
# udev rules and the default /etc/kait2en/touchbar.toml. The units hardcode
# /usr/local/bin, so the NixOS module (nix/modules/t2-touchbar) defines them
# natively; we ship the udev rules (with /bin/chgrp|chmod rewritten to
# coreutils) and the default config under $out for it to consume.
#
# FHS paths rewritten in postPatch: the renderer's Fedora font path for Adwaita
# Sans → nixpkgs adwaita-fonts (the Inter/Cantarell fallbacks are left as-is;
# the first one now always resolves), and since upstream 6b3199e the four
# per-script fallback faces the renderer loads for track titles the main font
# cannot draw (`FALLBACKS`: CJK, Armenian, Georgian, Ethiopic). Those are read
# by absolute path at runtime, so on NixOS they must be store paths or the
# titles silently fall back to the missing-glyph box. Each is the variable
# (`wght`) face the renderer varies, as on Fedora: NotoSansCJK-VF is the same
# OTC — face 0 is Japanese, which also covers Chinese and Korean — and the
# three `[wght].ttf` files are nixpkgs' noto-fonts equivalents.
{
  lib,
  rustPlatform,
  pkg-config,
  libinput,
  systemdLibs,
  adwaita-fonts,
  noto-fonts,
  noto-fonts-cjk-sans,
  coreutils,
}:

rustPlatform.buildRustPackage {
  pname = "kait2en-touchbar";
  version = "0.1.0";

  src = lib.cleanSource ./.;

  cargoLock.lockFile = ./Cargo.lock;

  nativeBuildInputs = [ pkg-config ];

  buildInputs = [
    libinput
    systemdLibs
  ];

  postPatch = ''
    substituteInPlace src/renderer.rs \
      --replace-fail '"/usr/share/fonts/adwaita-sans-fonts/AdwaitaSans-Regular.ttf"' \
                     '"${adwaita-fonts}/share/fonts/Adwaita/AdwaitaSans-Regular.ttf"' \
      --replace-fail '"/usr/share/fonts/google-noto-sans-cjk-vf-fonts/NotoSansCJK-VF.ttc"' \
                     '"${noto-fonts-cjk-sans}/share/fonts/opentype/noto-cjk/NotoSansCJK-VF.otf.ttc"' \
      --replace-fail '"/usr/share/fonts/google-noto-vf/NotoSansArmenian[wght].ttf"' \
                     '"${noto-fonts}/share/fonts/noto/NotoSansArmenian.ttf"' \
      --replace-fail '"/usr/share/fonts/google-noto-vf/NotoSansGeorgian[wght].ttf"' \
                     '"${noto-fonts}/share/fonts/noto/NotoSansGeorgian.ttf"' \
      --replace-fail '"/usr/share/fonts/google-noto-vf/NotoSansEthiopic[wght].ttf"' \
                     '"${noto-fonts}/share/fonts/noto/NotoSansEthiopic.ttf"'
  '';

  postInstall = ''
    install -Dm644 integration/udev/99-zz-kait2en-touchbar.rules \
      "$out/lib/udev/rules.d/99-zz-kait2en-touchbar.rules"
    substituteInPlace "$out/lib/udev/rules.d/99-zz-kait2en-touchbar.rules" \
      --replace-fail '/bin/chgrp' '${coreutils}/bin/chgrp' \
      --replace-fail '/bin/chmod' '${coreutils}/bin/chmod'
    install -Dm644 config/touchbar.toml "$out/share/kait2en-touchbar/touchbar.toml"
    install -Dm644 THIRD-PARTY-NOTICES.md \
      "$out/share/licenses/kait2en-touchbar/THIRD-PARTY-NOTICES.md"
  '';

  meta = {
    description = "Dark-first Touch Bar daemon for Apple T2 Macs";
    mainProgram = "kait2en-touchbar";
    platforms = [ "x86_64-linux" ];
    license = lib.licenses.gpl3Plus;
  };
}
