"""Replay RedReader and check the W10 clock backport in Megler.exe.
Pass the ARM APPX and matching linker map. Requires pefile and Unicorn.
"""
from pathlib import Path
import random
import struct
import sys
from zipfile import ZipFile

import pefile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
                               UC_ARM_REG_SP, UC_ARM_REG_PC, UC_ARM_REG_LR,
                               UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC)

with ZipFile(sys.argv[1]) as package:
    pe = pefile.PE(data=package.read('Megler.exe'))
symbols = {}
for line in Path(sys.argv[2]).read_text(errors='replace').splitlines():
    fields = line.split()
    if len(fields) >= 3 and fields[1] in (
            'mg_wp81_translate_fault', 'mg_mem_page_state', 'mg_ticks_ns',
            'tick_ns.state', '__imp_QueryPerformanceFrequency'):
        symbols[fields[1]] = int(fields[2], 16)

u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
base = pe.OPTIONAL_HEADER.ImageBase
image = pe.get_memory_mapped_image()
u.mem_map(base, (len(image) + 4095) & ~4095)
u.mem_write(base, image)
u.reg_write(UC_ARM_REG_C1_C0_2, 0xf00000)
u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
stop, sp, state, flags = 0x10000000, 0x10008000, 0x10001000, 0x10002000
u.mem_map(stop, 0x10000)

def call(name, *args):
    u.reg_write(UC_ARM_REG_SP, sp)
    u.reg_write(UC_ARM_REG_LR, stop | 1)
    for i, arg in enumerate(args):
        u.reg_write(UC_ARM_REG_R0 + i, arg)
    u.emu_start(symbols[name] | 1, stop, count=5000)
    assert u.reg_read(UC_ARM_REG_PC) == stop and u.reg_read(UC_ARM_REG_SP) == sp
    return u.reg_read(UC_ARM_REG_R0)

# Model only the host page query. Execute the real fault translator, including
# the linked C runtime's integer division. The adjacent page is unmapped.
def query(cpu, address, size, data):
    cpu.mem_write(cpu.reg_read(UC_ARM_REG_R1), b'\x01')
    cpu.mem_write(cpu.reg_read(UC_ARM_REG_R2), struct.pack('<I', prot))
    cpu.reg_write(UC_ARM_REG_R0, 1)
    cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))

addr = symbols['mg_mem_page_state'] & ~1
u.hook_add(UC_HOOK_CODE, query, begin=addr, end=addr)
pc = 0x747a9a08
u.mem_map(pc & ~4095, 4096)
u.mem_write(pc, bytes.fromhex('13f239e7 993265e0 072091e5'))
last = (pc | 4095) - 3
u.mem_write(last, bytes.fromhex('13f239e7'))
initial = [0x7806dce1, 0x7806f435, 12, 0xa10, 12, 0x75adeb11, 0x780657a1, 0x7806dce1,
           0x1420, 11, 0x7aa44fff, 0x0cebdcd8, 0x5fa2a9e0, 0x0cebdccc, 0x5faf79f8]
for prot, at, target in [(3, pc, 0), (5, pc, pc+8), (7, pc, pc+8), (5, last, last+4)]:
    expected = initial + [at]
    u.mem_write(state, struct.pack('<16I', *expected))
    u.mem_write(flags, struct.pack('<I', 0x20000010))
    assert call('mg_wp81_translate_fault', at, state, flags, flags+4) == target
    if target:
        expected[9] = 214
        if at == pc:
            expected[5] = 8
    assert u.mem_read(state, 64) == struct.pack('<16I', *expected)
    assert u.mem_read(flags, 4) == struct.pack('<I', 0x20000010)
print('Packaged RedReader division, page boundary and protection checks passed')

def frequency(cpu, address, size, data):
    cpu.mem_write(cpu.reg_read(UC_ARM_REG_R0), struct.pack('<Q', hz))
    cpu.reg_write(UC_ARM_REG_R0, 1)
    cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))

