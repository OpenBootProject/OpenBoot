@echo off
setlocal enabledelayedexpansion
rem Guest command of cpu-native-test.sh, integ-test.sh and allcores-test.sh (hw-run guest-cmd). Starts one background spinner per CPU the guest has (%NUMBER_OF_PROCESSORS%: 16 in
rem the old layout, 17 in a debug boot, 18 in a boot that gives cpu17 to the guest), ONE PINNED TO EACH CPU, and returns at once, so the health reads that follow the command see
rem Windows asking for performance on every cluster while the load runs. %1 is the carrier's drive, unused.
rem Why pinned: the first load run (2026-11-14) left cpu12-15 (the P cluster, MADT efficiency class 1) in WFI with desired = min while 12
rem unpinned spinners kept c0/c1 at 4380: the scheduler's choice of cores (class policy, parking) hid whether the CPPC path works on the P
rem cluster. A spinner pinned to a CPU takes the placement decision away: that CPU is busy, so its cluster must be asked for more.
rem WinPE cmd only: no PowerShell, no findstr. `start /affinity` takes a HEX mask, one bit per CPU. The list below is cpu0..cpu31 (1 2 4 8 10 ... 80000000); the loop takes
rem its first %NUMBER_OF_PROCESSORS% entries (cpu0-5 c0, cpu6-11 c1, cpu12-17 c2).
set /a started=0
echo cpu-native load: starting %NUMBER_OF_PROCESSORS% pinned spinners (NUMBER_OF_PROCESSORS=%NUMBER_OF_PROCESSORS%)
for %%m in (1 2 4 8 10 20 40 80 100 200 400 800 1000 2000 4000 8000 10000 20000 40000 80000 100000 200000 400000 800000 1000000 2000000 4000000 8000000 10000000 20000000 40000000 80000000) do (
    if !started! lss %NUMBER_OF_PROCESSORS% (
        start "" /b /affinity %%m cmd /c "for /l %%i in (1,1,2000000000) do @rem"
        set /a started+=1
    )
)
echo cpu-native load: started !started! of %NUMBER_OF_PROCESSORS%
exit /b 0
