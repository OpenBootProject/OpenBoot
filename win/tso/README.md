# TSO memory-order litmus

Native Windows ARM64/x64 no-write guest test. The process only prints to stdout; it creates no files, registry entries, or persistent state. `x`, `y`, each thread's private locked-RMW dummy, and the control block start on separate 64-byte lines. Threads are created suspended and pinned before entry. The default pair is CPU 0 and `min(8,n-1)`; equal/invalid CPUs are rejected.

## Measured routines

The two `.asm` files contain every measured architectural access; C `volatile` is not relied upon for ordering.

| Test | Producer / each SB thread | Consumer / second measured access | Forbidden outcome |
|---|---|---|---|
| `MP` | plain `x=1`, then `y=1` | plain `rY=y`, then `rX=x` | `rY=1,rX=0` |
| `SB-RELAXED` | plain own store | plain peer load | none: `r0=r1=0` is allowed by TSO |
| `SB-FENCED` | plain own store | x64 `MFENCE` / ARM64 `DMB ISH`, then plain peer load | `r0=r1=0` |
| `SB-LOCKED` | plain own store | x64 `LOCK ADD` / ARM64 private `LDAXR;STLXR` acquire/release RMW, then plain peer load | `r0=r1=0` |
| `MP-LFENCE` (x64) | same plain MP producer | plain `rY=y`, `LFENCE`, plain `rX=x` | `rY=1,rX=0` |
| `MP-ISB` (ARM64) | same plain MP producer | plain `rY=y`, `ISB`, plain `rX=x` | diagnostic count only; not a correctness gate |

The x64 LFENCE variant directly checks the Prism load-fence translation path. It must be zero on real x64 and for a TSO-assisted candidate. In a weak run, zero is explicitly `INCONCLUSIVE` (ISB/timing may hide weak ordering), never a weak-side failure; a nonzero x64 count fails. ARM64 ISB-only MP is diagnostic in both modes.

For SB, thread 0 stores `x` and loads `y`; thread 1 stores `y` and loads `x`. MP results pack `rY` into bit 0 and `rX` into bit 1. Every test prints all four outcome counts and:

```
TSO-LITMUS arch=... test=... iterations=... pair=CPU0,CPU1 forbidden=...
```

For `SB-RELAXED`, `forbidden=0` by definition and `both-zero` is printed separately as `ALLOWED`.

## Handshakes and invocation

Each iteration has a reset barrier and a completion barrier using Win32 `Interlocked*` full fences. Result reads occur before either thread can enter the next measurement. Only `YieldProcessor` spins and thread-join waits are used: no fixed sleeps. All handshakes are outside the measured routines.

```
tso-litmus-arm64.exe weak|tso [iterations [cpu0 cpu1]]
tso-litmus-x64.exe   weak|tso [iterations [cpu0 cpu1]]
```

Iterations default to 1,000,000 and are bounded to 1..100,000,000.

- `weak`: plain MP forbidden must be **nonzero**. Zero gives a distinct `INCONCLUSIVE` result.
- `tso`: plain MP forbidden must be zero.
- Fenced SB and locked SB always require zero. x64 LFENCE-MP always requires zero; ARM64 ISB-MP never gates.
- Relaxed SB never gates in either direction.

Exit status: `0` PASS, `2` gate FAIL, `3` weak plain-MP INCONCLUSIVE, `1` usage/setup/Win32 error. A gate failure takes precedence over inconclusive. LFENCE/ISB notes do not change the plain-MP weak control requirement.

## EWDK build

Use an x64 Windows build VM and a build-only source directory with `obj` present. Both builds use static CRT `/MT`; the resulting PEs depend only on `KERNEL32.dll`, not a VC/UCRT/toolchain DLL. `/Brepro` is passed to the linker.

ARM64 environment and tools:

```cmd
call C:\tools\ewdk-env.cmd x86_arm64
set WDKINC=%WDKContentRoot%Include\%Version_Number%
armasm64 -nologo -o obj\tso_litmus_arm64.obj tso_litmus_arm64.asm
cl /nologo /W4 /WX /wd4324 /O2 /MT /GS /arch:armv8.1 /DUNICODE /D_UNICODE /I "%WDKINC%\um" /I "%WDKINC%\ucrt" /I "%WDKINC%\shared" /c tso_litmus.c /Foobj\tso_litmus_arm64_c.obj
link /nologo /Brepro /subsystem:console /opt:ref /opt:icf /MAP:obj\tso-litmus-arm64.map /libpath:"%WDKContentRoot%Lib\%Version_Number%\um\arm64" /libpath:"%WDKContentRoot%Lib\%Version_Number%\ucrt\arm64" /out:obj\tso-litmus-arm64.exe obj\tso_litmus_arm64_c.obj obj\tso_litmus_arm64.obj kernel32.lib
```

For x64, use `amd64`, `ml64 /nologo /c /Foobj\tso_litmus_x64.obj tso_litmus_x64.asm`, omit `/arch:armv8.1`, use `_x64` object/output names, and replace both `arm64` library paths with `x64`.

## No-write package and evidence

- `./scratch/tso-litmus/pkg/` contains only `tso-litmus-arm64.exe`; install/copy that file as `obans\tso-litmus-arm64.exe` on the guest payload volume.
- `tso-litmus-weak.cmd` and `tso-litmus-tso.cmd` run `%1\obans\tso-litmus-arm64.exe` and return its status. Source copies are `hwrun/weak.cmd` and `hwrun/tso.cmd`.
- PE disassembly, maps, dependency/header inspection, x64 harness output, and hashes are in the same `evidence` directory. ARM64/M5 execution is not a host build validation step.
