/*
 * \_SB._OSC for the OpenBoot guest (platform-wide UUID 0811B06E-4A27-44F9-8D60-3CBBC22E7B48), the source of mCpusOscSsdt in CpuSsdt.c.
 * Grants CPPC (DWORD2 bit 5), CPPC v2 (bit 6) and flexible address space for CPPC registers (bit 14), nothing else.
 * The OperationRegion address is a placeholder; CpusOscSsdtBuild patches the QWORD to CppcBase + 0xFC0 (EL2 trace words).
 * Regenerate: iasl CpusOsc.asl, then paste the bytes into CpuSsdt.c (uefi/tests/test_cppc_osc.c checks blob == iasl output).
 */
DefinitionBlock ("", "SSDT", 2, "OPENBT", "OSC     ", 1)
{
    Scope (\_SB)
    {
        OperationRegion (OSCM, SystemMemory, 0x1F001200FC0, 0x10)
        Field (OSCM, DWordAcc, NoLock, Preserve)
        {
            OSCN, 32, // number of _OSC evaluations
            OSC2, 32, // last DWORD2 (support) as requested by the OS
            OSC3, 32, // last DWORD2 as returned
            OSCQ, 32  // last DWORD1 (status/query) as requested
        }
        Method (_OSC, 4, NotSerialized)
        {
            If (SizeOf (Arg3) < 8)
            {
                Return (Arg3)
            }
            CreateDWordField (Arg3, Zero, CDW1)
            CreateDWordField (Arg3, 4, CDW2)
            If (Arg0 == ToUUID ("0811B06E-4A27-44F9-8D60-3CBBC22E7B48"))
            {
                OSCN += 1
                OSCQ = CDW1
                OSC2 = CDW2
                CDW1 &= 0xFFFFFFE1                   // clear failure, unrecognized UUID, unrecognized revision, masked; keep Query
                If (Arg1 != 1)
                {
                    CDW1 |= 0x08                     // unrecognized revision
                }
                Local0 = CDW2 & 0x4060               // CPPC (5), CPPC v2 (6), flexible address space (14)
                If (Local0 != CDW2)
                {
                    CDW1 |= 0x10                     // capabilities masked
                }
                CDW2 = Local0
                OSC3 = Local0
                If (SizeOf (Arg3) >= 12)
                {
                    CreateDWordField (Arg3, 8, CDW3)
                    If (CDW3 != Zero)
                    {
                        CDW1 |= 0x10
                        CDW3 = Zero                  // no platform control granted
                    }
                }
            }
            Else
            {
                CDW1 |= 0x04                         // unrecognized UUID
            }
            Return (Arg3)
        }
    }
}
