# PC agent for the ESP Tracker "PC" app

The board shows CPU / RAM / GPU load, temperatures, disk and network of the PC it is plugged into. A small script on the PC
sends one status line per second through the board's USB cable (the same port that carries the log output, COM4 on this machine).

## Install and run
```
pip install psutil pyserial
python tools/pc_agent.py            # finds the board by USB VID:PID 303A:1001
python tools/pc_agent.py --port COM4
python tools/pc_agent.py --dry-run  # prints the lines instead of sending them (no board needed)
```
It reconnects by itself when the cable is unplugged and plugged in again. Stop it with Ctrl+C.

Only one program can hold the serial port: close the serial monitor (`tools/serial_monitor.py`, `tools/serial_capture.py`, idf monitor)
before starting the agent, and stop the agent before flashing over USB.

## What it sends
`PC {"cpu":12,"ram":43,"ramgb":13.7,"ramtot":31.9,"gpu":5,"gtemp":48,"vram":22,"ctemp":55,"disk":61,"up":120.5,"dn":3400,"host":"PC-NAME"}`
(percent, degrees C, KB/s; missing fields are shown as `--` on the board). The board ignores every other line, so the logs that
share the port are not a problem. GPU values need `nvidia-smi` on the PATH (NVIDIA only). The CPU temperature needs
LibreHardwareMonitor running with its remote web server enabled (Options -> Remote Web Server, port 8085); without it the CPU
temperature is simply not shown (Windows exposes no CPU temperature to plain Python).

## Autostart (Windows Task Scheduler)
Create a task: trigger "At log on", action "Start a program": `pythonw.exe` with arguments `C:\dev\esp-tracker\tools\pc_agent.py`
(`pythonw` has no console window), "Start in" `C:\dev\esp-tracker`.

## Optional single .exe
```
pip install pyinstaller
pyinstaller --onefile --noconsole tools/pc_agent.py
```
The result is `dist/pc_agent.exe`.

## Notes
- The agent opens the port with DTR and RTS off and never toggles them, because these lines can reset the ESP32-S3.
- Data flows PC -> board only; the board never executes anything it receives.
