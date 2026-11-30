# Serial Terminal (Native Qt6)

A high-performance C++ implementation of the Serial Terminal with Python plugin support.

## Features

- **High-Performance**: Non-blocking multi-threaded serial capture.
- **Precision Alignment**: Fixed 13px line-height for consistent terminal rendering.
- **Python Plugins**: Extend the terminal with custom Python decoders for real-time data analysis.
- **ANSI-Colored Decoder Output**: ANSI SGR colors from decoder plugins are rendered as theme-aware text runs, without HTML conversion.
- **Dynamic Rendering**: Chunked re-rendering of session history when toggling Hex/Text or changing decoders.
- **Cross-Platform**: Support for Linux, macOS, and Windows.
- **Smart Auto-scroll**: Intelligently pauses scrolling when inspecting historical data.
- **Terminal Search**: Find text in the currently displayed output, with case-insensitive search by default and optional case-sensitive or whole-word matching.
- **Send History**: Reuse the last 50 unique send inputs from the send dropdown. On Linux, history is stored as plaintext in `~/.cache/serial-monitor/history`.
- **Configurable Send Terminators**: Choose None, LF, CR, or CRLF for text sends; Hex sends remain unchanged.
- **Named Send Presets**: Save payloads with their Text/Hex mode and line ending. Selecting a preset loads it into the send controls without transmitting.
- **Connection Profiles**: Save and restore the port, baud rate, and Spy mode without automatically connecting.
- **Manual Port Entry**: Type a serial device path or choose a detected port from the same dropdown.
- **Linux Spy Mode**: Proxy a physical serial port through a virtual PTY and monitor both directions while another app communicates.
- **Light and Dark Themes**: Switch using the **Theme** dropdown. Your choice is saved across restarts; the first launch follows the desktop's current light/dark palette. Dark mode uses charcoal backgrounds, soft grey text, and muted green sent data to reduce glare. Switching themes recolours existing output without resetting decoders or changing your scroll position.

## Prerequisites

- **Qt 6**: (Widgets, SerialPort, Core)
- **Python 3**: Development headers required for embedding.
- **CMake**: 3.16+
- **C++17 Compiler**

### Install Dependencies (Linux)
- **Ubuntu/Debian**: `sudo apt install qt6-base-dev qt6-serialport-dev python3-dev`
- **Fedora**: `sudo dnf install qt6-qtbase-devel qt6-qtserialport-devel python3-devel`
- **Arch**: `sudo pacman -S qt6-base qt6-serialport python`

## Build Instructions

### One-Click Build
- **Linux/macOS**: `./build.sh`
- **Windows**: Double-click `build.bat`

### Manual Build
```bash
mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
cmake --build . --config Release
```

### Theme Tests
```bash
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

Tests require Qt 6's Test component and run headlessly with an isolated settings directory.

Run the Python decoder tests with `python3 -m unittest discover -s tests -p 'test_*.py'`.

### Command-line Port
Connect directly to a device path without adding it to the detected-port list:

```bash
./build/serial-terminal-qt --port /dev/ttyUSB0
```

The baud rate defaults to the value selected in the UI (115200 by default). Run `./build/serial-terminal-qt --help` to see the available options.

### Spy Mode (Linux)
Select **Spy mode** before connecting, choose the physical serial port and baud rate, then click **Connect**. Point the other application to the displayed virtual port instead of the physical port. The terminal forwards bytes both ways and displays traffic sent by the app and received from the device. Spy mode owns the physical port, so the other app must use the virtual PTY; it cannot continue opening `/dev/ttyUSB0` directly. The app first provides `/dev/pts/...`, then requests administrator authorization to create the more widely recognized `/dev/ttySpy0` symlink. If authorization is unavailable or denied, use the displayed `/dev/pts/...` path. The alias is removed when spy mode disconnects. Set the physical baud rate in this app; baud settings applied by the other app to the PTY do not change the hardware port. Manual sending is disabled while spying.

## Python Plugin System

Place `.py` scripts in the `plugins/` directory (located in the same folder as the executable).

### Plugin Template
Each plugin must implement a `decode_serial` function:

```python
# plugins/my_decoder.py
def decode_serial(raw_bytes: bytes) -> str:
    # Your custom decoding logic here
    # Example: convert bytes to a formatted string
    return f"[DECODED] {raw_bytes.hex().upper()}"
```

Select your plugin from the **"Decoder"** dropdown in the UI to apply it to live and historical data.

## Exporting Logs
The terminal initially renders about three screenfuls of output; scroll to the top to load older pages. Loaded pages accumulate as you browse. While you are scrolled back, new serial data remains in history but is not appended to the viewed page; scroll to the bottom to catch up. The full raw session remains in memory until you clear it or close the application. **"Export to File"** writes the complete history in the currently selected decoder or Hex mode. If decoding is still catching up, wait for it to finish before exporting. Memory usage grows with the session, especially when a plugin is selected because decoded results are cached for paging.

## Virtual UART Stress Test (Linux/macOS)
Run the pseudo-terminal sender in one terminal:

```bash
python3 tools/virtual_uart_stress.py --bytes-per-second 11520 --duration 60
```

In another terminal, pass the printed device path (for example, `/dev/pts/3`) directly to the app:

```bash
./build/serial-terminal-qt --port /dev/pts/3
```

The detected-port list remains unchanged. The default rate emulates 115200 baud with 8-N-1 framing; `--bytes-per-second 0` sends as fast as the receiver allows. Records are newline-terminated and include sequence numbers, so they work with the example streaming decoder. Use `--record-size` to change the record length, or omit `--duration` to run until Ctrl-C.
