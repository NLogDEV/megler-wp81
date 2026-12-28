"""Stage the ARM Dalvik runtime and write an uncompressed Phone APPX."""
from base64 import b64encode
from hashlib import sha1, sha256
from pathlib import Path
from struct import pack_into
from urllib.parse import quote, unquote
from urllib.request import urlretrieve
from xml.etree import ElementTree as ET
from zipfile import ZipFile, ZIP_STORED, ZIP_DEFLATED
from zlib import adler32

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / 'build/wp81'
APP = ROOT / 'app/WP81'
RUNTIME = ('https://github.com/Computershik73/megler-w10m/releases/download/'
           'v0.1.0.957/Megler_0.1.0.957_ARM.appx')
BLOCK = 65536


def fetch(url, digest):
    path = OUT / url.split('/')[-1]
    if not path.exists():
        print('Downloading', path.name, flush=True)
        tmp = path.with_suffix('.download')
        urlretrieve(url, tmp)
        tmp.replace(path)
    h = sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1048576), b''):
            h.update(chunk)
    if h.hexdigest() != digest:
        raise ValueError(f'Unexpected SHA-256 for {path}. Check the download.')
    return ZipFile(path)


def phone_drawing(dex):
    """WP81 ScrollView and HorizontalScrollView stop at the content bounds.
    In ViewConfiguration.getScaledOverflingDistance, use the same zero
    allowance as touch drags. Preserve fling velocity, friction and edge glow.
    """
    at = 0x3bd760
    code = bytes.fromhex('52 20 eb b7 15 01 c0 40 c8 10 15 01 00 3f c6 10 87 00 0f 00')
    if (sha256(dex).hexdigest() != '3b797e8ea76e19330a4224f0b51068e4e5aa5dfb18e15c1272033e50452f1b6b'
            or dex[at:at+len(code)] != code):
        raise ValueError('Review ViewConfiguration.getScaledOverflingDistance for this framework')
    # Paint.setTextSize in the 957 runtime ignores a zero size. Match
    # upstream bd8a5f73 so an app can hide its text without changing layout.
    paint = 0x2583f8
    setter = bytes.fromhex('12 00 2d 00 02 00 3d 00 06 00 12 60 70 30 3e 47 01 02 0e 00')
    if dex[paint:paint+len(setter)] != setter:
        raise ValueError('Review Paint.setTextSize for this framework')
    out = bytearray(dex)
    out[paint+6] = 0x3a  # if-lez -> if-ltz, after cmpl-float
    pack_into('<H', out, at+6, 0)  # const/high16 v1, 0.0f (was 6.0f)
    out[12:32] = sha1(out[32:]).digest()
    pack_into('<I', out, 8, adler32(out[12:]))
    return bytes(out)


def keyboard_on_focus(dex):
    """Phone-only change to the pinned framework's megler.InputMethods.focusChanged.

    In the onCheckIsTextEditor() branch, invoke show(now) instead of start(now).
    show starts the connection and asks the host only if the editor supplied one.
    Both static methods take a single View. The boolean result may be discarded.
    Keep the blur branch and all explicit show/hide calls unchanged.

    A view can request focus in onCreate, before it has a ViewRoot to notify.
    At first layout performLayout already calls mView.findFocus() but discards
    the result. In the focused window, pass a non-null result to setFocused.
    It ignores repeats, and the existing editor check still decides whether
    to ask for the keyboard.
    """
    call = 0xc6e7c + 16
    window, found = 0x11b9f8, 0x11ba1e
    if (sha256(dex).hexdigest() != '8741b3233b23b9e26d888bc623dbc4d71b8255ac73eed1dbb53951653d3482e5'
            or dex[call:call+6] != bytes.fromhex('71 10 81 27 02 00')
            or dex[window:window+4] != bytes.fromhex('38 00 0d 00')
            or dex[found:found+12] != bytes.fromhex('39 00 06 00 54 10 7e 3b 20 00 d7 01')):
        raise ValueError('Review InputMethods.focusChanged and ViewRoot.performLayout for this framework')
    out = bytearray(dex)
    pack_into('<H', out, call + 2, 0x277f)  # invoke-static {v2}, show(View)Z
    pack_into('<H', out, window + 2, 0x19)  # if !mHasFocus, go to return-void
    # if-eqz v0, return; invoke-virtual {v1,v0}, ViewRoot.setFocused(View)V; nop
    out[found:found+12] = bytes.fromhex('38 00 06 00 6e 20 15 32 01 00 00 00')
    out[12:32] = sha1(out[32:]).digest()
    pack_into('<I', out, 8, adler32(out[12:]))
    return bytes(out)


