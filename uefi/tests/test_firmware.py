#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import json
import os
from pathlib import Path
import re
import struct
import unittest
import uuid

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "Build" / "OpenBoot-AArch64" / "RELEASE_CLANGDWARF"
LZMA_GUID = uuid.UUID("ee4e5898-3914-4259-9d6e-dc7bd79403cf")


class FirmwareTest(unittest.TestCase):
    def test_final_entry_and_manifest(self):
        fd_path = OUT / "FV" / "OPENBOOT.fd"
        manifest_path = OUT / "FV" / "OpenBootHandoff.json"
        self.assertTrue(fd_path.exists(), "run ./uefi/build.sh first")
        manifest = json.loads(manifest_path.read_text())
        fd = fd_path.read_bytes()
        self.assertEqual(len(fd), manifest["firmware_size"])
        self.assertEqual(fd[8:16], b"OBUEFI01")
        branch = struct.unpack_from("<I", fd, 4)[0]
        self.assertEqual(branch & 0xFC000000, 0x14000000)
        displacement = (branch & 0x03FFFFFF) << 2
        self.assertEqual(manifest["firmware_base"] + displacement,
                         manifest["firmware_entry"])
        self.assertGreaterEqual(displacement, 0x10000)
        self.assertLess(displacement, 0x20000)
        self.assertGreaterEqual(manifest["fv_base"], manifest["firmware_base"])
        self.assertLessEqual(manifest["fv_base"] + manifest["fv_size"],
                             manifest["firmware_base"] + manifest["firmware_size"])

    def test_real_edk2_drivers_are_in_fv(self):
        xref = (OUT / "FV" / "Guid.xref").read_text()
        for module in ("DxeCore", "BdsDxe", "Fat", "PartitionDxe",
                       "OpenBootAicDxe", "OpenBootPmuEmuDxe", "OpenBootStorageDxe", "OpenBootGopDxe",
                       "OpenBootXhciPciDxe", "XhciDxe", "UsbBusDxe",
                       "UsbMassStorageDxe", "UsbKbDxe", "ConSplitterDxe",
                       "OpenBootNvmeDxe", "RealTimeClock",
                       "OpenBootAcpiDxe", "OpenBootRuntimeDxe"):
            self.assertIn(module, xref)
        self.assertNotIn("ArmPsciMpServicesDxe", xref)

    @staticmethod
    def file_guid(inf):
        src = ROOT / "uefi" / inf
        if not src.exists():
            src = ROOT / "uefi" / "edk2" / inf
        text = src.read_text()
        return uuid.UUID(re.search(r"FILE_GUID\s*=\s*([0-9A-Fa-f-]+)", text).group(1))

    def test_fv_has_no_nor_writer_and_variables_are_volatile(self):
        # UEFI must not use the SPI NOR: the NV store region sits on the macOS
        # NVRAM banks (uefi/notes/volatile-variables.md).
        fv = (OUT / "FV" / "FVMAIN.Fv").read_bytes()
        for inf in ("OpenBootPkg/Drivers/OpenBootNvStoreDxe/OpenBootNvStoreDxe.inf",
                    "MdeModulePkg/Universal/FaultTolerantWriteDxe/FaultTolerantWriteDxe.inf"):
            self.assertFalse(self.file_guid(inf).bytes_le in fv, f"{inf} is in FVMAIN")
        autogen = (OUT / "AARCH64" / "MdeModulePkg" / "Universal" / "Variable" / "RuntimeDxe" /
                   "VariableRuntimeDxe" / "DEBUG" / "AutoGen.h").read_text()
        self.assertRegex(autogen, r"#define _PCD_VALUE_PcdEmuVariableNvModeEnable\s+(1U|TRUE|\(\(BOOLEAN\)1U\))")

    def test_every_arch_protocol_has_a_producer_in_fv(self):
        # DxeCore asserts before BDS if an arch protocol is missing, and UEFI
        # drivers (no depex) wait for all of them.
        producers = {
            "gEfiSecurityArchProtocolGuid": "MdeModulePkg/Universal/SecurityStubDxe/SecurityStubDxe.inf",
            "gEfiCpuArchProtocolGuid": "ArmPkg/Drivers/CpuDxe/CpuDxe.inf",
            "gEfiMetronomeArchProtocolGuid": "MdeModulePkg/Universal/Metronome/Metronome.inf",
            "gEfiTimerArchProtocolGuid": "ArmPkg/Drivers/TimerDxe/TimerDxe.inf",
            "gEfiBdsArchProtocolGuid": "MdeModulePkg/Universal/BdsDxe/BdsDxe.inf",
            "gEfiWatchdogTimerArchProtocolGuid": "MdeModulePkg/Universal/WatchdogTimerDxe/WatchdogTimer.inf",
            "gEfiRuntimeArchProtocolGuid": "MdeModulePkg/Core/RuntimeDxe/RuntimeDxe.inf",
            "gEfiVariableArchProtocolGuid": "MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf",
            "gEfiVariableWriteArchProtocolGuid": "MdeModulePkg/Universal/Variable/RuntimeDxe/VariableRuntimeDxe.inf",
            "gEfiCapsuleArchProtocolGuid": "MdeModulePkg/Universal/CapsuleRuntimeDxe/CapsuleRuntimeDxe.inf",
            "gEfiMonotonicCounterArchProtocolGuid":
                "MdeModulePkg/Universal/MonotonicCounterRuntimeDxe/MonotonicCounterRuntimeDxe.inf",
            "gEfiResetArchProtocolGuid": "MdeModulePkg/Universal/ResetSystemRuntimeDxe/ResetSystemRuntimeDxe.inf",
            "gEfiRealTimeClockArchProtocolGuid": "EmbeddedPkg/RealTimeClockRuntimeDxe/RealTimeClockRuntimeDxe.inf",
        }
        notify = (ROOT / "uefi" / "edk2" / "MdeModulePkg" / "Core" / "Dxe" / "DxeMain" /
                  "DxeProtocolNotify.c").read_text()
        table = re.search(r"mArchProtocols\[\] = \{(.*?)\};", notify, re.S).group(1)
        fv = (OUT / "FV" / "FVMAIN.Fv").read_bytes()
        for name in re.findall(r"\{\s*&(g\w+)", table):
            self.assertIn(name, producers, "new arch protocol: name its producer")
            self.assertTrue(self.file_guid(producers[name]).bytes_le in fv,
                            f"{name}: {producers[name]} is not in FVMAIN")

    def test_sec_can_extract_fvmain_compact(self):
        # SEC's DecompressFirstFv (PrePiLib FfsProcessSection) decodes an
        # EFI_SECTION_COMPRESSION with BaseUefiDecompressLib; a GUIDED section
        # needs an extractor that a SEC library constructor registered.
        fd = (OUT / "FV" / "OPENBOOT.fd").read_bytes()
        manifest = json.loads((OUT / "FV" / "OpenBootHandoff.json").read_text())
        fv = manifest["fv_base"] - manifest["firmware_base"]
        section = fv + struct.unpack_from("<H", fd, fv + 0x30)[0] + 0x18
        if fd[section + 3] == 0x01:  # EFI_SECTION_COMPRESSION
            self.assertEqual(fd[section + 8], 0x01)  # EFI_STANDARD_COMPRESSION
            return
        self.assertEqual(fd[section + 3], 0x02)  # EFI_SECTION_GUID_DEFINED
        guid = uuid.UUID(bytes_le=fd[section + 4:section + 20])
        autogen = (OUT / "AARCH64" / "OpenBootPkg" / "Sec" / "OpenBootSec" / "DEBUG" /
                   "AutoGen.c").read_text()
        ctor = {LZMA_GUID: "LzmaDecompressLibConstructor"}.get(guid)
        self.assertTrue(ctor is not None and f"Status = {ctor} ();" in autogen,
                        f"SEC registers no extractor for the GUIDED section {guid}")

    def test_dxe_hob_list_is_set_before_serial_init(self):
        # The SerialPortLib reads the handoff GUID HOB in SerialPortInitialize,
        # which the DebugLib constructor calls. A DXE driver's HobLib must hold
        # the HOB list by then. PcdDxe ran the DebugLib constructor
        # first and faulted on gST->NumberOfTableEntries (FAR 0x68), gST NULL.
        checked = 0
        for path in sorted((OUT / "AARCH64").rglob("DEBUG/AutoGen.c")):
            body = re.search(r"ProcessLibraryConstructorList \([^)]*\)\s*\{(.*?)\n\}",
                             path.read_text(), re.S)
            calls = re.findall(r"Status = (\w+) \(", body.group(1)) if body else []
            if "HobLibConstructor" not in calls:
                continue
            serial = [i for i, c in enumerate(calls)
                      if c in ("SerialPortInitialize", "OpenBootDebugLibConstructor")]
            if serial:
                checked += 1
                self.assertLess(calls.index("HobLibConstructor"), serial[0],
                                f"{path.parent.parent.name}: {calls}")
        self.assertGreater(checked, 0)

    def test_apriori_dxe_order_satisfies_each_depex(self):
        # DxeCore starts APRIORI DXE drivers in list order without evaluating
        # their depex. Each driver's depex, including the depex its libraries
        # add, must name only protocols an earlier APRIORI driver produced.
        # PcdDxe ran first, and the UefiDevicePathLibDevicePathProtocol
        # constructor found no DevicePathUtilities protocol (Not Found).
        producers = {
            uuid.UUID("0379be4e-d706-437d-b037-edb82fb772a4"): "DevicePathDxe",  # DevicePathUtilities
            uuid.UUID("13a3f0f6-264a-3ef0-f2e0-dec512342f34"): "PcdDxe",  # EFI_PCD_PROTOCOL
            uuid.UUID("11b34006-d85b-4d0a-a290-d5a571310ef7"): "PcdDxe",  # PCD_PROTOCOL
            uuid.UUID("26baccb1-6f42-11d4-bce7-0080c73c8881"): "ArmCpuDxe",  # CPU arch
        }
        fdf = (ROOT / "uefi" / "OpenBootPkg" / "OpenBootPkg.fdf").read_text()
        infs = re.findall(r"INF\s+(\S+)", re.search(r"APRIORI DXE \{(.*?)\}", fdf, re.S).group(1))
        started = []
        for inf in infs:
            src = ROOT / "uefi" / inf
            if not src.exists():
                src = ROOT / "uefi" / "edk2" / inf
            name = re.search(r"BASE_NAME\s*=\s*(\w+)", src.read_text()).group(1)
            depex = (OUT / "AARCH64" / Path(inf).with_suffix("") / "OUTPUT" /
                     f"{name}.depex").read_bytes()
            i = 0
            while i < len(depex):
                op = depex[i]
                i += 1
                if op == 0x02:  # PUSH <GUID>
                    guid = uuid.UUID(bytes_le=depex[i:i + 16])
                    i += 16
                    self.assertIn(producers.get(guid), started,
                                  f"APRIORI {name} needs {guid} before it is produced")
                else:  # only AND, TRUE and END are expected
                    self.assertIn(op, (0x03, 0x06, 0x08), f"{name}: depex opcode {op:#x}")
            started.append(name)
        self.assertIn("PcdDxe", started)

    def test_debug_levels_keep_error_warn_info_load(self):
        # The console carries ERROR, WARN, INFO and LOAD ("Loading driver at"), never
        # POOL, PAGE, GCD, VERBOSE, DISPATCH or EVENT; quieter modules use a subset.
        header = (ROOT / "uefi" / "edk2" / "MdePkg" / "Include" / "Library" / "DebugLib.h").read_text()
        bits = {name: int(value, 16) for name, value in
                re.findall(r"#define (DEBUG_[A-Z]+)\s+(0x[0-9A-Fa-f]+)", header)}
        wanted = bits["DEBUG_ERROR"] | bits["DEBUG_WARN"] | bits["DEBUG_INFO"] | bits["DEBUG_LOAD"]
        dsc = (ROOT / "uefi" / "OpenBootPkg" / "OpenBootPkg.dsc").read_text()
        levels = re.findall(r"gEfiMdePkgTokenSpaceGuid\.Pcd(?:Fixed)?DebugPrintErrorLevel\|(0x[0-9A-Fa-f]+)", dsc)
        self.assertGreaterEqual(len(levels), 2)
        self.assertEqual(int(levels[0], 16), wanted)
        for value in map(lambda v: int(v, 16), levels):
            self.assertEqual(value & ~wanted, 0, hex(value))
            self.assertTrue(value & bits["DEBUG_ERROR"] and value & bits["DEBUG_LOAD"], hex(value))
        self.assertIn("DebugLib|OpenBootPkg/Library/OpenBootDebugLib/OpenBootDebugLib.inf", dsc)
        for module, value in (("OpenBootPkg/Drivers/OpenBootAicDxe/OpenBootAicDxe", wanted),
                              ("MdeModulePkg/Core/Dxe/DxeMain", wanted & ~bits["DEBUG_INFO"])):
            autogen = (OUT / "AARCH64" / module / "DEBUG" / "AutoGen.c").read_text()
            self.assertRegex(autogen, rf"_PCD_VALUE_PcdDebugPrintErrorLevel\s+0x{value:08X}U")

    def test_secure_boot_wiring_and_no_nor_writer(self):
        # PHASE-A-PLAN A1/A4: the capability exists, defaults OFF, and the
        # enabled wiring uses the real EDK2 pieces (never the OVMF
        # physical-presence dummy), keeps variables volatile and adds no
        # NOR writer. The default-off FD must stay byte-identical to the
        # stock build (checked by comparing build outputs, not here).
        dsc = (ROOT / "uefi" / "OpenBootPkg" / "OpenBootPkg.dsc").read_text()
        fdf = (ROOT / "uefi" / "OpenBootPkg" / "OpenBootPkg.fdf").read_text()
        self.assertIn("DEFINE SECURE_BOOT_ENABLE = FALSE", dsc)
        for wanted in (
            "AuthVariableLib|SecurityPkg/Library/AuthVariableLib/AuthVariableLib.inf",
            "NULL|SecurityPkg/Library/DxeImageVerificationLib/DxeImageVerificationLib.inf",
            "OpenBootPkg/Drivers/OpenBootSecureBootDxe/OpenBootSecureBootDxe.inf",
            "PlatformSecureLib|OpenBootPkg/Library/OpenBootPlatformSecureLib/OpenBootPlatformSecureLib.inf",
            "gEfiSecurityPkgTokenSpaceGuid.PcdOptionRomImageVerificationPolicy|0x04",
            "gEfiSecurityPkgTokenSpaceGuid.PcdFixedMediaImageVerificationPolicy|0x04",
            "gEfiSecurityPkgTokenSpaceGuid.PcdRemovableMediaImageVerificationPolicy|0x04",
        ):
            self.assertIn(wanted, dsc)
        self.assertIn("OpenBootPkg/Drivers/OpenBootSecureBootDxe/OpenBootSecureBootDxe.inf", fdf)
        # the OVMF UserPhysicalPresent()=TRUE dummy must never come back
        self.assertNotIn("OvmfPkg/Library/PlatformSecureLib", dsc)
        # volatile variables and no NOR writer hold in both capability states
        self.assertIn("PcdEmuVariableNvModeEnable|TRUE", dsc)
        self.assertNotIn("OpenBootNvStoreDxe.inf", fdf)
        self.assertNotIn("FaultTolerantWriteDxe.inf", fdf)
        # the trust blobs are compiled in from public material, documented
        # (the public tree generates SecureBootCerts.inc from OB_SECUREBOOT_CERT_DIR at build time)
        certs = (ROOT / "uefi" / "OpenBootPkg" / "Tools" / "gen_secure_boot_certs.py").read_text()
        for blob in ("mOpenBootPkSigList", "mOpenBootKekSigList", "mOpenBootDbSigList",
                     "mOpenBootDbxSigList"):
            self.assertIn(blob, certs)
        self.assertIn("sha256", certs)

    def test_driver_device_paths_are_unique(self):
        # InstallMultipleProtocolInterfaces refuses a device path another handle
        # already has (EFI_ALREADY_STARTED): each OpenBoot driver's VenHw GUID differs.
        guid = r"\{\s*0x([0-9A-Fa-f]{8})\s*,\s*0x([0-9A-Fa-f]{4})\s*,\s*0x([0-9A-Fa-f]{4})\s*,"
        seen = {}
        for source in sorted((ROOT / "uefi" / "OpenBootPkg" / "Drivers").glob("*/*.c")):
            for found in re.finditer(r"HW_VENDOR_DP,[^}]*\}\s*\},\s*(?://[^\n]*\n\s*)?" + guid,
                                     source.read_text()):
                key = "-".join(found.groups()).lower()
                self.assertNotIn(key, seen, f"{source.name} reuses the VenHw GUID of {seen.get(key)}")
                seen[key] = source.name
        self.assertGreaterEqual(len(seen), 4)

if __name__ == "__main__":
    unittest.main()
