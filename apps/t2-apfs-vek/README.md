# t2-apfs-vek

Per-boot, warm-gated refresh of the SEP-wrapped APFS **volume encryption key
(VEK)** that lets Linux mount the internal macOS APFS volume on an Apple T2
Mac, read-only, through the T2's own inline-AES engine.

## Background: how the T2 encrypts the disk

On a T2 Mac the internal SSD is **always encrypted in hardware**, FileVault on
or off. The NVMe controller (Apple's ANS2) carries an inline AES-128-XTS
engine that seals every block on its way to NAND; the tweak is the block
address. The key that engine uses is the per-volume **VEK** (32 bytes = two
AES-128 halves), reachable only through a chain of wrapped keys rooted in a
device key fused into the SEP:

```
SEP device key (fused, never leaves the SEP)
  └─ unwraps the media key            (T2 effaceable NOR, 'apfs'/MODKEY locker)
       └─ AES-128-XTS-decrypts the container keybag (nx_keylocker, ciphertext on disk)
            └─ yields the KB_TAG_VOLUME_KEY record (the wrapped VEK + KEK chain)
                 └─ SEP op 0x41 (fv_unwrap_vek) unwraps the VEK
                      └─ drives the ANS2 inline-AES engine
```

With FileVault off (`APFS_FS_ONEKEY`), no password sits in that chain — the
SEP releases the VEK automatically at boot. That is what this tool reproduces
from Linux, on the owner's own machine, with the owner's own SEP.

Two properties shape the design:

1. **The usable VEK form is session-bound.** Op 0x41 over the host keystore
   endpoint (ep7, `/dev/t2sep`) answers with a 64-byte **hardware-wrapped**
   VEK (magic `61 b0 01 00`), sealed to the *current boot's* SEP session —
   it is exactly the form the ANS2 engine accepts, and it **rotates every
   boot**. It cannot be cached: last boot's key is garbage this boot.
2. **A bad key panics the kernel.** Crypto-reads with a stale/cold key return
   garbage; the self-validating `apfs-t2` driver parses that garbage as a
   b-tree node and oopses. The key must therefore be *proven* before the
   mount ever sees it.

Additionally, ep7 is **warm-only** under Linux: it exists only after a
macOS boot in the same power session (cold → macOS → warm-restart → Linux).
A cold boot has no path to the key — by design the volume then simply does
not mount.

## What `vek-refresh` does (the whole gate)

A single pipeline, one subcommand, dry-run by default:

1. **Warm gate** — read the t2sep driver's cached ep7 `capabilities` sysfs
   attribute (no SEP op). Not warm → remove any stale key, exit 0, publish
   nothing: the gated mount does not run. Clean cold-boot path.
2. **Locate the pre-flight block** — a read-only walk of the **plaintext**
   APFS container metadata resolves the volume's current catalog-root paddr
   from its UUID (`--volume-uuid`). The catalog root is a copy-on-write
   b-tree root that relocates whenever macOS writes, so it is derived live,
   never cached.
3. **Mint** — ONE op 0x41 `fv_unwrap_vek` over ep7, with the volume's
   `KB_TAG_VOLUME_KEY` record (`--record`) as input → the fresh 64-byte
   wrapped VEK. STOP on any SEP error.
4. **Pre-flight (the panic firewall)** — ONE userspace crypto-read of the
   catalog-root block through the patched nvme's `NVME_IOCTL_CRYPTO_IO`
   ioctl, using the fresh key (CDW13 `0x1300` = wrapped-key mode, CDW14 =
   container-relative paddr as the XTS tweak). The decrypted block must pass
   its APFS **Fletcher64** checksum and carry a b-tree object type. A wrong
   key fails here, in userspace — never in the kernel mount.
5. **Publish** — atomically install the 64-byte wrapped VEK to tmpfs
   (default `/run/apfs-t2/vek`, 0600). The `apfs-t2` mount binds to this
   file via `t2vekfile=` + `ConditionPathExists`; on tmpfs it dies with the
   session it belongs to.

Safety contract: read-only throughout (NVMe READ + sysfs reads); exactly one
SEP op per `--commit`; STOP on any unexpected status; DRY-RUN by default
(prints the warm verdict, the op-0x41 frame, and the pre-flight parameters,
sends and writes nothing).

## Provisioning: the `--record` input

The op-0x41 input is the volume's `KB_TAG_VOLUME_KEY` record (~430–512 B),
which is **static on disk** — it lives in the container keybag and only
changes if the volume is re-keyed. Capturing it is a **one-time** step: unwrap
the media key (SEP op 0x32), AES-128-XTS-decrypt the `nx_keylocker` block,
and extract the record for the volume's UUID. The record is SEP-sealed —
useless without this machine's warm SEP — so it is safe to store in the
clear.

## Wire-compatibility is load-bearing

The SEP's AKS framing (84-byte v2 header, SHA-256[:16] digest over
bytes[20..]) and the op-0x41 body layout are pinned byte-for-byte by golden
unit tests, cross-checked against live macOS SEP traffic and the kernel
t2sep codec (`modules/t2sep`). A malformed ep7 frame can fault the SEP's
MDMA engine: do not "clean up" the framing.

Likewise the `#[repr(C)] NvmeCryptoIo` struct mirrors
`modules/t2-nvme/nvme_t2_crypto.h` (112 bytes, `_IOWR('N', 0x4a, …)` =
`0xC0704E4A`); unit tests enforce the pin.

Dependencies: `anyhow` + `libc` only.

## Usage

Normally wired up by `nix/modules/kait2en-apfs-vek`
(`hardware.kait2en.apfs.dynamicVek`) as the `apfs-t2-vek.service` oneshot.
Manually:

```sh
# dry run: warm verdict + the op-0x41 frame + the pre-flight plan, nothing sent
t2-apfs-vek vek-refresh --record @/path/to/record --volume-uuid <UUID>

# the real thing: ONE op 0x41 + pre-flight + publish to /run/apfs-t2/vek
t2-apfs-vek vek-refresh --record @/path/to/record --volume-uuid <UUID> --commit
```
