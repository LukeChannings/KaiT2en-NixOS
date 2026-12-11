{ stdenv, lib }:

stdenv.mkDerivation {
  pname = "t2-apfs-decrypt";
  version = "0.1.0";

  src = lib.cleanSource ./.;

  makeFlags = [ "PREFIX=$(out)" ];

  meta = {
    description =
      "Crypto-read tracer: drive the Apple T2 ANS2 inline-AES engine from Linux "
      + "to crypto-read one APFS block (read-only). Requires the KaiT2en nvme "
      + "patch adding NVME_IOCTL_CRYPTO_IO.";
    license = lib.licenses.gpl2Only;
    platforms = lib.platforms.linux;
    mainProgram = "t2-apfs-decrypt";
  };
}
