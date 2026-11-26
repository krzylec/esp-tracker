# PC agent for the ESP Tracker "PC" app

The board shows CPU / RAM / GPU load, temperatures, disk and network of the PC it is plugged into. A small script on the PC
sends one status line per second through the board's USB cable (the same port that carries the log output).

## Install and run
```
pip install psutil pyserial
python tools/pc_agent.py            # finds the board by USB VID:PID 303A:1001
python tools/pc_agent.py --port COM5   # only if auto-detection fails; use your board's port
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

## No Python: PowerShell agent
`tools\pc_agent.bat` (double click) runs `tools\pc_agent.ps1`, which sends the same lines using only Windows PowerShell 5.1.
Add `-DryRun` to print the lines instead of sending them, or `-Port COMx` to skip auto-detection.

## Autostart
`tools\install_pc_agent.bat` (run once, no admin rights) puts a shortcut "ESP Tracker PC agent" in your Startup folder. At every logon
it starts `pc_agent.ps1` with a hidden window, and the agent waits quietly until the board is plugged in. The script also starts the
agent right away. `tools\uninstall_pc_agent.bat` removes the shortcut and stops running agents. It does not use Task Scheduler.

To autostart the Python agent instead, create your own shortcut or Task Scheduler entry that runs
`pythonw.exe <repo>\tools\pc_agent.py` (`pythonw` has no console window) with the repository folder as "Start in".

## Optional single .exe
```
pip install pyinstaller
pyinstaller --onefile --noconsole tools/pc_agent.py
```
The result is `dist/pc_agent.exe` (`dist/`, `build/` and `*.spec` are git-ignored).

## Notes
- The agent opens the port with DTR and RTS off and never toggles them, because these lines can reset the ESP32-S3.
- Data flows PC -> board only; the board never executes anything it receives.
