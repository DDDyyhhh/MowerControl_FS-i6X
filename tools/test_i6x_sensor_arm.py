#!/usr/bin/env python3
"""Exercise the real I6X menu, snapshot provider and renderer in Thumb mode."""
import argparse
from pathlib import Path
import struct

from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0

from firmware_perf import Firmware


def check(elf, image, voltage, duplicate=False):
    fw = Firmware(elf, image, True)
    readings = [(39, 3, voltage), (4, 6, 82), (0, 0xe0, 0)]
    if duplicate:
        readings.append((16, 3, 123))
    fw.sensors(readings)
    snapshots = []
    provider = fw.sym["mowerUiReadLive(MowerUiSnapshot&)"]
    renderer = fw.sym["mowerUserRender()"]
    snapshot = resume = 0
    rendered = False

    def trace(cpu, address, size, data):
        nonlocal rendered, snapshot, resume
        if address == renderer:
            rendered = True
        if address == provider:
            assert rendered
            snapshot = cpu.reg_read(UC_ARM_REG_R0)
            resume = cpu.reg_read(UC_ARM_REG_LR) & ~1
        elif address == resume:
            snapshots.append(struct.unpack("<3H", cpu.mem_read(snapshot, 6)))
            resume = 0

    def aligned(cpu, access, where, size, value, data):
        if size in (2, 4) and where % size:
            raise AssertionError(f"M0 unaligned {size}-byte access at {where:#x}, PC={cpu.reg_read(UC_ARM_REG_PC):#x}")

    fw.cpu.hook_add(UC_HOOK_CODE, trace)
    fw.cpu.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, aligned)
    fw.call("menuMainView(unsigned char)")
    assert len(snapshots) == 1 and any(fw.read("displayBuf", 1024))
    valid, soc, actual = snapshots[0]
    assert valid == (0x401 if duplicate else 0x403) and soc == 82, snapshots
    assert actual == (0 if duplicate else voltage), snapshots
    print(f"PASS actual Thumb menu voltage={voltage}, duplicate={duplicate}, snapshot={actual}")


def check_clipping(elf, image):
    fw = Firmware(elf, image, True)

    def draw(y):
        fw.cpu.mem_write(fw.sym["displayBuf"], bytes(1024))
        fw.call("lcdDrawChar(int, int, unsigned char, unsigned long)", 20, y & 0xffffffff, ord("8"), 0x300)
        pixels = fw.read("displayBuf", 1024)
        return [bytes((pixels[x + 128 * (row // 8)] >> (row % 8)) & 1 for x in range(128))
                for row in range(64)]

    reference = draw(0)
    assert any(any(line) for line in reference)
    for y in (-16, -7, -5, -1, 53, 61, 64):
        expected = [reference[row - y] if 0 <= row - y < 64 else bytes(128) for row in range(64)]
        assert draw(y) == expected, y
    print("PASS actual Thumb top and bottom clipping")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("image", type=Path)
    args = parser.parse_args()
    for value in (0, 1234, 65535):
        check(args.elf, args.image, value)
    check(args.elf, args.image, 1234, duplicate=True)
    check_clipping(args.elf, args.image)
