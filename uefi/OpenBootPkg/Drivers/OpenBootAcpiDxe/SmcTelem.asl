/*
 * ACPI thermal zones over the SMC telemetry window of OpenBoot SMC_TELEM images (openboot/src/smc_telem.h, the source of mSmcTelemSsdt in
 * SmcTelemSsdt.c). EL2 answers every load of the window from a page it refreshes from the SMC; this table only reads it. Read-only: the only trip point is a passive _PSV of 130 C (never reached, above the CPU guard
 * HARD 110 C; Windows polls a zone only when it has a trip), no _PSL, no cooling device and no fan, so Windows reports the temperatures (MSAcpi_ThermalZoneTemperature, the thermal
 * counters) and cannot throttle or shut down because of them. An invalid channel (the validity mask bit is clear: no fresh SMC read, a stale
 * page, a dead engine) reads 2732 = 0.0 C, never a plausible temperature.
 * The OperationRegion address is a placeholder; SmcTelemSsdtBuild patches the QWORD to the record's Base.
 * Regenerate: iasl SmcTelem.asl, then paste the bytes into SmcTelemSsdt.c (uefi/tests/test_smctelem_ssdt.c checks blob == iasl output).
 */
DefinitionBlock ("", "SSDT", 2, "OPENBT", "SMCTEL  ", 1)
{
    External (\_SB.BPOL, MethodObj)    // SmcBattery.asl

    Scope (\_SB)
    {
        OperationRegion (STLM, SystemMemory, 0x1F001300000, 0x1000)
        Field (STLM, DWordAcc, NoLock, Preserve)
        {
            SMGC, 32,           // 0x00 magic "OBTM"
            SMVR, 32,           // 0x04 page version
            Offset (0x40),
            TCPU, 32,           // 0x40 CPU die, tenths of K
            TGPU, 32,           // 0x44 GPU die
            TSK0, 32,           // 0x48 skin (palm rest, Ts0P)
            TSK1, 32,           // 0x4C skin 2 (Ts1P)
            TAMB, 32,           // 0x50 ambient (TaLP)
            TBAT, 32,           // 0x54 battery (TB0T)
            TSSD, 32,           // 0x58 NAND (TH0x)
            TWFI, 32,           // 0x5C wireless (TW0P)
            Offset (0xC0),
            VMSK, 32            // 0xC0 valid mask, bit n = channel n (smc_telem.h enum smct_ch), 0 when the page is stale
        }

        // Arg0: the channel value (tenths of K), Arg1: the channel's bit in VMSK. 2732 = 0.0 C when the channel is not valid.
        Method (STMP, 2, NotSerialized)
        {
            If ((SMGC != 0x4D54424F) || (SMVR != 1))
            {
                Return (2732)
            }
            If ((VMSK & Arg1) == 0)
            {
                Return (2732)
            }
            Return (Arg0)
        }
    }

    Scope (\_TZ)
    {
        ThermalZone (TZCP)
        {
            Method (_TMP, 0, NotSerialized)
            {
                // Windows polls this zone every 5 s: the battery table (SmcBattery.asl), when installed and the EL2 signals nothing itself, tells it of
                // changes from here
                If (CondRefOf (\_SB.BPOL))
                {
                    \_SB.BPOL ()
                }
                Return (\_SB.STMP (\_SB.TCPU, 0x0001))
            }
            Name (_TSP, 20)
            Name (_TZP, 50)          // polling period 5 s (0.1 s units): the OS re-evaluates _TMP only with a trip point present (see _PSV)
            Name (_PSV, 4032)        // passive trip at 130 C (deci-Kelvin): above the CPU guard HARD 110 C, never fires; exists only so the OS polls _TMP
            Name (_TC1, 1)
            Name (_TC2, 1)           // no _PSL: no passive cooling device, the trip cannot throttle anything
        }
        ThermalZone (TZGP)
        {
            Method (_TMP, 0, NotSerialized) { Return (\_SB.STMP (\_SB.TGPU, 0x0002)) }
            Name (_TSP, 20)
            Name (_TZP, 50)          // polling period 5 s (0.1 s units): the OS re-evaluates _TMP only with a trip point present (see _PSV)
            Name (_PSV, 4032)        // passive trip at 130 C (deci-Kelvin): above the CPU guard HARD 110 C, never fires; exists only so the OS polls _TMP
            Name (_TC1, 1)
            Name (_TC2, 1)           // no _PSL: no passive cooling device, the trip cannot throttle anything
        }
        ThermalZone (TZS0)
        {
            Method (_TMP, 0, NotSerialized) { Return (\_SB.STMP (\_SB.TSK0, 0x0004)) }
            Name (_TSP, 20)
            Name (_TZP, 50)          // polling period 5 s (0.1 s units): the OS re-evaluates _TMP only with a trip point present (see _PSV)
            Name (_PSV, 4032)        // passive trip at 130 C (deci-Kelvin): above the CPU guard HARD 110 C, never fires; exists only so the OS polls _TMP
            Name (_TC1, 1)
            Name (_TC2, 1)           // no _PSL: no passive cooling device, the trip cannot throttle anything
        }
        ThermalZone (TZS1)
        {
            Method (_TMP, 0, NotSerialized) { Return (\_SB.STMP (\_SB.TSK1, 0x0008)) }
            Name (_TSP, 20)
            Name (_TZP, 50)          // polling period 5 s (0.1 s units): the OS re-evaluates _TMP only with a trip point present (see _PSV)
            Name (_PSV, 4032)        // passive trip at 130 C (deci-Kelvin): above the CPU guard HARD 110 C, never fires; exists only so the OS polls _TMP
            Name (_TC1, 1)
            Name (_TC2, 1)           // no _PSL: no passive cooling device, the trip cannot throttle anything
        }
        ThermalZone (TZAM)
        {
            Method (_TMP, 0, NotSerialized) { Return (\_SB.STMP (\_SB.TAMB, 0x0010)) }
            Name (_TSP, 20)
            Name (_TZP, 50)          // polling period 5 s (0.1 s units): the OS re-evaluates _TMP only with a trip point present (see _PSV)
            Name (_PSV, 4032)        // passive trip at 130 C (deci-Kelvin): above the CPU guard HARD 110 C, never fires; exists only so the OS polls _TMP
            Name (_TC1, 1)
            Name (_TC2, 1)           // no _PSL: no passive cooling device, the trip cannot throttle anything
        }
        ThermalZone (TZBT)
        {
            Method (_TMP, 0, NotSerialized) { Return (\_SB.STMP (\_SB.TBAT, 0x0020)) }
            Name (_TSP, 20)
            Name (_TZP, 50)          // polling period 5 s (0.1 s units): the OS re-evaluates _TMP only with a trip point present (see _PSV)
            Name (_PSV, 4032)        // passive trip at 130 C (deci-Kelvin): above the CPU guard HARD 110 C, never fires; exists only so the OS polls _TMP
            Name (_TC1, 1)
            Name (_TC2, 1)           // no _PSL: no passive cooling device, the trip cannot throttle anything
        }
        ThermalZone (TZSD)
        {
            Method (_TMP, 0, NotSerialized) { Return (\_SB.STMP (\_SB.TSSD, 0x0040)) }
            Name (_TSP, 20)
            Name (_TZP, 50)          // polling period 5 s (0.1 s units): the OS re-evaluates _TMP only with a trip point present (see _PSV)
            Name (_PSV, 4032)        // passive trip at 130 C (deci-Kelvin): above the CPU guard HARD 110 C, never fires; exists only so the OS polls _TMP
            Name (_TC1, 1)
            Name (_TC2, 1)           // no _PSL: no passive cooling device, the trip cannot throttle anything
        }
        ThermalZone (TZWF)
        {
            Method (_TMP, 0, NotSerialized) { Return (\_SB.STMP (\_SB.TWFI, 0x0080)) }
            Name (_TSP, 20)
            Name (_TZP, 50)          // polling period 5 s (0.1 s units): the OS re-evaluates _TMP only with a trip point present (see _PSV)
            Name (_PSV, 4032)        // passive trip at 130 C (deci-Kelvin): above the CPU guard HARD 110 C, never fires; exists only so the OS polls _TMP
            Name (_TC1, 1)
            Name (_TC2, 1)           // no _PSL: no passive cooling device, the trip cannot throttle anything
        }
    }
}
