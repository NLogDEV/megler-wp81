"""Exercise native launcher scheduling and COM boundaries in the ARM APPX.

Run with the same APPX and map arguments as test_start_runtime.py.
The optional Windows.WinMD argument is from the target WP8.1 phone.
"""
from pathlib import Path
import struct
import sys
import xml.etree.ElementTree as ET

from arm_host import cpu, hook, image, stack, stop, symbol, symbols, words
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
    'Keyboard': 'Dismiss Editor Secret CopyBuffer',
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
print('Five embedded XAML views and named controls passed')

if len(sys.argv) > 3:
    import dnfile
    metadata = dnfile.dnPE(sys.argv[3]).net.mdtables
    phone_api = {
        'IInputPaneStatics': 'GetForCurrentView',
        'IInputPane': 'add_Showing add_Hiding get_OccludedRect',
        'IStatusBar': 'get_OccludedRect',
        'IApplicationView2': 'get_VisibleBounds',
        'ITextBox': 'Select add_TextChanged put_InputScope',
        'IRichEditBox': 'get_Document',
        'ITextDocument': 'SetText GetRange',
        'ITextRange': 'SetText Copy',
        'IPasswordBox': 'add_PasswordChanged',
        'IKnownFoldersStatics': 'get_PicturesLibrary',
        'IKnownFoldersCameraRollStatics': 'get_CameraRoll',
        'IStorageFolder': 'GetItemAsync',
        'IStorageFolderQueryOperations': 'GetItemsAsync',
        'IStorageItem': 'GetBasicPropertiesAsync',
        'IStorageItemProperties': 'GetThumbnailAsync',
        'IStorageFile': 'OpenAsync',
        'IThumbnailProperties': 'get_Type',
        'IThreadPoolStatics': 'RunAsync',
        'IMediaCapture': 'InitializeAsync StartRecordToStreamAsync',
        'IMediaEncodingProfileStatics2': 'CreateWav',
        'IAudioEncodingPropertiesStatics': 'CreatePcm',
    }
    for row in metadata.TypeDef:
        name = str(row.TypeName)
        if name in phone_api:
            methods = {str(m.row.Name) for m in row.MethodList}
            assert set(phone_api.pop(name).split()) <= methods, name
    assert not phone_api, phone_api
    print('Keyboard, status bar, Pictures and audio capture methods found in phone metadata')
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
    icons = {str(field.row.Name) for field in types['Symbol'].FieldList}
    assert {'Add', 'Setting'} <= icons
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

# A backlog wakes the presenter only on the first complete picture of
# each burst. Removing its event must still allow UI-only presentation.
events.clear()
words(symbol('?frameEvent@phone'), 123)
words(symbol('__imp_SetEvent'), hook(stop+0x5400, lambda h, *_: events.append(h) or 1))
for _ in range(2):
    words(symbol('?ready@phone'), 0)
    for i in range(40):
        call('?pictureReady@phone', 0)
        assert read(symbol('?ready@phone')) == 1
assert events == [123, 123]
assert read(symbol('?produced@phone')) == 80
words(symbol('?frameEvent@phone'), 0)
words(symbol('?ready@phone'), 0)
call('?pictureReady@phone', 0)
assert read(symbol('?ready@phone')) == 1 and events == [123, 123]
print('ARM producer signaled once per burst of 40 frames and accepted UI fallback')

# XAML measures the host in logical units while Android renders pixels.
# Exercise the real ARM scale calculation for native, limited and resumed views.
output, chain, vtable = stop + 0x6000, stop + 0x6100, stop + 0x6200
words(output + 4, chain)
words(chain, vtable)
matrices = []


def transform(obj, address, *_):
    assert obj == chain
    matrices.append(struct.unpack('<6f', cpu.mem_read(address, 24)))


noop = hook(stop+0x6300, lambda *_: 1)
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

