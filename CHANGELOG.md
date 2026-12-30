# Nerkuri release notes

## 1.2.0 beta 1

This is the first release under the Nerkuri name. The desktop app, command-line monitor and encrypted recorder ship together.

### Monitor

- Compare CPU, RAM, GPU, network and disk activity at one point in time. Select a peak to inspect it.
- Find a process by name or PID. Inspect memory, threads, disk activity and visible connections.
- Switch to a floating monitor, adjust text size and contrast, or hide the sidebar.
- On Windows, display a gaming overlay with resource counters and optional PresentMon frame timing.

### Recording

- Run a background writer without opening earlier samples. Choose intervals for individual resources and limit archive size.
- Opt into process, network endpoint, GPU and NPU history where supported.
- Verify a recording against a saved receipt and export selected time ranges to CSV or JSON Lines.

### Before upgrading

Back up the complete vault while its writer is stopped. Keep the original public pin and reader key. The new application names don't change the existing encrypted format. Older readers may not understand optional streams and rotated segments.

Nerkuri doesn't import an old plaintext database on startup. The dashboard starts a new in-memory session unless you supply a vault. [Recorder options and examples](RECORDER.md)
