"""Check Phone package structure and imports. Signature trust is checked separately."""
import argparse
import base64
from hashlib import sha1, sha256
import io
from pathlib import Path
import struct
from urllib.parse import unquote
import xml.etree.ElementTree as ET
from zipfile import ZipFile, ZIP_STORED
from zlib import adler32

import pefile


def require(ok, why):
    if not ok:
        raise ValueError(why)


def phone_contracts(image):
    """The Phone 8.1 API set namespace is version 4, with 24-byte entries."""
    data = next(s.get_data() for s in image.sections if s.Name.rstrip(b'\0') == b'.apiset')

    def u(offset):
        return struct.unpack_from('<I', data, offset)[0]

    def name(offset):
        return data[u(offset):u(offset) + u(offset + 4)].decode('utf-16-le').lower()

    require(u(0) == 4, 'Expected an NT 6.3 API set schema')
    contracts = {}
    for i in range(16, 16 + 24 * u(12), 24):
        values = u(i + 20)
        for entry in range(values + 8, values + 8 + u(values + 4) * 20, 20):
            if not u(entry + 8):
                contracts[name(i + 4)] = name(entry + 12)
                break
    return contracts


def check_imports(images, directories):
    modules = {p.name.lower(): p for folder in directories for p in folder.iterdir()
               if p.suffix.lower() == '.dll'}
    contracts = phone_contracts(pefile.PE(str(modules['apisetschema.dll']), fast_load=True))
    cache = {}

    def exports(dll):
        if dll not in cache:
            require(dll in images or dll in modules, 'No matching DLL for ' + dll)
            pe = images[dll] if dll in images else pefile.PE(str(modules[dll]), fast_load=True)
            require(pe.FILE_HEADER.Machine == 0x1c4, 'Wrong DLL architecture for ' + dll)
            pe.parse_data_directories([0])
            symbols = pe.DIRECTORY_ENTRY_EXPORT.symbols
            cache[dll] = {s.ordinal for s in symbols} | {s.name for s in symbols if s.name}
        return cache[dll]

    for file, pe in images.items():
        pe.parse_data_directories([1, 13])
        count = 0
        for table in ('DIRECTORY_ENTRY_IMPORT', 'DIRECTORY_ENTRY_DELAY_IMPORT'):
            for lib in getattr(pe, table, []):
                dll = lib.dll.decode().lower()
                host = contracts.get(dll[4:-4], dll) if dll.startswith(('api-', 'ext-')) else dll
                for sym in lib.imports:
                    key = sym.name or sym.ordinal
                    require(key in exports(host), f'{file} needs {dll} ({host}) {key!r}')
                    count += 1
        require(count, 'Missing import table for ' + file)
        print(f'{file} matched {count} imports')


