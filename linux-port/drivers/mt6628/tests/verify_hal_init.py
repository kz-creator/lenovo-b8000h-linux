#!/usr/bin/env python3
"""Compare profile to isolated Thumb HAL execution. No device I/O or NVRAM.

Requires unicorn and pyelftools. Usage: verify_hal_init.py STOCK_HAL_SO
The stock library must have SHA-256 below. PLT logging and HCI send are
intercepted; only individual command builders run in emulated memory.
"""
import hashlib
import re
import struct
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1

EXPECTED_HASH = "9a61af50c0bd455c43bf72a6e577d5d0f74be481eaecb1920d8b4b269d96f08f"


def main():
    path = Path(sys.argv[1])
    assert hashlib.sha256(path.read_bytes()).hexdigest() == EXPECTED_HASH
    # Public MT6628 combo defaults; merge PCM, not any physical device's record.
    record = bytes.fromhex(
        "000046662801 6000 63100000 078000060507 03401f401f0004 8000 ffffff"
    ).ljust(64, b"\0")
    header = (Path(__file__).resolve().parents[1] / "btmtk-init.h").read_text()
    expected = []
    for op, length, payload in re.findall(
        r"\{\s*(0x[0-9a-f]+),\s*(\d+),\s*\{([^}]*)\}\s*\}", header
    ):
        n = int(length)
        data = bytes(int(v.strip(), 0) for v in payload.split(",") if v.strip())
        expected.append((int(op, 16), data.ljust(n, b"\0")[:n]))
    assert len(expected) == 18
    with path.open("rb") as stream:
        elf = ELFFile(stream)
        uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        uc.mem_map(0, 0x10000)
        uc.mem_map(0x20000, 0x10000)
        for segment in elf.iter_segments():
            if segment["p_type"] == "PT_LOAD":
                uc.mem_write(segment["p_vaddr"], segment.data())
        symbols = elf.get_section_by_name(".dynsym")
        # Resolve internal absolute symbol references without loading Android.
        for rel in elf.get_section_by_name(".rel.dyn").iter_relocations():
            if rel["r_info_type"] == 21:  # R_ARM_GLOB_DAT
                symbol = symbols.get_symbol(rel["r_info_sym"])
                if symbol["st_value"]:
                    uc.mem_write(rel["r_offset"], struct.pack("<I", symbol["st_value"]))
        uc.mem_write(0x5054, struct.pack("<I", 0x6628))  # g_chipId
        uc.mem_write(0x505c, record)  # GORM_Init copies at base 0x5058 + 4
        entries = struct.unpack("<20I", bytes(uc.mem_read(0x5004, 80)))
        assert entries[-1] == 0
        captured = []

        def hook(machine, address, size, _):
            if address == 0x924:  # __android_log_print@plt
                machine.reg_write(UC_ARM_REG_R0, 0)
                machine.reg_write(UC_ARM_REG_PC, machine.reg_read(UC_ARM_REG_LR))
            elif address == 0x122c:  # BT_SendHciCommand; intercept, never transmit
                ptr = machine.reg_read(UC_ARM_REG_R1)
                op, n = struct.unpack("<HB", bytes(machine.mem_read(ptr, 3)))
                captured.append((op, bytes(machine.mem_read(ptr + 3, n))))
                machine.emu_stop()

        uc.hook_add(UC_HOOK_CODE, hook)
        # FC1A uses the driver's own private address; compare the remaining entries.
        for entry in entries[1:-1]:
            uc.reg_write(UC_ARM_REG_SP, 0x2fff0)
            uc.reg_write(UC_ARM_REG_LR, 0xf001)
            uc.emu_start(entry, 0xf000, count=1000)
        assert captured == expected, (captured, expected)
        print("PASS: all 18 profile commands match isolated stock HAL builders")


if __name__ == "__main__":
    main()
