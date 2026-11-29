# t2-nvme — Apple T2 ANS2 inline-AES crypto read (out-of-tree nvme override)

Rebuilds **only** the two nvme modules (`nvme-core.ko`, `nvme.ko`) with a small
patch and makes them override the in-tree ones, instead of recompiling the
whole kernel via `boot.kernelPatches`. Part of the KaiT2en effort to add native
Touch ID / APFS support to Linux-on-T2 (touch-id-re Plan 39).

## What it adds

A read-only ioctl `NVME_IOCTL_CRYPTO_IO` (see `nvme_t2_crypto.h`) that issues a
standard NVMe READ (opcode `0x02`) carrying a 64-byte **wrapped** key inline in
the controller's 128-byte SQE. The T2 ANS2 engine unwraps the key with its
device key and AES-XTS-decrypts the block (LBA = tweak) — the same hardware path
macOS/apfs.efi use for APFS on this machine. Drives `apps/t2-apfs-decrypt`.

Small because mainline `nvme` **already** emits 128-byte I/O SQEs for this
controller (`NVME_QUIRK_128_BYTES_SQES`, `dev->io_sqes = 7`); the key just rides
in the otherwise-unused bytes 64..127 (`nvme_sq_copy_cmd`). **Read-only by
construction** (rejects any opcode but READ) and the extended SQE region is only
touched when a key is attached, so normal root-FS I/O is byte-for-byte unchanged.

## How it builds (no vendored source)

`package.nix` stages `drivers/nvme/host/*` from the booted kernel's own
`kernel.src`, drops in this `Makefile` (a trimmed in-tree Kbuild: `nvme-core` +
`nvme` only) and `nvme_t2_crypto.h`, applies
`0001-nvme-t2-ans2-crypto-read.patch`, and builds against the configured kernel.
It survives kernel bumps as long as the patch still applies.

The in-tree, upstream-submittable form of the same change (which edits the
kernel UAPI header directly) lives in touch-id-re at
`patches/currently-testing/nvme-t2-ans2-crypto-read`; this OOT variant differs
only in moving the UAPI struct/ioctl into the module-local `nvme_t2_crypto.h`.

## How the override works

The .ko install into `lib/modules/<ver>/updates/`, which `depmod` ranks above
`kernel/` (verified on kmod 31, default config). So `modprobe nvme` and the
NixOS initrd both resolve `nvme` / `nvme-core` to **ours**. No blacklist or
rename needed — the module names are unchanged, so autoload-by-PCI-modalias and
`/dev/nvme0` still work. Since root is on nvme, the patched modules are what the
initrd loads.

## Deploy / roll back

Included in the default `hardware.kait2en` module set, so a normal
`sudo nixos-rebuild boot` picks it up (rebuilding only the modules, not the
kernel). Reboot into the new generation. If a build or boot regresses, select
the **previous generation** at the bootloader. To disable permanently, drop
`t2-nvme` from `hardware.kait2en.modulePackages`.

### Verify after boot

```sh
# ours loaded from updates/, not kernel/
modinfo nvme | grep filename   # -> .../updates/nvme.ko
sudo t2-apfs-decrypt --key wrapped-media-key-64.bin --oracle keylocker.bin
```

## `0002-nvme-t2-crypto-kernel-export.patch` — in-kernel API for linux-apfs-rw

Adds `t2nvme_crypto_read_kern(bdev, slba, nlb, cdw13, cdw14, key64, buf, len)`
(EXPORT_SYMBOL_GPL): the same read-only inline-crypto READ as
`NVME_IOCTL_CRYPTO_IO`, but issued into a **kernel** buffer (`blk_rq_map_kern`),
with multipath-aware namespace resolution from the block_device. This lets the
T2-crypto `apfs` driver (`nix/pkgs/apfs-t2`, linux-apfs-rw) mount the
hardware-encrypted internal macOS data volume read-only — the kernel counterpart
of the patched apfs-fuse (touch-id-re Plan 39 M3). `apfs` references the symbol
weakly, so it is an optional, decoupled dependency.