def verify(package, directories):
    with ZipFile(package) as z:
        damaged = z.testzip()
        require(damaged is None, f'ZIP CRC failure in {damaged}')
        types = ET.fromstring(z.read('[Content_Types].xml'))
        overrides = [v.get('PartName') for v in types if v.get('PartName')]
        require(len(overrides) == len(set(overrides)), 'Duplicate content type override')
        if 'AppxSignature.p7x' in z.namelist():
            require('/AppxSignature.p7x' in overrides, 'Missing signature override')
        names = {unquote(n).replace('/', '\\'): n for n in z.namelist()}
        require(len(names) == len(z.namelist()), 'Duplicate URI')
        expected = set(names) - {'AppxBlockMap.xml', '[Content_Types].xml', 'AppxSignature.p7x'}
        count = 0
        for entry in ET.fromstring(z.read('AppxBlockMap.xml')):
            name = entry.attrib['Name']
            expected.remove(name)
            info = z.getinfo(names[name])
            require(info.compress_type == ZIP_STORED and not info.flag_bits & 8, name)
            require(info.file_size == int(entry.attrib['Size']), name)
            z.fp.seek(info.header_offset + 26)
            size = 30 + sum(struct.unpack('<HH', z.fp.read(4)))
            require(size == int(entry.attrib['LfhSize']), name)
            with z.open(info) as src:
                for block in entry:
                    data = src.read(65536)
                    require(data and sha256(data).digest() == base64.b64decode(block.attrib['Hash']), name)
                    count += 1
                require(not src.read(1), name)
        require(not expected, f'Unmapped files {expected}')
        print(f'Validated {count} blocks')
        manifest = ET.fromstring(z.read('AppxManifest.xml'))
        require(manifest.findtext('.//{*}OSMinVersion') == '6.3.1', 'Wrong target OS')
        require(manifest.find('{*}Identity').get('ProcessorArchitecture') == 'arm', 'Wrong target architecture')
        exe = 'Megler.exe'
        require(manifest.find('{*}Identity').get('Name') == 'Megler.Phone81', 'Wrong identity')
        require(any(e.get('Name') == 'picturesLibrary' for e in manifest.findall('.//{*}Capability')),
                'Missing Pictures library capability')
        require(any(e.get('Name') == 'microphone' for e in manifest.findall('.//{*}DeviceCapability')),
                'Missing microphone capability')
        apps = manifest.findall('.//{*}Application')
        require(len(apps) == 1 and apps[0].get('Executable') == exe, 'Expected a single Megler host')
        require(manifest.find('.//{*}Protocol') is None, 'Unexpected protocol registration')
        for element in manifest.iter():
            for key, value in element.attrib.items():
                if key.endswith('Logo') or key == 'Image':
                    require(value in names, 'Missing asset ' + value)
        require(manifest.findtext('.//{*}Logo') in names, 'Missing store logo')
        extensions = {e.text for e in manifest.findall('.//{*}FileType')}
        require({'.apk', '.apks', '.xapk', '.apkm'} <= extensions, 'Missing Android file associations')
        framework = b''.join(z.read(n) for n in names.values()
                             if n.startswith('android/framework/megler-framework') and n.endswith('.dex'))
        for symbol in (b'Lmegler/Installs;', b'Lmegler/PhoneApps;', b'installApk', b'appsList',
                       b'Landroid/content/pm/PackageInstaller;'):
            require(symbol in framework, f'Missing package installer support {symbol!r}')
        for folder in ('lib', 'framework', 'fonts', 'usr', 'etc'):
            require(any(n.startswith('android/' + folder + '/') for n in names.values()), folder)
        for rel in ('lib/libjavacore.so', 'lib/libopenjdk.so', 'framework/megler-framework.dex',
                    'framework/core-oj.dex', 'framework/framework-res.apk'):
            require(z.getinfo('android/' + rel).file_size > 0, rel)
        overlays = {
            'ui': 'c0b7fbb1302671187bff08749be5c9c57b25e836f2aef077e64dda6433bc913a',
            'egl': 'bf83e4c96d456414e7e4f31d9ab1e81aaffd693002606a4c6b49ea28341eca75',
            'motion': '373eac3201703b1705f183f66176420d541d71c665d9a2f2764e1e4e5476b003',
            'reader': '87f5d03c68e6f0ef07a2bf52a80bc618462529669f1209e9445f403679f14fb0',
            'orientation': 'add2cd82d4c2ae0098b1a00cdd28cb2dd876a7512fd2034dfb8643a1ca35af0b',
        }
        for name, digest in overlays.items():
            file = f'phone-{name}.dex'
            require(sha256(z.read('android/framework/' + file)).hexdigest() == digest, f'Unexpected {name} overlay')
            require(file.encode() in z.read(exe), f'{name} overlay is not loaded')
        # Extra chain links must never become anchors, even in test builds.
        roots = sorted(n for n in z.namelist() if n.startswith('android/etc/security/cacerts/'))
        require(sha256(b''.join(n.encode() + z.read(n) for n in roots)).hexdigest() ==
                'f467892253fa93bd38aa305ee710e998ce615d37855827de26e55a90f9a981a8', 'System trust store changed')
        require(sha256(z.read('android/etc/security/intermediates.pem')).hexdigest() ==
                '371128486d6109b969ae49de3ee25cc6326f5dc5d5218e80fb82ff0862dbbfe5', 'Unexpected issuer bundle')
        require(sha256(z.read('android/framework/phone-issuers.dex')).hexdigest() ==
                '641a6ca1bf3b0b5192ededd0ef1d418758bcd3f7b09863e3171f54fc2c18825c', 'Unexpected Usagi overlay')
        print('Verified Usagi intermediate cache and unchanged Android trust anchors')
        dex = z.read('android/framework/megler-framework.dex')
        require(dex[12:32] == sha1(dex[32:]).digest() and
                struct.unpack_from('<I', dex, 8)[0] == adler32(dex[12:]), 'ViewConfiguration DEX checksum')
        require(dex[0x3bd764:0x3bd768] == bytes.fromhex('15 01 00 00'), 'ScrollView overfling must be zero')
        require(dex[0x2583fe:0x258402] == bytes.fromhex('3a 00 06 00'), 'Paint must accept zero text size')
        text = z.read('android/framework/megler-stubs.txt')
        index = z.read('android/framework/megler-stubs.hash')
        magic, length, count = struct.unpack_from('<4sII', index)
        require(magic == b'MGSH' and length == len(text) and count == len(text.splitlines()) and
                len(index) == 12 + 8 * count, 'Invalid framework stub index')
        hashes = struct.unpack_from(f'<{count}Q', index, 12)
        require(list(hashes) == sorted(hashes), 'Unsorted framework stub index')
        dex = z.read('android/framework/megler-framework-classes2.dex')
        require(dex[12:32] == sha1(dex[32:]).digest() and
                struct.unpack_from('<I', dex, 8)[0] == adler32(dex[12:]), 'Framework DEX checksum')
        require(dex[0xc6e8c:0xc6e92] == bytes.fromhex('71 10 7f 27 02 00'),
                'InputMethods.focusChanged must call show(View)')
        require(dex[0x11b9f8:0x11b9fc] == bytes.fromhex('38 00 19 00') and
                dex[0x11ba1e:0x11ba2c] == bytes.fromhex('38 00 06 00 6e 20 15 32 01 00 00 00 0e 00'),
                'First layout must adopt an already focused view in the active window')
        with ZipFile(io.BytesIO(z.read('megler-demo.apk'))) as demo:
            lib = demo.read('lib/armeabi-v7a/libmegler-demo.so')
            require(lib.startswith(b'\x7fELF\x01') and lib[18:20] == b'\x28\0', 'Wrong demo ABI')
        with ZipFile(io.BytesIO(z.read('hello.apk'))) as hello:
            require(hello.read('classes.dex').startswith(b'dex\n'), 'Missing Hello DEX')
        provider = z.read('android/app/webview/webview.apk')
        require(sha256(provider).hexdigest() == '19a2cdf16d451ee1a3dea8e5d5b369dc85e7bbc616701d6a41a51e851cfd37c4',
                'Expected Android System WebView 128.0.6613.88 for ARM')
        with ZipFile(io.BytesIO(provider)) as apk:
            require(apk.testzip() is None, 'WebView APK CRC error')
            require(apk.read('classes.dex').startswith(b'dex\n'), 'Missing WebView DEX')
            with apk.open('lib/armeabi-v7a/libwebviewchromium.so') as lib:
                header = lib.read(20)
                require(header.startswith(b'\x7fELF\x01\x01') and header[18:20] == b'\x28\0', 'Wrong WebView ABI')
        with ZipFile(io.BytesIO(z.read('webview-test.apk'))) as demo:
            require(b'Landroid/webkit/WebView;' in demo.read('classes.dex'), 'Missing WebView client')
        print('Verified ARM System WebView 128 and its test client')
        images = {}
        for name in ('Megler.exe', 'libEGL.dll', 'libGLESv2.dll'):
            pe = pefile.PE(data=z.read(name), fast_load=True)
            opt = pe.OPTIONAL_HEADER
            require(pe.FILE_HEADER.Machine == 0x1c4, name)
            require((opt.MajorSubsystemVersion, opt.MinorSubsystemVersion) <= (6, 3), name)
            require(opt.DllCharacteristics & 0x1000, 'Missing AppContainer bit in ' + name)
            images[name.lower()] = pe
        if directories:
            check_imports(images, directories)
        print('Package checks passed. Verify the signature separately.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('package', type=Path)
    parser.add_argument('dll_directories', nargs='*', type=Path, help='System32 and unpacked ARM Phone VCLibs')
    args = parser.parse_args()
    verify(args.package, args.dll_directories)
