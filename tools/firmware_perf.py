#!/usr/bin/env python3
"""Count Thumb instructions and check outputs in the two production images.

Run after build_blade_ok.sh. Optional directory arguments contain saved
firmware.{elf,bin} and control_chassis.{elf,bin} pairs, oldest first.
Counts exclude scheduling, peripheral transfers and Flash wait states.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess

from unicorn import Uc, UC_ARCH_ARM, UC_HOOK_CODE, UC_MODE_MCLASS, UC_MODE_THUMB
from unicorn.arm_const import (
    UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1,
    UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_SP,
    UC_CPU_ARM_CORTEX_M0, UC_CPU_ARM_CORTEX_M4,
)

ROOT = Path(__file__).resolve().parents[1]
RADIO = ROOT / "OpenI6X/FS-I6X/opentx/build-mower-ok-gcc15/firmware"
BOARD = ROOT / "control_chassis/build/gcc15/mower-ok-release/control_chassis"
FLASH = 0x08000000
RETURN = FLASH + 0x7fff0


class Firmware:
    def __init__(self, elf, image, radio):
        nm = subprocess.check_output(["arm-none-eabi-nm", "-C", str(elf)], text=True)
        self.sym = {name: int(addr, 16) for addr, name in
                    re.findall(r"^([0-9a-f]+) . (.+)$", nm, re.M)}
        self.cpu = cpu = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        cpu.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0 if radio else UC_CPU_ARM_CORTEX_M4)
        cpu.mem_map(FLASH, 0x80000)
        cpu.mem_write(FLASH, image.read_bytes())
        cpu.mem_map(0x20000000, 0x4000 if radio else 0x20000)
        if not radio:
            cpu.mem_map(0xe000e000, 0x1000)  # Cortex-M system registers
            cpu.mem_map(0x1fff7000, 0x1000)  # fixed test device ID
        start = self.sym["_sdata"]
        cpu.mem_write(start, bytes(cpu.mem_read(self.sym["_sidata"], self.sym["_edata"] - start)))
        cpu.reg_write(UC_ARM_REG_SP, self.sym["_estack"])
        cpu.hook_add(UC_HOOK_CODE, self._count)

    def _count(self, cpu, address, size, data):
        self.instructions += 1

    def call(self, name, arg0=0, arg1=0, arg2=0, arg3=0):
        cpu = self.cpu
        cpu.reg_write(UC_ARM_REG_R0, arg0)
        cpu.reg_write(UC_ARM_REG_R1, arg1)
        cpu.reg_write(UC_ARM_REG_R2, arg2)
        cpu.reg_write(UC_ARM_REG_R3, arg3)
        cpu.reg_write(UC_ARM_REG_LR, RETURN | 1)
        self.instructions = 0
        cpu.emu_start(self.sym[name] | 1, RETURN, count=1_000_000)
        if cpu.reg_read(UC_ARM_REG_PC) != RETURN or cpu.reg_read(UC_ARM_REG_SP) != self.sym["_estack"]:
            raise RuntimeError(f"{name} did not return normally")
        return self.instructions

    def read(self, name, size=4):
        return self.cpu.mem_read(self.sym[name], size)

    def word(self, name):
        return int.from_bytes(self.read(name), "little")

    def sensors(self, readings):
        # I6X v223 EEPROM records are 14 bytes. Live items are 32 bytes.
        write = self.cpu.mem_write
        write(self.sym["telemetryData"], b"\x01" * 14)
        if "telemetryStreaming" in self.sym:
            write(self.sym["telemetryStreaming"], b"\x01")
        for slot in range(40):
            write(self.sym["telemetryItems"] + 32 * slot + 12, b"\xff")
        for slot, sensor_id, value in readings:
            write(self.sym["g_model"] + 0x938 + 14 * slot + 1, struct.pack("<H", sensor_id))
            item = self.sym["telemetryItems"] + 32 * slot
            write(item, struct.pack("<i", value))
            write(item + 12, b"\x00")


def render(base):
    fw = Firmware(base.with_suffix(".elf"), base.with_suffix(".bin"), True)
    fw.cpu.mem_write(fw.sym["g_vbat100mV"], b"N")
    fw.sensors([(0, 3, 4860), (1, 6, 82), (2, 0x13, 75), (3, 2, 3200),
                (4, 0x16, 1), (5, 0x15, 0), (6, 0xe0, 0)])
    counts, screens = {}, {}
    for page, name in enumerate(("home", "maintenance", "debug")):
        fw.cpu.mem_write(fw.sym["mowerUserPage"], bytes([page]))
        fw.cpu.mem_write(fw.sym["displayBuf"], bytes(1024))
        counts[name] = fw.call("mowerUserRender()")
        pixels = fw.read("displayBuf", 1024)
        if not any(pixels):
            raise RuntimeError(f"blank {name}")
        screens[name] = hashlib.sha256(pixels).hexdigest()
    return counts, screens


def start_rtos(fw):
    fw.call("osKernelInitialize")
    if fw.cpu.reg_read(UC_ARM_REG_R0) != 0:
        raise RuntimeError("osKernelInitialize failed")
    fw.call("MX_FREERTOS_Init")
    for name in ("Task_MotionHandle", "Task_CommHandle", "Task_BMS_SensorHandle",
                 "Task_ReportHandle", "Task_CANTXHandle", "Task_CANRXHandle",
                 "Sem_RS485_TxHandle", "Sem_RS485_RxHandle",
                 "Queue_RxDataHandle", "Queue_SR04DataHandle", "Queue_CanTxHandle", "Queue_CanRxHandle"):
        if not fw.word(name):
            raise RuntimeError(f"RTOS allocation failed for {name}")
    return fw.word("xFreeBytesRemaining")


def ibus_frame(steering):
    frame = struct.pack("<BB14H", 0x20, 0x40, steering, 1500, 1500, 1500,
                        1000, 1000, 1000, 1000, *([1500] * 6))
    return frame + struct.pack("<H", 65535 - sum(frame))


def receive_message(fw, seq, tick, data):
    message = 0x2001e000
    fw.cpu.mem_write(fw.sym["uwTick"], struct.pack("<I", tick))
    fw.cpu.mem_write(message, struct.pack("<IIH", tick, seq, len(data)) + data)
    return fw.call("RemoteBackend_ProcessRxMessage", message)


def chassis(base):
    fw = Firmware(base.with_suffix(".elf"), base.with_suffix(".bin"), False)
    free = start_rtos(fw)
    fw.call("RemoteBackend_Init")
    frame = ibus_frame(1510)
    bad = frame[:-1] + bytes([frame[-1] ^ 1])
    counts, outputs = {}, hashlib.sha256()
    for seq, (name, data, accepted, errors) in enumerate((
        ("first", frame, 1, 0), ("valid", frame, 2, 0), ("crc", bad, 2, 1),
        ("crc_then_valid", bad + frame, 3, 2), ("prefix", frame[:13], 3, 2),
        ("suffix", frame[13:], 4, 2), ("two_frames", frame * 2, 6, 2),
    )):
        counts[name] = receive_message(fw, seq + 1, 100 + seq * 7, data)
        published = fw.read("g_flysky_publication", 84)
        diag = fw.read("g_rx_diagnostics", 36)
        if (published[80] != 1 or struct.unpack_from("<I", published, 60)[0] != accepted
                or struct.unpack_from("<I", diag, 20)[0] != errors):
            raise RuntimeError(f"unexpected i-BUS publication or CRC counter for {name}")
        outputs.update(published)
        outputs.update(diag)

    # One 10 ms sample after 26 warm-up frames, with a changing steering input.
    command = 0x2001e100
    for seq in range(27):
        tick = 200 + 10 * seq
        cost = receive_message(fw, seq + 8, tick, ibus_frame(1510 + seq))
        cost += fw.call("RemoteBackend_Advance", tick)
        cost += fw.call("RemoteBackend_GetCommand", command)
        data = fw.cpu.mem_read(command, 120)
        if not fw.cpu.reg_read(UC_ARM_REG_R0) or struct.unpack_from("<I", data, 116)[0] != tick:
            raise RuntimeError(f"missing current command for {tick}")
        outputs.update(data)
    counts["receive_advance_get"] = cost
    return counts, outputs.hexdigest(), free


def measure(directory):
    board = directory / "control_chassis" if directory else BOARD
    radio = directory / "firmware" if directory else RADIO
    display, screens = render(radio)
    receive, digest, free = chassis(board)
    return {"images": str(directory or "local"), "free_heap_after_init": free,
            "instructions": {**receive, **display}, "outputs": {**screens, "rx": digest}}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("images", nargs="*", type=Path)
    parser.add_argument("--runs", type=int, default=1)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    reference = None
    for _ in range(args.runs):
        for directory in args.images or [None]:
            result = measure(directory)
            if reference is not None and reference != result["outputs"]:
                raise SystemExit(f"Firmware output mismatch in {directory}: {result}")
            reference = result["outputs"]
            print(json.dumps(result), flush=True)
