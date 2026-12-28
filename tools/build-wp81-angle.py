"""Build the Phone 8.1 ANGLE revision from the WindowsStore 2.1.1 package."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import subprocess
import xml.etree.ElementTree as ET

REV = '247eff5b0053df7befabd4ed22b2c3586782317e'
SHA256 = 'eb56bce61f3fb7c698d3c5559be7f303d8e10ea96c63ecd588703fc9fe5e8042'
ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/wp81/angle'
SOURCE = OUT / 'source'
PATCH = ROOT / 'angle/wp81.patch'


def prepare():
    archive = OUT / 'source.tgz'
    SOURCE.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        tmp = archive.with_suffix('.download')
        subprocess.run(['curl', '-fLsS', '--retry', '3', '-o', tmp,
                        'https://codeload.github.com/microsoft/angle/tar.gz/' + REV], check=True)
        if hashlib.sha256(tmp.read_bytes()).hexdigest() != SHA256:
            raise ValueError('Wrong ANGLE download hash')
        tmp.replace(archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
        raise ValueError('Wrong ANGLE source hash')
    subprocess.run(['tar', '-xzf', archive, '--strip-components=1', '-C', SOURCE], check=True)
    subprocess.run(['patch', '-p1', '-i', PATCH], cwd=SOURCE, check=True)
    (OUT / 'id').mkdir(exist_ok=True)
    (OUT / 'id/commit.h').write_text(f'#define ANGLE_COMMIT_HASH "{REV[:12]}"\n'
                                    '#define ANGLE_COMMIT_HASH_SIZE 12\n'
                                    '#define ANGLE_COMMIT_DATE "WP81"\n')


def sources():
    projects = Path('winrt/8.1/windowsphone/src')
    for name in ('angle_common', 'preprocessor', 'translator_lib', 'translator_static',
                 'libANGLE', 'libGLESv2', 'libEGL'):
        project = ET.parse(projects / (name + '.vcxproj'))
        for item in project.findall('.//{*}ClCompile[@Include]'):
            path = (projects / item.get('Include').replace('\\', '/')).resolve()
            yield name, path.relative_to(SOURCE)


def compile_one(item):
    name, path = item
    obj = OUT / (path.as_posix().replace('/', '_') + '.obj')
    flags = [args.clang, '--driver-mode=cl', '--target=armv7-pc-windows-msvc', '/nologo',
             '/c', '/O2', '/MT', '/Gy', '/Gw', '/std:c++14', '/D_ARM_', '/DNDEBUG',
             '/DWINAPI_FAMILY=WINAPI_FAMILY_APP', '/D_WIN32_WINNT=0x0603', '/DWIN32',
             '/D_CRT_SECURE_NO_WARNINGS', '/D_HAS_EXCEPTIONS=0', '/DNOMINMAX',
             '/DANGLE_TRANSLATOR_STATIC', '/DANGLE_ENABLE_HLSL', '/DANGLE_ENABLE_D3D11',
             '/DGL_APICALL=', '/DGL_GLEXT_PROTOTYPES=', '/DEGLAPI=',
             '/Isrc', '/Iinclude', '/Isrc/third_party/khronos', '/I' + str(OUT)]
    if name.startswith('lib'):
        flags.append('/D' + name.upper() + '_IMPLEMENTATION')
    subprocess.run(flags + ['/Fo' + str(obj), str(path)], check=True)
    return obj


def link(name, objects):
    flags = [args.link, '/dll', '/appcontainer', '/subsystem:windows,6.03', '/machine:arm',
             '/dynamicbase', '/nxcompat', '/manifest:no', '/opt:ref', '/opt:icf',
             '/def:src/' + name + '/' + name + '.def', '/out:' + str(OUT / (name + '.dll'))]
    ignore = 'kernel32 user32 advapi32 ole32 oleaut32 shell32 gdi32 uuid runtimeobject'
    flags.extend('/nodefaultlib:' + n + '.lib' for n in ignore.split())
    subprocess.run(flags + objects + ['windowsapp.lib', 'onecoreuap.lib', 'd3d11.lib',
                   'd3dcompiler.lib', 'dxguid.lib', 'dxgi.lib'], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('-j', '--jobs', type=int, default=4)
    parser.add_argument('--clang', default='clang')
    parser.add_argument('--link', default='lld-link')
    parser.add_argument('--force', action='store_true')
    args = parser.parse_args()
    # Reuse a complete DLL pair only for the same recipe, patch and toolchain.
    key = hashlib.sha256(Path(__file__).read_bytes() + PATCH.read_bytes())
    for tool in (args.clang, args.link):
        key.update(subprocess.check_output([tool, '--version']))
    key.update(os.environ.get('INCLUDE', '').encode())
    key.update(os.environ.get('LIB', '').encode())
    stamp = OUT / 'built.sha256'
    outputs = [OUT / 'libGLESv2.dll', OUT / 'libEGL.dll', SOURCE / 'LICENSE']
    if not args.force and stamp.exists() and all(p.exists() for p in outputs):
        if stamp.read_text() == key.hexdigest():
            print('Using cached Phone ANGLE build')
            raise SystemExit(0)
    prepare()
    stamp.write_text('')
    os.chdir(SOURCE)
    files = list(sources())
    print(f'Compiling {len(files)} ANGLE files for Windows Phone ARM', flush=True)
    with ThreadPoolExecutor(args.jobs) as pool:
        objects = list(pool.map(compile_one, files))
    gles = [obj for (name, _), obj in zip(files, objects) if name != 'libEGL']
    egl = [obj for (name, _), obj in zip(files, objects) if name == 'libEGL']
    link('libGLESv2', gles)
    link('libEGL', egl + [OUT / 'libGLESv2.lib'])
    stamp.write_text(key.hexdigest())
