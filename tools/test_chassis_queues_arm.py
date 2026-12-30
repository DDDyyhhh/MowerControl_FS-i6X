#!/usr/bin/env python3
"""Check queue payloads and adjacent bytes using the linked FreeRTOS allocator."""
from unicorn.arm_const import UC_ARM_REG_R0

from firmware_perf import BOARD, Firmware, start_rtos


def check_queue(fw, name, size, depth):
    handle = fw.word(name)
    source, target = 0x2001e000, 0x2001e100
    marker = b"\xff" * 8
    for i in range(depth):
        fw.cpu.mem_write(source, bytes([i]) * size + bytes(len(marker)))
        fw.call("osMessageQueuePut", handle, source)
        assert fw.cpu.reg_read(UC_ARM_REG_R0) == 0, (name, "put", i)
    fw.call("osMessageQueuePut", handle, source)
    assert fw.cpu.reg_read(UC_ARM_REG_R0) != 0, (name, "expected full")
    for i in range(depth):
        fw.cpu.mem_write(target, bytes([i ^ 0xff]) * size + marker)
        fw.call("osMessageQueueGet", handle, target)
        assert fw.cpu.reg_read(UC_ARM_REG_R0) == 0, (name, "get", i)
        actual = fw.cpu.mem_read(target, size + len(marker))
        assert actual == bytes([i]) * size + marker, (name, "payload or guard", i, actual)
    print(f"PASS {name} depth={depth} bytes={size} FIFO and guard")


if __name__ == "__main__":
    firmware = Firmware(BOARD.with_suffix(".elf"), BOARD.with_suffix(".bin"), False)
    print(f"FreeRTOS free heap after MX_FREERTOS_Init: {start_rtos(firmware)} B")
    check_queue(firmware, "Queue_SR04DataHandle", 66, 4)
    check_queue(firmware, "Queue_RxDataHandle", 76, 16)
    check_queue(firmware, "Queue_CanRxHandle", 20, 128)
    check_queue(firmware, "Queue_CanTxHandle", 20, 256)
