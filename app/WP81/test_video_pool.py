"""Exercise the packaged ARM texture pool against a mock D3D11 device.
Run with the unsigned APPX and its matching linker map, as for test_420o.py.
"""
import struct
from arm_host import cpu, symbol, words, hook, stop, stack
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC

pool, video, device = stop + 0x1000, stop + 0x2000, stop + 0x3000
texture_table, slots = stop + 0x4000, stop + 0x5000
total = symbol('?gPictureBytes@')
sizes = {}
fail_creation = False


def read(addr, n=1):
    return struct.unpack('<%dI' % n, cpu.mem_read(addr, 4*n))


def call(method, *args):
    for i, value in enumerate(args[:4]):
        cpu.reg_write(UC_ARM_REG_R0+i, value)
    words(stack, *args[4:])
    cpu.reg_write(UC_ARM_REG_SP, stack)
    cpu.reg_write(UC_ARM_REG_LR, stop | 1)
    entry = '?readLocked@Picture@' if method == 'readLocked' else '?' + method + '@GpuPool@'
    cpu.emu_start(symbol(entry) | 1, stop, count=50000)
    assert cpu.reg_read(UC_ARM_REG_PC) == stop and cpu.reg_read(UC_ARM_REG_SP) == stack
    return cpu.reg_read(UC_ARM_REG_R0)


def create(obj, desc, data, out):
    assert obj == device and not data
    if fail_creation:
        return 0x8007000e
    tex = stop + 0x6000 + len(sizes)*16
    sizes[tex] = read(desc, 2)
    words(tex, texture_table)
    return words(out, tex)


def ignore(*args):
    return 0


# Single-threaded test. Reserve capacity for two idle slots in the pool's
# vector. The ARM compiler uses 24-byte slots and a 48-byte mutex.
for name in ('?lock@_Mutex_base@', '_Mtx_unlock', '__security_check_cookie'):
    hook(symbol(name), ignore)
words(pool+60, slots, slots, slots+48)
words(video+4, 1)
words(video+32, device)
words(device, device+4)
words(device+4+5*4, hook(stop+0x7000, create))
words(texture_table+2*4, hook(stop+0x7100, ignore))
words(texture_table+10*4, hook(stop+0x7200, lambda obj, dst, *_: words(dst, *sizes[obj])))

frame = 854*480*4
for i in range(10):
    slot = slots + 128 + i*24
    call('take', pool, slot, video, 854, 480)
    assert read(slot)[0] and read(total, 2) == ((i+1)*frame, 0)
    assert bool(call('lastSlot', pool)) == (i == 9)
last = read(slot)[0]
extra = slots + 512
call('take', pool, extra, video, 854, 480)
assert read(extra)[0] == 0 and read(extra+16)[0] == 1  # S_FALSE, no device failure
for _ in range(100):
    call('give', pool, slot)
    call('take', pool, slot, video, 854, 480)
    assert read(slot)[0] == last and len(sizes) == 10
    assert read(total, 2) == (10*frame, 0)

# A resize or a replacement device must not reuse a stale texture.
call('give', pool, slot)
words(video+4, 2)
fail_creation = True
call('take', pool, extra, video, 854, 480)
assert not read(extra)[0] and read(total, 2) == (9*frame, 0)
fail_creation = False
call('take', pool, slot, video, 640, 360)
assert read(slot)[0] != last and read(total, 2) == (9*frame+640*360*4, 0)
print('Packaged 480p GPU slot reuse, budget refusal, generation change and allocation rollback passed')

# Two converted pictures use one staging texture. The D3D rows include
# padding which must never be visible in the packed BGRA output.
picture, context = stop + 0x8000, stop + 0x9000
mapped, copied = stop + 0xa000, stop + 0xb000
width, height, pitch = 5, 3, 32
source = read(slot)[0]
words(video, 1)
words(video+36, context)
words(picture, 4, width, height)
words(picture+0x44, pool)
words(picture+0x50, source)
words(picture+0x68, video)
words(context, context+4)
operations = []


def copy_resource(obj, dst, src, _):
    assert src == source and dst != src and sizes[dst] == (width, height)
    operations.append('copy')


def map_stage(obj, tex, sub, mode):
    assert tex != source and sub == 0 and mode == 1
    operations.append('map')
    dest = read(cpu.reg_read(UC_ARM_REG_SP)+4)[0]
    return words(dest, mapped, pitch, 0)


def resize(obj, count, *_):
    assert count == width*height*4
    return words(obj, copied, copied+count, copied+count)


def copy_row(dst, src, count, _):
    assert count == width*4
    cpu.mem_write(dst, bytes(cpu.mem_read(src, count)))
    return dst


hook(symbol('?resize@?$vector@EV?$allocator@E@'), resize)
hook(symbol('memcpy'), copy_row)
words(context+4+47*4, hook(stop+0x7300, copy_resource))
words(context+4+14*4, hook(stop+0x7400, map_stage))
words(context+4+15*4, hook(stop+0x7500, lambda *_: operations.append('unmap')))
created = len(sizes)
for frame_id in (1, 2):
    rows = [bytes([frame_id+y])*(width*4) for y in range(height)]
    cpu.mem_write(mapped, b''.join(row.ljust(pitch, b'\xcc') for row in rows))
    assert call('readLocked', picture)
    assert read(picture+0x70, 4) == (3, width, height, copied)
    assert read(picture+0x84)[0] == width*4
    assert bytes(cpu.mem_read(copied, width*height*4)) == b''.join(rows)
    assert len(sizes) == created + 1
assert operations == ['copy', 'map', 'unmap']*2
print('Packaged BGRA staging texture reuse and padded row copies passed')
