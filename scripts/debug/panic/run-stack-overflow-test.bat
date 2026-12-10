@echo off
:: run-stack-overflow-test.bat -- Test stack overflow panic (Double Fault)
:: Requires: crash_test=9 in resources/boot/boot.conf, then a build.
:: The kernel runs a stack into its guard page, and the CPU raises #DF.
:: Verifies: IST-based Double Fault handler, panic screen naming the guard.
echo.
echo  WARNING: This triggers a stack overflow (Double Fault) panic.
echo  Set crash_test=9 in resources/boot/boot.conf and build first, then run this.
echo.
powershell.exe -ExecutionPolicy Bypass -File "%~dp0..\..\machines\run-qemu.ps1" -Accel whpx
pause
