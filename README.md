<p align="center">
  <img src="resources/branding/readme-banner.png" alt="USB Restoration Tool — A fresh start for your USB drive." width="1200">
</p>

# USB Restoration Tool

[![Build](https://github.com/KaroqDave/USB-Restoration-Tool/actions/workflows/build.yml/badge.svg)](https://github.com/KaroqDave/USB-Restoration-Tool/actions/workflows/build.yml)
[![Latest release](https://img.shields.io/github/v/release/KaroqDave/USB-Restoration-Tool?label=release)](https://github.com/KaroqDave/USB-Restoration-Tool/releases/latest)
[![Nightly build](https://img.shields.io/badge/nightly-download-6b7280)](https://github.com/KaroqDave/USB-Restoration-Tool/releases/tag/nightly)
[![Platforms](https://img.shields.io/badge/platforms-Windows%20%7C%20Linux-087f70)](https://github.com/KaroqDave/USB-Restoration-Tool/releases/latest)
[![License](https://img.shields.io/badge/license-MIT-087f70)](LICENSE)

Restore an ISO-written or unusable USB drive to one partition with a label you
choose (`USB` by default).
Choose **GPT or MBR** and **exFAT, FAT32 or NTFS**. Linux also supports **ext4**.

Built with Qt 6 for Windows and Linux. Tested across multiple devices and systems.

> **Restoring erases every partition and file on the selected drive.** Check the
> model and capacity before confirming. Only USB disks are eligible; system,
> protected and read-only disks are refused.

> [!TIP]
> **New in 2.0**
>
> - **Counterfeit-drive check.** The restore stops if sampled writes fail to
>   read back. The app estimates usable capacity when the samples support it.
>   It is on by default and can be turned off for a faster restore.
> - **Automatic drive detection.** The list updates by itself when a USB drive is
>   plugged in or removed.
> - **Your own volume label.** Name the new volume instead of always `USB`.
>
> Details are in [What's New in 2.0.0](#previously-in-200).

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/app-dark.png">
  <img src="docs/images/app-light.png" alt="USB Restoration Tool with drive selection, drive details and restore settings." width="960">
</picture>

Interface preview with an example drive.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/confirm-dark.png">
  <img src="docs/images/confirm-light.png" alt="Confirmation dialog naming the drive, the new layout and what is mounted from it, with Erase and restore disabled until the acknowledgement is ticked." width="520">
</picture>

Before anything is erased, the confirmation names the drive, the layout it will
get and what is mounted from it. **Erase and restore** stays disabled until you
tick the acknowledgement. Progress and the result appear in the same window.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/restore-dark.gif">
  <img src="docs/images/restore-light.gif" alt="Animation of a restore: the acknowledgement is ticked, each step moves from waiting to done, cancelling is disabled once writing begins, and the dialog ends on Restore complete." width="520">
</picture>

Each step is marked as it starts and finishes. Cancelling is possible until the
first write; after that the restore runs to its result. Step timings in the
animation are illustrative.

## Download and run

| Build | What it is | Download |
| --- | --- | --- |
| **Stable** | The latest full release. Use this one. | [Latest release](https://github.com/KaroqDave/USB-Restoration-Tool/releases/latest) |
| **Nightly** | A test build published after a successful build triggered by a push to `main`. | [Nightly build](https://github.com/KaroqDave/USB-Restoration-Tool/releases/tag/nightly) |
| **Previews** | Test builds published after successful runs triggered by open pull requests from this repository. Each is titled "Preview of pull request #N". | [All releases and pre-releases](https://github.com/KaroqDave/USB-Restoration-Tool/releases) |

Nightly and preview builds are marked **Pre-release** and show their build label
beside the version, such as "v2.0.0 · nightly build 42". Use them only on drives
whose contents do not matter. Each ships the same files as a release, with a
`.sha256` beside each one.

### Windows

1. Download and extract `USB-Restoration-Tool-<version>.zip`.
2. Run `usb-restoration-tool.exe` and approve the Administrator prompt.

Keep the bundled DLLs and plugin folders beside the executable. Starting with
2.0.0, compare the ZIP's SHA-256 hash against the accompanying `.zip.sha256`
file. In PowerShell, run `Get-FileHash` with the path to the downloaded ZIP.
`SHA256SUMS.txt` inside the archive covers the bundled files, including in
1.9.5. Unsigned builds may show a SmartScreen warning.
If runtime DLLs are missing, install the
[Visual C++ Redistributable (x64)](https://aka.ms/vs/17/release/vc_redist.x64.exe).

### Linux

Restores require Linux 5.15 or later with disk-sequence support and the loop
driver available (`/dev/loop-control`).

Native packages pull in the formatters and pkexec. On Ubuntu 24.04 or later and
Debian 13 or later, install the `.deb`:

```bash
sudo apt install ./usb-restoration-tool_*_amd64.deb
```

On Fedora 43 or later, install the `.rpm`:

```bash
sudo dnf install ./usb-restoration-tool-*.x86_64.rpm
```

An installed build runs the GUI as your normal user and asks for authentication
when restoring. Launch it from the applications menu or run `usb-restoration-tool`.
See [Development](docs/development.md) to build and install from source.

The portable AppImage runs the whole application as root:

```bash
chmod +x USB-Restoration-Tool-*-x86_64.AppImage
sudo ./USB-Restoration-Tool-*-x86_64.AppImage
```

With the AppImage or a source build, install the formatter for the filesystem you want:

| Filesystem | Debian / Ubuntu | Fedora | Arch |
| --- | --- | --- | --- |
| exFAT | `exfatprogs` | `exfatprogs` | `exfatprogs` |
| FAT32 | `dosfstools` | `dosfstools` | `dosfstools` |
| NTFS | `ntfs-3g` | `ntfsprogs` | `ntfs-3g` |
| ext4 | `e2fsprogs` | `e2fsprogs` | `e2fsprogs` |

If the AppImage cannot connect to your display, allow root access temporarily:

```bash
xhost +SI:localuser:root
sudo ./USB-Restoration-Tool-*-x86_64.AppImage
xhost -SI:localuser:root
```

If FUSE is unavailable, extract the AppImage and run it:

```bash
./USB-Restoration-Tool-*-x86_64.AppImage --appimage-extract
sudo ./squashfs-root/AppRun
```

## Restore a drive

1. Connect the USB drive and select it in the app. **New in 2.0:** drives appear
   and disappear from the list as they are plugged in and removed; **Refresh**
   scans again on demand.
2. Check its model, capacity and listed volumes.
3. Choose the partition style, filesystem and volume label (**new in 2.0**). GPT,
   exFAT and `USB` are the defaults. Labels use letters A to Z, digits, spaces, `-` and `_`, up
   to 11 characters for exFAT and FAT32, 16 for ext4 and 32 for NTFS. FAT32
   labels are written in upper case.
4. Select **Restore USB**, read the summary, tick the acknowledgement and confirm.

The header cycles **Language: Auto**, **English**, and **German**; the choice is
saved, and Auto uses German or English when that is the system language.

**New in 2.0:** with **Check the drive's real capacity** ticked, the default,
the restore checks the drive's reported capacity before creating the final
partition. It writes and reads back under 6 MiB spread across the drive. A
readback mismatch, or a drive that stops working part way through, stops the
restore; the message gives a capacity estimate when the samples support one.
On a slow stick the check can add a minute or more, so untick it to skip it.
Use a full write-and-verify test to check the entire drive.

**Cancel** stops the restore before destructive work begins. Existing volumes may
need remounting or drive-letter reassignment. Once destructive work starts, leave
the drive connected until the operation finishes.

The result is one volume with the chosen label. Windows assigns a drive letter; Linux
leaves mounting to the desktop.

## Troubleshooting

Close file browsers and other programs using the drive if it cannot be unmounted
or opened. A stalled device may take time to respond; the app displays how long
it has been silent and guidance for the current stage.

**Activity** shows the session log. **Open log file** opens
`usb-restoration-tool.log` beside the app. The app writes nothing outside its
own folder: settings go to `usb-restoration-tool.ini` beside it, and where the
folder cannot be written, as for an installed Linux package, neither is kept.

## What's New in 2.0.2

- Restore helper messages strip invisible byte order marks and replace
  malformed Unicode so the text displays consistently in the app.

### Previously, in 2.0.1

- **Everything stays in the app's folder.** Settings are saved in
  `usb-restoration-tool.ini` beside the app, or beside the `.AppImage` file,
  instead of the Windows registry or `~/.config`. The log no longer falls back
  to per-user application data.
- Where that folder cannot be written, such as an installed Linux package,
  nothing is saved at all. The settings start from their defaults each time,
  and **Activity** still shows the session.
- Run with `sudo`, the AppImage hands its settings and log to the owner of the
  folder they are in. It writes nothing in a folder owned by root, such as
  `/usr/bin`, or one other users can write to, such as `/tmp`.
- Settings saved by 2.0.0 are not carried over. To remove what 2.0.0 left
  behind: on Windows, the registry key `HKEY_CURRENT_USER\Software\KaroqDave`
  and the folder `%LOCALAPPDATA%\KaroqDave`; on Linux, `~/.config/KaroqDave`
  and `~/.local/share/KaroqDave` (for the AppImage, the same under `/root`).

### Previously, in 2.0.0

- **Check for counterfeit drives.** The app writes and reads back under
  6 MiB spread across the drive before creating the final partition. On
  Windows, the check follows removal of the old partitions. A readback
  mismatch, or a drive that stops working part way through, stops the
  restore. The app estimates usable capacity when the samples support it.
  The check is on by default; untick **Check the drive's real capacity** to
  skip it, since it can add a minute or more on a slow stick.
- **The drive list keeps itself up to date.** Plugging in or removing a USB
  drive rescans on its own, and on Linux so does mounting or unmounting one.
  The selected drive stays selected; if it is unplugged, nothing is selected
  instead of another drive.
- **Choose the volume label.** `USB` stays the default. Labels can be up to 11
  characters for exFAT and FAT32, 16 for ext4 and 32 for NTFS; FAT32 labels
  are written in upper case.
- More dependable on slow drives: Linux waits for the new partition to settle
  instead of checking it once, and Windows retries when it gives the new
  volume a drive letter at the same moment the restore does.
- The restore helper protocol is now version 6. Upgrade the installed app and
  helper together.

See [CHANGELOG.md](CHANGELOG.md) for release history.

## Development and safety

- [Development](docs/development.md): build, test, package and project structure.
- [Linux helper](docs/polkit-helper.md): privilege separation and protocol.
- [Tasks](docs/TODO.md): remaining work.
- [Security policy](SECURITY.md): safety checks and vulnerability reporting.

## License

[MIT](LICENSE).
