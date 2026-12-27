/*
 * A battery (PNP0C0A), an AC adapter (ACPI0003) and a lid (PNP0C0D) for Windows' in-box drivers, over the SMC telemetry window of OpenBoot SMC_TELEM images
 * (openboot/src/smc_telem.h; the source of mSmcBatterySsdt in SmcBatterySsdt.c). Written from the ACPI specification. EL2 answers every load of the
 * window from a page it refreshes from the SMC; this table only reads it.
 *
 * Unknown is never 0. A page older than 3 s is served by EL2 with an empty valid mask; a channel whose mask bit is clear reads here as 0xFFFFFFFF
 * ("unknown" in _BST and _BIX), and _PSR then says "online", so Windows is never told of a flat battery or a lost adapter that nobody measured. An
 * EL2 without the three capacity channels (bits 21 to 23) gives a battery with unknown capacity. A page without the magic or with another version: no
 * battery and no adapter (_STA 0). The critical bit of _BST is never set.
 *
 * The lid: channel 24 is the raw byte of the SMC key MSLD. Closed is reported ONLY when that byte is valid and equals 1; anything else, a stale or missing
 * page included, is OPEN. That 1 means closed is NOT PROVED on this machine (no capture holds a value; other software reads non-zero as closed). Header flag
 * bit 3 says the EL2 has the field; without it there is no lid device (_STA 0). No power or sleep button is described.
 *
 * Units: mWh and mW (Power Unit 0), the units of Windows' battery interface, so the in-box driver converts nothing (with mAh and an unknown design
 * voltage it showed no capacity and no percentage). The page has mAh and mA; both are scaled by ONE nominal 11540 mV. That constant is a scale only and
 * no reading: Apple specifies 99.6 Wh for this 16-inch model and B0FC read 8629 mAh on it (2026-12-26), 99.6 Wh / 8629 mAh = 11.54 V. The percentage
 * and the time estimate (capacity / rate) do not depend on it. Remaining = percent x full / 100.
 * Without a full charge capacity but with a percentage: full = design = 100 and remaining = percent, so Windows still shows the percentage; a current
 * other than 0 then has no rate (mW against a capacity of 100 would be nonsense).
 * BNTF notifies only on a change. An EL2 with header flag bit 4 raises SPI 149 (edge; openboot/src/smc_telem.h SMCT_EV_INTID) when the lid, the source,
 * charging or the percentage change, and once some seconds after the first read of the page: the Generic Event Device GEDB calls BNTF from its _EVT.
 * Without that bit GEDB is absent (_STA 0) and BPOL, called by the TZCP thermal zone's _TMP (SmcTelem.asl), which Windows polls every 5 s, calls BNTF.
 * The OperationRegion address is a placeholder; SmcBatterySsdtBuild patches the QWORD to the record's Base.
 * Regenerate: iasl SmcBattery.asl, then paste the bytes into SmcBatterySsdt.c (uefi/tests/test_smcbat_ssdt.c checks blob == iasl output).
 */
