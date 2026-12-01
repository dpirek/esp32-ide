# ESP32 IDE

A native Ubuntu desktop editor for ESP32 projects, written in C++17 with GTK 4. The serial monitor uses Linux serial ports directly.

## Build and run

Build dependencies are a C++ compiler, CMake, pkg-config, and GTK 4.12 or later development headers. On Ubuntu, install any missing dependencies with:

```sh
sudo apt install g++ cmake pkg-config libgtk-4-dev
```

```sh
cmake -S . -B build
cmake --build build
./build/esp32-ide
./build/esp32-ide /path/to/esp32-project
```

## Use the editor

- **Open Project** (Ctrl+O) opens a local folder. Expand directories and select a file to edit. **Save** (Ctrl+S) writes changes. C, C++, and Arduino sketches get basic syntax highlighting.
- **USB Serial** lists USB serial devices and updates when boards are plugged in or removed. Select a port and baud rate and click **Connect**. The default is 115200 baud.
- **Device Log** shows live serial output. Use **Auto-scroll** to follow new output or **Clear** to empty the log.
