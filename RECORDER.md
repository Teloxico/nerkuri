# Recording encrypted history with Nerkuri

Nerkuri Recorder 1.2 writes timestamped telemetry directly into a password-protected local vault. The default is four system totals. Each selected total has its own schedule. Optional streams share one extra sampling thread. One writer seals batches in memory before persistence. The GUI uses this same archive code. Neither monitor automatically opens a legacy database.

**Compatibility.** Standard recordings and the 21-column export retain the original layout. This reader accepts older vaults and mixed sessions. Use the current reader after adding detail, typed history or rotation. Keep the whole original vault backed up before changing versions. There is no automatic plaintext import.

## First run on Windows

Open PowerShell as your normal account in the extracted Windows package folder. If building from source, use the paths to your own binaries. Use a new vault directory on a local drive with Windows ACLs. The parent directory must already exist.

```powershell
$exe = (Resolve-Path .\nerkuri-recorder.exe).Path
$vault = Join-Path $env:USERPROFILE 'Nerkuri-Private'
& $exe init --vault $vault
```

In a packaged Windows installation, keep vaults outside AppData. [Windows can remove redirected files during uninstall](https://learn.microsoft.com/en-us/windows/msix/desktop/desktop-to-uwp-behind-the-scenes). If you already have a vault, continue using its original path and back it up with the writer stopped.

Type a long, unique passphrase twice in the hidden prompt. **Save the printed 96-character pin separately**, for example in a password manager. The pin is public and identifies the enrolled keys. Copy only the characters after `pin=`. On subsequent runs, reuse the original pin.

```powershell
$pin = Read-Host 'Original public pin'
& $exe record --vault $vault --pin $pin --duration-ms 10000
& $exe verify --vault $vault --pin $pin
& $exe export --vault $vault --pin $pin --format csv --output .\first-run.csv
```

Export prompts for the passphrase and **creates a plaintext file**. Choose a trusted private destination outside the vault, away from shared or synchronized folders. The output must be new. The first two commands above can run with `reader.key` offline.

### Run in the background

For example, record CPU and RAM at 500 ms, network at 1 s and disk at 2 s, with a 1 GiB logical archive limit. The quoted argument preserves spaces in the vault path. Stop the process using the second block.

```powershell
$argsForRecorder = 'record --vault "{0}" --pin {1} --period-ms cpu=500,memory=500,disk=2000 --max-mib 1024' -f $vault,$pin
$task = Start-Process -FilePath $exe -ArgumentList $argsForRecorder -WindowStyle Minimized -PassThru
```

```powershell
& $exe stop --vault $vault --pin $pin
$task.WaitForExit()
$task.ExitCode
& $exe verify --vault $vault --pin $pin
```

`stop` posts a local request. Wait for the writer to exit before backing up the directory. Verify returns the latest committed receipt. A nonzero writer exit means an error occurred. A minimized process can make errors easy to miss, so test the desired configuration in a terminal first.

## Linux and macOS

In the extracted folder, use a real local path without symbolic links. In a shell, run `init` once, then enter the public pin when prompted by the shell. The ampersand runs the writer in the background for this login session.

```sh
exe=./nerkuri-recorder
vault="$HOME/Nerkuri-Private"
"$exe" init --vault "$vault"
printf 'Original public pin: '
read -r pin
"$exe" record --vault "$vault" --pin "$pin" --max-mib 1024 &
writer=$!
```

When you have enough samples, run these commands in the same terminal. The last command saves a **plaintext** JSON Lines file.

```sh
"$exe" stop --vault "$vault" --pin "$pin"
wait "$writer"
"$exe" verify --vault "$vault" --pin "$pin"
"$exe" export --vault "$vault" --pin "$pin" --format jsonl --output ./history.jsonl
```

The recorder also accepts Ctrl+C and POSIX SIGTERM. A regular stop checks at most once per second, plus any time needed for an in-flight native call, verification and disk writes. A hung driver can delay shutdown. Startup verifies the existing archive before sampling begins.

## Using the GUI with a vault

Run `init` once using the first-run instructions. These examples use the existing `$vault` and `$pin`. Pick one launch mode.

```powershell
$gui = (Resolve-Path .\Nerkuri.exe).Path
# Read saved rows. Allow a background recorder to continue owning the vault.
& $gui --vault $vault --pin $pin --view-only
# Record a new encrypted dashboard session without opening existing data.
& $gui --vault $vault --pin $pin --process-network --processes
# Open prior history and start a new encrypted session. Stop any other writer first.
& $gui --vault $vault --pin $pin --unlock --process-network --endpoints --history-ms 5000
```

Run from a terminal for the passphrase prompt. `--view-only` and `--unlock` verify and open the most recent 4,096 rows **as of launch**. Use **History & vault** to filter by type, name or address and inspect all fields. A new launch refreshes that snapshot. The GUI still has live tabs. `--view-only` prevents vault appends. SQLite may maintain its own sidecars when reading. `--expect RECEIPT` checks a saved checkpoint before proceeding. `--password-stdin` requires a pipe and one of the two reading modes.

With a vault attached for writing, the dashboard records `timeline` rows with available CPU, RAM, swap, interface, disk, GPU and battery readings. GPU devices are included unless `--no-gpu` is used. Network owner, address and process rows each require their own switches. The dashboard takes at most one history sample per live refresh. Pausing stops sampling. The GUI flushes in batches after about five seconds or 192 rows. Closing normally drains the queue. `nerkuri-recorder stop` can end GUI recording while leaving live views open. Wait for the stopped state or close the GUI before starting another writer. A recording error is visible and causes a nonzero exit.

The GUI uses [SQLite in-memory tables](https://sqlite.org/inmemorydb.html) for live charts, with periodic trimming to 4,096 rows per telemetry table. Rules, alerts, layout and report previews are session-only. `--no-db` disables periodic RAM snapshots at launch and cannot be combined with a vault. No GUI plaintext export is offered. User-requested CLI exports and reports, redirected stdout and screenshots can contain plaintext.

## Process network and device history

```powershell
& $exe record --vault $vault --pin $pin --duration-ms 60000 --process-network --processes --gpu --npu --history-ms 5000 --history-limit 64
& $exe export --vault $vault --pin $pin --format jsonl --schema traffic --output .\traffic.jsonl
& $exe export --vault $vault --pin $pin --format csv --schema timeline --output .\coverage.csv
```

The extra streams are opt-in. `--history-ms` sets their target interval from 1,000 to 3,600,000 ms, default 5,000. `--history-limit` caps each type independently at 1 to 256 rows per sample, default 64. Larger limits, short intervals and accelerator queries increase cost. The background network sampler skips adapter inventory and DNS configuration. Recording process metrics skips path, command-line and account lookup. No external service, packet inspection, privilege prompt or driver installation is required.

| Recording option | Export schema | Meaning |
|---|---|---|
| Any optional stream | `timeline` | Session source, UTC and monotonic timestamps, available row counts before caps, limit, missed periods and network coverage. Background aggregate readings use their own basic or extended export. |
| `--process-network` | `traffic` | PID, start token where known, process name, visible TCP and UDP counts, established count and available byte rates. Measured activity ranks ahead of ownership-only rows. |
| `--process-network --endpoints` | `endpoints` | Sensitive local and remote IP addresses, ports, protocol, state, visible owner and available rates, RTT and retransmissions. Remote connections rank ahead of listeners. No reverse DNS. |
| `--processes` | `processes` | Top processes by CPU, then memory and PID. Resident bytes, threads, normalized CPU percentage, process I/O rates and available active GPU data. Windows process I/O can include non-disk transfers. |
| `--gpu` | `gpu` | Driver-reported adapter name, vendor, load, memory, shared usage, temperature, power, clock and busiest engine where exposed. |
| `--npu` | `npu` | Recorder-only opt-in. Windows [DXCore NPU devices](https://learn.microsoft.com/en-us/windows/win32/dxcore/dxcore-adapter-attribute-guids) may report busiest engine load, highest current clock and temperature. Linux [Intel VPU sysfs](https://github.com/torvalds/linux/blob/master/Documentation/ABI/testing/sysfs-driver-ivpu) may report load and current clock. AMD XDNA inventory only. No macOS provider. Unavailable sources return a status row. |

Use one `--schema` per export. The defaults exclude these additional rows. In machine-readable output `rows` and `missed` describe totals during recording, `history_rows` and `history_missed` describe extra streams. Export reports the count for the requested projection. Group history rows by `session` and `monotonic_us` and join processes using both `pid` and `start_token` when available. Tokens are opaque platform-specific strings. Missing tokens cannot establish continuity. Snapshot timestamps are collection times, not exact connection or transfer times. Rates are B/s. Numeric nulls or empty cells mean unavailable. Names and other labels are sanitized and bounded to 128 UTF-8 bytes. CSV guards leading spreadsheet formula characters. JSONL preserves sanitized labels.

Windows desktop battery charge and disk rates remain fields of the encrypted timeline. Its UTC records capture time. Query completion times are available in the live views and the in-memory session database. The encrypted timeline format has no separate timestamp columns for those fields. A pending, failed or expired read leaves the corresponding fields empty. The first storage reading after startup or a pause establishes a rate baseline. A charge of 0% and measured idle storage rates remain valid. This change adds no thermal log or extra writes.

GPU detail rows in new Windows desktop recordings and standalone recordings use `utc_us` at the end of the GPU read. `monotonic_us` remains the shared capture key. Join to the timeline by session and this key, then compare the two UTC values for approximate age when the system clock is stable. A UTC range cut can split a group at its boundaries. Older recordings used capture UTC throughout. A GPU row describes a driver query that can span time, and the driver can report an average over a separate measurement window.

The Windows GUI records each completed GPU query at most once per history stream. History periods longer than the refresh use the latest eligible query. While waiting for the first reading or after expiry, the timeline carries no GPU load and there can be no GPU detail rows. A missing load stays empty. The dashboard only attaches per-process GPU data when it has a fresh query and a matching Windows process generation. The standalone recorder keeps its existing separate detail thread and the selected history interval.

**Ownership and throughput are different.** The coverage field describes a sample. `ownership_only` does not establish whether bytes were sent. A measured zero is distinct from no reading. Socket counters only describe matched connections. Unseen, short-lived, shared, recycled or protected sockets can be missing. Loopback, acknowledgements, tunnels and proxies prevent reconciliation with hardware-interface totals. Addresses cannot identify content, intent or an ultimate recipient.

- Windows reads [IP Helper ESTATS](https://learn.microsoft.com/en-us/windows/win32/api/iphlpapi/nf-iphlpapi-getpertcpconnectionestats) for up to 256 established TCP candidates per sample, rotating with overlap. Most connections may have counters disabled. Packaged installations only read existing counters. In the portable build, explicitly adding `--enable-estats` with `--process-network` permits [enabling counters](https://learn.microsoft.com/en-us/windows/win32/api/iphlpapi/nf-iphlpapi-setpertcpconnectionestats) under existing administrator rights. They can remain active until connection close. No Windows UDP byte attribution.
- Linux uses socket diagnostics and TCP_INFO with a procfs fallback. Attribution requires a surviving socket, stable process generation and a unique visible owner. Like Windows, `tcp_ack` outbound means acknowledged bytes. UDP owners can be listed without byte rates.
- macOS uses a bounded numeric [nettop](https://keith.github.io/xcode-man-pages/nettop.1.html) sample pair, approximately three seconds apart. `process_bytes` can include TCP, UDP and loopback. Cached samples are marked. There may be gaps between pairs. Do not integrate cached rates as fresh measurements. Native verification is still required.

## Automatic encrypted segments

Set `--rotate-mib 64` on a writer to move completed encrypted batches into private `segment-*.rms` files once the active ciphertext reaches about 64 MiB. This includes the crossing batch and any earlier active tail. Set it on each recording that should rotate. The signed chain and receipts span all files. The first rotation promotes the archive layout to version 2. Older executables cannot read it.

The writer flushes and rereads the new segment before committing its SQLite index and removing the corresponding active rows in the same database transaction. An interruption may leave an unindexed ciphertext segment or private staging file. Recovery ignores such files. The program never deletes historical segments. Keep the stopped vault together. Rotation does not shorten full-chain verification, change keys, or reclaim SQLite free pages. `--max-mib` for the recorder includes those pages plus indexed segment sizes. Allow space for staging, sidecars and orphans. Verification remains linear in all stored ciphertext.

## Optional detail

With a vault and the public pin from the first run, this records a one-minute session. Both commands work with an existing vault. Export includes **all** sessions unless you specify a time window.

```powershell
& $exe record --vault $vault --pin $pin --duration-ms 60000 --detail cpu,memory,network,disk --network-cache
& $exe export --vault $vault --pin $pin --format jsonl --schema extended --output .\details.jsonl
```

Omit `--network-cache` on Linux and macOS. Basic and extended totals omit process names, device names, disk serials and endpoint addresses. An extended export adds 30 columns to the existing 21. A column stays empty when its group is absent, that level of detail was disabled, a counter is unavailable or a rate lacks a valid interval.

| Group | Extra fields and units | Scope |
|---|---|---|
| CPU | `cpu_user_percent`, `cpu_system_percent`, `cpu_idle_percent`, `cpu_iowait_percent`, `cpu_steal_percent` | Percent of all accounted processor time. Only Linux splits out I/O wait and steal. Busy excludes wait and includes steal. |
| Memory | `commit_B`, `commit_limit_B`, `cache_B`, `kernel_paged_B`, `kernel_nonpaged_B`, `processes`, `threads`, `handles`, `swap_used_B`, `compressed_B`, `wired_B` | Windows provides commit, system cache, kernel pools and counts. Linux provides Committed_AS, CommitLimit, Cached and used swap. macOS supplies file-backed pages as a cache estimate, compressor storage and wired bytes. Commit semantics differ between systems. |
| Network | `interface_count`, `rx_packets`, `tx_packets`, `rx_errors`, `tx_errors`, `rx_drops`, `tx_drops` | Interface count plus cumulative counters across the current selection. Rebaseline differences on membership changes or decreases. macOS transmit drops are natively 32-bit and can wrap. |
| Disk | `device_count`, `read_iops`, `write_iops`, `read_mean_ms`, `write_mean_ms`, `in_flight` | Windows and Linux include operations per second, mean request duration in milliseconds when operations completed and current queue depth. macOS adds device count only. Queue depth is instantaneous. |
| Any detailed group | `collection_us` | Time spent collecting that group in microseconds. This is elapsed time, not CPU consumption or total encryption and storage cost. |

All extended integer values in JSONL are decimal strings. Floating-point percentages, throughput, IOPS and latency are numbers. Select `--schema extended` even if you recorded with `--detail`. The default projection intentionally omits those columns.

## Controls

| Option | Meaning |
|---|---|
| `--metrics cpu,memory,network,disk` | Comma-separated subset for recording or export. All four by default. Unselected readers never start. |
| `--detail cpu,memory` | Record extra fields for any comma-separated subset of enabled groups. Disabled by default. |
| `--network-cache` | Windows only, requires network collection. Use cached hardware interface IDs with change notifications and full reconciliation after 30 seconds. Falls back to table queries on missing notification support, lookup inconsistencies or more than eight adapters. An unannounced new interface can be missed until refresh. |
| `--schema basic` or `--schema extended` | Export 21 or 51 columns respectively. Default basic. |
| `--interval-ms 1000` | Common sample period. Minimum 250 ms, disk minimum 1000 ms. Maximum one hour. |
| `--period-ms cpu=250,memory=500` | Per-group overrides for selected groups. Disk must explicitly stay at or above 1000 ms if the common period is shorter. |
| `--duration-ms 60000` | Run for one minute after startup verification. Omit for continuous recording. Explicit maximum 365 days. |
| `--flush-ms 5000` | Target age of the oldest pending row. Accepts 100 through 60000 ms. More frequent commits increase I/O and encryption overhead. |
| `--max-mib 1024` | Stop and roll back a batch that exceeds the logical SQLite page and indexed segment budget. Default unlimited. Allow extra space for WAL, shared memory, filesystem overhead, keys and exports. There is no automatic deletion. |
| `--from-us N --until-us N` | Optional UTC Unix microsecond export window, inclusive start and exclusive end. |
| `--format csv` or `--format jsonl` | Required for export, along with `--output NEW_FILE`. |
| `--expect SEQUENCE:DIGEST` | Verify that an independently stored receipt is a prefix of the current history. Works with record, verify and export. Pass the value after `receipt=`. |
| `--password-stdin` | For automation only, read one UTF-8 line from a nonterminal pipe for init or export. No second entry check. Use a trusted secret source. Avoid shell literals, arguments, environment variables and files containing a password. |

If one source is unavailable, its status is recorded with empty measurements. An explicit denial or unsupported provider retires that source for this run. Transient unavailability receives three retries after 2, 4 and 8 periods, then retires. Other groups continue. Restart after granting permission or adding a device. There is no request for administrator rights, driver or privileged helper in this release.

## Reading the data

Each row describes **one group at its actual observation time**. For ML or reporting, align by session and time with an explicit maximum age for each group. Separate threads can finish in different orders. Avoid treating missing fields as zero.

- `session` is a random run identifier. `batch` and `index` order entries in the archive. `utc_us` is wall time at read completion. `monotonic_us` is the local steady clock. Only use steady differences within a session.
- `span_us` measures the interval for a delta, `period_ms` is the configured cadence and `missed` counts skipped deadline slots. Scheduled retry delays are separate from missed deadlines. There is no burst replay. Memory is instantaneous.
- `status` is `ok`, `warmup`, `reset`, `denied`, `unsupported` or `unavailable`. The first reading and readings after detected gaps reestablish baselines. Counter rollback and detectable device set changes invalidate rates. A discontinuity can occur between observations without being visible to the program.
- `cpu_percent` is aggregate busy time divided by elapsed counted CPU time, from 0 to 100. `memory_total_B` and `memory_available_B` are bytes. `rx_B`, `tx_B`, `read_B` and `write_B` are cumulative bytes. Corresponding `_Bps` values are bytes per second over the measured span. Rates include any traffic or I/O caused by the machine's own services, including archive writes.
- CSV missing fields are empty. JSON Lines missing fields are `null`. JSON byte counts are decimal strings so even unsigned 64-bit values round-trip. Convert to unsigned integers or exact decimals for analysis. Timestamps and rates are numeric.

| Group | Windows | Linux | macOS source, untested on hardware |
|---|---|---|---|
| CPU | GetSystemTimes excluding idle from kernel time. On multi-group machines, read processor time per group through NtQuerySystemInformationEx when available. | /proc/stat, idle plus I/O wait considered idle. Guest time is already counted. | Mach host CPU ticks |
| RAM | GlobalMemoryStatusEx | MemTotal and MemAvailable | hw.memsize and free plus inactive pages as an estimate |
| Network | Hardware interfaces using the normal GetIfTable2Ex view, optionally GetIfEntry2 | Non-loopback /proc/net/dev | Non-loopback NET_RT_IFLIST2 |
| Disk | Raw PDH byte counters matched by physical disk index | Whole devices with a device link in /sys/block, 512-byte diskstats sectors | IOBlockStorageDriver statistics |

The Windows network view changed from raw to normal counters. Do not join rates across versions without checking the interface scope. Windows read/write PDH instance sets must agree. A detected change rebaselines the next rate. Same-index device replacement with larger counters can go undetected. Windows optional operation and latency counters come from the aggregate PDH instance.

OS totals have different scopes. Virtual interfaces can double count on Linux and macOS, while a hardware-only view can omit tunnels. Containers can expose host totals. Disk counters measure transfers, not SSD wear. The recorder does not log packet contents, DNS queries, VPN status, SSD wear or bug reports. Select process, endpoint and accelerator streams separately.

## Security and recovery

- **Back up the stopped vault as a unit**, including all `segment-*.rms` files and SQLite sidecars. Never copy only a live `archive.db`. Keep the pin and recent receipts separately. Loss of either the passphrase or `reader.key` makes decryption unavailable. The recorder never persists a password. Enrollment, GUI unlock and export necessarily handle it in process memory.
- `public.keys` contains a hybrid recipient and a signing verification key. Their joint SHA-384 fingerprint is the pin. `reader.key` contains the reader seed wrapped with AES-256-GCM and an Argon2id password key using the [RFC 9106 memory-constrained settings](https://www.rfc-editor.org/rfc/rfc9106.html#section-4), 64 MiB, three passes, four lanes. A weak passphrase remains vulnerable to offline guesses.
- `writer.key` is an owner-readable ML-DSA-65 **signing seed**. It can authorize new history but cannot decrypt it. Keeping the protected reading key offline during recording reduces exposure. Keep the signing key private and protect the original executable and its launch settings.
- The recorder encrypts each batch in memory with [BoringSSL HPKE](https://github.com/google/boringssl/blob/0.20261208.0/include/openssl/hpke.h), [X-Wing](https://github.com/google/boringssl/blob/0.20261208.0/include/openssl/xwing.h) (ML-KEM-768 and X25519), HKDF-SHA256 and AES-256-GCM. The hybrid suite follows the pinned library's draft encoding. The archive format and integration have no independent security certification. Keep format compatibility tests when changing the pinned library.
- SQLite sees ciphertext, sequence numbers, a cumulative digest, the signed head and optional numeric segment indices. File sizes, timing and batch counts remain observable. The writer binds batches to the pinned identity, previous digest and position. It uses fixed SQL, bound values, restricted SQLite settings, a single writer lock and atomic transactions. Startup and verification scan history in order, so time grows with archive size. Export verifies and decrypts a consistent snapshot. A long export can grow the WAL during recording.
- **Verification needs no password.** It checks the signed chain. Export and GUI unlock also authenticate and decrypt the batch contents. A valid older snapshot can pass verification on its own. Use `--expect` with a trusted recent receipt to detect rollback past that point. A copied vault, erased history, or missing tail newer than the last independent receipt may go unnoticed.
- A person controlling the OS, executable or recorder account could observe live data, steal the signing seed, change input before encryption, stop collection or replace the expected pin. This software cannot guarantee detection of those actions. The system may page memory or save crash dumps. Exports create private plaintext staging files in the chosen output folder. A hard kill during export can leave a `.rm-export-*` file there.
- Each commit uses [SQLite WAL with synchronous FULL](https://www.sqlite.org/wal.html). A crash can lose the pending batch and a write in progress. Under normal load a flush starts after five seconds or at 192 pending rows. A full 256-row totals queue or 2,048-row history queue causes explicit failure if storage cannot keep up. An OS hang, storage failure or power loss can exceed the configured window. After an interruption, keep the sidecars, run `verify` with your saved receipt, then restart. Preserve a copy before investigating a failure.

## Build and test

Use CMake 3.24 or above and a C++20 toolchain with joining threads and stop tokens. The recorder-only build downloads the pinned SQLite, BoringSSL and Argon2 sources. The Windows default omits NASM, and the MinGW executable uses static compiler runtimes.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_GUI=OFF -DBUILD_CLI=OFF -DBUILD_RECORDER=ON -DBUILD_TESTS=OFF
cmake --build build --config Release --target ResourceRecorder --parallel 4
```

For tests use a separate build directory with Python 3 and GoogleTest. On multi-configuration generators the executables are in the corresponding configuration subdirectory.

```sh
cmake -S . -B build/tests -DCMAKE_BUILD_TYPE=Release -DBUILD_GUI=OFF -DBUILD_CLI=OFF -DBUILD_RECORDER=ON -DBUILD_TESTS=ON
cmake --build build/tests --config Release --target ResourceRecorder RecorderTests --parallel 4
ctest --test-dir build/tests -C Release -R Recorder --output-on-failure
```

The command parser is in [main.cpp](https://github.com/Teloxico/nerkuri/blob/main/src/recorder/main.cpp). [collector.cpp](https://github.com/Teloxico/nerkuri/blob/main/src/recorder/collector.cpp) schedules readers from [totals.cpp](https://github.com/Teloxico/nerkuri/blob/main/src/recorder/totals.cpp). [archive.cpp](https://github.com/Teloxico/nerkuri/blob/main/src/recorder/archive.cpp) owns persistence and export. [envelope.cpp](https://github.com/Teloxico/nerkuri/blob/main/src/recorder/envelope.cpp) owns the pinned cryptographic suite. [private_files.cpp](https://github.com/Teloxico/nerkuri/blob/main/src/recorder/private_files.cpp) owns filesystem access. Tests cover [C++ invariants](https://github.com/Teloxico/nerkuri/blob/main/src/tests/recorder_tests.cpp) and [the command-line lifecycle](https://github.com/Teloxico/nerkuri/blob/main/src/tests/recorder_integration.py).
