#!/bin/sh
# Use the same ECJ 3.40.0 and R8 8.3.37 as the reader overlay.
set -eu
cd "$(dirname "$0")"
framework=../../../core/framework/src
overlay=../../../core/framework-overlay
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Compile-only signatures added to Android's classes in the pinned runtime.
# Only MeglerEGL, its inner classes and EGLNative go through D8.
cat > "$tmp/SurfaceTexture.java" <<'JAVA'
package android.graphics;
public class SurfaceTexture {
    public android.view.View meglerView;
    public native int[] meglerSize();
    public native int meglerGpuId();
    public native void meglerGpuFrame(int id, int w, int h);
    public native Canvas meglerLock(Rect dirty);
    public native void meglerPost(Canvas canvas);
}
JAVA
cat > "$tmp/Surface.java" <<'JAVA'
package android.view;
public class Surface {
    public SurfaceView meglerView;
    public android.graphics.SurfaceTexture meglerTexture;
}
JAVA
cat > "$tmp/SurfaceView.java" <<'JAVA'
package android.view;
public class SurfaceView extends View {
    public SurfaceView() { super(null); }
    public native int[] meglerSurfaceSize();
    public native void meglerSetGL(boolean gl);
}
JAVA
cat > "$tmp/GLSurfaceView.java" <<'JAVA'
package android.opengl;
public class GLSurfaceView {
    public static native javax.microedition.khronos.opengles.GL meglerGL();
}
JAVA
cat > "$tmp/Native.java" <<'JAVA'
package megler;
public class Native {
    public static native int screenWidth();
    public static native int screenHeight();
}
JAVA
{
    sed '$d' "$framework/megler/EGLNative.java"
    cat "$overlay/megler/EGLNative.java.members"
    echo '}'
} > "$tmp/EGLNative.java"

egl=javax/microedition/khronos/egl
java -jar "$ECJ" -8 -g:none -proc:none -classpath "$ANDROID_JAR" -d "$tmp" \
    "$tmp"/*.java "$framework/$egl"/EGL*.java "$overlay/$egl/MeglerEGL.java"
java -cp "$R8" com.android.tools.r8.D8 --min-api 21 --lib "$ANDROID_JAR" --output "$tmp" \
    "$tmp/megler/EGLNative.class" "$tmp/$egl"/MeglerEGL*.class
cp "$tmp/classes.dex" ../phone-egl.dex
