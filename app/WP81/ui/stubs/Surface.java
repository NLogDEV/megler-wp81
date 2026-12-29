// Compile-only. The phone framework also tags offscreen reader surfaces.
package android.view;
public class Surface {
    public android.media.ImageReader meglerImageReader;
    @SuppressWarnings("serial") public static class OutOfResourcesException extends RuntimeException {}
    public Surface(android.graphics.SurfaceTexture texture) {}
    public native boolean isValid();
    public native void release();
    public native android.graphics.Canvas lockCanvas(android.graphics.Rect dirty);
    public native void unlockCanvasAndPost(android.graphics.Canvas canvas);
}
