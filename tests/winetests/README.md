# Wine d3d11 conformance tests (standalone test binary + runner)

LICENCE RULE (maintainer, 2026-11-26): Wine's tests are LGPL. They live ONLY as a separate test binary, built from a Wine release
tarball kept outside this repository (`./scratch/winetests/src`). Never link any of it into agxumd / agxkmd, never put it into a
driver package. This directory holds only our own build scripts, the runner, a small patch description (`patches/`, a diff of
one test file: test selection / strict adapter / adapter line), and two tiny shims. The built `d3d11_test.exe` is not committed.

Pinned: Wine 11.0 (sha256 c07a6857933c1fc60dff5448d79f39c92481c1e9db5aa628db9d0358446e0701), llvm-mingw 20261117 (aarch64-w64-mingw32, ucrt).

## Build (host, no build-vm needed)
    tests/winetests/winetests.sh build        # -> ./scratch/winetests/build/d3d11_test.exe (Windows ARM64, static CRT)
    tests/winetests/winetests.sh selftest     # parser self-test on sample/

## Run (M5 steps are scheduled by the scheduler)
    winetests.sh push                          # exe + run_winetests.ps1 -> C:\agx\winetests
    TAG=r1 winetests.sh run both [test_blend,test_texture]   # hw (our adapter) then WARP; one process per test, 60 s timeout
    TAG=r1 winetests.sh pull                   # results -> ./scratch/winetests/results/r1/{hw,warp}
    TAG=r1 winetests.sh summarize              # table, hw next to warp
On the M5 directly: `run_winetests.ps1 [-Only a,b] [-Warp] [-TimeoutSec 60] [-Tag r1]`. Per test it writes `<test>.out`, `<test>.err`,
`<test>-umd-<pid>.log` (AGXUMD_LOGFILE) and `results.csv`. The test list is `d3d11_test.exe d3d11 --list` (165 entries).

## Exe switches (after the test name `d3d11`)
`--only a,b` run only these test functions; `--from <test>` / `--to <test>` (BATCHRUN: the first / last test of the range in suite order; an unknown name prints `AGXTEST error ...` and exits 2; combined with `--only` both apply; `--list` honours them); `--list`; `--single` (no worker threads); `--strict` (no silent fallback to WARP/REF:
a failing hardware device creation means no device); `--warp`; `--adapter N`; `--validate`. First stdout line:
`WINETESTS-ADAPTER: <name> vid= did= warp=0|1 strict=0|1`. The runner marks a hw run whose adapter is not ours `/NOT-OUR-ADAPTER` (hazard 49).

Verdicts: PASS, FAIL (Test failed: lines or failures in the summary), SKIP (nothing ran), CRASH (timeout, unhandled exception, or no
summary line). `removed` is a text match for DXGI device-removed/hung/reset codes in the output.

## Batch mode (BATCHRUN)
With `--single` the exe prints `AGXTEST start <name>` and `AGXTEST end <name> <fail> <todo> <skip> <run> <ms>` around each test (a test queued once per feature level is one test).
`run_winetests_ob.ps1 -Batch` runs one process over the tests and restarts it with `--from <next>` after a crash / timeout / removal / KMD hang. `fake/fake_d3d11_test.c` is a
scripted stand-in (our own code) for testing the runner logic without a GPU.
