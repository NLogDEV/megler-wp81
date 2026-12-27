"""Run the packaged ARM output negotiator with mock Media Foundation and D3D.
Usage: python app/WP81/test_420o.py path/to/ARM.appx path/to/Megler.map
Requires pefile and Unicorn. Field offsets are for the phone clang-cl build.
"""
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
stop, codec, video, stack = 0x10000000, 0x10001000, 0x10002000, 0x1003f000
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

def interface(index, methods):
    obj = stop + 0x3000 + index*0x400
    words(obj, obj+4)
    for slot, fn in {1: ignore, 2: ignore, **methods}.items():
        words(obj+4+4*slot, hook(obj+0x200+4*slot, fn))
    return obj

def ignore(*args):
    pass

def allocate(size, *_):
    global heap
    result = heap
    heap += (size+15) & ~15
    assert heap < stack - 16384
    return result

hook(symbol("??2@YAPAXI@Z"), allocate)
for name in ("??3@YAXPAXI@Z", "??3@YAXPAX@Z", "?shared@GfxHost", "?lockDevice@GfxHost",
             "?unlockDevice@GfxHost", "?fail@Codec@", "?videoFailed@"):
    hook(symbol(name), ignore)

def guid(fmt):
    return bytes(cpu.mem_read(symbols["MFVideoFormat_" + fmt], 16))

def get_type(obj, stream, index, dst):
    global offered
    if index >= len(formats):
        return 0xc00d36b9
    offered = formats[index]
    return words(dst, media)

def get_guid(obj, key, dst, _):
    assert key == symbols["MF_MT_SUBTYPE"]
    cpu.mem_write(dst, guid(offered))

def set_type(obj, stream, src, flags):
    assert src == media and flags == 0
    selected.append(offered)

def check_format(obj, fmt, dst, _):
    checked.append(fmt)
    return words(dst, support.get(fmt, 0))

media = interface(0, {
    7: lambda *_: 0x80004005,  # optional metadata
    8: lambda obj, key, dst, _: words(dst, 360, 480),
    10: get_guid,
    15: lambda *_: 0x80004005,
})
mft = interface(1, {
    7: lambda obj, stream, dst, _: words(dst, sample_flags, 0, 0),
    14: get_type, 16: set_type,
})
processor = interface(2, {})
enumerator = interface(3, {8: check_format})
device = interface(4, {
    4: lambda obj, enum, i, dst: words(dst, processor),
    10: lambda obj, desc, dst, _: words(dst, enumerator),
})
context = interface(5, {i: ignore for i in (13, 15, 27, 28, 30, 31, 37)})

def choose(types, gpu=True, samples=0x100, supported=True):
    global formats, checked, selected, heap, sample_flags, support
    heap = stop + 0x10000
    formats, checked, selected, sample_flags = types, [], [], samples
    support = {106: int(supported), 87: 2}  # 420_OPAQUE input, BGRA output
    cpu.mem_write(codec, bytes(1024))
    words(codec, 1, 0, mft)  # H.264
    words(codec+104, int(gpu), video if gpu else 0)
    words(video+40, device, context, 0, 0x9300)
    cpu.reg_write(UC_ARM_REG_SP, stack)
    cpu.reg_write(UC_ARM_REG_LR, stop | 1)
    cpu.reg_write(UC_ARM_REG_R0, codec)
    cpu.emu_start(symbol("?chooseVideoOutput@Codec@") | 1, stop, count=50000)
    assert cpu.reg_read(UC_ARM_REG_PC) == stop and cpu.reg_read(UC_ARM_REG_SP) == stack
    return bool(cpu.reg_read(UC_ARM_REG_R0))

assert guid("420O")[:4] == b"420O"
assert choose(["420O"]) and selected == ["420O"] and checked == [106, 87]
assert cpu.mem_read(codec+87, 1) == b"\x01"
assert struct.unpack("<4I", cpu.mem_read(codec+184, 16)) == (480, 360, 480, 360)
assert choose(["420O", "NV12"]) and selected == ["NV12"] and not checked
assert choose(["P010"]) and selected == ["P010"] and not checked
assert not choose(["420O"], samples=0) and not checked
assert not choose(["420O"], supported=False) and checked == [106, 87]
assert not choose(["420O"], gpu=False) and not selected
print("Packaged H.264 output negotiation, DXVA formats and rejection paths passed")
