"""Test a built Palm SHA-256 ARM resource, or compare two, with Unicorn."""

import hashlib
from pathlib import Path
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_HOOK_CODE, UC_MODE_ARM
from unicorn.arm_const import (
    UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1,
    UC_ARM_REG_R2, UC_ARM_REG_R4, UC_ARM_REG_R11, UC_ARM_REG_SP,
    UC_CPU_ARM_PXA255, UC_CPU_ARM_PXA270,
)

ENTRY, INPUT, REQUEST, OUTPUT, STACK, RETURN = range(0x10000, 0x70000, 0x10000)
PAIR, DIGEST = 0x80000000, 0x40000000
DATA = bytes(range(256)) * 64
# Vary blocks across an entire 16 KiB storage slice, plus two prefix blocks.
STREAM = hashlib.shake_256(b"PalmSyncthing").digest(len(DATA) + 128)
IV = bytes.fromhex("6a09e667bb67ae853c6ef372a54ff53a510e527f9b05688c1f83d9ab5be0cd19")
SAVED = {reg: 0x12340000 + reg for reg in range(UC_ARM_REG_R4, UC_ARM_REG_R11 + 1)}


def run(code, cpu):
    arm = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    arm.ctl_set_cpu_model(cpu)
    arm.mem_map(ENTRY, RETURN - ENTRY)
    arm.mem_write(ENTRY, code)
    for reg, value in SAVED.items():
        arm.reg_write(reg, value)

    def call(request):
        arm.mem_write(REQUEST, request)
        arm.reg_write(UC_ARM_REG_R0, 0)
        arm.reg_write(UC_ARM_REG_R1, REQUEST)
        arm.reg_write(UC_ARM_REG_R2, 0)
        arm.reg_write(UC_ARM_REG_SP, STACK)
        arm.reg_write(UC_ARM_REG_LR, RETURN)
        arm.emu_start(ENTRY, RETURN, count=2_000_000)
        assert arm.reg_read(UC_ARM_REG_PC) == RETURN and arm.reg_read(UC_ARM_REG_R0) == 1
        assert arm.reg_read(UC_ARM_REG_SP) == STACK
        assert all(arm.reg_read(reg) == value for reg, value in SAVED.items())

    def update(address, count, pair, first=0, second=0):
        call(struct.pack(">20I", address, count | pair, first, second, *range(1, 17)))
        return arm.mem_read(REQUEST + 16, 64 if pair else 32)

    def check_stream(address, count, prefixes):
        # The bridge supplies complete blocks and optional leading blocks.
        # Finish both states with a separate padded update, as on the Palm.
        flag = PAIR if len(prefixes) == 2 else 0
        header = struct.pack(">4I", address, count | flag, prefixes[0], prefixes[-1] if flag else 0)
        call(header + IV * len(prefixes))
        states = bytes(arm.mem_read(REQUEST + 16, 32 * len(prefixes)))
        size = (count + bool(prefixes[0])) * 64
        arm.mem_write(OUTPUT, b"\x80" + bytes(55) + struct.pack(">Q", size * 8))
        call(struct.pack(">4I", OUTPUT, 1 | flag, 0, 0) + states)
        for i, prefix in enumerate(prefixes):
            start = prefix - address
            message = STREAM[start:start + 64] if prefix else b""
            expected = hashlib.sha256(message + STREAM[:64 * count]).digest()
            assert arm.mem_read(REQUEST + 16 + i * 32, 32) == expected

    states = []
    for offset in range(4):
        address = INPUT + offset
        arm.mem_write(address, DATA)
        for length in [*range(128), 2048, len(DATA)]:
            call(struct.pack(">3I", address, DIGEST | length, OUTPUT))
            assert arm.mem_read(OUTPUT, 32) == hashlib.sha256(DATA[:length]).digest()
        arm.mem_write(address, STREAM)
        for blocks in (0, 1, 3, 32, 256):
            first = address + 64 * blocks
            for prefixes in [(0,), (first,), (0, 0), (first, first), (first, first + 64)]:
                check_stream(address, blocks, prefixes)
                states.append(update(address, blocks, PAIR if len(prefixes) == 2 else 0, *prefixes))
        assert arm.mem_read(address, len(STREAM)) == STREAM

    def tick(*args):
        nonlocal instructions
        instructions += 1

    counts = {}
    arm.hook_add(UC_HOOK_CODE, tick)
    arm.ctl_flush_tb()  # Recompile cached blocks with the instruction hook.
    for pair in (0, PAIR):
        for offset in (0, 1):
            arm.mem_write(INPUT + offset, DATA)
            instructions = 0
            update(INPUT + offset, 32, pair)
            assert instructions > 0
            counts[(1 + bool(pair), offset)] = instructions
    return states, counts


if __name__ == "__main__":
    if not __debug__:
        sys.exit("Run without -O to enable the SHA-256 assertions")
    if len(sys.argv) == 2:
        code = Path(sys.argv[1]).read_bytes()
        for model in (UC_CPU_ARM_PXA255, UC_CPU_ARM_PXA270):
            run(code, model)
        print("ARM SHA-256 tests passed on PXA255 and PXA270")
        sys.exit(0)
    if len(sys.argv) != 3:
        sys.exit("Usage: test_sha256_arm.py [baseline.bin] sha256-armlet.bin")
    before, after = (Path(name).read_bytes() for name in sys.argv[1:])
    print(f"Resource bytes: {len(before)} -> {len(after)}")
    for cpu in (UC_CPU_ARM_PXA255, UC_CPU_ARM_PXA270):
        base, old = run(before, cpu)
        candidate, new = run(after, cpu)
        assert base == candidate
        print("PXA255" if cpu == UC_CPU_ARM_PXA255 else "PXA270")
        for key, count in old.items():
            print(f"states={key[0]} offset={key[1]}: {count} -> {new[key]} "
                  f"({new[key] / count - 1:+.2%})")
