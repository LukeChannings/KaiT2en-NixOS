# t2-apfs-decrypt

Plan 39 **M2 tracer**: issue one read-only NVMe *crypto* READ to the Apple T2
ANS2 controller and get back a hardware-decrypted APFS block. It uses the
`NVME_IOCTL_CRYPTO_IO` ioctl added by the KaiT2en nvme patch
(`patches/currently-testing/nvme-t2-ans2-crypto-read`), which carries a 64-byte
wrapped key inline in the controller's 128-byte SQE. The ANS2 engine unwraps
the key with its device key and AES-XTS-decrypts the block (LBA = tweak).

Read-only and non-destructive: the tool only ever sets opcode `0x02` (READ).

## Prerequisites

1. Boot the kernel with the nvme crypto-read patch applied (see that patch's
   README — `boot.kernelPatches`, new NixOS generation, rollback if needed).
2. A 64-byte **wrapped** key file. For the container keybag this is the op-0x32
   reply body: take `captures/effaceable-20261129/op32-reply-v1.hex` and slice
   bytes `0x08..0x48` (the 64B `{16B hdr 0x0001b061 | 32B | 16B}` output):
   ```sh
   xxd -r -p op32-reply-v1.hex | dd bs=1 skip=8 count=64 of=wrapped-media-key-64.bin
   ```
   Sanity: `wrapped-media-key-64.bin` must start `61 b0 01 00`.

## Run

```sh
# default target = nx_keylocker (paddr 18700963), mode 3 (wrapped media key)
sudo t2-apfs-decrypt \
    --key wrapped-media-key-64.bin \
    --oracle keylocker.bin \
    --out   keylocker.decrypted.bin
```

Options: `--dev` (default `/dev/nvme0n1`), `--slba`, `--nlb`, `--mode`
(default 3), `--tag`, `--nsid`, `--out`, `--oracle`.

## Interpreting the result

- **ioctl OK (status 0)** + **output DIFFERS from oracle** + **kl_version == 2**
  → the hardware crypto-read path works; Plan 39 M2 is proven. Everything after
  is engineering (M3: wire into apfs-fuse via a block shim).
- **positive ioctl rc** = an NVMe completion status. STOP; re-check `--mode`,
  the key bytes, and `--slba`. Do not brute-force.
- **output identical to oracle** = no decryption happened; re-RE the SQE map
  (touch-id-re `sep-re/plan39-nvme-crypto-sqe-map.md`).

## Discipline

One command per attempt; stop on any error status. Never point this at
`nvme0n1p1` (EFI) with writes — it can't write anyway, but keep to reads.
