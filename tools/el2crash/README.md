# el2crash: read a frozen Windows ARM64 guest through the EL2 debug monitor

Windows on the M5 never writes a crash dump (the hazard list 51), but after a bugcheck the guest stays frozen with its memory intact until the reboot. These tools read that memory over EL2 (`mon rd64`), read only.

| File | Where it runs | What |
| --- | --- | --- |
| `fbmb.py` | M1 (copied to `/tmp/fbmb.py` by el2crash.py) | batch transport: ONE native-KIS ch-0 session, one monitor command per stdin line, reply then a `\x01END` line. 20 s timeout per command, a late reply is drained. About 2-6 ms per `rd64` (a 4 KB page in 0.7 s). Needs `/tmp/hwrun_m1.py` like fbm.py. One KIS reader at a time. |
| `el2crash.py` | host | `regs`, `va2pa <va>`, `rdva <va> <n>`, `modules`, `sym <va>`, `ctx <p3>`, `stack <sp> [n]`, `crash [--out dir]`, `dram` |
| `bsod-check.sh` | host | is the guest bugchecked? `el2crash.py bugcheck` (KiBugCheckData: code + 4 params, exit 2) plus the symbols of p4 and the frozen pc. Run it as soon as ssh to the guest stops answering. |
| `validate.py` | host | read-only check on the live guest (see EL2CRASH.md) |

## What it does
- DRAM safety: the monitor's own DRAM clamp (`crc32 <pa> 8` answers "range is not DRAM" outside) is bisected once to get the DRAM ranges (0x10000000000..0x10007a00000 and 0x10007e00000..end; the DBG region is a hole). Every physical read, including every page-table descriptor, must lie inside; otherwise the walk stops with an error. No `wr*` is ever sent (the Mon class asserts it). Stage 2 is the identity, so guest PA = host PA.
- Stage-1 walk: TTBR1 and TCR_EL1 from `el2regs` (any vCPU; the kernel half is shared), 4 KB granule, T1SZ from TCR[21:16], start level and start table alignment derived from it, table / block / page descriptors, output address [47:12].
- Modules: find ntoskrnl by scanning down from a kernel pc for MZ + PE (64 KB steps), binary-search its export name table for `PsLoadedModuleList`, walk the LDR_DATA_TABLE_ENTRY list (DllBase @0x30, SizeOfImage @0x40, FullDllName @0x48, BaseDllName @0x58). Cached in `/tmp/el2crash-cache.json` (checked by an MZ read and TTBR1).
- Symbols: module + RVA; if `EL2CRASH_BIN` (default `./scratch/h-artifacts/m2/el2crash/bin`) holds the guest's own copy of the image, also the function start from `.pdata` and the nearest export; if `EL2CRASH_SYMS` (default `./scratch/static analysis-dxgkrnl28000`) holds `syms_<module>.tsv` from the matching public PDB, the nearest public symbol (demangled with llvm-undname). Check the PDB GUID against the image before trusting the names (the 28000 PDBs match this guest).
- `ctx`: ARM64_NT_CONTEXT (0x390 bytes; layout checked against winnt.h 10.0.28000.0: ContextFlags +0, Cpsr +4, X0..X28 +8, Fp +0xf0, Lr +0xf8, Sp +0x100, Pc +0x108, V +0x110, Fpcr +0x310). `crash` also decodes the EXCEPTION_RECORD at p2.
- `crash`: saves agxlog, el2brk, el2cpus, el2regs (all vCPUs), bootargs, the module list, CONTEXT (`context.bin`), the stack from Sp up to the end of its mapping (`stack-8k.bin`) and `crash.txt` into `--out` (default `./scratch/h-artifacts/m2/el2crash/repro1`). p1..p3 come from the `BUGCHECK 0x3b ...` line of `hwprobe agxlog`.

## Use
```
python3 el2crash.py regs
python3 el2crash.py va2pa 0xfffff801e767c7e8
python3 el2crash.py modules
python3 el2crash.py bugcheck        # BUGCHECK code p1..p4, exit 2; exit 0 when none is recorded
python3 el2crash.py ctx 0xfffffc80632c4050
python3 el2crash.py crash --out ./scratch/h-artifacts/m2/el2crash/repro1
```
Limits: only resident pages can be read (a paged-out page is reported as an invalid descriptor); the guest must be frozen or the data is a moving target; the Fp chain needs frame-pointer frames.

## Transport

`EL2CRASH_LINK=oblink` sends every monitor command through oblinkd (`OBLINK_CTL=host:port`, default 127.0.0.1:7766; start it with `python3 -m oblink daemon` on the host that has the USB cable, or forward its port over ssh). `EL2CRASH_LINK=kis` (the default until the switch) is the old ssh `fbmb.py` path. The per-command timeout is 20 s (one retry); a reply of status E01 (`range is not DRAM`, `fault ESR`) is returned as text, a dead link raises `ConnectionError`.
