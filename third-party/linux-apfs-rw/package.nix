# linux-apfs-rw with Apple T2 inline-AES read support — see ./KAIT2EN.md.
#
# nixpkgs ships linux-apfs-rw as the out-of-tree `apfs` kernel module
# (`linuxPackages.apfs`, upstream https://github.com/linux-apfs/linux-apfs-rw).
# This package is that package plus `./linux-apfs-rw-t2-crypto.patch`, so the
# internal macOS APFS *data* volume (hardware-encrypted by the T2 ANS2, VEK
# sealed in the SEP) mounts read-only on Linux — the kernel-module counterpart
# of the patched apfs-fuse.
#
# The patch is OPT-IN: with the mount options unset the module behaves exactly
# like upstream. It engages only when given
#   -o t2vek=<128 hex>,t2base=<partition first-LBA>
# where t2vek is the 64-byte SEP-wrapped volume key (bridgeOS op 0x41) and
# t2base maps apfs block numbers to absolute namespace LBAs. It then routes
# encrypted reads through the KaiT2en-patched `nvme`'s inline-crypto READ:
#   - volume metadata (fs-tree): self-validating — only blocks that fail their
#     Fletcher64 checksum are crypto-read (tweak = block number);
#   - file data: crypto-read with tweak = extent crypto_id + block offset.
# The nvme kernel entry point `t2nvme_crypto_read_kern` is a WEAK symbol here,
# so this builds and loads even against an unpatched nvme; the feature simply
# returns -ENODEV until the t2-nvme crypto export (modules/t2-nvme) is present.
#
# `apfs` is a kernel module, so it is bound to one kernel. The default here is
# the one from `pkgs.linuxPackages`; point it at another kernel's package set
# with `.override`, which is what the NixOS module does:
#
#   pkgs.linux-apfs-rw.override { apfs = config.boot.kernelPackages.apfs; }
#
# The sources next to this file are the vendored upstream tree (see
# ./UPSTREAM.md) used by the Fedora DKMS installer; this derivation builds
# nixpkgs' pinned release, not that copy.
{
  linuxPackages,
  apfs ? linuxPackages.apfs,
}:

# `apfs-t2` is what the rest of the tree calls this driver (the
# `apfs-t2-vek.service` unit, apps/t2-apfs-vek, modules/t2-nvme), so the
# derivation keeps that name even though the attribute is `linux-apfs-rw`.
apfs.overrideAttrs (old: {
  pname = "apfs-t2";
  patches = (old.patches or [ ]) ++ [ ./linux-apfs-rw-t2-crypto.patch ];
})
