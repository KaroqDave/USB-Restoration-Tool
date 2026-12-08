# Security Policy

USB Restoration Tool erases disks with elevated permission — the whole
process as Administrator on Windows; on Linux a separate root helper on an
installed build, or the whole process under sudo and in the AppImage. Both
facts shape what counts as a security issue here: anything that could cause
the tool to write to a disk other than the one the user confirmed, and
anything that could let code run with the privilege the tool holds.

## Supported Versions

Only the major.minor line of the latest stable release receives security fixes.
[Latest stable release](https://github.com/KaroqDave/USB-Restoration-Tool/releases/latest)

## Safety Model

The tool never writes to a disk that has not passed all of the following. Each
is a refusal, not a warning.

| Check | Refused when |
|-------|--------------|
| Bus type | The disk is not on the USB bus, per the system enumeration **and** per the raw device handle |
| Boot / system | The system marks the disk as either |
| Protected location | The disk holds `C:`, the Windows drive, or the drive the app runs from; `/`, `/boot`, `/boot/efi`, `/efi`, `/etc`, `/home`, `/nix`, `/opt`, `/srv`, `/usr` or `/var` on Linux |
| System disk | The disk is the one a protected filesystem is mounted from |
| State | The disk is offline, read-only, or reports write protection |
| Geometry | Under 8 MB, an unsupported sector size, or too small for a valid layout |
| Identity | Device path, size, sector size, serial number, unique ID, or model changed since selection |
| Acknowledgement | The summary dialog naming that disk was not accepted with its checkbox ticked |

A mount point counts as protected when it *is* one of those paths or when it
*contains* one, so a disk mounted at `/` is refused for holding `/boot` whether
or not `/boot` is a separate mount.

### Time-of-check to time-of-use

A device path is not a stable name for a device. Windows reuses a disk number
as soon as a device is unplugged, and a Linux device node can be re-created
pointing elsewhere. Everything decided before the disk is opened therefore
describes a disk the path may no longer name.

The tool closes that gap by re-reading identity from the open handle itself:

- **Windows** — `IOCTL_STORAGE_GET_DEVICE_NUMBER`,
  `IOCTL_STORAGE_QUERY_PROPERTY`, `IOCTL_DISK_GET_LENGTH_INFO`,
  `IOCTL_DISK_GET_DRIVE_GEOMETRY_EX` and `IOCTL_DISK_IS_WRITABLE`.
- **Linux** — `fstat` against the `major:minor` sysfs reports for that disk,
  `BLKGETSIZE64`, `BLKSSZGET`, the `ro` attribute, and the bus path re-read
  from sysfs.

Both run immediately after opening and again immediately before the first
destructive write. What happens after the partition table is written differs:

- **Windows** keeps the handle open for the whole restore. Partition deletion,
  volume discovery, the drive letter and the format address the disk by number
  through WMI and volume handles rather than through that handle, so the handle
  is asked again before the deletion, before the new volume is given a letter,
  and right before the format. A live handle that still reports the number is what
  proves no other disk has been given it.
- **Linux** requires kernel 5.15 or later with disk sequence support. The sequence
  reported by the open descriptor must match the enumerated instance, and fresh
  sysfs identity must agree with the selection. The physical disk stays open
  exclusively through partitioning and formatting. A temporary loop mapping
  retains that same backing file and exposes only the planned partition range
  to `mkfs`; no formatter reopens the physical disk or partition pathname.
  The mapping is prepared before destructive work, held exclusively until
  formatting, then flushed and detached before the partition table is reread.

A refusal at that stage leaves the original stick with a new partition table
and no filesystem; running the restore on it again finishes the job.

On Linux the exclusive open is itself a gate: `O_EXCL` on a block device is
refused by the kernel while any partition of it is mounted or otherwise
claimed, so reaching the write means nothing is live underneath it.

On Windows, drive-letter ownership is decided through
`IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS` on a handle opened with no access
rights. A write handle is only opened for a letter that has already proved to
sit on the target disk, and the extent check is repeated on that handle before
it is locked and dismounted. Volumes with no drive letter, found through
`FindFirstVolumeW`, go through the same checks. A volume that may still have a
letter is left to the letter pass, so protected letters stay untouched.
After formatting, the tool uses the verified volume GUID for label operations
and checks that the reported drive letter still resolves to that volume.

### Capacity check

The capacity check looks for counterfeit drives that report more space than
their flash holds. It runs before the final partition is created.

- It runs after every check above, including the acknowledgement and the
  identity re-check, and writes through the same verified handle the restore
  uses: the exclusive Linux descriptor, or on Windows the open physical-drive
  handle, which it tries to reopen uncached with `ReOpenFile`. On Windows the
  check follows partition deletion, the empty GPT and the lock attempt.
- It writes only inside the reported disk size: at most about 90 blocks of
  64 KiB, under 6 MiB in all, on a power-of-two grid, at each smaller power
  of two, and at the very end. Each block names its own offset and a random
  number for this run. The writes are not forced to flash one by one; the tool
  flushes once, reads the blocks back and compares them. On Linux they go
  through a second, `O_DIRECT` descriptor reopened from the verified one
  through `/proc/self/fd`, never the path, and the read cache must be dropped
  before any block is read back.
- The check is on by default. Turned off, the step is still reported, as
  skipped, and nothing is written in it; the GUI passes the choice to the
  Linux helper as `--capacity-check on|off`, and a missing value means on.
- Cancelling is disabled before destructive work begins. That is the
  capacity check on Linux and partition deletion on Windows.
- A missing block or a block found at another offset stops the restore. The
  message gives a capacity estimate when the samples support one. A write or
  read that fails after earlier ones succeeded also stops it, and the message
  says where the drive stopped working. That applies only to errors the drive
  itself returns, such as an I/O error, and only while the drive is still
  attached: a stick pulled mid-check fails with an I/O error too, so Linux
  requires the device to still report its full size and Windows requires the
  open handle to pass the identity check. A refused, busy or vanished device, a
  failure on the first write and a failed flush are reported as the device
  errors they are, so a volume Windows has not finished removing is never
  mistaken for a counterfeit. The drive's
  earlier contents are no longer intact, which the acknowledgement already covered.
- The sample at the end can expose writes that a drive discards past its real
  capacity. The power-of-two grid helps expose address wrapping when the wrap
  size aligns with the sampled offsets. A passing result verifies the sampled
  blocks. A full write-and-verify test checks the entire drive.

### Elevated-process hardening

Windows:

- The DLL search order is narrowed with `SetDefaultDllDirectories` before any
  other DLL loads, removing the current directory and `%PATH%` — the two
  locations an unprivileged user can most easily influence.
- COM is initialised process-wide with `RPC_C_AUTHN_LEVEL_PKT_PRIVACY`, and
  each WMI proxy is set to the same level.
- The manifest requests elevation up front rather than letting the tool fail
  partway through a disk operation. There is no self-elevation path.
- Release builds are compiled with `/sdl /guard:cf` and linked with
  `/guard:cf /CETCOMPAT /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA`.
- The log and the project link are opened at the logged-in user's integrity
  level rather than launching a browser as Administrator.

Linux:

- `PR_SET_DUMPABLE` is turned off, so a crash cannot leave a core dump of a
  root process where the invoking session can read it.
- The umask is tightened at startup, so files the app creates are not group- or
  world-readable.
- `mkfs` is resolved from a fixed list of system directories rather than
  through `$PATH`, which a caller reaching root through `sudo` may control. It
  is executed with an argument list, never through a shell.
- Builds are compiled with `-D_FORTIFY_SOURCE=2 -fstack-protector-strong` and
  linked with `-pie -Wl,-z,relro,-z,now,-z,noexecstack`.

Both:

- Every count and offset a driver reports is bounded against the bytes actually
  returned before it is used to index a buffer.
- The app takes no command-line arguments. There is no way to script a restore
  from the GUI, and that is deliberate.

The one exception is `usb-restoration-helper` on an installed Linux build. It
takes the restore request as arguments, and any local process can start it
through pkexec once polkit grants administrator authentication. It treats every
argument as a claim it may only refuse on: it enumerates the disk itself, builds
its own protected set, and runs every check above before opening anything. See
the [helper design](docs/polkit-helper.md).

The helper also outlives its caller. A closed output pipe or a terminal hangup
does not stop it, so a GUI that crashes or is closed mid-write does not leave a
half-restored stick behind.

### What the log contains

The log lives beside the executable as `usb-restoration-tool.log` (beside the
`.AppImage` file for the AppImage), next to the settings in
`usb-restoration-tool.ini`. Nothing is written anywhere else: where that folder
cannot be written, neither file is kept. Running as root, the app refuses a
folder owned by root, such as `/usr/bin` for the installed packages, and a
folder other users can write to; it opens the log without following a link in
its place and gives both files to the folder's owner. It records
the model, size, bus, sector size, mount points and volume labels of the target
disk, plus each step and any system error text. It does not record serial
numbers or unique IDs. Redact anything you would rather not share before
attaching it to a report.

## Reporting a Vulnerability

Open a [GitHub security advisory](https://github.com/KaroqDave/USB-Restoration-Tool/security/advisories/new)
with:

- Tool version, and the Windows version or Linux distribution and kernel.
- On Linux, how the tool was run: installed build, AppImage, or under `sudo`.
- The disk layout and USB model, if relevant.
- The log file, with anything private redacted.

Please do not publish a working bypass of the destructive-action gates before
there is a fixed release.