def parts():
    yield 'AppxManifest.xml', (APP / 'AppxManifest.xml').read_bytes()
    for overlay in ('ui', 'egl', 'motion', 'reader', 'orientation', 'issuers'):
        file = f'phone-{overlay}.dex'
        yield 'android/framework/' + file, (APP / file).read_bytes()
    # Chain candidates only. Keep this outside the system root store.
    yield 'android/etc/security/intermediates.pem', (APP / 'intermediates.pem').read_bytes()
    yield 'Megler.exe', (OUT / 'Megler.exe').read_bytes()
    for file in sorted((ROOT / 'app/Megler/Assets').glob('*.png')):
        if file.name != 'SplashScreen.png':
            yield 'Assets/' + file.name, file.read_bytes()
    for file in sorted((APP / "Assets").glob("*.png")):
        yield "Assets/" + file.name, file.read_bytes()
    for label, file in [('Megler', 'LICENSE'), ('Framework', 'core/framework/NOTICE'),
                        ('zlib', 'core/third_party/zlib/README'),
                        ('libxaac', 'core/third_party/libxaac/NOTICE'),
                        ('Apache-2.0', 'core/third_party/libxaac/LICENSE')]:
        yield 'Licenses/' + label + '.txt', (ROOT / file).read_bytes()
    yield 'Licenses/OpenH264.txt', (ROOT / 'build/openh264/LICENSE').read_bytes()
    for file in ['COPYING', 'PATENTS']:
        yield 'Licenses/WebP-' + file + '.txt', (ROOT / 'build/webp' / file).read_bytes()
    for dll in ('libGLESv2.dll', 'libEGL.dll'):
        yield dll, (OUT / 'angle' / dll).read_bytes()
    yield 'Licenses/ANGLE.txt', (OUT / 'angle/source/LICENSE').read_bytes()
    # Only Android data and guest libraries. Do not reuse the Windows 10 host,
    # ART boot image, packages from the Play Store, or system DLLs from a ROM.
    with fetch(RUNTIME, '47355e05f2e57c661bfb3d198004251f1162610f4f4861bd885863cd938292ec') as src:
        # DVM loads the provider from /system. The launcher test is a separate client APK.
        provider = 'android/app/webview/webview.apk'
        yield provider, src.read(provider)
        yield 'webview-test.apk', src.read('demo/webview.apk')
        for name in ('megler-demo.apk', 'hello.apk'):
            yield name, src.read('demo/' + name)
        for name in sorted(src.namelist()):
            if name.startswith(('android/lib/', 'android/usr/', 'android/etc/', 'android/fonts/')) or (
                    name.startswith('android/framework/') and name.count('/') == 2):
                data = src.read(name)
                if name == 'android/framework/megler-framework.dex':
                    data = phone_drawing(data)
                elif name == 'android/framework/megler-framework-classes2.dex':
                    data = keyboard_on_focus(data)
                if name == 'android/framework/megler-stubs.txt':
                    # Omit only the signatures implemented by the UI overlay.
                    from ui.signatures import remaining_stubs
                    data = remaining_stubs(data)
                    # The pinned framework predates the precomputed signature index.
                    from runpy import run_path
                    index = run_path(str(ROOT / 'tools/list-stubs.py'))['stub_index']
                    yield 'android/framework/megler-stubs.hash', index(data)
                yield unquote(name), data


def pack(dest, entries):
    # The block map uses decoded Windows paths. ZIP part names are OPC URIs.
    # Stored blocks have no Size attribute or data descriptor.
    blocks = ET.Element('BlockMap', xmlns='http://schemas.microsoft.com/appx/2010/blockmap',
                        HashMethod='http://www.w3.org/2001/04/xmlenc#sha256')
    types = ET.Element('Types', xmlns='http://schemas.openxmlformats.org/package/2006/content-types')
    mime = {'png': 'image/png', 'xml': 'text/xml', 'txt': 'text/plain',
            'dll': 'application/x-msdownload', 'exe': 'application/x-msdownload'}
    exts = set()
    with ZipFile(dest, 'w', compression=ZIP_STORED, allowZip64=False) as z:
        for name, data in entries:
            uri = quote(name, safe='/')
            z.writestr(uri, data)
            file = ET.SubElement(blocks, 'File', Name=name.replace('/', '\\'), Size=str(len(data)),
                                 LfhSize=str(30 + len(uri)))
            for pos in range(0, len(data), BLOCK):
                digest = sha256(data[pos:pos + BLOCK]).digest()
                ET.SubElement(file, 'Block', Hash=b64encode(digest).decode('ascii'))
            if '.' in name.split('/')[-1]:
                exts.add(name.rsplit('.', 1)[1].lower())
            else:
                ET.SubElement(types, 'Override', PartName='/' + uri, ContentType='application/octet-stream')
        for ext in sorted(exts):
            ET.SubElement(types, 'Default', Extension=ext, ContentType=mime.get(ext, 'application/octet-stream'))
        for part, kind in [('AppxManifest.xml', 'manifest+xml'), ('AppxBlockMap.xml', 'blockmap+xml')]:
            ET.SubElement(types, 'Override', PartName='/' + part, ContentType='application/vnd.ms-appx.' + kind)
        z.writestr('AppxBlockMap.xml', ET.tostring(blocks, 'utf-8', xml_declaration=True))
        # The signer adds the signature override and deflates this part.
        # Match its ZIP method up front so its local header stays consistent.
        z.writestr('[Content_Types].xml', ET.tostring(types, 'utf-8', xml_declaration=True), ZIP_DEFLATED)


if __name__ == '__main__':
    target = OUT / 'Megler_WP81_ARM.appx'
    pack(target.with_suffix('.tmp'), parts())
    target.with_suffix('.tmp').replace(target)
    print('Unsigned package:', target)
