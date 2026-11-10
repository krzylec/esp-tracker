@echo off
rem Starts the PC agent for the ESP Tracker "PC" app (no Python needed). Double click, leave the window open (or minimized).
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0pc_agent.ps1" %*
