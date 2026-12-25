// Phone overlay. Keep the compressed stream, never a page-sized pixel cache.
package android.graphics;

import android.os.ParcelFileDescriptor;
import java.io.*;
import java.util.Arrays;

public final class BitmapRegionDecoder {
    private byte[] data;
    private final int length, width, height;
    private final String mime;

    private BitmapRegionDecoder(byte[] bytes, int count) throws IOException {
        BitmapFactory.Options info = new BitmapFactory.Options();
        info.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(bytes, 0, count, info);
        if (info.outWidth <= 0 || info.outHeight <= 0) throw new IOException("Unsupported image");
        width = info.outWidth;
        height = info.outHeight;
        mime = info.outMimeType;
        data = bytes;
        length = count;
    }

    public static BitmapRegionDecoder newInstance(InputStream in) throws IOException {
        // Most file streams need exactly one allocation. available() is only a hint.
        int hint = in.available();
        byte[] bytes = new byte[hint > 0 && hint <= 16 * 1024 * 1024 ? hint : 16384];
        int n = 0;
        while (true) {
            if (n == bytes.length) {
                int next = in.read();
                if (next < 0) break;
                if (n > Integer.MAX_VALUE / 2) throw new IOException("Image too large");
                bytes = Arrays.copyOf(bytes, n * 2);
                bytes[n++] = (byte) next;
            }
            int read = in.read(bytes, n, bytes.length - n);
            if (read < 0) break;
            if (read == 0) throw new IOException("Image stream stalled");
            n += read;
        }
        return new BitmapRegionDecoder(bytes, n);
    }

    public static BitmapRegionDecoder newInstance(String path) throws IOException {
        FileInputStream in = new FileInputStream(path);
        try { return newInstance(in); } finally { in.close(); }
    }

    public static BitmapRegionDecoder newInstance(byte[] bytes, int start, int count) throws IOException {
        if (start < 0 || count < 0 || start > bytes.length - count) throw new ArrayIndexOutOfBoundsException();
        return new BitmapRegionDecoder(Arrays.copyOfRange(bytes, start, start + count), count);
    }

    public static BitmapRegionDecoder newInstance(ParcelFileDescriptor fd) throws IOException {
        return newInstance(fd.getFileDescriptor(), false);
    }

    public static BitmapRegionDecoder newInstance(FileDescriptor fd, boolean shared) throws IOException {
        return newInstance(new FileInputStream(fd));
    }

    public static BitmapRegionDecoder newInstance(String path, boolean shared) throws IOException {
        return newInstance(path);
    }

    public static BitmapRegionDecoder newInstance(InputStream in, boolean shared) throws IOException {
        return newInstance(in);
    }

    public static BitmapRegionDecoder newInstance(byte[] bytes, int start, int count, boolean shared) throws IOException {
        return newInstance(bytes, start, count);
    }

    private void check() {
        if (data == null) throw new IllegalStateException("Recycled region decoder");
    }

    public synchronized void recycle() { data = null; }
    public synchronized boolean isRecycled() { return data == null; }
    public synchronized int getWidth() { check(); return width; }
    public synchronized int getHeight() { check(); return height; }

    private static native long tile(byte[] bytes, int length, int x, int y, int w, int h, int sample);

    public synchronized Bitmap decodeRegion(Rect rect, BitmapFactory.Options opts) {
        check();
        int x = Math.max(0, rect.left), y = Math.max(0, rect.top);
        int right = Math.min(width, rect.right), bottom = Math.min(height, rect.bottom);
        if (right <= x || bottom <= y) throw new IllegalArgumentException("Empty image region");
        int sample = opts != null && opts.inSampleSize > 1 ? Integer.highestOneBit(opts.inSampleSize) : 1;
        int w = 1 + (right - x - 1) / sample, h = 1 + (bottom - y - 1) / sample;
        Bitmap.Config config = opts != null && opts.inPreferredConfig == Bitmap.Config.RGB_565
            && "image/jpeg".equals(mime) ? Bitmap.Config.RGB_565 : Bitmap.Config.ARGB_8888;
        Bitmap reuse = opts != null ? opts.inBitmap : null;
        if (opts != null) {
            opts.outWidth = w;
            opts.outHeight = h;
            opts.outMimeType = mime;
            opts.outConfig = config;
            if (opts.inJustDecodeBounds) return null;
        }
        if (reuse != null && (reuse.isRecycled() || !reuse.isMutable() ||
                reuse.getAllocationByteCount() < (long) w * h * (config == Bitmap.Config.RGB_565 ? 2 : 4)))
            throw new IllegalArgumentException("Cannot reuse bitmap for tile");
        long nativeBitmap = tile(data, length, x, y, right - x, bottom - y, sample);
        if (nativeBitmap == 0) {
            if (opts != null) opts.outWidth = opts.outHeight = -1;
            return null;
        }
        Bitmap result = new Bitmap(nativeBitmap, w, h, config, reuse != null || (opts != null && opts.inMutable));
        if (config == Bitmap.Config.RGB_565) result.setHasAlpha(false);
        if (reuse == null) return result;
        reuse.meglerTakeOver(result);
        return reuse;
    }
}