# Drive one iteration of the packaged worker at a time. The fake driver
# delays its slot, rejects a busy flip and loses the device on demand.
worker, context, guard, texture, back = (stop+i for i in (0x7000, 0x8000, 0x9000, 0xa000, 0xb000))
step = '?step@FramePresenter@phone'
ready = symbol('?ready@phone')
words(worker, output, 123, 456, 0, 1)  # output, wake, thread, gate, enabled
words(worker+120, 1)  # assigned
words(output+32, back, context)
words(output+56, guard, 1, 0)
words(output+96, 777)  # latency handle
words(symbol('?picture@phone'), texture)
words(symbol('?screenW@phone'), 480)
words(symbol('?screenH@phone'), 800)
for obj in (context, guard, texture):
    words(obj, obj+0x100)
words(texture+0x104, noop, noop)
events.clear()
slots, flips = [], []


def wait_slot(h, timeout, alertable, unused):
    assert (h, timeout, alertable) == (777, 20, 0)
    events.append('wait')
    return slots.pop(0)


def copy(ctx, dst, src, unused):
    assert (ctx, dst, src) == (context, back, texture)
    events.append('copy')


def flip(obj, sync, flags, unused):
    assert (obj, sync, flags) == (chain, 1, 8)
    events.append('flip')
    return flips.pop(0)


def mock(name, offset, fn):
    words(symbol('__imp_' + name), hook(stop+offset, fn))


mock('AcquireSRWLockExclusive', 0xc000, lambda *_: events.append('lock'))
mock('ReleaseSRWLockExclusive', 0xc100, lambda *_: events.append('unlock'))
mock('WaitForSingleObjectEx', 0xc200, wait_slot)
mock('CloseHandle', 0xc300, lambda h, *_: events.append(('close', h)) or 1)
mock('QueryPerformanceCounter', 0xc400, lambda dst, *_: words(dst, 1000, 0) or 1)
mock('QueryPerformanceFrequency', 0xc500, lambda dst, *_: words(dst, 1000000, 0) or 1)
words(context+0x100+47*4, hook(stop+0xc600, copy))
words(vtable+8*4, hook(stop+0xc700, flip))
words(guard+0x110, hook(stop+0xc800, lambda *_: events.append('enter')),
      hook(stop+0xc900, lambda *_: events.append('leave')))

# No frame or device lock during the latency wait. Newer frames replace
# the queued picture even during a busy retry, using the same granted slot.
words(symbol('?produced@phone'), 1)
slots[:] = [258, 0]  # WAIT_TIMEOUT then WAIT_OBJECT_0
flips[:] = [0x887a000a, 0]
assert call(step, worker) == 0 and events == ['wait'] and read(ready) == 1
call('?pictureReady@phone', 0)
assert call(step, worker) == 1 and not read(ready)
transfer = ['lock', 'enter', 'copy', 'leave', 'unlock', 'enter', 'flip', 'leave']
assert events == ['wait', 'wait'] + transfer, events
assert read(worker+24) == 0 and read(worker+56) == 1
events.clear()
call('?pictureReady@phone', 0)
assert call(step, worker) == 0xffffffff and events == transfer, events
assert read(worker+24) == 1 and read(worker+40) == 3
assert read(worker+44) == 1 and read(worker+52) == 2
events.clear()
assert call(step, worker) == 0xffffffff and not events

# Defer a UI handoff if the worker still owns the gate. The disabled
# worker must leave the pending picture untouched until resumed.
available = [0, 1]
mock('TryAcquireSRWLockExclusive', 0xca00, lambda *_: available.pop(0))
call('?pictureReady@phone', 0)
assert not call('?park@FramePresenter@phone', worker) and read(worker+120)
assert call(step, worker) == 0xffffffff and not events and read(ready)
assert call('?park@FramePresenter@phone', worker) and not read(worker+120)
call('?resume@FramePresenter@phone', worker, output)
assert events == ['unlock', 123]
events.clear()

