# Reading the monitor

## Follow a spike

Click a graph or its peak in **Overview**. Read the value at the marker in each row. The average uses valid samples within the visible time range. The process list and the rightmost column always describe the latest sample. Press `Esc` to resume live inspection.

Receive and send share a scale. So do disk reads and writes. A line below the baseline represents traffic in the other direction. A gap means the reading is missing.

**Settings → Sampling** changes how often Nerkuri asks for data. The shortest selectable interval is 250 ms. A slow driver can take longer. Windows samples GPU, battery and thermal readings separately, so their timestamps can differ from the CPU sample.

## Find a connection

In **Network → By process**, open **View** and request live rates. Allow at least two readings. Select a process to see the addresses and ports the system associates with it. Nerkuri doesn't inspect packet contents or query an external service for your public IP.

| Platform | Where the readings come from | What can be missing |
| --- | --- | --- |
| Windows | IP Helper reports owners. TCP ESTATS can supply byte counters. | An ordinary account may see owners only. Packaged installations read existing counters only. In portable builds, `--enable-estats` requires existing administrative rights and can leave counters on until the socket closes. |
| Linux | Socket diagnostics and TCP_INFO supply acknowledged and received bytes. | Other users' sockets, shared sockets and short connections may lack a single measurable owner. |
| macOS | The optional system `nettop` provider reports process totals. | A process total doesn't tell you how much went to each address. |

A VPN, proxy or shared service may own the connection. Neither an IP address nor an upload count tells you what was sent. Interface totals include traffic the process table may miss. See [recording process traffic](../RECORDER.md#process-network-and-device-history) to keep these readings.

## Check the hardware

- **CPU and memory** show load, cores and resident memory. On Windows, private commit and private working set measure different things. Only the latter counts private pages currently resident in RAM.
- **GPU** lists individual adapters. Overview shows the first adapter. Session history uses the busiest adapter in each sample. Driver support determines which clocks, temperatures, engines and memory counters appear.
- **Disk** separates capacity from activity. On Windows, partitions can share one physical disk's activity. Choose **Read NVMe health once** for controller estimates when available. Percentage used estimates the share of the drive's rated endurance already consumed. It cannot predict a failure date.
- **Power & sensors** depends on the readings your computer exposes. A missing sensor or a denied query can leave a blank even when other tools with a vendor driver can show the value.

## Mini view

Press `Ctrl+M`. Drag the grip to reposition the window. Use **Settings → Mini view** to select fields, opacity and always-on-top behavior. **Fade over readings** makes the display nearly transparent under the pointer. The grip and corner buttons stay visible. Preferences last for this session.

## Gaming HUD on Windows

1. Run the game in a window or borderless fullscreen. In **Settings → Gaming HUD**, select its process.
2. Pick a preset, then adjust the corner, text size, opacity and fields.
3. Start the HUD and switch back to the game. You can minimize Nerkuri. The overlay passes clicks through and hides while the game is out of focus.

Windows can deny access to frame events. Disable **Frame timing with PresentMon** to keep the resource overlay. The app doesn't grant permissions, inject code into the game or install a driver. Protected games and exclusive fullscreen can prevent capture or display.

| Field | How to read it |
| --- | --- |
| FPS | Application presents over the most recent second on the busiest swap chain. |
| 1% low | 1,000 divided by the mean of the slowest 1% of frame intervals in milliseconds. It needs 100 intervals and uses up to ten seconds of history. |
| P99 | The 99th percentile frame interval for the last second. A larger number means longer waits. |
| Displayed and drops | Observed display changes and application presents without a display event. |
| App and generated | Shown separately only when the capture includes explicit frame types. [PresentMon 2.6.1](https://github.com/GameTechDev/PresentMon/blob/v2.6.1/PresentMon/CsvOutput.cpp) cannot distinguish every generator, including DLSS-G. |
| Client | The size of the game's window content. Upscaling can make the internal rendering resolution different. |

The HUD keeps frame samples in memory. It doesn't export a game trace. For CPU, memory and device history, [record a session](../RECORDER.md) separately.
