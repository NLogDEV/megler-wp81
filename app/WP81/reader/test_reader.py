"""Offline Usagi 1.2 integration test. Uses local APKs without modifying them.

Pass a Megler ARM test runner (or wrapper), the staged Android root, hello.apk,
Usagi 1.2 APK and smali classpath. Requires Pillow. No reader account or server.
"""
import argparse
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from PIL import Image


def build(args, tmp):
    # The Hello manifest and resources provide a minimal Activity. Use the
    # actual Usagi viewer, its coroutine dispatchers and file URI handling.
    dex = tmp / 'classes.dex'
    subprocess.run(['java', '-cp', args.smali, 'org.jf.smali.Main', 'a',
                    str(Path(__file__).with_name('probe')), '-o', str(dex)], check=True)
    apk = tmp / 'viewer.apk'
    with ZipFile(args.hello) as hello, ZipFile(args.usagi) as usagi, ZipFile(apk, 'w') as guest:
        for name in hello.namelist():
            if name != 'classes.dex' and not name.startswith('META-INF/'):
                guest.writestr(name, hello.read(name))
        guest.write(dex, 'classes.dex')
        for i, name in enumerate(('classes.dex', 'classes2.dex', 'classes3.dex'), 2):
            guest.writestr(f'classes{i}.dex', usagi.read(name))
        for name in usagi.namelist():
            if name.startswith('META-INF/services/kotlinx'):
                guest.writestr(name, usagi.read(name))
    return apk


def test(args, tmp):
    apk = build(args, tmp)
    data = tmp / 'data'
    downloads = data / 'sdcard' / 'Download'
    downloads.mkdir(parents=True)
    page = Image.new('RGB', (768, 1536), 'red')
    page.paste((16, 144, 240), (121, 297, 640, 1340))
    page.save(downloads / 'page.webp', lossless=True)
    result = subprocess.run([args.runner.resolve(), '--java', 'app', apk, data, args.android.resolve(),
                             '-', 'verbose', '480x800@213', 'wait:5200'],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                            errors='replace', timeout=90)
    # The test harness itself also succeeds if the viewer never loads.
    output = result.stdout
    for event in ('Preparing', 'PASS onReady', 'PASS onImageLoaded'):
        before, marker, output = output.partition('ReaderProbe: ' + event)
        if not marker:
            raise SystemExit(result.stdout + '\nMissing reader event ' + event)
        print(event)
    result.check_returncode()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('runner', 'android', 'hello', 'usagi'):
        parser.add_argument(arg, type=Path)
    parser.add_argument('smali')
    with TemporaryDirectory() as folder:
        test(parser.parse_args(), Path(folder))
