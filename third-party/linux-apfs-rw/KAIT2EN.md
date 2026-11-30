# Kait2en changes — apfs-t2, linux-apfs-rw with Apple T2 inline-AES read support

The vendored sources in this directory are unmodified upstream (see
`UPSTREAM.md`). The Kait2en change is `linux-apfs-rw-t2-crypto.patch`, applied
by `package.nix` on top of nixpkgs' out-of-tree `apfs` driver (linux-apfs-rw
0.3.22) so the **internal macOS APFS data volume** — which the T2's ANS2 NVMe
controller encrypts in hardware, with the volume key (VEK) sealed in the Secure
Enclave and never released to the host in plaintext — mounts **read-only** on
Linux. It is the kernel-module counterpart of the patched `apfs-fuse`.

Both delivery paths apply the same patch:

| path | base sources | applied by |
|---|---|---|
| Nix | nixpkgs' pinned `apfs` release (0.3.22) | `package.nix` |
| Fedora DKMS | the vendored tree in this directory (`v0.3.22-14`) | `scripts/fedora/install-dkms-modules.sh`, to the `/usr/src` copy |

The patch is kept against the 0.3.22 release nixpkgs pins, where it applies
exactly; against the vendored tree it applies with offsets. Keeping it out of
the vendored sources is what lets that copy stay byte-identical to upstream and
so trivial to re-sync — but it does mean both bases have to be re-checked when
either moves.

`package.nix` is exposed as `pkgs.linux-apfs-rw` through this flake's overlay
(`perSystem.overlayAttrs` in flake.nix, attached to every profile and to the
`kait2en-kernel` module export), and is the default for
`hardware.kait2en.apfs.package`. Override that option with
`config.boot.kernelPackages.apfs` for the stock driver.

## Opt-in: default behaviour is unchanged

With no extra mount options the module behaves **exactly** like upstream. The T2
path engages only when both options are given:

```
mount -t apfs -o ro,t2vek=<128 hex>,t2base=<first-LBA> /dev/nvme0n1p2 /mnt
```

- `t2vek=` — the **64-byte SEP-wrapped VEK** (128 hex chars) for the target
  volume, obtained from bridgeOS **op 0x41** on a warm ep7 (`t2-apfs-vek
  vek-refresh`, apps/t2-apfs-vek; the wrapped form starts `61 b0 01 00 …`).
  This is not a plaintext key — it drives the hardware engine, exactly as
  macOS does.
- `t2base=` — the partition's first **namespace LBA** (4 KiB units), so
  `absolute LBA = t2base + apfs block number`. For `/dev/nvme0n1p2` this is
  `76806` (`sfdisk -d` / sector-size 4096).

## How it works (key-routing model)

| on-disk zone | encryption | how apfs-t2 reads it |
|---|---|---|
| container metadata (nxsb, omaps, checkpoint, APSB, spaceman) | plaintext | normal read |
| volume catalog (fs-tree) metadata objects | VEK, AES-XTS tweak = block no. | **self-validating**: only blocks failing their Fletcher64 checksum are crypto-read (`apfs_read_object_block` → `apfs_t2_decrypt_object`) |
| file-data extents | VEK, tweak = extent `crypto_id` + block offset | custom `read_folio`/`readahead` (`apfs_t2_read_folio`) |

All crypto reads are issued through the KaiT2en-patched `nvme`'s exported
`t2nvme_crypto_read_kern` (modules/t2-nvme, patch `0002`), which runs the same
ANS2 inline-AES READ as `NVME_IOCTL_CRYPTO_IO` into a kernel buffer. The symbol
is referenced **weakly**, so apfs-t2 builds and loads even against an unpatched
`nvme`; the feature then just returns `-ENODEV`.

Read-only by construction (only NVMe READ 0x02; no key is ever plaintext).

## Status

Both modules compile against the kernel and the cross-module symbol resolves
(`nvme-core.ko` exports `t2nvme_crypto_read_kern`; `apfs.ko` holds the matching
weak ref). **Not yet boot-tested** as a kernel mount — the equivalent userspace
path (patched apfs-fuse, same keys/tweaks) is proven end-to-end.
First boot test: `modprobe nvme` (patched) then mount as above and
`ls /mnt`; compare against the apfs-fuse mount.