# A driver with a stuck latency handle falls back to vsync. A failed
# Present must stop the worker and surface its reason on the UI thread.
slots[:] = [258] * 6
flips[:] = [0x887a0005]
for _ in range(5):
    assert call(step, worker) == 0 and read(ready)
assert call(step, worker) == 0xffffffff
assert events == ['wait']*6 + [('close', 777)] + transfer, events
assert not read(output+96) and not read(worker+16)
assert read(worker+28) == 0x887a0005 and read(worker+24) == 1
# An unsupported flag mid-session must never make the worker block in
# Present. The UI retries that same buffer without waiting for a new one.
words(worker+16, 1)
words(worker+28, 0)
call('?pictureReady@phone', 0)
events.clear()
flips[:] = [0x887a0004]
assert call(step, worker) == 0xffffffff and events == transfer
assert not read(worker+16) and not (read(output+60) & 255) and read(output+64) == 1
words(vtable+8*4, hook(stop+0xcb00, lambda obj, sync, flags, _: events.append((sync, flags))))
assert call('?submit@Output@phone', output, 0) == 0
assert events[-3:] == ['enter', (1, 0), 'leave'] and not read(output+64)
print('ARM slot waits, newest-frame retry, frame accounting, UI handoff and GPU failure passed')

# Recreate a producer running twice as fast as presentation. Inspect the
# real log arguments at the ARM varargs boundary without invoking the CRT.
samples = []


def capture(dst, size, fmt, path):
    if size == 384:
        assert bytes(cpu.mem_read(path, 6)) == b'worker'
        sp = cpu.reg_read(UC_ARM_REG_SP)
        samples.append(struct.unpack('<dddIIII', cpu.mem_read(sp+8, 40)))
    return words(dst, 0)