DefinitionBlock ("", "SSDT", 2, "OPENBT", "SMCBAT  ", 1)
{
    Scope (\_SB)
    {
        OperationRegion (SBAT, SystemMemory, 0x1F001300000, 0x1000)
        Field (SBAT, DWordAcc, NoLock, Preserve)
        {
            BMGC, 32,           // 0x00 magic "OBTM"
            BVER, 32,           // 0x04 page version
            Offset (0x18),
            BFLG, 32,           // 0x18 header flags: bit 3 = the page has the lid field, bit 4 = EL2 signals changes
            Offset (0x7C),
            BMNS, 32,           // 0x7C channel 15: external source connected
            BCHG, 32,           // 0x80 channel 16: charging
            BPCT, 32,           // 0x84 channel 17: percent
            BCUR, 32,           // 0x88 channel 18: mA, two's complement, below 0 out of the battery
            BVLT, 32,           // 0x8C channel 19: mV
            Offset (0x94),
            BFUL, 32,           // 0x94 channel 21: full charge capacity, mAh
            BDES, 32,           // 0x98 channel 22: design capacity, mAh
            BCYC, 32,           // 0x9C channel 23: cycle count
            BLID, 32,           // 0xA0 channel 24: the raw MSLD byte
            Offset (0xC0),
            BMSK, 32            // 0xC0 valid mask, bit n = channel n
        }

        Method (BPOK, 0, NotSerialized)
        {
            If ((BMGC == 0x4D54424F) && (BVER == 1))
            {
                Return (One)
            }
            Return (Zero)
        }

        // 1 = this page has the lid field
        Method (BHLD, 0, NotSerialized)
        {
            If (BPOK () && (BFLG & 0x08))
            {
                Return (One)
            }
            Return (Zero)
        }

        // _LID's value: 0 (closed) only for a valid raw 1; One (open) for everything else
        Method (BOPN, 0, NotSerialized)
        {
            Local0 = BMSK
            Local1 = BLID
            Local0 &= BMSK
            If (BPOK () && (Local0 & 0x01000000) && (Local1 == One))
            {
                Return (Zero)
            }
            Return (One)
        }

        // Arg0: the channel value, Arg1: the mask, Arg2: the channel's bit, Arg3: nonzero when 0 is not a value of this channel
        Method (BVAL, 4, NotSerialized)
        {
            If ((Arg1 & Arg2) == Zero)
            {
                Return (0xFFFFFFFF)
            }
            If (Arg3 && (Arg0 == Zero))
            {
                Return (0xFFFFFFFF)
            }
            Return (Arg0)
        }

        // mAh or mA to mWh or mW at the nominal 11540 mV (see above); unknown stays unknown
        Method (BMWH, 1, NotSerialized)
        {
            If (Arg0 == 0xFFFFFFFF)
            {
                Return (Arg0)
            }
            Return ((Arg0 * 11540) / 1000)
        }

        // One reading of the page: {mains, charging, percent, current magnitude, voltage, full, design, cycles, discharge sign}; 0xFFFFFFFF = unknown.
        // The mask is read before and after the values, so a page that turns stale in between gives no value.
        Method (BSNP, 0, Serialized)
        {
            Name (SNAP, Package (9) {})
            Local0 = BMSK
            Local1 = BMNS
            Local2 = BCHG
            Local3 = BPCT
            Local4 = BCUR
            Local5 = BVLT
            Local6 = BFUL
            SNAP [6] = BDES
            SNAP [7] = BCYC
            Local0 &= BMSK
            If (!BPOK ())
            {
                Local0 = Zero
            }
            SNAP [0] = BVAL (Local1, Local0, 0x00008000, Zero)
            SNAP [1] = BVAL (Local2, Local0, 0x00010000, Zero)
            SNAP [2] = BVAL (Local3, Local0, 0x00020000, One)
            If (DerefOf (SNAP [2]) > 100)
            {
                SNAP [2] = 0xFFFFFFFF
            }
            SNAP [3] = 0xFFFFFFFF
            SNAP [8] = Zero
            If (Local0 & 0x00040000)
            {
                If (Local4 & 0x80000000)
                {
                    SNAP [3] = (0x0000000100000000 - Local4)
                    SNAP [8] = One
                }
                Else
                {
                    SNAP [3] = Local4
                }
            }
            SNAP [4] = BVAL (Local5, Local0, 0x00080000, One)
            SNAP [5] = BVAL (Local6, Local0, 0x00200000, One)
            SNAP [6] = BVAL (DerefOf (SNAP [6]), Local0, 0x00400000, One)
            SNAP [7] = BVAL (DerefOf (SNAP [7]), Local0, 0x00800000, Zero)
            If ((DerefOf (SNAP [5]) == 0xFFFFFFFF) && (DerefOf (SNAP [2]) != 0xFFFFFFFF))
            {
                // the percentage alone
                SNAP [5] = 100
                SNAP [6] = 100
                If (DerefOf (SNAP [3]) != Zero)
                {
                    SNAP [3] = 0xFFFFFFFF
                }
            }
            Else
            {
                SNAP [3] = BMWH (DerefOf (SNAP [3]))
                SNAP [5] = BMWH (DerefOf (SNAP [5]))
                SNAP [6] = BMWH (DerefOf (SNAP [6]))
            }
            Return (SNAP)
        }

        // _BST's Battery State: 2 charging, 1 discharging (no external source, or current out of the battery), 0 neither or unknown
        Method (BSTA, 1, NotSerialized)
        {
            If (DerefOf (Arg0 [1]) == One)
            {
                Return (0x02)
            }
            If ((DerefOf (Arg0 [0]) == Zero) || (DerefOf (Arg0 [8]) == One))
            {
                Return (One)
            }
            Return (Zero)
        }

        Method (BREM, 1, NotSerialized)
        {
            Local0 = DerefOf (Arg0 [2])
            Local1 = DerefOf (Arg0 [5])
            If ((Local0 == 0xFFFFFFFF) || (Local1 == 0xFFFFFFFF))
            {
                Return (0xFFFFFFFF)
            }
            Return ((Local0 * Local1) / 100)
        }

        // _PSR: 0 only when the page says so
        Method (BPSR, 1, NotSerialized)
        {
            If (DerefOf (Arg0 [0]) == Zero)
            {
                Return (Zero)
            }
            Return (One)
        }

        // What BNTF told Windows last; the start value is one no reading has, so the first call notifies
        Name (LSTA, 0x0000000100000000)
        Name (LMNS, 0x0000000100000000)
        Name (LPCT, 0x0000000100000000)
        Name (LFUL, 0x0000000100000000)
        Name (LDES, 0x0000000100000000)
        Name (LCYC, 0x0000000100000000)
        Name (LLID, 0x0000000100000000)
        Name (IFUL, 0x0000000100000000)     // the full capacity _BIX last gave; the start value: never asked

        // Tells Windows of a change: AC0 when the source changed; BAT0 0x80 when the state, source or percentage changed; BAT0 0x81 when the
        // information (full or design capacity, cycles) changed. Current and voltage alone do not notify.
        Method (BNTF, 0, Serialized)
        {
            If (!BPOK ())
            {
                Return (Zero)
            }
            If (BHLD ())
            {
                Local0 = BOPN ()
                If (Local0 != LLID)
                {
                    LLID = Local0
                    Notify (\_SB.LID0, 0x80)
                }
            }
            Local0 = BSNP ()
            Local1 = BSTA (Local0)
            Local2 = BPSR (Local0)
            Local3 = DerefOf (Local0 [2])
            If ((DerefOf (Local0 [5]) != LFUL) || (DerefOf (Local0 [6]) != LDES) || (DerefOf (Local0 [7]) != LCYC))
            {
                LFUL = DerefOf (Local0 [5])
                LDES = DerefOf (Local0 [6])
                LCYC = DerefOf (Local0 [7])
                Notify (\_SB.BAT0, 0x81)
            }
            If ((Local1 != LSTA) || (Local2 != LMNS) || (Local3 != LPCT))
            {
                If (Local2 != LMNS)
                {
                    Notify (\_SB.AC0, 0x80)
                }
                LSTA = Local1
                LMNS = Local2
                LPCT = Local3
                Notify (\_SB.BAT0, 0x80)
            }
            Return (Zero)
        }

        // The thermal zone's hook: the fallback for an EL2 that signals nothing
        Method (BPOL, 0, NotSerialized)
        {
            If (!(BFLG & 0x10))
            {
                BNTF ()
            }
        }

        // The events of an EL2 with flag bit 4
        Device (GEDB)
        {
            Name (_HID, "ACPI0013")
            Name (_UID, Zero)
            Name (_CRS, ResourceTemplate ()
            {
                Interrupt (ResourceConsumer, Edge, ActiveHigh, Exclusive) { 149 }
            })
            Method (_STA, 0, NotSerialized)
            {
                If (BPOK () && (BFLG & 0x10))
                {
                    Return (0x0F)
                }
                Return (Zero)
            }
            Method (_EVT, 1, Serialized)
            {
                BNTF ()
            }
        }

        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, Zero)
            Method (_STA, 0, NotSerialized)
            {
                If (BPOK ())
                {
                    Return (0x1F)
                }
                Return (Zero)
            }
            Name (_PCL, Package (1) { \_SB })
            Method (_BIX, 0, Serialized)
            {
                Name (INFO, Package (20)
                {
                    Zero,           // revision
                    Zero,           // power unit: mWh
                    0xFFFFFFFF,     // design capacity
                    0xFFFFFFFF,     // last full charge capacity
                    One,            // rechargeable
                    11540,          // design voltage, mV: the nominal scale above, not a reading
                    Zero,           // design capacity of warning: no firmware level, the power plan decides
                    Zero,           // design capacity of low
                    0xFFFFFFFF,     // cycle count
                    0xFFFFFFFF,     // measurement accuracy
                    0xFFFFFFFF,     // max sampling time
                    0xFFFFFFFF,     // min sampling time
                    0xFFFFFFFF,     // max averaging interval
                    0xFFFFFFFF,     // min averaging interval
                    One,            // capacity granularity 1
                    One,            // capacity granularity 2
                    "SMC battery",  // model
                    "0",            // serial number: none published
                    "LION",         // type
                    "OpenBoot"      // OEM information
                })
                Local0 = BSNP ()
                INFO [2] = DerefOf (Local0 [6])
                INFO [3] = DerefOf (Local0 [5])
                INFO [8] = DerefOf (Local0 [7])
                IFUL = DerefOf (Local0 [5])
                Return (INFO)
            }
            Method (_BST, 0, Serialized)
            {
                Name (STAT, Package (4) {})
                Local0 = BSNP ()
                STAT [0] = BSTA (Local0)
                STAT [1] = DerefOf (Local0 [3])
                STAT [2] = BREM (Local0)
                STAT [3] = DerefOf (Local0 [4])
                // Windows may have asked for _BIX before the capacity was read, and an EL2 signal need not follow: ask it to read _BIX again
                Local1 = DerefOf (Local0 [5])
                If ((IFUL != 0x0000000100000000) && (Local1 != IFUL))
                {
                    IFUL = Local1
                    Notify (\_SB.BAT0, 0x81)
                }
                Return (STAT)
            }
        }

        Device (LID0)
        {
            Name (_HID, EisaId ("PNP0C0D"))
            Method (_STA, 0, NotSerialized)
            {
                If (BHLD ())
                {
                    Return (0x0F)
                }
                Return (Zero)
            }
            Method (_LID, 0, NotSerialized)
            {
                Return (BOPN ())
            }
        }

        Device (AC0)
        {
            Name (_HID, "ACPI0003")
            Name (_UID, Zero)
            Method (_STA, 0, NotSerialized)
            {
                If (BPOK ())
                {
                    Return (0x0F)
                }
                Return (Zero)
            }
            Name (_PCL, Package (1) { \_SB })
            Method (_PSR, 0, NotSerialized)
            {
                Return (BPSR (BSNP ()))
            }
        }
    }
}
