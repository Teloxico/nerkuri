# <img src="assets/nerkuri.png" width="46" height="46" alt="" align="absmiddle"> Nerkuri

Watch system activity live. Find the process behind a spike. Keep an encrypted history.

**[Downloads](https://github.com/Teloxico/nerkuri/releases)** · [Recorder guide](RECORDER.md) · [What's new](CHANGELOG.md) · [Build from source](docs/build.md)

![Nerkuri inspecting a spike in the timeline, then showing network activity by process and the selected process's connections](docs/images/nerkuri.gif)

*Windows desktop with simulated readings and example addresses. [Still image](docs/images/overview.png)*

## First run

Extract the whole archive. Start with your normal user account. The dashboard keeps the session in memory unless you open a vault.

| Download | Open | Requirements |
| --- | --- | --- |
| [Windows x64](https://github.com/Teloxico/nerkuri/releases/download/v1.2.0-beta.1/Nerkuri-Windows-x64.zip) | `Nerkuri.exe` | x64, Direct3D 11 |
| [Linux x64](https://github.com/Teloxico/nerkuri/releases/download/v1.2.0-beta.1/Nerkuri-Linux-x64.tar.gz) | `./nerkuri` | x64, built on Ubuntu 24.04, X11 or XWayland and OpenGL 3.3 |
| [Apple silicon](https://github.com/Teloxico/nerkuri/releases/download/v1.2.0-beta.1/Nerkuri-macOS-arm64.zip) · [Intel Mac](https://github.com/Teloxico/nerkuri/releases/download/v1.2.0-beta.1/Nerkuri-macOS-x64.zip) | `Nerkuri.app` | macOS 26 |

[Check the file hashes](https://github.com/Teloxico/nerkuri/releases/download/v1.2.0-beta.1/SHA256SUMS.txt) before opening a download. These are beta builds. Windows packages are unsigned. Mac builds have a local signature and no Apple notarization. If your computer blocks the download, [build from source](docs/build.md) or follow your organization's software policy.

The first beta predates GitHub attestations. To check the origin of a newer development build, sign in to GitHub, open a successful [main branch build](https://github.com/Teloxico/nerkuri/actions/workflows/native.yml?query=branch%3Amain+is%3Asuccess) and download **Verified-downloads** under **Artifacts**. Extract the outer ZIP, then [verify the archive for your platform](CODE_SIGNING.md#verify-an-attested-build).

## Investigate a slowdown

1. In **Overview**, click **Peak** beside a resource. All the charts follow the same time marker. Step through samples with the arrow keys. Press `Esc` to return to live readings.
2. Check **Top processes**. This list stays live while you inspect the past. To investigate a process that already exited, you need a recording made with process history enabled.
3. Open **Network** and choose **View** to enable per-process rates. Select a process to see its connections. A dash means the operating system didn't supply a measurement. Short connections, shared sockets and proxies can leave traffic unattributed.

| [Inspect a process](docs/images/processes.png) | [Check network activity](docs/images/traffic.png) |
| --- | --- |
| [![Process table with the selected program's memory and disk counters](docs/images/processes.png)](docs/images/processes.png) | [![Network view with received bytes per second and coverage by process](docs/images/traffic.png)](docs/images/traffic.png) |

Press `Ctrl+K` to find a page or action. Type `@` before a process name. **Settings** includes text size, contrast, sampling, and the fields and opacity of the mini view.

## Keep an eye on a game or a long job

| [Mini view](docs/monitoring.md#mini-view) | [Gaming HUD for Windows](docs/monitoring.md#gaming-hud-on-windows) |
| --- | --- |
| ![Floating monitor showing CPU, memory, GPU and transfer speeds](docs/images/mini-view.png) | ![Game overlay with sample application and generated frames, 1% low and frame times](docs/images/gaming-hud.png) |
| Press `Ctrl+M` to switch views. The readings can fade when you move the pointer over them. | Pick a game under **Settings → Gaming HUD**. Frame timing needs trace access. The split appears only when the capture identifies generated frames. |

*Both previews use sample readings.*

## Work from a terminal

Run a command from the extracted folder. On Windows, use `.\nerkuri-cli.exe` in PowerShell.

```sh
./nerkuri-cli --json --no-db
```

It prints one JSON snapshot to standard output and exits. Add `--tcp-detail` for visible socket owners and available rates. Treat the output as private. Run `./nerkuri-cli --help` for all options.

For longer sessions, use **nerkuri-recorder**. Pick separate intervals for CPU, memory, network and disk. You can also opt into process, connection and device history. After setup the writer can collect with the reader key offline. Reading history requires the passphrase and the reader key.

[Make your first recording](RECORDER.md) · [Understand coverage](docs/monitoring.md) · [Report a problem](SECURITY.md)

[Privacy](PRIVACY.md) · [Code signing policy](CODE_SIGNING.md) · [Package a release](docs/releasing.md)

## License

Nerkuri is available under the [MIT License](LICENSE). Bundled components retain their [own licenses](packaging/licenses/), including the [IBM Plex font](src/gui/IBM-Plex-LICENSE.txt).
