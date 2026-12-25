"""Rebuild the two small Phone overlays from the pinned Megler ARM APPX using smali 2.5.2."""
from hashlib import sha256
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory
from zipfile import ZipFile
import sys


def issuers(src):
    # Each app-created KeyStore has its own manager. Seed only the
    # intermediate cache. All verification methods stay unchanged.
    manager = 'android/security/net/config/NetworkSecurityTrustManager'
    delegate = 'Lcom/android/org/conscrypt/TrustManagerImpl;'
    init = f'    iput-object v2, p0, L{manager};->mDelegate:{delegate}'
    if src.count(init) != 1:
        raise ValueError('Unexpected trust manager constructor')
    src = src.replace(init, init + f'\n    invoke-static {{v2}}, L{manager};->cacheIssuers({delegate})V')
    return src + f'\n.method private static native cacheIssuers({delegate})V\n.end method\n'


def orientation(src):
    # AppRunner.relaunch: the replacement activity inherits the logical
    # activity's requested orientation before it joins the stack. Its
    # onCreate can still change it. A newly launched activity is unaffected.
    at = '    invoke-virtual {v1, v3}, Landroid/app/Activity;->meglerSetRetained(Ljava/lang/Object;)V'
    if src.count(at) != 1 or src.rsplit(at, 1)[0].rsplit('.method ', 1)[1].split('(')[0] != 'static relaunch':
        raise ValueError('Check the AppRunner.relaunch registers')
    return src.replace(at, at + """
    invoke-virtual {p0}, Landroid/app/Activity;->getRequestedOrientation()I
    move-result v2
    invoke-virtual {v1, v2}, Landroid/app/Activity;->setRequestedOrientation(I)V""")


def build(apk, classpath, name, expected, cls, edit):
    data = apk.read('android/framework/' + name)
    if sha256(data).hexdigest() != expected:
        raise ValueError('Check the framework version for ' + name)
    with TemporaryDirectory() as tmp:
        dex = Path(tmp) / 'input.dex'
        dex.write_bytes(data)
        src = Path(tmp) / 'src'
        run(['java', '-cp', classpath, 'org.jf.baksmali.Main', 'd', dex, '--classes',
             f'L{cls};', '-o', src], check=True)
        path = src / (cls + '.smali')
        path.write_text(edit(path.read_text(encoding='utf-8')), encoding='utf-8')
        run(['java', '-cp', classpath, 'org.jf.smali.Main', 'a', src,
             '-o', Path(__file__).with_name('phone-' + edit.__name__ + '.dex')], check=True)


if __name__ == '__main__':
    with ZipFile(sys.argv[1]) as apk:
        build(apk, sys.argv[2], 'megler-framework.dex',
              '3b797e8ea76e19330a4224f0b51068e4e5aa5dfb18e15c1272033e50452f1b6b',
              'android/security/net/config/NetworkSecurityTrustManager', issuers)
        build(apk, sys.argv[2], 'megler-framework-classes2.dex',
              '8741b3233b23b9e26d888bc623dbc4d71b8255ac73eed1dbb53951653d3482e5',
              'megler/AppRunner', orientation)
