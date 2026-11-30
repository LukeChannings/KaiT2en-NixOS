# linux-apfs-rw

Source: https://github.com/linux-apfs/linux-apfs-rw

Commit: `6cf6de8ad6fa4cb634a700b5d0436d73ee01942c` (`v0.3.22-14-g6cf6de8`)

License: GPL-2.0-only, see `LICENSE`. Files under `lzfse/` are BSD-3-Clause
(Apple Inc.), `libzbitmap.c` and `libzbitmap.h` are GPL-2.0-or-later OR MIT.
Each file carries its `SPDX-License-Identifier`.

The vendored sources are unmodified upstream; `.gitignore` is left out. The
Kait2en additions sit *next to* them and are listed in `KAIT2EN.md`:

- `linux-apfs-rw-t2-crypto.patch` — Apple T2 inline-AES read support
- `package.nix` — the Nix package applying that patch
- `KAIT2EN.md`

The installer (`scripts/fedora/install-dkms-modules.sh`) copies the vendored
tree to `/usr/src`, applies `linux-apfs-rw-t2-crypto.patch` to that copy, and
registers it with DKMS as `linux-apfs-rw`, building the `apfs` module. The patch
is inert unless the T2 mount options are given, so the module behaves like
upstream otherwise. Mounts are read-only unless `-o readwrite` is passed.
