"""Compare two PalmSyncthing SHA-256 ARM resources with Unicorn."""

import hashlib
from pathlib import Path
import struct
import sys

from unicorn import Uc, UC_ARCH_ARM, UC_HOOK_CODE, UC_MODE_ARM
from unicorn.arm_const import (
    UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1,
    UC_ARM_REG_R2, UC_ARM_REG_SP, UC_CPU_ARM_PXA255, UC_CPU_ARM_PXA270,
)

ENTRY, INPUT, REQUEST, OUTPUT, STACK, RETURN = range(0x10000, 0x70000, 0x10000)
PAIR, DIGEST = 0x80000000, 0x40000000
DATA = bytes(range(256)) * 64


def run(code, cpu):
    arm = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    arm.ctl_set_cpu_model(cpu)
    arm.mem_map(ENTRY, RETURN - ENTRY)
    arm.mem_write(ENTRY, code)

    def call(request):
        arm.mem_write(REQUEST, request)
        arm.reg_write(UC_ARM_REG_R0, 0)
        arm.reg_write(UC_ARM_REG_R1, REQUEST)
        arm.reg_write(UC_ARM_REG_R2, 0)
        arm.reg_write(UC_ARM_REG_SP, STACK)
        arm.reg_write(UC_ARM_REG_LR, RETURN)
        arm.emu_start(ENTRY, RETURN, count=1_000_000)
        assert arm.reg_read(UC_ARM_REG_PC) == RETURN and arm.reg_read(UC_ARM_REG_R0) == 1

    def update(address, count, pair, first=0, second=0):
        call(struct.pack(">20I", address, count | pair, first, second, *range(1, 17)))
        return arm.mem_read(REQUEST + 16, 64 if pair else 32)

    states = []
    for offset in range(4):
        address = INPUT + offset
        arm.mem_write(address, DATA)
        for length in [*range(128), 2048, len(DATA)]:
            call(struct.pack(">3I", address, DIGEST | length, OUTPUT))
            assert arm.mem_read(OUTPUT, 32) == hashlib.sha256(DATA[:length]).digest()
        for blocks in (0, 1, 3, 32):
            first = address + 64 * blocks
            for prefix in (0, first):
                states.append(update(address, blocks, 0, prefix))
            for prefixes in [(0, 0), (first, first), (first, first + 64)]:
                states.append(update(address, blocks, PAIR, *prefixes))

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
