# t2-apfs-vek: per-boot, warm-gated refresh of the SEP-wrapped APFS volume
# encryption key for the T2 ANS2 inline-AES mount (apfs-t2). Warm-gate (ep7
# sysfs read, no SEP op) -> read-only container walk for the catalog-root
# paddr -> ONE op 0x41 over /dev/t2sep -> Fletcher64 pre-flight via the
# patched-nvme NVME_IOCTL_CRYPTO_IO -> publish the 64-byte wrapped VEK to
# tmpfs (0600). Headless CLI; wired up by nix/modules/kait2en-apfs-vek.
#
# The NvmeCryptoIo #[repr(C)] mirror must track modules/t2-nvme/
# nvme_t2_crypto.h (112 bytes, ioctl 0xC0704E4A); the in-crate unit tests pin
# both at build time.
{ lib, rustPlatform }:

rustPlatform.buildRustPackage {
  pname = "t2-apfs-vek";
  version = "0.1.0";

  src = lib.cleanSource ./.;

  cargoLock.lockFile = ./Cargo.lock;

  meta = {
    description = "Per-boot warm-gated SEP-wrapped APFS VEK refresh for Apple T2 Macs";
    mainProgram = "t2-apfs-vek";
    platforms = lib.platforms.linux;
    license = lib.licenses.gpl3Plus;
  };
}
