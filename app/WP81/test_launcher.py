"""Exercise native launcher scheduling and COM boundaries in the ARM APPX.

Run with the same APPX and map arguments as test_start_runtime.py.
The optional Windows.WinMD argument is from the target WP8.1 phone.
"""
from pathlib import Path
import struct
import sys
import xml.etree.ElementTree as ET

from arm_host import cpu, hook, image, stack, stop, symbol, words
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_SP, UC_ARM_REG_S0, UC_ARM_REG_S1


def call(prefix, *args):
    for i, arg in enumerate(args):
        cpu.reg_write(UC_ARM_REG_R0 + i, arg)
    cpu.reg_write(UC_ARM_REG_SP, stack)
    cpu.reg_write(UC_ARM_REG_LR, stop | 1)
    cpu.emu_start(symbol(prefix) | 1, stop, count=10000)
    assert cpu.reg_read(UC_ARM_REG_PC) == stop and cpu.reg_read(UC_ARM_REG_SP) == stack
    return cpu.reg_read(UC_ARM_REG_R0)


def read(address):
    return struct.unpack('<I', cpu.mem_read(address, 4))[0]


pages = {
    'Library': 'Apps Demos Empty Add Settings Notice Options Title Subtitle Icon Initial Badge',
    'Options': 'Title Subtitle Open Safe Pin Cache Data Remove Notice Back',
    'Settings': 'Resolver Logging Adaptive Native Limit Notice Back',
    'Prompt': 'Heading Progress Summary Package Detail Warning Review Previous Next Accept Cancel',
}
controls = set()
properties = set()
for page, names in pages.items():
    markup = Path(__file__).with_name('xaml').joinpath(page + '.xaml').read_text(encoding='utf-8')
    assert markup.encode('utf-16-le') in image, page
    elements = list(ET.fromstring(markup).iter())
    found = [e.attrib['{http://schemas.microsoft.com/winfx/2006/xaml}Name'] for e in elements
             if '{http://schemas.microsoft.com/winfx/2006/xaml}Name' in e.attrib]
    assert len(found) == len(set(found)) and set(found) == set(names.split()), (page, found)
    for element in elements:
        name = element.tag.split('}')[-1]
        if '.' in name:
            properties.add(tuple(name.split('.', 1)))
        else:
            controls.add(name)
            properties.update((name, a) for a in element.attrib if not a.startswith('{') and '.' not in a)
print('Four embedded XAML views and named controls passed')

if len(sys.argv) > 3:
    import dnfile
    metadata = dnfile.dnPE(sys.argv[3]).net.mdtables
    types = {str(row.TypeName): row for row in metadata.TypeDef
             if str(row.TypeNamespace).startswith('Windows.UI.Xaml')}
    required = controls | {'IDispatcherTimerFactory', 'ISwapChainPanelFactory', 'IApplicationFactory',
                           'IApplicationOverrides', 'IListViewBase2', 'IContentControl2', 'IXamlReaderStatics'}
    assert required <= types.keys(), sorted(required - types.keys())
    members = {str(row.Parent.row.TypeName): {str(prop.row.Name) for prop in row.PropertyList}
               for row in metadata.PropertyMap if str(row.Parent.row.TypeNamespace).startswith('Windows.UI.Xaml')}
    for name, prop in properties:
        owner = name
        while owner in types and prop not in members.get(owner, set()):
            base = types[owner].Extends.row
            owner = str(base.TypeName) if base else None
        assert owner in types, (name, prop)
    symbols = {str(field.row.Name) for field in types['Symbol'].FieldList}
    assert {'Add', 'Setting'} <= symbols
    print('Launcher controls, properties, app bar icons and factories found in phone metadata')

# WRL may be queried before the composable XAML Application has an inner
# object. An unknown interface must fail without dereferencing it.
view, iid, out = stop + 0x1000, stop + 0x2000, stop + 0x2100
words(iid, 17, 19, 23, 29)
words(out, 123)
assert call('?QueryInterface@View@phone@@UAA', view, iid, out) == 0x80004002
assert read(out) == 0

# WP8.1 ARM View.timer and IDispatcherTimer slots. Repeated requests for
# the current cadence must not restart it and starve keyboard/watchdog work.
timer, methods = stop + 0x3000, stop + 0x3100
events = []
words(view + 0x3c, timer)
words(timer, methods)
words(methods + 7*4, hook(stop+0x4000, lambda obj, unused, lo, hi: events.append(lo | hi << 32)))
words(methods + 11*4, hook(stop+0x4100, lambda *_: events.append('start')),
      hook(stop+0x4200, lambda *_: events.append('stop')))
for interval in (0, 25, 25, 0, 0, 3500, 1, 1, 0):
    call('?schedule@View@phone', view, interval)
assert events == [250000, 'start', 'stop', 35000000, 'start', 'stop', 10000, 'start', 'stop'], events
print('ARM XAML factory probe, timer cadence, idle stop and restart passed')

# Simulate a backlog of complete pictures before the dispatcher catches up.
# RunAsync must follow the producer unlock and enqueue one wake per burst.
events.clear()
queue, callback, table = stop+0x5000, stop+0x5100, stop+0x5200
words(symbol('?dispatcher@phone'), queue)
words(symbol('?wake@phone'), callback)
words(queue, table)
words(callback, table)
noop = hook(stop+0x5400, lambda *_: 1)
words(table+4, noop, noop)
words(symbol('__imp_ReleaseSRWLockExclusive'), hook(stop+0x5500, lambda *_: events.append('unlock')))


def dispatch(obj, priority, handler, result):
    assert (obj, priority, handler) == (queue, 0, callback)
    assert events[-1] == 'unlock'
    events.append('post')
    return words(result, 0)


words(table+8*4, hook(stop+0x5600, dispatch))
for _ in range(2):
    words(symbol('?ready@phone'), 0)
    for i in range(40):
        call('?pictureReady@phone', 0)
        call('?unlockProducer@phone')
        assert read(symbol('?ready@phone')) == 1
assert events == (['unlock', 'post'] + ['unlock'] * 39) * 2
print('ARM producer posted two callbacks for two bursts of 40 frames, both outside the lock')

# XAML measures the host in logical units while Android renders pixels.
# Exercise the real ARM scale calculation for native, limited and resumed views.
output, chain, vtable = stop + 0x6000, stop + 0x6100, stop + 0x6200
words(output + 4, chain)
words(chain, vtable)
matrices = []


def transform(obj, address, *_):
    assert obj == chain
    matrices.append(struct.unpack('<6f', cpu.mem_read(address, 24)))


words(vtable, hook(stop+0x6400, lambda obj, iid, result, unused: words(result, chain)), noop, noop)
words(vtable+34*4, hook(stop+0x6500, transform))
for width, height in [(480, 800), (480, 853), (768, 1280), (1080, 1920)]:
    words(output+0x4c, width, height)
    for w, h in [(360, 600), (360, 640), (384, 640), (0, 0)]:
        for reg, value in [(UC_ARM_REG_S0, w), (UC_ARM_REG_S1, h)]:
            cpu.reg_write(reg, struct.unpack('<I', struct.pack('<f', value))[0])
        count = len(matrices)
        result = call('?sizePanel@Output@phone', output)
        if not w:
            assert result == 1 and len(matrices) == count
            continue
        assert result == 0 and len(matrices) == count + 1
        sx, xy, yx, sy, x, y = matrices[-1]
        assert (xy, yx, x, y) == (0, 0, 0, 0)
        assert abs(sx * width - w) < .001 and abs(sy * height - h) < .001
print('ARM XAML panel bounds, limited and native buffer scales and zero-size transition passed')
