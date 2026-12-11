# t2sep-preboot: a UEFI image that seats SEP keystore endpoint 7 before Linux
# boots cold, then chainloads the real loader.
#
# A warm restart out of macOS leaves ep7 created (it persists for the SEP power
# cycle), which is why `t2sep` can use it warm. A cold Linux boot never creates
# it. touch-id-re's static RE (HYPOTHESES 45.O) proved the macOS kernel obtains
# ep7 by a purely host-driven endpointForHandle(7) + SET_OOL_IN/OUT mailbox
# sequence that needs no SEP advertisement, so this image replays exactly that
# sequence on the real 106b:1802 BAR4 (register-for-register with
# t2sep_mailbox.c / t2sep_control) and hands off to the loader.
#
# Build notes are identical to apps/t2-hybrid-gpu-control/preboot.nix:
#
# 1. The x86_64-unknown-uefi target has no prebuilt std in nixpkgs' rustc, so we
#    build core/alloc/compiler_builtins from source with cargo's -Z build-std
#    (nightly => RUSTC_BOOTSTRAP), vendoring both the app's and rust-std's
#    Cargo.lock crates into one merged directory.
# 2. The chainload targets are substituted into the source (the CHAINLOAD array
#    is fixed-size two), primary loader first.
{
  lib,
  stdenv,
  cargo,
  rustc,
  rustPlatform,
  lld,
  runCommand,
  # Backslash-separated UEFI paths, primary loader first. Defaults: systemd-boot
  # and the removable-media fallback every ESP has.
  chainload ? [
    "\\EFI\\systemd\\systemd-bootx64.efi"
    "\\EFI\\BOOT\\BOOTX64.EFI"
  ],
}:

let
  src = lib.cleanSource ./preboot;

  appVendor = rustPlatform.importCargoLock { lockFile = ./preboot/Cargo.lock; };
  stdVendor = rustPlatform.importCargoLock {
    lockFile = "${rustPlatform.rustLibSrc}/Cargo.lock";
  };

  vendor = runCommand "t2sep-preboot-vendor" { } ''
    mkdir -p $out
    for tree in ${appVendor} ${stdVendor}; do
      for crate in "$tree"/*; do
        name=$(basename "$crate")
        [ -e "$out/$name" ] || ln -s "$crate" "$out/$name"
      done
    done
    cat > $out/config.toml <<EOF
    [source.crates-io]
    replace-with = "vendored-sources"

    [source.vendored-sources]
    directory = "$out"
    EOF
  '';

  quoted = map (path: ''cstr16!("${lib.replaceStrings [ "\\" ] [ "\\\\" ] path}")'') chainload;
in
assert lib.assertMsg (
  lib.length chainload == 2
) "chainload must have exactly 2 entries: CHAINLOAD is a [&CStr16; 2]";
stdenv.mkDerivation {
  pname = "t2sep-preboot";
  version = "0.1.0";
  inherit src;

  nativeBuildInputs = [
    cargo
    rustc
    lld # the uefi target links PE with lld in MSVC flavour
  ];

  RUSTC_BOOTSTRAP = 1;
  __CARGO_TESTS_ONLY_SRC_ROOT = "${rustPlatform.rustLibSrc}";

  postPatch = ''
    substituteInPlace src/main.rs \
      --replace-fail 'cstr16!("\\EFI\\systemd\\systemd-bootx64.efi")' '${lib.elemAt quoted 0}' \
      --replace-fail 'cstr16!("\\EFI\\BOOT\\BOOTX64.EFI")' '${lib.elemAt quoted 1}'
  '';

  buildPhase = ''
    runHook preBuild
    export CARGO_HOME=$PWD/.cargo-home
    mkdir -p "$CARGO_HOME"
    cp ${vendor}/config.toml "$CARGO_HOME/config.toml"
    cargo build --release --locked --offline \
      --target x86_64-unknown-uefi \
      -Z build-std=core,alloc,compiler_builtins \
      -Z build-std-features=compiler-builtins-mem
    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    install -Dm644 target/x86_64-unknown-uefi/release/t2sep-preboot.efi \
      "$out/share/t2sep/t2sep-preboot.efi"
    runHook postInstall
  '';

  dontFixup = true;

  meta = {
    description = "UEFI image seating SEP keystore endpoint 7 before a cold Linux boot";
    platforms = [ "x86_64-linux" ];
    license = lib.licenses.gpl3Plus;
  };
}
