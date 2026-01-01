@echo off
rem Minimal guest command for hw-run guest-cmd: proves the guest reached its command path (HWRUN-START/-DONE come from the wrapper). %1 is the carrier drive.
echo hw-run min.cmd: guest alive, cpus=%NUMBER_OF_PROCESSORS%
ver
exit /b 0