hook(symbol('snprintf'), capture)
hook(symbol('?logLine@phone'), lambda *_: 0)
words(vtable+8*4, hook(stop+0xcc00, flip))
words(vtable+16*4, hook(stop+0xcd00, lambda *_: 0x887a0004))  # statistics unavailable
words(worker+16, 1)
words(output+60, 1)
words(symbol('?produced@phone'), 0)
cpu.mem_write(worker+40, bytes(80))
mock('QueryPerformanceFrequency', 0xce00, lambda dst, *_: words(dst, 3000000, 0) or 1)
mock('QueryPerformanceCounter', 0xcf00, lambda dst, *_: words(dst, clock, 0) or 1)
clock = 1000
words(worker+72, clock, 0)  # beginning of the first sample window
for burst in (2, 1):
    flips[:] = [0] * (300 // burst)
    for i in range(300):
        call('?pictureReady@phone', 0)
        clock += 50000
        if (i + 1) % burst == 0:
            assert call(step, worker) == 0xffffffff
assert samples == [(5.0, 60.0, 30.0, 150, 0, 150, 0),
                   (5.0, 60.0, 60.0, 300, 0, 0, 0)], samples
print('ARM telemetry distinguished 30 and 60 fps submissions at a simulated 60 fps input')

# A producer that finished drawing into the chain can bypass CopyResource.
# A subsequent ordinary frame must still be copied.
for direct in (True, False):
    events.clear()
    flips[:] = [0]
    call('?pictureReady@phone', 0)
    if direct:
        cpu.mem_write(symbol('?directPending@phone'), b'\x01')
    assert call(step, worker) == 0xffffffff
    assert events == (['lock', 'unlock', 'enter', 'flip', 'leave'] if direct else transfer), events
print('ARM fullscreen handoff skipped the copy and restored normal composition')

# Capture requests should be accepted only while visible. Changing the
# generation immediately invalidates an old sink, even before UI polling.
request = stop + 0x19000
words(request, 0, 0, 0, 0, 0, 0, 0, 0, 0)
answers = [2, 1]  # deny once, grant on another request

def consent(cv, lock, ms, flags):
    assert cv == request+20 and lock == request and 0 < ms <= 60000 and not flags
    assert read(request+28) and not read(request+8)
    words(request+24, answers.pop(0), 0)
    return 1

mock('SleepConditionVariableSRW', 0x1f000, consent)
mock('GetTickCount64', 0x1f100, lambda *_: cpu.reg_write(UC_ARM_REG_R0+1, 0) or 100)
assert not call('?start@CaptureRequest@phone', request, 48000, 1)
words(request + 16, 1)
for rate, channels in [(0, 1), (48000, 0), (44100, 3)]:
    assert not call('?start@CaptureRequest@phone', request, rate, channels)
assert not call('?start@CaptureRequest@phone', request, 44100, 2)
assert read(request+24) == 2 and not read(request+4)
assert not call('?start@CaptureRequest@phone', request, 44100, 2)  # no automatic retry
permission = '?permission@CaptureRequest@phone'
assert call(permission, request, 0) == 2 and answers == [1]
assert call(permission, request, 1) == 1
assert call(permission, request, 1) == 1  # keep the grant for this session
assert call('?start@CaptureRequest@phone', request, 44100, 2)
assert not answers
assert (read(request+4), read(request+8), read(request+12)) == (1, 44100, 2)
call('?stop@CaptureRequest@phone', request)
assert read(request+4) == 2 and not read(request+8)
mock('WakeAllConditionVariable', 0x1f200, lambda *_: 0)
answer = '?answer@CaptureRequest@phone'
words(request+24, 0, 8)
call(answer, request, 7, 1)  # stale UI action
assert read(request+28) == 8 and read(request+24) == 0
call(answer, request, 8, 0)
assert read(request+24) == 2 and not read(request+28)
words(request+28, 9)
call(answer, request, 9, 0)
assert call(permission, request, 1) == 3 and not read(request+28)
print('ARM microphone consent, foreground capture, PCM format and stale actions passed')

# Exercise the packaged filesystem bridge with a fake phone broker.
# Only explicitly shared, normalized paths may reach the library.
path, err, info = stop+0x1a000, stop+0x1b000, stop+0x1c000
seen = []
hook(symbol('mg_alloc'), lambda *_: stop+0x1d000)
hook(symbol('free'), lambda *_: 0)
def query(name, stat, names, entries):
    seen.append((bytes(cpu.mem_read(name, 200)).split(b'\0')[0], stat, names, entries))
    return 0

relative = 'Camera Roll/Năm 2026/ảnh.jpg'.encode()
cpu.mem_write(path, b'megler-link:/0/' + relative + b'\0')
words(symbol('g_foreign_set'), 1)
call('mg_wp81_gallery_set', hook(stop+0x1e000, query))
assert call('mg_path_stat', path, info, err)
assert seen == [(relative, info, 0, 0)], seen
cpu.mem_write(path, b'megler-link:/0\0')
assert call('mg_path_list_stat', path, 123, 0, err)
assert call('mg_path_list', path, 456, 0, err)
assert seen[1:] == [(b'', 0, 0, 123), (b'', 0, 456, 0)]
for bad in (b'../file', b'folder//file', b'album/./file'):
    cpu.mem_write(path, b'megler-link:/0/' + bad + b'\0')
    assert not call('mg_path_stat', path, info, err)
assert len(seen) == 3
for flags in (2, 3, 4, 8, 16, 32):
    words(stack, 0, err)
    words(err, 0)
    assert not call('?open@Gallery@phone', 0, 0, path, flags)
    assert read(err) == 2
words(symbol('g_foreign_set'), 0)
cpu.mem_write(path, b'megler-link:/0/photo.jpg\0')
assert not call('mg_path_stat', path, info, err) and len(seen) == 3
print('ARM Pictures listing, nested Unicode paths, read-only opens and disabled library passed')

# Drive the packaged TextChanged callback with a mock XAML TextBox.
# The ARM Windows C++ ABI keeps up to seven UTF-16 units inline.
keyboard, editor, methods, value = (stop+i for i in (0x22000, 0x22100, 0x22200, 0x22400))
words(keyboard+8, editor)
words(editor, methods)
getter = hook(stop+0x22500, lambda obj, out, *_: words(out, value))
words(methods + 6*4, getter)  # ITextBox.Text and IPasswordBox.Password
words(keyboard+40, 32, 0, 0, 0, 1, 7)  # previous text is the spacer
words(keyboard+64, 0x0101)  # ready, active
typed = []

def encode(cp, flags, src, length):
    assert cp == 65001
    data = cpu.mem_read(src, length*2).decode('utf-16-le').encode()
    buf = read(cpu.reg_read(UC_ARM_REG_SP))
    if buf:
        cpu.mem_write(buf, data)
    return len(data)

mock('WindowsGetStringRawBuffer', 0x22600, lambda v, out, *_: words(out, len(raw)//2) or v)
mock('WindowsDeleteString', 0x22700, lambda *_: 0)
mock('WideCharToMultiByte', 0x22800, encode)
hook(symbol('megler_text_key'), lambda key, *_: typed.append(key))
hook(symbol('megler_text_commit'), lambda p, *_: typed.append(bytes(cpu.mem_read(p, 16)).split(b'\0')[0].decode()))
for content, expected in [
        (' a', ['a']), (' ắ', [1, 'ắ']), (' ắ', []),
        (' ắ😁', ['😁']), (' ắ😃', [1, '😃']), (' ắ', [1]), (' ', [1])]:
    raw = content.encode('utf-16-le')
    cpu.mem_write(value, raw + b'\0\0')
    typed.clear()
    assert not call('?changed@NativeKeyboard@phone', keyboard, 0)
    assert typed == expected, (content, typed)
# Simulate a password control putting its caret before the spacer,
# or selecting it. Neither should delete anything in the guest field.
assigned = []
words(keyboard+12, editor)
words(keyboard+64, 0x010101)  # ready, active, password
words(methods + 7*4, hook(stop+0x22900, lambda obj, s, *_: assigned.append(bytes(cpu.mem_read(s, 4)))))
mock('WindowsCreateStringReference', 0x22a00, lambda src, n, hdr, out: words(out, src))
for content, expected in [('x ', ['x']), ('y', ['y']), (' z', ['z']), ('', [1])]:
    raw = content.encode('utf-16-le')
    cpu.mem_write(value, raw + b'\0\0')
    typed.clear()
    assert not call('?changed@NativeKeyboard@phone', keyboard, 1)
    assert typed == expected and assigned.pop() == b' \0\0\0'
print('ARM native text entry, Vietnamese replacement, emoji deletion and password reset passed')

# Execute the actual phone export with mock WP8.1 XAML and text objects.
# Vtable slots from IRichEditBox, ITextDocument and ITextRange in Windows.WinMD.
box, doc, selection, table, source = [stop+i for i in (0x23000, 0x23200, 0x23400, 0x23600, 0x23800)]
for obj in (box, doc, selection):
    words(obj, table)
exported = []
def set_doc(obj, options, value, _):
    assert obj == doc and options == 0
    exported.append(bytes(cpu.mem_read(value, len(raw))) if value else 'clear')
    return 0

def get_range(obj, start, end, out):
    assert obj == doc and start == 0 and end == selected
    words(out, selection)

def activate(name, dst, *_):
    expected = 'Windows.ApplicationModel.DataTransfer.DataPackage'.encode('utf-16-le') + b'\0\0'
    assert cpu.mem_read(name, len(expected)) == expected
    return words(dst, box)

def factory(name, iid, dst, _):
    expected = 'Windows.ApplicationModel.DataTransfer.Clipboard'.encode('utf-16-le') + b'\0\0'
    assert cpu.mem_read(name, len(expected)) == expected
    if not modern: return 0x80040154
    return words(dst, doc)

mock('WindowsCreateString', 0x24000, lambda src, size, dst, _: words(dst, src))
mock('RoActivateInstance', 0x24100, activate)
mock('RoGetActivationFactory', 0x24800, factory)
words(table, hook(stop+0x24200, lambda obj, iid, out, _: words(out, box)))
words(table+2*4, hook(stop+0x24300, lambda *_: 1))
words(table+18*4, hook(stop+0x24400, lambda obj, out, *_: words(out, doc)))
words(table+23*4, hook(stop+0x24500, get_range))
words(table+31*4, hook(stop+0x24600, set_doc))
words(table+29*4, hook(stop+0x24700, lambda obj, *_: exported.append(obj)))
words(table+16*4, hook(stop+0x24900, lambda obj, s, *_: exported.append(bytes(cpu.mem_read(s, len(raw))))))
words(table+7*4, hook(stop+0x24a00, lambda obj, data, *_: exported.append(data)))
words(table+8*4, hook(stop+0x24b00, lambda *_: exported.append('flush')))
for modern in (False, True):
    for content in ('Chào 🌎', 'a\r\nb'):
        raw = content.encode('utf-16-le')
        selected = len(raw)//2 - content.count('\r\n')
        cpu.mem_write(source, raw + b'\0\0')
        words(source+16, len(raw)//2, 7)
        exported.clear()
        assert not call('?copyToPhone@Keyboard@phone', source, box)
        assert exported == ([raw, box, 'flush'] if modern else [raw, selection, 'clear']), exported
print('ARM Unicode clipboard via WinRT DataPackage and attached Phone 8.1 XAML range passed')

# The splitdex workaround must never override an APK's higher minimum.
hook(symbol('mg_flag'), lambda *_: 0)
hook(symbols['mg_log'], lambda *_: 0)
for package in (b'com.instagram.lite', b'com.facebook.lite', b'com.instagram.android'):
    cpu.mem_write(source, package+b'\0')
    for minimum in (24, 25, 26):
        call('mg_java_compat_decide', source, minimum)
        expected = 25 if package.endswith(b'.lite') and minimum <= 25 else 0
        assert call('mg_java_compat_sdk') == expected
print('ARM Lite startup profiles and APK minimum SDK guards passed')

# Mock folder I/O, the VM's String objects and the clock at the edge of
# Native.listFolder. Only the second path to the same roll may reuse a result.
request, arg, guest, host = [stop+i for i in (0x25000, 0x25100, 0x25200, 0x25400)]
words(request+16, arg)
words(arg, guest)
listings = []
hook(symbols['mg_dvm_string_utf8'], lambda value, *_: value)
hook(symbols['mg_dvm_new_string'], lambda *_: len(listings))
hook(symbols['mg_fs_host_path'], lambda *_: host)
hook(symbols['mg_path_list_stat'], lambda *_: listings.append(1) or 1)
hook(symbols['mg_time_monotonic_ns'], lambda *_: cpu.reg_write(UC_ARM_REG_R0+1, 0) or now)
for name in ('mg_lock_acquire', 'mg_lock_release'):
    hook(symbols[name], lambda *_: 0)

def album(name, linked=True):
    cpu.mem_write(guest, b'/storage/emulated/0/' + name + b'\0')
    cpu.mem_write(host, b'megler-link:/0/Camera Roll\0' if linked else b'local/DCIM/Camera\0')
    call('Native_listFolder', request)
    return read(request+24)

now = 100
camera, pictures = b'DCIM/Camera', b'Pictures/Camera Roll'
assert album(camera) == album(pictures) == 1
assert album(pictures) == 2
assert album(camera, False) == 3 and album(pictures) == 4
assert album(camera) == 5
now += 2000000001
assert album(pictures) == 6
print('ARM Camera Roll aliases share one listing, respecting local folders and expiry')
