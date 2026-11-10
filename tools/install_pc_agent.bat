@echo off
rem Makes the PC agent start by itself at every Windows logon (hidden window): a shortcut in your Startup folder, no admin rights needed.
rem The agent then waits quietly until the board is plugged into USB, so plugging it in is all that is needed.
rem Run once (double click). Remove with tools\uninstall_pc_agent.bat.
powershell -NoProfile -ExecutionPolicy Bypass -Command "$d='%~dp0'; $l=Join-Path ([Environment]::GetFolderPath('Startup')) 'ESP Tracker PC agent.lnk'; $s=(New-Object -ComObject WScript.Shell).CreateShortcut($l); $s.TargetPath='powershell.exe'; $s.Arguments='-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File \"'+$d+'pc_agent.ps1\"'; $s.WorkingDirectory=$d; $s.WindowStyle=7; $s.Save(); Write-Host 'Startup shortcut created:' $l"
echo Starting the agent now...
start "" powershell -NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File "%~dp0pc_agent.ps1"
pause
