# gpu-runtime-pm rebased onto 7.2

The series one directory up targets the kernel Fedora stable ships, which is
the series `nix/pkgs/kernel` selects — currently 7.3. ZFS
(`hardware.kait2en.zfs`) holds the kernel back to 7.2, the newest series
OpenZFS supports, and four entries of that series do not apply there.

This directory holds rebased copies of exactly those four. `nix/pkgs/gpu-runtime-pm`
resolves every entry of `../series` under a directory named for the kernel's
`major.minor` before falling back to the top-level file, so the ordering still
comes from the one `series` and nothing else is duplicated.

## Why each one diverges

Two tree-wide 7.3 changes account for all of it:

* 7.3 split the `amdgpu_dm` megafile. `amdgpu_dm.c` became
  `amdgpu_dm_connector.c`, `amdgpu_dm_backlight.c`, `amdgpu_dm_audio.c`,
  `amdgpu_dm_cursor.c`, `amdgpu_dm_dmub.c` and `amdgpu_dm_freesync.c`. On 7.2
  the code these patches touch is still in `amdgpu_dm.c`, at different line
  numbers but with identical context.
* `smu_set_ac_dc()` grew a second parameter in 7.3.

| Patch | Divergence |
| --- | --- |
| `0003-…-5K-iMacs` | The three `amdgpu_dm_connector.c` hunks retargeted at `amdgpu_dm.c`. The file therefore appears twice in the patch; `patch` applies the sections in order and absorbs the line-number drift as offsets. |
| `0006-…-AC-DC-notification` | `smu_set_ac_dc(…, true)` → `smu_set_ac_dc(…)`, matching 7.2's one-parameter signature. |
| `0007-…-panel-power-savings` | Retargeted from `amdgpu_dm_backlight.c` to `amdgpu_dm.c`, and the hunk rewritten: 7.2's `amdgpu_dm_should_create_sysfs()` has no `link` local (the `panel_type`/CACP check that introduced it is 7.3-only), so the rebase declares `struct dc_link *link` itself. The guard it adds, `link->edp_sink_present`, is unchanged and present on 7.2. |
| `0014-…-scope-the-5K-iMac-quirk` | The two comment-only `amdgpu_dm_connector.c` hunks retargeted at `amdgpu_dm.c`. Nothing else; the patch only fails because it builds on 0003. |

## Maintenance

These are copies, so a change to one of the four upstream patches has to be
mirrored here. The build is the gate: an entry that stops applying fails
`nix build .#gpu-runtime-pm-zfs` (gated by `nix flake check`) rather than
silently dropping out.

Delete a file here as soon as the held-back series no longer needs it, and
delete the whole directory when ZFS no longer needs a held-back kernel — the
same event that retires `nix/modules/kait2en-zfs` and the `nixpkgs-zfs` input.
