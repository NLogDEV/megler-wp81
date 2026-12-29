// Compile-only. Reuse the phone framework's bounded image queue.
package android.media;
import java.nio.ByteBuffer;
public class ImageReader {
    public static native ImageReader newInstance(int w, int h, int format, int max);
    public native int getWidth();
    public native int getHeight();
    public native int getImageFormat();
    public native android.view.Surface getSurface();
    public native Image acquireLatestImage();
    public native void close();
    public native ByteBuffer phoneDequeueRgba();
    public native ByteBuffer meglerDequeue();
    public native void meglerCancel(ByteBuffer data);
    public native void meglerQueue(ByteBuffer data, long timestamp);
}
