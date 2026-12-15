@echo off
:: run-vbox.bat -- Launch Astra-OS in VirtualBox

cd /d "%~dp0"
powershell -ExecutionPolicy Bypass -File "%~dp0run-vbox.ps1"
pause
