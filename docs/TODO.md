# Tasks

## Next

- Release 2.0.1: test the pull request's preview (settings and log only in the
  app's folder; nothing in the registry, `%LOCALAPPDATA%` or `~/.config`),
  merge it and tag `v2.0.1`.
- Optional: restore a disposable stick on Linux from the 2.0.0 `.deb` or
  AppImage. Only CI has covered Linux so far, including the root and
  device-mapper tests.
- Optional: remove what 2.0.0 left outside its folder on first start of 2.0.1.
  Not done, because it means deleting outside the folder.
- On Windows, run `./scripts/build-standalone.ps1` with `pwsh` from an unelevated
  shell. CI cannot cover this: its runners are elevated. Check that it writes
  `USB-Restoration-Tool-<version>.zip.sha256` beside the zip.
- On Windows, configure, build and test with the `windows` preset from a local
  Developer PowerShell. CI's `build-windows-preset` job covers the same steps.

## Recently completed

- 2026-12-08: 2.0.0 released (PR #17, tag `v2.0.0` on `2b3e129`). Hotfix 2.0.1:
  `platform/app_folder.*` names the one folder the app writes into (beside the
  executable, or the `.AppImage` file); settings use an `.ini` there instead of
  the registry and `~/.config`, and the log lost its per-user fallback.

- 2026-12-08: Tested the 2.0.0 preview on Windows with a real stick: a full
  restore, the capacity check ticked (65 s) and unticked (skipped), volume
  labels (exFAT and NTFS keep their case, FAT32 came out as `STICK`, invalid
  labels refused) and drive detection (plug, unplug, swap, typing during a
  rescan). All passed.

- 2026-12-08: The first Windows test of the preview spent 477 s in the
  capacity check (step 7) on one stick: about 480 scattered 64 KiB blocks,
  each forced to flash. The probe now writes about 40 to 90 blocks, Windows
  drops `FILE_FLAG_WRITE_THROUGH`, Linux writes through an `O_DIRECT` twin of
  the verified descriptor instead of the `O_SYNC` one, and one flush precedes
  the read-back. The check is optional: a checkbox, on by default and saved,
  with the helper argument `--capacity-check on|off`. The same stick then took
  65 s (64755 ms).

- 2026-12-08: Final review. A stick pulled during the capacity check is no
  longer called counterfeit (device presence is checked first; Windows'
  `ERROR_GEN_FAILURE` is not a media error). The partition wait compares only
  the disk sequence once the listing passes. The probe logs progress every 5 s
  instead of each quarter, so a slow stick does not trip the 15 s stall notice.
  The plan text updates during scans and shows typed text literally; the disk
  list stays usable during scans. Probe messages, summary and progress moved
  into `core/capacity_probe` for both backends; `BlockDevice::dropReadCache()`
  replaces the flush flag; `isValidVolumeLabel` and duplicated helpers removed.
  Left for after 2.0: one selection model in `MainWindow` instead of three
  flags, the debounce timer as the pending state, one enabled-state function,
  a shared poll helper for the wait loops, and a three-way partition check.

- 2026-12-02: Release review. Background scans no longer disable the label
  field and options mid-edit; only Restore waits. A failed scan keeps the
  selection for the next good scan instead of logging the drive as removed.
  A probe write or read that fails after earlier I/O succeeded is explained as
  a likely counterfeit with where it stopped (`capacityProbeIoRefusal`), but
  only for media errors (`isMediaErrorNumber`, `isMediaErrorCode`), so access
  denied, busy or unplugged keep their own error. The device-mapper test now
  covers a drive that errors past 32 MiB too.

- 2026-12-02: Documented preview eligibility, Windows checksum availability
  and capacity-check limits. The release workflow installs `dmsetup` for the
  wrapping-drive test. Preview publishing and cleanup handle leftover tags
  and surface GitHub deletion errors.

- 2026-12-02: Follow-up review fixes. Windows verifies labels by volume GUID
  and preserves confirmed ownership mismatches. Keyboard focus leaves the
  disk selection empty. Capacity estimates require evidence of a cutoff or
  wrapping. Preview cleanup surfaces GitHub deletion errors.

- 2026-12-02: Review fixes for 2.0.0. Windows retries the first raw probe write
  while the old volume is leaving. Linux requires cache invalidation before
  reading back the probe. Rescans keep a cleared selection empty after drive
  removal. Preview publishing and cleanup share a queue and check the PR state.

- 2026-12-01: Preview builds. `build.yml` publishes every green same-repository
  pull request run as the pre-release `preview-pr-N` and every green push to
  `main` as `nightly`, skipping a run a newer commit has overtaken;
  `preview-cleanup.yml` deletes `preview-pr-N` when the pull request closes.
  A comment on the pull request links its preview and is edited on each publish.
  The README's download table links Stable, Nightly and the releases list.
  `USBRESTORE_BUILD_LABEL` shows "PR N preview build R" or "nightly build R"
  beside the version; the helper and package versions stay `PROJECT_VERSION`.

- 2026-12-01: Counterfeit-drive check. `core/capacity_probe.*` plans tagged
  64 KiB blocks on a power-of-two grid plus every smaller power of two and the
  last block, and judges the read-back. It runs as `RestoreStep::ProbeCapacity`
  on Linux before partitioning and on Windows after removing the old partitions.
  Linux reads from the exclusive descriptor after `fsync` and `BLKFLSBUF`.
  Windows tries to reopen the handle with `FILE_FLAG_NO_BUFFERING`. Protocol
  version 6.
- 2026-12-01: Audited the Windows steps after partitioning. Waiting for the new
  volume already polled for 60 s. Two single checks could race: assigning a
  drive letter (Windows automount may take the same letter first) and the
  ownership check after `refreshDisk`. `assignDriveLetter()` and
  `waitForVolumeOwnership()` retry for 10 s. The second retries transient
  open and extent-query failures. `test_wmi.cpp` stages both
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
