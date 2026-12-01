# Tasks

## Next

- Confirm in CI that the Linux loop tests pass on the `sanitizers` and `.deb`
  jobs with the partition-wait fix below. The environment that made the fix
  could not scan loop partitions, so only CI can run those tests.
- On Windows, run `./scripts/build-standalone.ps1` with `pwsh` from an unelevated
  shell. CI cannot cover this: its runners are elevated. Check that it writes
  `USB-Restoration-Tool-<version>.zip.sha256` beside the zip.
- On Windows, configure, build and test with the `windows` preset from a local
  Developer PowerShell. CI's `build-windows-preset` job covers the same steps.

## Recently completed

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
