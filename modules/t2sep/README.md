# t2sep

SEP mailbox transport for the Apple T2, PCI device `106b:1802`. It is the only
way to reach **AppleKeyStore** from Linux.

## Status: packaged, never loaded

Upstream does not install it: `install-dkms-modules.sh` lists it for removal
instead and `AUTOINSTALL` is `no`. This fork packages it anyway — `nix build
.#t2sep`, and `hardware.kait2en` puts it in `boot.extraModulePackages` —
because the SEP token minting behind `t2-services/t2-touchid` needs it built
(and module-signed) against the kernel the machine actually boots.

Packaged is not loaded. The module carries no `MODULE_DEVICE_TABLE`, so it
never autoloads and never binds, and it appears in neither
`hardware.kait2en.loadModules` nor `initrdModules`. Load it by hand for SEP
work.

A module only loads on the vermagic it was compiled for, so pick the build
that matches the kernel you booted:

| Host | Package | Kernel |
|---|---|---|
| Default | `nix build .#t2sep` | the 7.3 series `nix/pkgs/kernel` selects |
| `hardware.kait2en.zfs` | `nix build .#t2sep-zfs` | the held-back 7.2.13 |

On a configured machine neither is needed: `hardware.kait2en` builds the
module set against whichever kernel that host boots and puts it in
`boot.extraModulePackages`, so `modprobe t2sep` just works.

Touch ID does not go through here. The sensor hangs on the SEP endpoint `sbio`
inside bridgeOS and is reachable only over BridgeXPC on the BCE/NCM link.

## Use

```text
modprobe t2sep                   # map BAR4, report mailbox state via sysfs, send nothing
modprobe t2sep register_ool=1    # register OOL DMA, create /dev/t2sep
```

`/dev/t2sep` offers one ioctl, `T2SEP_IOC_EXCHANGE`: endpoint, operation,
request bytes in, response bytes out. The wire format lives in user space; see
`apps/t2-aks`.

Before registering either DMA buffer the driver sends Apple's side-effect-free
endpoint-0 NOP and requires its reply.

**SEP keeps the two registered 16 KiB DMA addresses and has no unregister
command.** The SEP's MDMA engine may DMA into them until the next *power
cycle*, so the driver must never return those pages to the kernel allocator.

### Safe teardown via a reserved region at a fixed low address (preferred)

Reserve a 64 KiB region at boot and point the driver at it with `ool_phys=`; it
`memremap()`s that region and carves the four 16 KiB OOL buffers out of it, so
they live in reserved RAM the page allocator never owns. A stale SEP write can
then only land in that region, and `modprobe -r t2sep` / reload is safe.

The region **must be SEP-reachable**: the SEP's MDMA engine DMAs to the raw
physical address and panics (`:SEPD/MDMA:`) on anything above its reach (~16 GiB;
plan 34). We therefore reserve a **fixed low address** with `memmap=` rather than
`reserve_mem=` -- `reserve_mem=` can't pin an address and its top-down placement
lands high (it hit ~18 GiB on a 16 GiB machine and crashed the SEP).

Add to the kernel command line (NixOS: `boot.kernelParams`) and the modprobe
options, with a low address inside a free System-RAM span (check your e820 map):

```text
memmap=64K$0x50000000          # reserve 64 KiB at 1.25 GiB, out of the allocator
options t2sep ool_phys=0x50000000   # (boot.extraModprobeConfig)
```

The driver refuses `ool_phys` if the region is above the SEP's reach
(`T2SEP_DMA_BITS`) or still overlaps usable System RAM (`region_intersects`), so
a wrong/un-reserved address **fails safe** instead of crashing or corrupting.
`ool_status` reports `pool=1` when the region is active. Requires `iommu=pt`
(identity domain): the SEP is handed the raw physical address as its device
address, which is only correct when the IOMMU does not translate (plan 22.C/D).

### Fallback: pinned shared RAM

Without the carveout the driver falls back to `dma_alloc_coherent()` from
general RAM; because those pages cannot be safely freed while the SEP owns the
registration, it leaks them and **pins itself until reboot** (`ool_status`
shows `retained=1`). Do not force-unload or unbind it in this mode.

## Diagnostics

`mailbox_status`, `ool_status`, `capabilities` and `discovery` sysfs
attributes. Passive discovery decodes endpoint `0xfd` into a
FourCC-to-endpoint table and cannot be combined with OOL registration:

```text
modprobe t2sep discovery_window_ms=30000
modprobe t2sep start_sep=1 probe_testing=1
modprobe t2sep probe_control=1
```

`start_sep=1` performs the BAR4 IOP startup writes. It is an active hardware
operation and off by default.

## Tests

`tests/run.sh` is a host unit test (no kernel or hardware needed) for the AKS
ep7 request wire format. It compiles the real driver builder from `t2sep_aks.h`
and asserts it emits the exact v2 `GET_CAPABILITIES` frame the SEP accepts —
byte-identical to the userspace golden shared with `t2-sep-mint.py` and `sepctl`
`mailbox.rs`. A drift back to the old v1 `0x48`/version-1 header (which panics
the SEP's `SEPD/MDMA` DMA engine on a warm ep7, Plan 34) fails this test or the
compile-time `static_assert`s in `t2sep_aks.h`.

```text
modules/t2sep/tests/run.sh        # ok ... all checks passed
```