stub = stop + 0x100
u.mem_write(symbols['__imp_QueryPerformanceFrequency'], struct.pack('<I', stub | 1))
u.hook_add(UC_HOOK_CODE, frequency, begin=stub, end=stub)
rng = random.Random(95727)
for hz in (32768, 3579545, 10000000, 19200000, 24000000, 1000000000):
    sample = [0, 1, hz-1, hz, hz+1, 2**32, 2**32+1]
    sample += [rng.randrange(hz * 86400 * 365) for _ in range(200)]
    for first in (1, 0):  # another initializer active, then fresh and cached
        u.mem_write(symbols['tick_ns.state'], struct.pack('<I', first))
        previous = 0
        for ticks in sorted(sample):
            low = call('mg_ticks_ns', ticks & 0xffffffff, ticks >> 32)
            ns = low | (u.reg_read(UC_ARM_REG_R1) << 32)
            assert previous <= ns and ticks*10**9//hz - ns in (0, 1), (ticks, hz, ns)
            previous = ns
print('Packaged Windows clock passed at six counter frequencies')

# Exercise Output::uploadFrame in the actual ARM image. Model the Release
# ARM32 Output layout and trap the D3D11 calls at their COM vtable slots.
from unicorn.arm_const import UC_ARM_REG_R3
for line in Path(sys.argv[2]).read_text(errors='replace').splitlines():
    fields = line.split()
    if len(fields) < 3:
        continue
    name = fields[1]
    if name.startswith('?uploadFrame@Output@phone@@'):
        symbols['upload'] = int(fields[2], 16)
    elif name.startswith('?front@phone@@') and name.endswith('.0'):
        symbols['front'] = int(fields[2], 16)
    elif name in ('__imp_AcquireSRWLockExclusive', '__imp_ReleaseSRWLockExclusive'):
        symbols[name] = int(fields[2], 16)

def words(address, *values):
    u.mem_write(address, struct.pack('<%dI' % len(values), *values))

obj, ctx, table, pixels = (stop + n for n in (0x3000, 0x3100, 0x3200, 0x4000))
teb = 0x12000000
u.mem_map(teb, 0x10000)
u.cpr_write(15, 0, 13, 0, 2, 0, False, teb)
words(teb + 0x2c, teb + 0x100)
words(teb + 0x100, teb + 0x200)
words(symbols['front'], pixels)
words(ctx, table)
words(obj + 0x4c, 1, 128)  # widthPx, heightPx after canvasGeneration and height
noop, copy, update = stop + 0x200, stop + 0x204, stop + 0x208
for address in (noop, copy, update):
    u.mem_write(address, b'\x70\x47')  # bx lr
for op in ('Acquire', 'Release'):
    words(symbols['__imp_' + op + 'SRWLockExclusive'], noop | 1)
words(table + 47*4, copy | 1, update | 1)  # CopyResource, UpdateSubresource
words(table + 4*4, noop | 1, noop | 1)  # device lock Enter, Leave
words(obj + 0x38, ctx)

def transfer(cpu, address, size, data):
    assert cpu.reg_read(UC_ARM_REG_R0) == ctx
    dest = cpu.reg_read(UC_ARM_REG_R1)
    if address == copy:
        src = cpu.reg_read(UC_ARM_REG_R2)
    else:
        assert address == update
        assert cpu.reg_read(UC_ARM_REG_R2) == 0 and cpu.reg_read(UC_ARM_REG_R3) == 0
        src, pitch = struct.unpack('<II', cpu.mem_read(cpu.reg_read(UC_ARM_REG_SP), 8))
        assert pitch == 4
    assert src == pixels
    cpu.mem_write(dest, bytes(cpu.mem_read(src, 512)))

