"""Compile the ARM Phone WinRT host with clang-cl and package the app."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = Path('build/wp81')
HOST = Path('app/WP81')


def build(args):
    # Use the same ARM ABI as VS 2022. _WIN32_WINNT prevents the Windows 10
    # headers from silently replacing VirtualAlloc with VirtualAllocFromApp.
    flags = [args.clang, '--driver-mode=cl', '--target=armv7-pc-windows-msvc',
             '/nologo', '/c', '/O1', '/MT', '/Gy', '/Gw', '/utf-8', '/D_ARM_',
             '/DWINAPI_FAMILY=WINAPI_FAMILY_APP', '/D_WIN32_WINNT=0x0603', '/DMG_WP81',
             '/DWIN32', '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/DWIN32_LEAN_AND_MEAN',
             '/D_CRT_SECURE_NO_WARNINGS', '/D_CRT_NONSTDC_NO_WARNINGS', '/DNDEBUG']
    if args.mobile:
        flags.append('/I' + args.mobile)
    for dependency, marker in [('sqlite', 'sqlite3.c'), ('webp', 'src/dec/webp_dec.c')]:
        if not (Path('build') / dependency / marker).exists():
            raise SystemExit(f'Run bash tools/{dependency}-fetch.sh before building.')
        flags += [f'/DMG_HAVE_{dependency.upper()}=1', '/Ibuild/' + dependency]
    sources = sorted(Path('core/src').rglob('*.c')) + sorted(Path('core/third_party/zlib').glob('*.c'))
    # Only decoder DSP units. The Windows Phone ARM ABI includes NEON.
    webp = Path('build/webp/src/dsp')
    sources += [webp / (name + '_neon.c') for name in
                ('alpha_processing', 'dec', 'filters', 'lossless', 'upsampling', 'yuv')]
    sources += [HOST / 'App.cpp', HOST / 'Output.cpp', Path('app/Megler/player/GfxHost.cpp'),
                Path('app/Megler/player/MediaHost.cpp'), Path('app/Megler/player/CodecHost.cpp')]
    avc = Path('build/openh264/codec')
    if not (avc / 'api/wels/codec_api.h').exists():
        raise SystemExit('Run bash tools/openh264-fetch.sh before building.')
    for directory in ('common/src', 'decoder/core/src', 'decoder/plus/src'):
        sources += sorted((avc / directory).glob('*.cpp'))
    objects = OUT / 'arm'
    objects.mkdir(parents=True, exist_ok=True)

    def compile_one(src):
        obj = objects / (src.as_posix().replace('/', '_') + '.obj')
        if src.suffix == '.c':
            mode = ['/TC', '/std:c11', '/Icore/third_party/zlib', '/Icore/third_party/libxaac']
            # Prioritize the interpreter and collector's inner loops. Keep
            # cold services and the rest of the binary optimized for size.
            if src.parent in (webp, Path('core/src/webp')) or src.stem in {
                    'mg_dvm_interp', 'mg_dvm_object', 'mg_dvm_gc', 'mg_dvm_heap', 'mg_java_gfx'}:
                mode.append('/O2')
        else:
            mode = ['/std:c++17', '/D_HAS_EXCEPTIONS=0', '/Icore/include', '/Iapp/Megler']
            mode += ['/I' + str(avc / 'api/wels')]
            if avc in src.parents:
                mode += ['/O2', '/I' + str(avc / 'common/inc'), '/I' + str(avc / 'decoder/core/inc'),
                         '/I' + str(avc / 'decoder/plus/inc'), '/I' + str(avc / 'api')]
        subprocess.run(flags + mode + ['/Fo' + str(obj), str(src)], check=True)
        return f'"{obj}"\n'

    # The return app is a separate process and package, with no Android runtime.
    helper=compile_one(HOST/'Handoff.cpp').strip().strip('"')
    print(f'Compiling {len(sources)} files for Windows Phone 8.1 ARM', flush=True)
    with ThreadPoolExecutor(args.jobs) as pool:
        rsp = OUT / 'link.rsp'
        rsp.write_text(''.join(pool.map(compile_one, sources)), encoding='utf-8')
    ignore = 'kernel32 user32 advapi32 ole32 oleaut32 shell32 gdi32 uuid runtimeobject'
    subprocess.run([args.link,helper,'/out:'+str(OUT/'Handoff.exe'),
                    '/appcontainer','/subsystem:windows,6.03','/machine:arm',
                    '/dynamicbase','/nxcompat','/manifest:no','/opt:ref','/opt:icf',
                    *('/nodefaultlib:'+n+'.lib' for n in ignore.split()),
                    'windowsapp.lib','onecoreuap.lib'],check=True)
    # The SDK umbrella libraries also provide XAudio2Create, from 2.9.
    subprocess.run([args.link, '@' + str(rsp), '/out:' + str(OUT / 'Megler.exe'),
                    '/map:' + str(OUT / 'Megler.map'),
                    '/appcontainer', '/subsystem:windows,6.03', '/machine:arm',
                    '/dynamicbase', '/nxcompat', '/manifest:no', '/opt:ref', '/opt:icf',
                    *('/nodefaultlib:' + n + '.lib' for n in ignore.split()),
                    'xaudio2_8.lib', 'windowsapp.lib', 'onecoreuap.lib', 'd3d11.lib',
                    'mfplat.lib', 'mfreadwrite.lib', 'mfuuid.lib', 'dxguid.lib', 'dxgi.lib', 'd2d1.lib', 'dwrite.lib'], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--clang', default='clang')
    parser.add_argument('--link', default='lld-link')
    parser.add_argument('--mobile', help='Windows Mobile extension SDK WinRT include directory')
    parser.add_argument('-j', '--jobs', type=int, default=4)
    parser.add_argument('--compile-only', action='store_true')
    parser.add_argument('--package-only', action='store_true')
    args = parser.parse_args()
    os.chdir(ROOT)
    if not args.package_only:
        build(args)
    if not args.compile_only:
        subprocess.run([sys.executable, HOST / 'package.py'], check=True)
