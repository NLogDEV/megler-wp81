#!/bin/sh
# Rebuild the standalone dex with ecj 3.40.0 and R8 8.3.37 on JRE 21.
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# Compile-only declarations from Megler's pinned framework, including its
# package-private Bitmap constructor. Only BitmapRegionDecoder goes into D8.
cat > "$tmp/Types.java" <<'JAVA'
package android.graphics;
class Rect { int left, top, right, bottom; }
class Bitmap {
    static class Config { static Config ARGB_8888, RGB_565; }
    Bitmap(long id, int w, int h, Config c, boolean mutable) {}
    native void meglerTakeOver(Bitmap b);
    native void setHasAlpha(boolean alpha);
    native int getAllocationByteCount();
    native boolean isMutable();
    native boolean isRecycled();
}
class BitmapFactory {
    static class Options {
        boolean inMutable, inJustDecodeBounds;
        int inSampleSize, outWidth, outHeight;
        Bitmap.Config inPreferredConfig, outConfig;
        Bitmap inBitmap;
        String outMimeType;
    }
    static native Bitmap decodeByteArray(byte[] b, int start, int size, Options opts);
}
JAVA
cat > "$tmp/ParcelFileDescriptor.java" <<'JAVA'
package android.os;
public class ParcelFileDescriptor { public native java.io.FileDescriptor getFileDescriptor(); }
JAVA
java -jar "$ECJ" -8 -g:none -proc:none -d "$tmp" "$tmp"/*.java BitmapRegionDecoder.java
java -cp "$R8" com.android.tools.r8.D8 --min-api 21 --output "$tmp" "$tmp/android/graphics/BitmapRegionDecoder.class"
cp "$tmp/classes.dex" ../phone-reader.dex