u.hook_add(UC_HOOK_CODE, transfer, begin=copy, end=update)
for buffers in (2, 3):
    expected = bytearray(512)
    for n in range(240):
        dest = stop + 0x5000 + 512*(n % buffers)
        if n % 29 == 0:  # unrelated content left by an overlay
            u.mem_write(dest, b'\xff'*512)
        row = (0, 127, 64)[n % 3]
        expected[4*row:4*row+4] = bytes([n+1])*4
        u.mem_write(pixels, bytes(expected))
        words(obj + 0x20, dest, ctx, 1, 128, n, pixels if n % 2 else 0)
        call('upload', obj)
        assert u.mem_read(dest, 512) == expected, (buffers, n)
print('Packaged GPU and CPU uploads passed with two and three simulated buffers')

# Rebuild only on a device change. A separate display should survive the
# loss and try to rejoin once per new graphics generation.
for line in Path(sys.argv[2]).read_text(errors='replace').splitlines():
    fields = line.split()
    if len(fields) < 3:
        continue
    name = fields[1]
    if name.startswith(('?needsRebuild@Output@phone@@', '?shared@GfxHost@', '?device@GfxHost@', '?deviceGeneration@GfxHost@')):
        symbols[name[1:].split('@')[0]] = int(fields[2], 16)
    elif name in ('mg_lock_acquire', 'mg_lock_release', 'mg_time_monotonic_ns') or (
            name in ('J', 'push_event') and fields[-1].endswith('drivers_mg_java.c.obj')):
        symbols[name] = int(fields[2], 16)

def stub_result(name, result):
    def enter(cpu, address, size, data):
        value = result()
        cpu.reg_write(UC_ARM_REG_R0, value & 0xffffffff)
        cpu.reg_write(UC_ARM_REG_R1, value >> 32)
        cpu.reg_write(UC_ARM_REG_PC, cpu.reg_read(UC_ARM_REG_LR))
    pc = symbols[name] & ~1
    u.hook_add(UC_HOOK_CODE, enter, begin=pc, end=pc)

stub_result('shared', lambda: ctx)
stub_result('device', lambda: active)
stub_result('deviceGeneration', lambda: generation)
words(obj, ctx)
words(obj + 0x44, 7)  # canvasGeneration
for lock, active, generation, expected in [
        (ctx, ctx, 7, False), (ctx, 0, 7, True), (ctx, ctx + 4, 8, True),
        (0, 0, 7, False), (0, ctx, 7, False), (0, ctx + 4, 8, True)]:
    words(obj + 0x38, lock)
    assert call('needsRebuild', obj) == expected
print('Packaged shared device loss, replacement and separate display retry passed')

# Same ARM32 build, Java input queue. Leave the UI stalled while moves
# accumulate. Other pointers, up and cancel must retain their ordering.
stub_result('mg_lock_acquire', lambda: 0)
stub_result('mg_lock_release', lambda: 0)
stub_result('mg_time_monotonic_ns', lambda: tick * 1000000)
java = symbols['J']
events, count = java + 0x41cc, java + 0x59d0
for package, moves in [(b'com.facebook.lite', [1, 99, 100]), (b'other.app', list(range(1, 101)))]:
    u.mem_write(java + 0x198, package + b'\0')
    words(count, 0)
    tick = 0
    call('push_event', 0, 0, 0, 0)
    for tick in range(1, 101):
        call('push_event', 1, 0, tick, tick)
    rest = [(1, 1, 6, 7), (1, 0, 8, 9), (2, 0, 8, 9), (3, 1, 6, 7)]
    for event in rest:
        call('push_event', *event)
    want = [(0, 0, 0, 0)] + [(1, 0, t, t) for t in moves] + rest
    assert int.from_bytes(u.mem_read(count, 4), 'little') == len(want)
    assert list(struct.iter_unpack('<4i', u.mem_read(events, len(want) * 16))) == want
    times = u.mem_read(events + 256 * 16 + 4, (len(moves) + 1) * 8)
    assert [t for t, in struct.iter_unpack('<Q', times)] == [0] + moves
print('Packaged Facebook Lite input queue, timestamps, finger boundaries and ordinary app input passed')
