"""Exercise the packaged ARM loader, graphics synchronization and game timing."""
import struct
from arm_host import cpu, symbol, symbols, words, hook, stop, stack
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


# An A32 system-call trap may arrive with PC at its second halfword.
# Use a synthetic site and track where the runtime would resume.
fault, regs, flags, site = (stop+i for i in (0x27000, 0x27100, 0x27200, 0x27300))
lookups, resumed = [], []

def lookup(pc, out, *_):
    lookups.append(pc)
    if pc != site:
        return 0
    words(out, resume)
    return 1

def next_handler(pc, reg, out, *_):
    # Stand in for an unrelated TP trap after a failed syscall lookup.
    words(reg, 2)
    words(out, pc+16)
    return 1

hook(symbols['mg_patch_svc_target'], lookup)
hook(symbols['mg_patch_tp_target'], next_handler)
hook(symbols['mg_guest_tp_get'], lambda *_: 0)
hook(symbols['mg_bionic_syscall_raw'], lambda *_: 123)
hook(symbols['trace_syscall'], lambda *_: 0)
hook(symbols['mg_fault_resume_at'], lambda f, pc, *_: resumed.append(pc))
words(fault, 1, 0xc000001d, 0, 0, regs, flags)
for pc, mode, resume, probes, handled in (
    (site+2, 0x10, site+4, [site+2, site], True),
    (site,   0x10, site+4, [site], True),
    (site+2, 0x30, site+4, [site+2], False),
    (site+2, 0x10, site+3, [site+2, site], False),
    (site+8, 0x10, site+4, [site+8], False),
):
    words(flags, mode)
    words(regs, *([0]*7 + [20] + [0]*7 + [pc]))
    lookups.clear()
    resumed.clear()
    assert call('on_fault', fault)
    assert lookups == probes and resumed == [resume if handled else pc+16]
    assert read(regs) == (123 if handled else 0)
print('ARM trap alignment, Thumb exclusion and unrelated fault routing passed')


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
poll_flags = []


def poll(ctx, event, data, size):
    assert event == query + 0x1000 and ctx == context
    poll_flags.append(read(cpu.reg_read(UC_ARM_REG_SP)))
    return status.pop(0) if len(status) > 1 else status[0]


words(symbols['__imp_Sleep'], hook(slot+0x400, lambda *_: 0))
method(context, 29, poll)
method(query, 2, lambda *_: events.append('free'))
previous = query + 0x1000
assert call('mg_phone_fence_submit', device, slot, 0) and not poll_flags
for i in range(2):
    assert call('mg_phone_fence_submit', device, slot, previous) and read(slot) == query
    assert events[-3:] == [('end', query), 'flush', 'release']
assert events.count('create') == 1
assert poll_flags == [1, 1]  # immediate completions never force submission
status = [1, 1, 0]
assert call('mg_phone_fence_submit', device, slot, previous)
assert poll_flags[-3:] == [1, 1, 1]  # the frame submission already flushed both events
for failure in (1, 0x887a0005):  # busy until timeout, device removed
    status[0] = failure
    assert not call('mg_phone_fence_submit', device, slot, previous)
assert events.count('release') == events.count('flush') == 6
call('mg_phone_fence_free', query)
assert events[-1] == 'free'
print('Packaged D3D11 event submission, reuse, completion, timeout and device removal passed')

# Exercise the actual ARM Output::submit with a busy DXGI chain. The
# device lock must be released after every attempt, including failures.
output, chain, guard = (stop+i for i in (0x9000, 0xa000, 0xb000))
submit = next(name for name in symbols if name.startswith('?submit@Output@phone@@'))
words(output+4, chain)
words(output+56, guard, 1, 0)  # ARM32 Output.deviceLock, nonblocking, retries
for obj in chain, guard:
    words(obj, obj+0x100)
method(guard, 4, lambda *_: events.append('enter'))
method(guard, 5, lambda *_: events.append('leave'))


def present(obj, interval, flags, unused):
    assert obj == chain and interval == 1
    events.append(flags)
    return status.pop(0)


method(chain, 8, present)
for attempt in range(1, 501):
    status = [0x887a000a]  # DXGI_ERROR_WAS_STILL_DRAWING
    assert call(submit, output, 0) == (1 if attempt < 500 else 0x800705b4)
    assert events[-3:] == ['enter', 8, 'leave'] and not status
assert read(output+64) == 0
for hr in (0, 0x887a0005):
    status = [hr]
    assert call(submit, output, 0) == hr and events[-3:] == ['enter', 8, 'leave']
status = [0x887a0004, 0]  # present flags unsupported on this device
assert call(submit, output, 0) == 0 and events[-4:] == ['enter', 8, 0, 'leave']
status = [0]
assert call(submit, output, 0) == 0 and events[-3:] == ['enter', 0, 'leave']
print('Packaged nonblocking Present, lock release, stuck-chain timeout and driver fallback passed')

# Mock two direct layers and the shared device lock. The real compositor
# must re-signal after an overlay redraw, flushing just once per picture.
composition, gpu = stop+0xc000, stop+0xd000
words(composition+0x4a0, gpu)  # ARM32 Composition.dev
words(gpu+4, device)
hook(symbol('?shared@GfxHost@'), lambda *_: 0)
hook(symbol('?lockDevice@GfxHost@'), lambda *_: events.append('lock'))
hook(symbol('?unlockDevice@GfxHost@'), lambda *_: events.append('unlock'))
sample = next(name for name in symbols if name.startswith('?fenceSamples@'))
first = composition+0xac  # Layer.sampling, sampled, fenced
second = first+0x84
events.clear()
call(sample, composition)
assert events == []
words(first, 1)
words(second, 1, query+0x800)
for redraw in range(2):
    words(first+8, 0)
    words(second+8, 0)
    call(sample, composition)
    assert read(first+8) == read(second+8) == 1
    assert events[-6:] == ['lock', ('end', query), ('end', query+0x800), 'flush', 'unlock', 'release']
assert events.count('create') == 1
print('Direct layer read completion, retained redraws and one flush per composition passed')

# Android Display reports both intervals as Java longs in nanoseconds.
display = stop + 0xe000
for method, expected in [('Display_app_offset', 1_000_000),
                         ('Display_deadline', 1_000_000_000 // 60 - 5_000_000)]:
    words(display + 24, 0xffffffff, 0xffffffff)
    call(method, display)
    assert read(display + 24) == expected and read(display + 28) == 0
print('ARM Display vsync offset and presentation deadline passed')

# Exercise the API 33 accessors with a timestamp larger than a 32-bit long.
frame = stop + 0x1e000
timestamp, period = 7000000000, 16393443
cpu.mem_write(frame, struct.pack('<qqq', timestamp, period, 1234))
assert call('frame_length', frame) == 1 and not call('frame_preferred', frame)
for name, value in [('frame_time', timestamp), ('frame_id', 1234),
                    ('frame_expected', timestamp + period),
                    ('frame_deadline', timestamp + period - 5000000)]:
    low = call(name, frame, 0)
    assert low + (cpu.reg_read(UC_ARM_REG_R0+1) << 32) == value
assert call('frame_id', frame, 1) == 0xffffffff
assert not call('frame_expected', frame, 1)
print('ARM native choreographer timing, deadlines and indices passed')
