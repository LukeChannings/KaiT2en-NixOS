# Patched nvme-core + nvme (PCI) built out-of-tree for the Apple T2 ANS2
# inline-AES crypto read (touch-id-re Plan 39, M4). We do NOT vendor the nvme
# source: it is staged from the booted kernel's own `kernel.src`
# drivers/nvme/host/*, our patch applied, and built by the shared
# buildKernelModule. The result installs into lib/modules/<ver>/updates so it
# overrides the in-tree nvme / nvme-core in both modprobe and the initrd
# (depmod ranks updates/ above kernel/ — verified on kmod 31).
#
# Read-only by construction: the added NVME_IOCTL_CRYPTO_IO rejects any opcode
# but READ (0x02); normal I/O SQEs are left byte-for-byte unchanged (the 128-
# byte-SQE crypto region is only touched when a wrapped key is attached).
{
  lib,
  runCommand,
  kernel,
  buildKernelModule,
}:

let
  # Stage drivers/nvme/host/* from the exact booted kernel source, drop in the
  # Kbuild + the module-local crypto UAPI header, and apply the patch.
  src = runCommand "t2-nvme-src-${kernel.version}" { } ''
    mkdir -p $out
    tar -C $out --strip-components=4 -xf ${kernel.src} \
      --wildcards 'linux-*/drivers/nvme/host/*.c' 'linux-*/drivers/nvme/host/*.h'
    cp ${./Makefile} $out/Makefile
    cp ${./nvme_t2_crypto.h} $out/nvme_t2_crypto.h
    patch -d $out -p1 < ${./0001-nvme-t2-ans2-crypto-read.patch}
    patch -d $out -p1 < ${./0002-nvme-t2-crypto-kernel-export.patch}
  '';
in
buildKernelModule {
  pname = "t2-nvme";
  version = "0.1";
  inherit src;
  # Override the in-tree modules rather than sit beside them in misc/.
  moduleSubdir = "updates";
  meta = {
    description =
      "Patched nvme (PCI) + nvme-core: Apple T2 ANS2 inline-AES crypto read "
      + "(NVME_IOCTL_CRYPTO_IO, read-only); overrides the in-tree nvme via updates/";
    license = lib.licenses.gpl2Only;
  };
}
