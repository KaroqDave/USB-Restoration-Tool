# Tasks

## Next

2.0 is planned as one release PR. In order:

1. Done: automatic drive detection (see below). Check it on Windows with a
   real stick: plug, unplug and swap while a drive is selected.
2. Done: user-chosen volume label (see below). Check on Windows that a lowercase
   exFAT or NTFS label keeps its case and a FAT32 label comes out upper case.
   Regenerate the README previews (`docs/development.md`, "The README's
   interface previews") on a machine with the usual fonts and the Qt SVG
   plugin: the main window now has a Volume label field.
3. Done: Windows drive-letter and post-refresh volume races (see below). Only
   the logic is tested; a real restore on Windows should confirm nothing else
   changed.
4. Design an optional fake-capacity check (write and read back across the
   drive). It is a new destructive step, so `SECURITY.md` changes first.

- Confirm in CI that the Linux loop tests pass on the `sanitizers` and `.deb`
  jobs with the partition-wait fix below. The environment that made the fix
  could not scan loop partitions, so only CI can run those tests.
- On Windows, run `./scripts/build-standalone.ps1` with `pwsh` from an unelevated
  shell. CI cannot cover this: its runners are elevated. Check that it writes
  `USB-Restoration-Tool-<version>.zip.sha256` beside the zip.
- On Windows, configure, build and test with the `windows` preset from a local
  Developer PowerShell. CI's `build-windows-preset` job covers the same steps.

## Recently completed

- 2026-12-01: Audited the Windows steps after partitioning. Waiting for the new
  volume already polled for 60 s. Two single checks could race: assigning a
  drive letter (Windows automount may take the same letter first) and the
  ownership check after `refreshDisk`. `assignDriveLetter()` and
  `waitForVolumeOwnership()` now retry for 10 s; the second retries only an
  open failure, never a volume on another disk. `test_wmi.cpp` stages both
  races.

- 2026-12-01: The volume label is a field in the main window. The rules moved
  from `restore_protocol` to `core/disk` as `checkVolumeLabel()`, per
  filesystem; the helper's argument parser, `performLinuxRestore` and
  `WindowsDiskService::restore` each re-check it before any step.

- 2026-12-01: The drive list rescans on device changes.
  `DiskService::watchDevices` uses netlink uevents (kernel and udev groups) and
  `/proc/self/mountinfo` on Linux, and disk and volume interface notifications
  on a message-only window on Windows. The GUI debounces bursts by 750 ms,
  defers while a restore or its dialog is open, and reselects only a drive
  `isSameRestoreTarget()` accepts. Only CI has built the Windows half.

- 2026-12-01: Fixed the flaky loop test `rereadsPartitionTableAfterFormatting`.
  Closing the disk's writable descriptor makes udev re-read the partition table
  itself, so `p1` can vanish or belong to no disk for a moment. The restore and
  the test now share `waitForNewPartition()`, which retries until `p1` is listed
  under the disk and fails at once if the disk sequence is wrong. The test's
  setup wait is now 15 s; CI once needed 3050 ms against the old 3 s timeout.
- 2026-11-06: The Windows release zip gets a `.zip.sha256` beside it, in
  `sha256sum` format, like the AppImage, `.deb` and `.rpm`. The build and
  release workflows upload it. Only CI has run the script.
- 2026-11-06: Released v1.9.5. PRs #13, #14 and #15 were merged into `main` in
  order and `v1.9.5` was tagged; the release workflow published all assets.
  The Linux loop tests passed as root on 2026-11-05, and a restore on a
  disposable USB drive succeeded. The 1.9.5 changes are in the changelog.

Release history is in [CHANGELOG.md](../CHANGELOG.md). Keep completion notes
here only while a task is still in flight.

Design boundaries and intentional exclusions are in [polkit-helper.md](polkit-helper.md)
and [SECURITY.md](../SECURITY.md).
