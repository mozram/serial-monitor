# Serial Terminal (Native Qt6)

A high-performance C++ implementation of the Serial Terminal with Python plugin support.

## Features

- **High-Performance**: Non-blocking multi-threaded serial capture.
- **Precision Alignment**: Fixed 13px line-height for consistent terminal rendering.
- **Python Plugins**: Extend the terminal with custom Python decoders for real-time data analysis.
- **Dynamic Rendering**: Instant re-rendering of entire history when toggling Hex/Text or changing decoders.
- **Cross-Platform**: Support for Linux, macOS, and Windows.
- **Smart Auto-scroll**: Intelligently pauses scrolling when inspecting historical data.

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
The terminal shows the most recent 5,000 text blocks, while the full raw session history is retained in memory until you clear it or close the application. Use **"Export to File"** to export the complete history in the currently selected decoder or Hex mode. If decoding is still catching up, wait for it to finish before exporting. Memory usage grows with the length of the session.
