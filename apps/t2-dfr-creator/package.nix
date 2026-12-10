# t2-dfr-creator (apps/t2-dfr-creator): a GTK4/libadwaita Python app that
# makes the white SVG icons kait2en-touchbar draws on personal keys (upstream
# 13c451e, `icon = "<name>.svg"` under ~/.config/kait2en-touchbar/icons/).
# It vectorises images with potrace, renders text and Nerd Font glyphs with
# Pillow, previews through rsvg-convert, and restarts the user daemon.
#
# Upstream's install.sh `dnf install`s gtk4, libadwaita, python3-gobject,
# python3-pillow, potrace and librsvg2-tools, then copies `dfr_studio/*.py` to
# /usr/local/share/t2-dfr-creator and the launcher to /usr/local/bin. Here the
# same layout goes under $out, with:
#
#   - the launcher's hardcoded `sys.path.insert(0, "/usr/local/share/...")`
#     pointed at $out/share/t2-dfr-creator, and its `/usr/bin/python3`
#     shebang patched by wrapPythonPrograms;
#   - the .desktop's Exec=/TryExec=/usr/local/bin → $out/bin;
#   - the tools it shells out to put on PATH: potrace (vectorize.py),
#     rsvg-convert (preview) and fc-match/fc-list/fc-cache (font picker and the
#     Nerd Font download). These are store paths ahead of the system's, as
#     Fedora's dnf line makes them a hard dependency. `systemctl --user` (the
#     "Restart Touch Bar" button) is appended instead, so the system's own
#     systemd wins when it is on PATH.
#
# No root at runtime and nothing outside the user's home: ~/.config/
# kait2en-touchbar/{icons,keys.toml}, ~/.config/dfr-creator, ~/.cache/
# {dfr-creator,dfr-studio} and, for the optional Nerd Font, ~/.local/share/
# fonts, which NixOS's fontconfig reads by default (fonts.fontconfig.
# includeUserConf).
{
  lib,
  python3Packages,
  wrapGAppsHook4,
  gobject-introspection,
  gtk4,
  libadwaita,
  potrace,
  librsvg,
  fontconfig,
  systemd,
}:

python3Packages.buildPythonApplication {
  pname = "t2-dfr-creator";
  version = "0.3.0";
  pyproject = false;

  src = lib.cleanSource ./.;

  nativeBuildInputs = [
    wrapGAppsHook4
    gobject-introspection
  ];

  buildInputs = [
    gtk4
    libadwaita
  ];

  dependencies = with python3Packages; [
    pygobject3
    pillow
  ];

  postPatch = ''
    substituteInPlace t2-dfr-creator \
      --replace-fail '"/usr/local/share/t2-dfr-creator"' "\"$out/share/t2-dfr-creator\""
    substituteInPlace org.t2dfrcreator.gtk.desktop \
      --replace-fail '/usr/local/bin/' "$out/bin/"
  '';

  dontBuild = true;

  installPhase = ''
    runHook preInstall
    install -d "$out/share/t2-dfr-creator/dfr_studio"
    install -m644 dfr_studio/*.py "$out/share/t2-dfr-creator/dfr_studio/"
    install -Dm755 t2-dfr-creator "$out/bin/t2-dfr-creator"
    install -Dm644 org.t2dfrcreator.gtk.desktop \
      "$out/share/applications/org.t2dfrcreator.gtk.desktop"
    install -Dm644 org.t2dfrcreator.gtk.svg \
      "$out/share/icons/hicolor/scalable/apps/org.t2dfrcreator.gtk.svg"
    runHook postInstall
  '';

  # One wrapper, not two: let wrapPythonPrograms carry the GApps environment.
  dontWrapGApps = true;
  preFixup = ''
    makeWrapperArgs+=(
      "''${gappsWrapperArgs[@]}"
      --prefix PATH : ${
        lib.makeBinPath [
          potrace
          librsvg
          fontconfig.bin
        ]
      }
      --suffix PATH : ${lib.makeBinPath [ systemd ]}
    )
  '';

  # The launcher imports from $out/share, outside site-packages, so the usual
  # pythonImportsCheck cannot see it; prove the module tree parses instead
  # (without writing __pycache__ into $out).
  doInstallCheck = true;
  installCheckPhase = ''
    runHook preInstallCheck
    ${python3Packages.python.interpreter} -c 'import ast, sys; [ast.parse(open(f).read(), f) for f in sys.argv[1:]]' \
      "$out"/share/t2-dfr-creator/dfr_studio/*.py
    runHook postInstallCheck
  '';

  meta = {
    description = "Creates white SVG icons for the KaiT2en Touch Bar's personal keys";
    mainProgram = "t2-dfr-creator";
    platforms = lib.platforms.linux;
    license = lib.licenses.gpl3Plus;
  };
}
