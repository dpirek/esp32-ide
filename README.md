# ESP32 IDE

A native Ubuntu desktop editor for ESP32 project folders. It uses the system Python 3, GTK 4 through PyGObject, and pySerial. All three are installed on the machine this was built for.

Run from this directory:

```sh
./esp32-ide.py
./esp32-ide.py /path/to/esp32-project
```

- **Open Project** (Ctrl+O) opens a local folder. Expand directories and select a file to edit. **Save** (Ctrl+S) writes changes. C, C++, and Arduino sketch files get basic syntax highlighting.
- **USB Serial** detects USB serial ports and updates when boards are plugged in or removed. Select a port and baud rate and click **Connect**. The default is 115200 baud. Output appears in **Device Log**.
- **Auto-scroll** follows new output. Turn it off to read earlier lines, or use **Clear** to empty the log.
