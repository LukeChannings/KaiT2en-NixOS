# t2sep-preboot — seat SEP endpoint 7 from EFI before a cold Linux boot

A `x86_64-unknown-uefi` image that creates the SEP keystore endpoint (ep7) on
the real T2 `106b:1802` mailbox **before** Linux starts, then chainloads the
loader. It closes the cold-boot gap that today only the macOS-login → warm-restart
workflow fills.

## Why this can work (the reversal)

`t2sep` gets a live ep7 **warm** because a prior macOS boot created it and the
endpoint persists for the SEP's power cycle. A **cold** Linux boot never creates
it, and for a long time that looked like a hard wall ("the SEP won't advertise
ep7 to Intel cold").

touch-id-re's static RE (`HYPOTHESES.csv` 45.O) overturned the host-side half of
that: the macOS kernel does **not** wait for an advertisement. `AppleKeyStore`
obtains ep7 by calling `AppleSEPManager::endpointForHandle(7)` — which **creates
the endpoint blind** from the index alone (no discovery/advert-table lookup;
`endpointIsAdvertised` has zero callers on that path) — and then registers two
16 KiB out-of-line buffers with `SET_OOL_IN` / `SET_OOL_OUT`. That registration
is the only wire traffic, and its format is byte-identical to what
`t2sep_control()` already sends warm.

So an EFI image can replay the same mailbox sequence cold. The one remaining
unknown is **SEP-side**: will the cold SEP service an ep7 OOL registration it
never advertised to Intel? This image is the experiment that answers it.

## What it does

1. Only acts when **armed** (EFI var `T2SepEp7Arm` byte0 == 1). Unarmed it is a
   transparent chainloader and never touches the SEP.
2. Finds the `106b:1802` function via `EFI_PCI_IO_PROTOCOL` (config dword0 ==
   `0x1802106b`).
3. Allocates two 16 KiB `EfiReservedMemoryType` OOL buffers and maps them
   common-buffer DMA (SEP-visible device addresses). Reserved so a chainloaded
   Linux leaves them intact (same rationale as `t2sep`'s reserved OOL pool).
4. Posts, on BAR4, mirroring `t2sep_mailbox.c` / `t2sep_control()`:
   - `SET_OOL_IN`  (opcode 2) tag 1, target ep 7
   - `SET_OOL_OUT` (opcode 3) tag 2, target ep 7
   each `word0 = 0 | tag<<8 | opcode<<16 | 7<<24`, `word1 = dev_addr>>12`,
   `word2 = 0x4000`, `word3 = 0`; waits for the tagged EP0 reply.
5. Writes the outcome to EFI var `T2SepEp7Result` (see layout below) and
   **always chainloads** so a failure can never wedge the boot.

It never writes the IOP start/reset registers (`0x8028/0x8040/0x8048`) — the
cold SEP is already running — and never issues a keybag op.

### `T2SepEp7Result` layout (28 bytes, little-endian)

| off | size | meaning |
|-----|------|---------|
| 0   | 1 | version (1) |
| 1   | 1 | SEP found (1/0) |
| 2   | 1 | SET_OOL_IN code: 0 ok, 1 timeout, 2 sep-result, 3 flooded, 4 bar/alloc |
| 3   | 1 | SET_OOL_OUT code (same enum) |
| 4   | 4 | SEP result word for IN (when code 2) |
| 8   | 4 | SEP result word for OUT |
| 12  | 8 | IN buffer device address |
| 20  | 8 | OUT buffer device address |

Read it from Linux: `hexdump -C /sys/firmware/efi/efivars/T2SepEp7Result-7e1dca1b-5b2e-4c9a-9d3f-5e70ad3c0001`.

## Arm / disarm (owner-gated; AGENTS.md live-safety)

```
GUID=7e1dca1b-5b2e-4c9a-9d3f-5e70ad3c0001
# arm (one SEP transaction on the next boot)
printf '\x07\x00\x00\x00\x01' > /sys/firmware/efi/efivars/T2SepEp7Arm-$GUID   # attrs NV|BS|RT + value 1
# disarm
printf '\x07\x00\x00\x00\x00' > /sys/firmware/efi/efivars/T2SepEp7Arm-$GUID
```
(The 4-byte attribute prefix `07 00 00 00` = NON_VOLATILE|BOOTSERVICE|RUNTIME is
required by efivarfs.)

## Build

```
nix-build -E 'with import <nixpkgs> {}; callPackage ./preboot.nix {}'
# -> result/share/t2sep/t2sep-preboot.efi   (PE32+ UEFI image)
```

Same `-Z build-std` toolchain dance as `apps/t2-hybrid-gpu-control/preboot.nix`
(no prebuilt std for `x86_64-unknown-uefi` in nixpkgs' rustc).

## Validation path (do NOT skip to live)

- **M1 build.** `nix-build` the image. Resolve any `uefi`-crate API drift at the
  `pci_io`/`boot` edges (the PCI protocol FFI is hand-written against the stable
  UEFI ABI; the crate helpers — `open_protocol`, `allocate_pages`, device-path
  builder — are the only version-sensitive calls).
- **M2 offline.** Boot it under the touch-id-re QEMU rig against
  `packages/sep-vfio-device` (the emulated `106b:1802`). The device's
  `decode_tx` must log the two EP0 `SET_OOL` ops with endpoint byte3 == 7 and
  reply; `T2SepEp7Result` codes must be 0/0. This proves the wire bytes and the
  `uefi` API before any hardware.
- **M3 live (owner-gated, one shot).** Deploy to the ESP, put it first in
  BootOrder, arm, cold-boot. Read `T2SepEp7Result`:
  - codes `0/0` → the cold SEP **accepted** the ep7 registration → cold bring-up
    is real; wire `t2sep` to reuse the registered reserved OOL buffers instead of
    re-registering.
  - `SepResult` (code 2) → the SEP rejected it; the result word is the SEP error
    to decode next.
  - timeout (code 1) → no reply; the cold SEP ignores an un-advertised ep7 setup
    (the EFI-timing or SEP-side-gate branch).
  Per AGENTS.md §SAFETY: one SEP transaction per boot, STOP on any unexpected
  status, never touch the system keybag.
