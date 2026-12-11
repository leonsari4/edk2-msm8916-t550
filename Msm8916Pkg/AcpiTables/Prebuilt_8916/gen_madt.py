#!/usr/bin/env python3
"""Generate Madt.acpi for MSM8916 / APQ8016 (4x Cortex-A53, GICv2).

ACPI 6.0 MADT (revision 4) with 80-byte GICC entries.  ARM64 Windows
identifies processors by the GICC MPIDR field, which the old 40-byte
(ACPI 5.0) entries do not have.

Secondary cores: the FADT does not claim PSCI, so the OS starts them through
the ARM parking protocol (mailboxes at PARK_BASE + 0x1000 * (n + 1)).
Drivers/MpParkDxe starts CPU1-3 (TrustZone SCM cold-boot address + ACC power
up, as on the stock kernel) into a spin loop on those mailboxes and sets the
GICC Enabled flag at ReadyToBoot for each core that really arrived.  The
static table therefore keeps only CPU0 enabled: a core that fails to start
is never offered to the OS.

Usage: python3 gen_madt.py [output]   (default: Madt.acpi next to this file)
"""
import os
import struct
import sys

OEM_ID = b"QCOM  "
OEM_TABLE_ID = b"QCOMEDK2"
OEM_REVISION = 1
CREATOR_ID = b"QCOM"
CREATOR_REVISION = 1

GICD_BASE = 0x0B000000
GICC_BASE = 0x0B002000
GICH_BASE = 0x0B001000
GICV_BASE = 0x0B004000
VGIC_MAINT_GSIV = 16  # PPI 0
PMU_GSIV = 23  # PPI 7
PARK_BASE = 0x80300000

CPU_COUNT = 4
ENABLED_CPUS = 1


def gicc(cpu):
    flags = 1 if cpu < ENABLED_CPUS else 0
    body = struct.pack(
        "<BBHIIIIIQQQQIQQB3s",
        0x0B,  # GICC
        80,
        0,
        cpu,  # CPU interface number
        cpu,  # ACPI processor UID (matches DSDT CPUn _UID)
        flags,
        1,  # parking protocol version
        PMU_GSIV,
        PARK_BASE + 0x1000 * (cpu + 1),
        GICC_BASE,
        GICV_BASE,
        GICH_BASE,
        VGIC_MAINT_GSIV,
        0,  # GICR base (GICv2: none)
        cpu,  # MPIDR: Aff0 = core, single cluster
        0,  # efficiency class
        b"\0\0\0",
    )
    assert len(body) == 80
    return body


def gicd():
    body = struct.pack("<BBHIQIB3s", 0x0C, 24, 0, 0, GICD_BASE, 0, 2, b"\0\0\0")
    assert len(body) == 24
    return body


def build():
    entries = b"".join(gicc(c) for c in range(CPU_COUNT)) + gicd()
    length = 36 + 8 + len(entries)
    hdr = struct.pack(
        "<4sIBB6s8sI4sI",
        b"APIC",
        length,
        4,  # revision (ACPI 6.0)
        0,  # checksum, patched below
        OEM_ID,
        OEM_TABLE_ID,
        OEM_REVISION,
        CREATOR_ID,
        CREATOR_REVISION,
    )
    table = bytearray(hdr + struct.pack("<II", GICC_BASE, 0) + entries)
    table[9] = (-sum(table)) & 0xFF
    assert sum(table) & 0xFF == 0
    return bytes(table)


if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "Madt.acpi")
    data = build()
    with open(out, "wb") as f:
        f.write(data)
    print(f"wrote {out}: {len(data)} bytes")
