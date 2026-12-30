# Build Nerkuri

Use Git, CMake 3.24 or newer, Ninja, a C++20 compiler and Python 3 for the command-line tests. The first configure step downloads pinned libraries. You need an internet connection for that step.

## Install the tools

- **Windows x64**. In an MSYS2 UCRT64 terminal, run `pacman -S --needed git mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,python}`. Stay in that terminal for the build.
- **Ubuntu 24.04**. Run `sudo apt install build-essential cmake git ninja-build python3 libgl-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev`.
- **macOS 26**. Install Xcode 26 or newer and select its command-line tools. If you use Homebrew, run `brew install cmake ninja`.

## Compile and test

```sh
git clone https://github.com/Teloxico/Resource-Management-System.git
cd Resource-Management-System
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure --no-tests=error
cmake --install build --component Nerkuri --prefix build/portable
```

CTest should finish with zero failures. The tests use temporary recordings and exercise live counters, report redaction, database writes, frame statistics, and encrypted export and recovery. The last command puts the applications and license files in `build/portable`. Run `./build/portable/nerkuri-cli --json --no-db` for a snapshot.

Use `-DBUILD_TESTS=OFF` to omit GoogleTest and the Python tests. For a [recorder-only build](../RECORDER.md#build-and-test), turn off the GUI and CLI as well. A minimal build doesn't need display libraries.

### Windows frame capture

To include frame capture, download the x64 console program from [Intel PresentMon 2.6.1](https://github.com/GameTechDev/PresentMon/releases/tag/v2.6.1). Put `PresentMon/PresentMon-2.6.1-x64.exe` beside `Nerkuri.exe`. The application checks its SHA-256 before launching it.

```text
809c339627136cb618b1c702a330045614d90bed42a9a4c74f0d817d8142845a
```

The [release workflow](../.github/workflows/native.yml) does this for Windows packages. You can run the resource overlay without the helper.

### Linux desktop launcher

To add a launcher for your account, run these commands from the extracted folder. Your desktop session must include `$HOME/.local/bin` on its search path.

```sh
install -Dm755 nerkuri "$HOME/.local/bin/nerkuri"
install -Dm644 nerkuri.png "$HOME/.local/share/icons/hicolor/512x512/apps/nerkuri.png"
install -Dm644 nerkuri.desktop "$HOME/.local/share/applications/nerkuri.desktop"
```

## Source layout

[Native collectors](../src/core/) read platform counters. The [desktop app](../src/gui/) and [terminal monitor](../src/cli/) display them. The [recorder](../src/recorder/) schedules samples and encrypts batches before writing to SQLite. The desktop app uses that same archive format.
