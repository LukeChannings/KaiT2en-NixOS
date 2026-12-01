# t2-power-indicator (apps/t2-power-indicator): the GNOME Shell extension
# upstream added in fd6338b. It shows the SMC's system total power (the `PSTR`
# key) in the top bar, read every two seconds straight from the t2smc hwmon
# device — so it needs `hardware.kait2en.kernel`'s t2smc module loaded, and
# nothing else: no daemon, no unit, no helper, no udev rule, no D-Bus name.
#
# A TypeScript source tree built with `tsc` (the only dependencies are the
# compiler and the @girs type stubs, all devDependencies). Mirrors the
# Makefile's `install` target, which ships exactly two files — metadata.json
# and the compiled dist/extension.js — into
# share/gnome-shell/extensions/<uuid>, where GNOME Shell finds them through
# the system profile (the same route as t2-truetone's extension).
#
# Upstream has no version for it: neither package.json nor metadata.json
# carries one (GNOME takes the extension version from metadata.json's
# optional `version`, which upstream omits), so this follows the sibling apps'
# 0.1.0.
{
  lib,
  buildNpmPackage,
}:

let
  uuid = "t2-power-indicator@kait2en";
in
buildNpmPackage {
  pname = "t2-power-indicator";
  version = "0.1.0";

  src = lib.cleanSource ./.;

  npmDepsHash = "sha256-ICtZHaLs77CGjZQ1bwJywi4h6QgVkcmyJPWfR23kfVU=";

  # `npm run build` is plain `tsc` into ./dist; there is no npm package to
  # install, so the Makefile's two-file layout is reproduced directly.
  installPhase = ''
    runHook preInstall
    install -Dm644 -t "$out/share/gnome-shell/extensions/${uuid}" \
      metadata.json dist/extension.js
    runHook postInstall
  '';

  passthru.extensionUuid = uuid;

  meta = {
    description = "GNOME Shell extension showing the T2 SMC's total system power";
    platforms = lib.platforms.linux;
    license = lib.licenses.gpl3Plus;
  };
}
