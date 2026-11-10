@echo off
powershell -NoProfile -ExecutionPolicy Bypass -Command "Remove-Item (Join-Path ([Environment]::GetFolderPath('Startup')) 'ESP Tracker PC agent.lnk') -ErrorAction SilentlyContinue; Get-CimInstance Win32_Process -Filter \"Name='powershell.exe'\" | Where-Object { $_.CommandLine -like '*pc_agent.ps1*' } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force }; Write-Host 'Removed.'"
pause
