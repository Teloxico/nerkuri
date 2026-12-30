# <img src="assets/nerkuri.png" width="46" height="46" alt="" align="absmiddle"> Nerkuri

Watch system activity live. Find the process behind a spike. Keep an encrypted history.

**[Downloads](https://github.com/Teloxico/Resource-Management-System/releases)** · [Recorder guide](RECORDER.md) · [What's new](CHANGELOG.md) · [Build from source](docs/build.md)

![Nerkuri inspecting a spike in the timeline, then showing network activity by process and the selected process's connections](docs/images/nerkuri.gif)

*Windows desktop with simulated readings and example addresses. [Still image](docs/images/overview.png)*

## First run

Extract the whole archive. Start with your normal user account. The dashboard keeps the session in memory unless you open a vault.

| Download | Open | Requirements |
| --- | --- | --- |
| [Windows](https://github.com/Teloxico/Resource-Management-System/releases) | `Nerkuri.exe` | x64, Direct3D 11 |
| [Linux](https://github.com/Teloxico/Resource-Management-System/releases) | `./nerkuri` | x64, built on Ubuntu 24.04, X11 or XWayland and OpenGL 3.3 |
| [macOS](https://github.com/Teloxico/Resource-Management-System/releases) | `Nerkuri.app` | macOS 26, choose Apple silicon or Intel |

These are beta builds. Windows packages are unsigned. Mac builds have a local signature and no Apple notarization. If your computer blocks the download, [build from source](docs/build.md) or follow your organization's software policy.

## Investigate a slowdown

1. In **Overview**, click **Peak** beside a resource. All the charts follow the same time marker. Step through samples with the arrow keys. Press `Esc` to return to live readings.
2. Check **Top processes**. This list stays live while you inspect the past. To investigate a process that already exited, you need a recording made with process history enabled.
3. Open **Network** and choose **View** to enable per-process rates. Select a process to see its connections. A dash means the operating system didn't supply a measurement. Short connections, shared sockets and proxies can leave traffic unattributed.

| [Inspect a process](docs/images/processes.png) | [Check network activity](docs/images/traffic.png) |
| --- | --- |
| [![Process table with the selected program's memory and disk counters](docs/images/processes.png)](docs/images/processes.png) | [![Network view with received bytes per second and coverage by process](docs/images/traffic.png)](docs/images/traffic.png) |

Press `Ctrl+K` to find a page or action. Type `@` before a process name. `Ctrl+M` switches to the floating monitor. **Settings** includes text size, contrast, sampling, and the fields and opacity of the mini view. On Windows you can also [set up the gaming overlay](docs/monitoring.md#gaming-hud-on-windows).

## Work from a terminal

Run a command from the extracted folder. On Windows, use `.\nerkuri-cli.exe` in PowerShell.

```sh
./nerkuri-cli --json --no-db
```

It prints one JSON snapshot to standard output and exits. Add `--tcp-detail` for visible socket owners and available rates. Treat the output as private. Run `./nerkuri-cli --help` for all options.

For longer sessions, use **nerkuri-recorder**. Pick separate intervals for CPU, memory, network and disk. You can also opt into process, connection and device history. After setup the writer can collect with the reader key offline. Reading history requires the passphrase and the reader key.

[Make your first recording](RECORDER.md) · [Understand coverage](docs/monitoring.md) · [Report a problem](SECURITY.md)

## License

Nerkuri is available under the [MIT License](LICENSE). Bundled components retain their [own licenses](packaging/licenses/), including the [IBM Plex font](src/gui/IBM-Plex-LICENSE.txt).
