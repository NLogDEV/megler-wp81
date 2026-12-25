"""Run the Phone framework's ScrollView in the offline ARM test runner."""
import argparse
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile

parser = argparse.ArgumentParser(description=__doc__)
for arg in ('runner', 'android', 'hello'):
    parser.add_argument(arg, type=Path)
parser.add_argument('smali')
args = parser.parse_args()

with TemporaryDirectory() as folder:
    tmp = Path(folder)
    dex = tmp / 'classes.dex'
    root = Path(__file__).resolve().parent
    subprocess.run(['java', '-cp', args.smali, 'org.jf.smali.Main', 'a',
                    root / 'MainActivity.smali', root.parent / 'reader/probe/App.smali',
                    '-o', dex], check=True)
    apk = tmp / 'scroll.apk'
    with ZipFile(args.hello) as hello, ZipFile(apk, 'w') as guest:
        for name in hello.namelist():
            if name != 'classes.dex' and not name.startswith('META-INF/'):
                guest.writestr(name, hello.read(name))
        guest.write(dex, 'classes.dex')
    result = subprocess.run([args.runner.resolve(), '--java', 'app', apk, tmp / 'data',
                             args.android.resolve(), '-', 'verbose', '480x800@213', 'wait:1200'],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                            errors='replace', timeout=90)
    samples = [int(x) for x in re.findall(r'EdgeProbe: (-?\d+)', result.stdout)]
    if len(samples) != 12:
        raise SystemExit(result.stdout + '\nMissing edge samples')
    result.check_returncode()
    print('ScrollView offsets at top and bottom:', samples[:6], samples[6:])
    assert samples == [0]*6 + [800]*6
