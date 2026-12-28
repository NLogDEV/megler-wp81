"""Exercise the packaged ARM ELF relocator and D3D11 producer queries."""
import struct
from arm_host import cpu, symbols, words, hook, stop, stack
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC


def read(addr):
    return struct.unpack('<I', cpu.mem_read(addr, 4))[0]


def call(name, *args):
    for i, arg in enumerate(args):
        cpu.reg_write(UC_ARM_REG_R0+i, arg)
    cpu.reg_write(UC_ARM_REG_SP, stack)
    cpu.reg_write(UC_ARM_REG_LR, stop | 1)
    cpu.emu_start(symbols[name] | 1, stop, count=50000)
    assert cpu.reg_read(UC_ARM_REG_PC) == stop and cpu.reg_read(UC_ARM_REG_SP) == stack
    return cpu.reg_read(UC_ARM_REG_R0)


# Count instructions starting at every possible halfword near SIMD
# boundaries, including unaligned buffers, short tails and rejected registers.
for pos in range(0, 68, 2):
    for word, expected in [(0x0f70ee1d, 1), (0xdf70ee1d, 0),
                           (0xee1d0f70, 1), (0xef000000, 2)]:
        buf = bytearray([0x55] * 104)
        struct.pack_into('<I', buf, pos, word)
        addr = stop + 0x8101
        cpu.mem_write(addr, bytes(buf))
        count = expected if not (pos % 4) or (word & 0xffff) == 0xee1d else 0
        assert call('mg_patch_count_tp_reads', addr, len(buf)) == count
        assert call('mg_patch_count_tp_reads', addr, pos + 3) == 0
print('ARM island sizing, SIMD boundaries, alignment and truncated inputs passed')


# ARM32 mg_lib offsets from mg_ld_internal.h. Two ordinary RELs and one
# IRELATIVE. Running the resolver on the first pass would fail this test.
lib, image, table, deferred = (stop+i for i in (0x1000, 0x2000, 0x3000, 0x4000))
words(lib+20, image, 0, 0x1000)
words(lib+108, table, 0, 16, 0)
words(table, 0x10, 23, 0x14, 23, 0x18, 160)
words(image+16, 4, 8, 0x101)
words(deferred, 1)
assert call('relocate', lib, 1, deferred)
assert read(deferred) == 0 and read(image+16) == image+4 and read(image+20) == image+8
words(lib+116, 24)
words(image+16, 4, 8)
calls = []


def resolver(*args):
    calls.append(1)
    return 0x34567891


hook(image+0x100, resolver)
assert call('relocate', lib, 1, deferred)
assert read(deferred) == 1 and read(image+24) == 0x101 and not calls
assert call('relocate', lib, 2, 0)
assert read(image+24) == 0x34567891 and read(image+16) == image+4 and calls == [1]
print('Packaged ARM ELF relative relocations and deferred resolver passed')

# COM method indices from the D3D11 device, immediate context and query.
device, context, query, slot = (stop+i for i in (0x5000, 0x6000, 0x7000, 0x8000))
for obj in device, context, query:
    words(obj, obj+0x100)
events = []
status = [0]
clock = 0


def method(obj, index, fn):
    words(obj + 0x100 + index*4, hook(obj + 0x400 + index*4, fn))


def create(d, desc, dst, unused):
    assert d == device and read(desc) == read(desc+4) == 0
    events.append('create')
    return words(dst, query)


def counter(dst, *_):
    global clock
    clock += 10000000
    words(dst, clock, 0)
    return 1


words(symbols['__imp_QueryPerformanceCounter'], hook(slot+0x200, counter))
words(symbols['__imp_QueryPerformanceFrequency'], hook(slot+0x300, lambda dst, *_: words(dst, 10**9, 0) or 1))
words(symbols['__imp_SwitchToThread'], hook(slot+0x100, lambda *args: 1))
method(device, 24, create)
method(device, 40, lambda d, dst, *_: words(dst, context))
method(context, 2, lambda *_: events.append('release'))
method(context, 28, lambda c, q, *_: events.append(('end', q)))
method(context, 111, lambda *_: events.append('flush'))
method(context, 29, lambda *_: status[0])
method(query, 2, lambda *_: events.append('free'))
for i in range(2):
    assert call('mg_phone_fence_submit', device, slot) and read(slot) == query
    assert events[-3:] == [('end', query), 'flush', 'release']
    assert call('mg_phone_fence_ready', device, query)
assert events.count('create') == 1
for failure in (1, 0x887a0005):  # busy until timeout, device removed
    status[0] = failure
    assert not call('mg_phone_fence_ready', device, query)
assert events.count('release') == 6
call('mg_phone_fence_free', query)
assert events[-1] == 'free'
print('Packaged D3D11 event submission, reuse, completion, timeout and device removal passed')
