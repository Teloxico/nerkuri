# Nerkuri privacy policy

Effective 30 December 2026 · Applies to the desktop app, terminal monitor and recorder on Windows, Linux and macOS.

Nerkuri runs on your computer. There is no Nerkuri account, analytics service, advertising identifier, automatic crash upload or cloud copy of your history. The maintainers receive no readings from the app. We do not sell or share them.

## What the monitor can see

- **System activity.** CPU, GPU, memory, storage, battery, temperature and traffic readings, device names, startup entries, computer and account names and operating system details help explain resource use.
- **Programs.** Local process information can include program names, IDs, account names, paths and command lines. Command lines can contain secrets. Access depends on your platform and permissions. An elevated session can reveal more about other users.
- **Connections.** IP and MAC addresses, gateway and DNS settings, ports, socket owners and byte counts can reveal who you communicate with. Turning off per-process rates can still leave addresses visible. In the portable Windows build, explicitly enabled TCP counters can stay active until connections close. Nerkuri does not record packet contents.
- **Games.** Starting frame capture on Windows launches Intel PresentMon locally. Nerkuri reads timing data from the helper to draw the overlay. Stop capture to end this session.

Use a standard account unless you need an advanced counter. You can inspect the current session under **Settings → Privacy**. **Settings → Sampling** controls in-memory snapshots and desktop alerts. Alerts may remain in your operating system's notification history.

## When data leaves your computer

The **Network → Connection test** is off by default. Starting it makes repeated connection attempts to the IPv4 address shown, initially `1.1.1.1`. You can change the target before starting. The test tries TCP port 443, then 53 if needed, and can also check your local gateway. The destination and network operators can see the source address and timing. The test sends no monitoring history. Choose **Stop test** to stop it.

Your operating system, distribution site and backup or sync provider can handle information independently. For example, [GitHub](https://docs.github.com/en/site-policy/privacy-policies/github-general-privacy-statement) handles downloads and issues on this repository. [Microsoft](https://www.microsoft.com/privacy/privacystatement) handles Store services. If we receive Store crash reports, we will use them only to troubleshoot, restrict access to maintainers and delete any personal information they contain within 30 days of receipt. Files saved to shared or synchronized folders may leave the device.

## What stays on disk

| Action | What happens |
| --- | --- |
| Open the dashboard | Live samples and settings stay in memory for the session. Closing the app ends that session. Turning off snapshots does not stop an active vault writer. |
| Start a [vault recording](RECORDER.md) | The recorder saves encrypted, timestamped readings in the directory you choose. Its default streams cover CPU, memory, disk and network totals. Desktop recordings can also include swap, battery and GPU readings. Optional streams can identify programs, devices and remote endpoints. |
| Unlock or export history | Reading requires the reader key and passphrase. The passphrase is handled in memory. Vault files also contain key material, public metadata and record boundaries. Keep the entire directory private. |
| Save or redirect output | Exports and reports are plaintext. Terminal JSON can contain your computer name and connection details. CSV may contain process names and drive paths. Terminal scrollback, clipboard history, operating system diagnostics and backups may retain copies. |

You control how long recordings stay on disk. Rotation splits files and does not erase old history. Stop the writer, close the app and remove the vault directory to delete a recording. Delete separately stored keys, exports, reports and backups you no longer need. For a Windows Store installation, choose a vault outside AppData. Windows can remove private app storage on uninstall. Back up recordings you want to keep before uninstalling. Deleting the only reader key can permanently prevent recovery.

## Reporting problems and contacting us

`nerkuri-cli --report .` creates a local file with coarse resource levels, issue codes and a trigger category. Read it before sharing. `--no-anonymize` includes private details such as host and account names, addresses and running programs. Keep that output private. Nerkuri never sends a report automatically.

For a privacy question, [open an issue](https://github.com/Teloxico/nerkuri/issues) without personal data. Public posts are visible to others. For a security concern, follow the [private reporting guidance](SECURITY.md). The maintainers cannot retrieve, reset or delete a vault on your computer.
