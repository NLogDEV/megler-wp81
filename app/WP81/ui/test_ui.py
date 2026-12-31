"""Exercise the shipped UI DEX in the offline ARM runner and pinned Android root."""
import argparse
import os
from pathlib import Path
from subprocess import run, PIPE, STDOUT
from tempfile import TemporaryDirectory
from zipfile import ZipFile

parser = argparse.ArgumentParser(description=__doc__)
for arg in ('runner', 'android', 'hello'):
    parser.add_argument(arg, type=Path)
args = parser.parse_args()
here = Path(__file__).resolve().parent
android = args.android.resolve()
if (android / 'framework/phone-ui.dex').read_bytes() != (here.parent / 'phone-ui.dex').read_bytes():
    raise SystemExit('Update the test root with the UI overlay being tested')

with TemporaryDirectory() as folder:
    tmp = Path(folder)
    # Compile-only signatures for APIs missing from older SDK jars.
    (tmp / 'GLSurfaceView.java').write_text("""package android.opengl;
public class GLSurfaceView extends android.view.SurfaceView {
    public GLSurfaceView(android.content.Context c) { super(c); }
    public native void surfaceChanged(android.view.SurfaceHolder holder, int format, int w, int h);
    public native void meglerRenderSize(int width, int height, int renderWidth, int renderHeight);
}""")
    (tmp / 'Layout.java').write_text("""package android.text;
public abstract class Layout {
    public enum Alignment { ALIGN_NORMAL, ALIGN_CENTER, ALIGN_OPPOSITE }
    public native long getLineRangeForDraw(android.graphics.Canvas canvas);
    public native int getLineTop(int line);
    public native void fillCharacterBounds(int start, int end, float[] out, int offset);
    public native void drawText(android.graphics.Canvas canvas, int first, int last);
    public native void drawText(android.graphics.Canvas canvas);
}""")
    (tmp / 'BoringLayout.java').write_text("""package android.text;
public class BoringLayout extends Layout {
    public BoringLayout(CharSequence s, TextPaint p, int w, Alignment a, float mult, float extra,
                        Metrics m, boolean pad, TextUtils.TruncateAt t, int width, boolean fallback) {}
    public native CharSequence getText();
    public native int getLineCount();
    public static class Metrics {}
    public static native Metrics isBoring(CharSequence s, TextPaint p, TextDirectionHeuristic d,
                                          boolean fallback, Metrics m);
    public static native BoringLayout make(CharSequence s, TextPaint p, int w, Alignment a, Metrics m,
                                           boolean pad, TextUtils.TruncateAt t, int h, boolean fallback);
}""")
    # Exercise the package-scoped gesture observer in the offline test root.
    # This fixture contains only the probe code and the hello resources.
    package = 'com.facebook.orca'
    (tmp / 'App.java').write_text('package ' + package + '; public class App extends android.app.Application {}')
    activity = (here / 'probe/MainActivity.java').read_text()
    (tmp / 'MainActivity.java').write_text(activity.replace('package megler.test.hello;', 'package ' + package + ';'))
    (tmp / 'PhoneLayout.java').write_text('''package megler;
public final class PhoneLayout {
    public static native void dispatchLongPress(android.view.GestureDetector.OnGestureListener listener,
        android.view.MotionEvent event, String packageName);
    public static native boolean dispatchTap(android.view.GestureDetector.OnGestureListener listener,
        android.view.MotionEvent event, String packageName);
}''')
    sdk = os.environ['ANDROID_JAR']
    run(['java', '-jar', os.environ['ECJ'], '-8', '-g:none', '-proc:none', '-cp', sdk, '-d', tmp,
         here / 'probe/MessageHost.java', here / 'HardwareRenderer.java',
         *sorted((here / 'stubs').glob('*.java')), *tmp.glob('*.java')], check=True)
    run(['java', '-cp', os.environ['R8'], 'com.android.tools.r8.D8', '--min-api', '21',
         '--lib', sdk, '--output', tmp, *tmp.glob('com/facebook/orca/*.class'), *tmp.glob('com/discord/nativeapp/leyline/*.class')], check=True)
    apk = tmp / 'probe.apk'
    with ZipFile(args.hello) as hello, ZipFile(apk, 'w') as out:
        for name in hello.namelist():
            if name != 'classes.dex' and not name.startswith('META-INF/'):
                data = hello.read(name)
                if name == 'AndroidManifest.xml':
                    old = 'megler.test.hello'.encode('utf-16-le')
                    new = package.encode('utf-16-le')
                    assert len(old) == len(new) and data.count(old) == 1
                    data = data.replace(old, new)
                out.writestr(name, data)
        out.write(tmp / 'classes.dex', 'classes.dex')
    result = run([args.runner.resolve(), '--java', 'app', apk, tmp / 'data', android, '-', '1',
                  '480x800@213', 'wait:1200'], stdout=PIPE, stderr=STDOUT, text=True,
                 errors='replace', timeout=100)
    if result.returncode or 'PhoneUIProbe: PASS' not in result.stdout or 'GestureProbe: PASS' not in result.stdout:
        raise SystemExit(result.stdout + '\nUI probe failed')
    print('ARM Messenger missing-feature tap and long press, message queue, line clips, scaled touch, nested scrolling, span priority, inline icon advance, theme lookup, worker burst, forced measurement, cached row rebinding, container-only message updates, API 33 BoringLayout, listener mutation, character bounds, text alignment, changed and unchanged frames, HardwareRenderer, RGBA readback and YUV planes passed')
