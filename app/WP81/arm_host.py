"""Load the WP8.1 ARM executable and linker map supplied on the command line."""
from pathlib import Path
import struct
import sys
from zipfile import ZipFile

import pefile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_SP, UC_ARM_REG_PC,
                               UC_ARM_REG_LR, UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC)

with ZipFile(sys.argv[1]) as package:
    pe = pefile.PE(data=package.read("Megler.exe"))
symbols = {}
for line in Path(sys.argv[2]).read_text(errors="replace").splitlines():
    fields = line.split()
    if len(fields) >= 3 and fields[0].startswith("000") and len(fields[2]) == 16 and fields[2].startswith("00"):
        symbols[fields[1]] = int(fields[2], 16)

def symbol(prefix):
    return next(value for key, value in symbols.items() if key.startswith(prefix))

cpu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
base = pe.OPTIONAL_HEADER.ImageBase
image = pe.get_memory_mapped_image()
cpu.mem_map(base, (len(image) + 4095) & ~4095)
cpu.mem_write(base, image)
cpu.reg_write(UC_ARM_REG_C1_C0_2, 0xf00000)
cpu.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
stop, stack = 0x10000000, 0x1003f000
cpu.mem_map(stop, 0x40000)

def words(addr, *values):
    cpu.mem_write(addr, struct.pack("<%dI" % len(values), *values))
    return 0

def hook(address, fn):
    def run(u, pc, size, user):
        result = fn(*(u.reg_read(UC_ARM_REG_R0+i) for i in range(4)))
        u.reg_write(UC_ARM_REG_R0, result or 0)
        u.reg_write(UC_ARM_REG_PC, u.reg_read(UC_ARM_REG_LR))
    cpu.hook_add(UC_HOOK_CODE, run, begin=address, end=address)
    cpu.mem_write(address, b"\x70\x47")  # bx lr
    return address | 1
