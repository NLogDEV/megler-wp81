"""Exercise Chromium's short syscall on the packaged ARM executable and link map."""
import struct
import sys
from pathlib import Path
from zipfile import ZipFile

import pefile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
                               UC_ARM_REG_R3, UC_ARM_REG_SP, UC_ARM_REG_PC, UC_ARM_REG_LR)

with ZipFile(sys.argv[1]) as appx:
    pe = pefile.PE(data=appx.read('Megler.exe'))
symbols = {}
for line in Path(sys.argv[2]).read_text(errors='replace').splitlines():
    fields = line.split()
    if len(fields) >= 3 and fields[1] in ('g_syscall', 'mg_g_futex'):
        symbols[fields[1]] = int(fields[2], 16)

u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
base = pe.OPTIONAL_HEADER.ImageBase
image = pe.get_memory_mapped_image()
u.mem_map(base, (len(image) + 4095) & ~4095)
u.mem_write(base, image)
stop, sp = 0x10000000, 0x10008000
u.mem_map(stop, 0x10000)
# Stop at the futex helper so this test needs no Windows imports. With
# FUTEX_WAKE_PRIVATE the two words above sp are the saved r7 and lr in
# libwebviewchromium.so+0xdfb12e, not additional syscall arguments.
for op in (129, 128, 132):
    stack = struct.pack('<4I', 0x10203040, 0x615effc3, 0x7ba7de6c, 0x45678901)
    u.mem_write(sp, stack)
    u.reg_write(UC_ARM_REG_SP, sp)
    u.reg_write(UC_ARM_REG_LR, stop | 1)
    regs = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
    for reg, arg in zip(regs, (240, 0x10001000, op, 1)):
        u.reg_write(reg, arg)
    helper = symbols['mg_g_futex'] & ~1
    u.emu_start(symbols['g_syscall'] | 1, helper, count=500)
    assert u.reg_read(UC_ARM_REG_PC) == helper
    assert [u.reg_read(r) for r in regs[:3]] == [0x10001000, op, 1]
    if op == 132:
        assert u.reg_read(regs[3]) == 0x10203040
        assert u.mem_read(u.reg_read(UC_ARM_REG_SP), 8) == stack[4:12]
    u.reg_write(UC_ARM_REG_R0, 0)
    u.emu_start(u.reg_read(UC_ARM_REG_LR), stop, count=100)
    assert u.reg_read(UC_ARM_REG_PC) == stop and u.reg_read(UC_ARM_REG_SP) == sp
    assert u.mem_read(sp, len(stack)) == stack, 'syscall overwrote its caller’s stack'
print('ARM syscall stack preservation and futex forwarding passed')
