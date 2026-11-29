# nvme: Apple T2 ANS2 inline-AES crypto read (read-only)

Adds `NVME_IOCTL_CRYPTO_IO` to the in-tree `nvme` driver so Linux can drive the
T2 ANS2 controller's **inline AES-XTS engine** — the same hardware path macOS
and apfs.efi use to decrypt APFS on this machine. This is the KaiT2en analog of
macOS `IONVMeFamily`'s per-command crypto SQE (see touch-id-re Plan 39, M4).

## Why this is possible with a tiny patch

The ANS2 controller (`106b:2005`) already gets `NVME_QUIRK_128_BYTES_SQES` in
mainline `nvme`, so `dev->io_sqes = 7` and every I/O SQ entry is **128 bytes**
(`drivers/nvme/host/pci.c`). Normal commands fill bytes 0..63 and leave 64..127
unused. macOS packs a 64-byte *wrapped* key into exactly that region
(`AppleNVMeRequest::BuildCommandReadStruct`, touch-id-re `sep-re/plan39-nvme-
crypto-sqe-map.md`). The controller advertises `sqes = 0x76` (max 128B, min 64B)
and `lbaf0 lbads=12` (4096-byte LBAs).

## What the patch does

- `include/uapi/linux/nvme_ioctl.h`: new `struct nvme_crypto_io` +
  `NVME_IOCTL_CRYPTO_IO` (`_IOWR('N', 0x4a, ...)`).
- `drivers/nvme/host/nvme.h`: `struct nvme_request` gains `crypto_klen` +
  `crypto_key[64]`.
- `drivers/nvme/host/pci.c` `nvme_sq_copy_cmd()`: when an I/O SQE is 128 bytes
  **and a key is attached**, pack it into bytes 64..127 per the macOS layout
  (`ext+0x00 = key[0:4]` header word `0x0001b061`, `ext+0x10 = key[0x10:0x40]`).
  Normal I/O SQEs are left **byte-for-byte unchanged** (the extended region is
  only touched when `crypto_klen == 64`), so root-FS traffic is unaffected.
- `drivers/nvme/host/ioctl.c` `nvme_crypto_io_cmd()`: builds a standard READ
  (opcode `0x02`) with CDW13 = `keyTag | securityMode<<8 | wrapped<<12`,
  attaches the wrapped key, submits on the namespace I/O queue via the normal
  blk-mq path.

## Safety

- **Read-only by construction.** `nvme_crypto_io_cmd` rejects any opcode other
  than `0x02` (read); no write/format/sanitize/admin command can be issued
  through it. Requires `CAP_SYS_ADMIN`.
- Normal I/O path is untouched for non-crypto commands.
- Only the Apple 128-byte-SQE quirk path is affected; on any other controller
  `nvmeq->sqes == NVME_NVM_IOSQES` and the new branch is never entered.

## Deploy on NixOS (generation rollback = the safety net)

`nvme` is a module built into the kernel derivation, so apply via
`boot.kernelPatches` in the host config and stage a **new generation**:

```nix
boot.kernelPatches = [{
  name = "nvme-t2-ans2-crypto-read";
  patch = ../KaiT2en-NixOS/patches/currently-testing/nvme-t2-ans2-crypto-read/0001-nvme-apple-t2-ans2-inline-crypto-read.patch;
}];
```

```sh
sudo nixos-rebuild boot          # build + stage, keep the running kernel
sudo reboot                      # boot the patched generation
# if it misbehaves: pick the PREVIOUS generation at the bootloader (rollback)
```

The patch applies cleanly to `linux-7.2.15` (this box). Verify:
`patch -p1 --dry-run < 0001-...patch` from a kernel source root.

## Test (Plan 39 M2 tracer)

```sh
sudo t2-apfs-decrypt --key wrapped-media-key-64.bin \
     --oracle keylocker.bin          # defaults: /dev/nvme0n1, slba 18700963, mode 3
```
Success = output differs from the encrypted oracle AND `kl_version == 2`.
