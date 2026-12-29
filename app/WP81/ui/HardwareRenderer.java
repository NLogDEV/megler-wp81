package android.graphics;

import android.view.Surface;
import android.media.ImageReader;
import java.nio.ByteBuffer;
import java.util.concurrent.Executor;

/** Methods merged into the pinned renderer. The phone posts synchronously to
 * Megler's existing Surface producers. The caller owns the surface and node. */
public class HardwareRenderer {
    private static final int SYNC_OK = 0, SYNC_LOST_SURFACE_REWARD_IF_FOUND = 2,
        SYNC_CONTEXT_IS_STOPPED = 4, SYNC_FRAME_DROPPED = 8;

    private static volatile boolean phoneDisabled;
    private Surface phoneSurface;
    private Bitmap phoneBuffer;
    private Canvas phoneCanvas;
    private RenderNode phoneContent;
    private boolean phoneOpaque, phoneStopped, phoneDestroyed;
    // The phone's RenderNode has no shadow pass yet. Keep the light state
    // and validate inputs without painting fake shadows into the buffer.
    @SuppressWarnings("unused")
    private float phoneX, phoneY, phoneZ, phoneRadius, phoneAmbient, phoneSpot;

    public static boolean isDrawingEnabled() { return !phoneDisabled; }
    public static void setDrawingEnabled(boolean enabled) { phoneDisabled = !enabled; }
    public void setOpaque(boolean opaque) { phoneOpaque = opaque; }
    public boolean isOpaque() { return phoneOpaque; }
    public void setContentRoot(RenderNode node) { phoneContent = node; }
    public void setSurface(Surface surface) { setSurface(surface, false); }
    public void setSurface(Surface surface, boolean discardBuffer) {
        if (phoneSurface != surface || discardBuffer) phoneDiscard();
        phoneSurface = surface;
        if (surface != null) phoneDestroyed = false;
    }
    public void start() { phoneStopped = false; }
    public void stop() { phoneStopped = true; }

    public void destroy() {
        phoneDiscard();
        phoneDestroyed = true;
        phoneSurface = null;
        phoneContent = null;
    }

    public void setLightSourceGeometry(float x, float y, float z, float radius) {
        if (!(Math.abs(x) <= Float.MAX_VALUE && Math.abs(y) <= Float.MAX_VALUE
                && z > 0 && z <= Float.MAX_VALUE && radius > 0 && radius <= Float.MAX_VALUE))
            throw new IllegalArgumentException("Invalid light geometry");
        phoneX = x;
        phoneY = y;
        phoneZ = z;
        phoneRadius = radius;
    }

    public void setLightSourceAlpha(float ambient, float spot) {
        if (!(ambient >= 0 && ambient <= 1 && spot >= 0 && spot <= 1))
            throw new IllegalArgumentException("Invalid shadow alpha");
        phoneAmbient = ambient;
        phoneSpot = spot;
    }

    public FrameRenderRequest createRenderRequest() {
        FrameRenderRequest request = new FrameRenderRequest();
        request.phoneOwner = this;
        return request;
    }

    private void phoneDiscard() {
        if (phoneCanvas != null) phoneCanvas.setBitmap(null);
        if (phoneBuffer != null) phoneBuffer.recycle();
        phoneCanvas = null;
        phoneBuffer = null;
    }

    private void phoneDraw(Canvas canvas, RenderNode root) {
        // A reused back buffer may hold a completely different frame.
        canvas.drawColor(phoneOpaque ? 0xff000000 : 0, PorterDuff.Mode.SRC);
        if (root != null) root.meglerDraw(canvas);
    }

    // An ImageReader has no Surface canvas. Draw into one reusable bitmap
    // and copy the pixels to a leased direct buffer in Android RGBA order.
    private int phoneReadback(ImageReader reader, RenderNode root) {
        if (reader.getImageFormat() != 1) return SYNC_LOST_SURFACE_REWARD_IF_FOUND;
        ByteBuffer data = null;
        boolean ready = false;
        try {
            data = reader.phoneDequeueRgba();
            if (data == null) return SYNC_FRAME_DROPPED;
            if (phoneBuffer == null)
                phoneBuffer = Bitmap.createBitmap(reader.getWidth(), reader.getHeight(), Bitmap.Config.ARGB_8888);
            if (phoneCanvas == null) phoneCanvas = new Canvas(phoneBuffer);
            phoneDraw(phoneCanvas, root);
            data.clear();
            phoneBuffer.copyPixelsToBuffer(data);
            data.flip();
            ready = true;
        } catch (OutOfMemoryError noBuffer) {
            phoneDiscard();
            return SYNC_FRAME_DROPPED;
        } finally {
            if (!ready && data != null) reader.meglerCancel(data);
        }
        reader.meglerQueue(data, System.nanoTime());
        return SYNC_OK;
    }

    int phonePost() {
        if (phoneDestroyed || phoneStopped || phoneDisabled) return SYNC_CONTEXT_IS_STOPPED;
        Surface surface = phoneSurface;
        RenderNode root = phoneContent;
        if (surface == null || !surface.isValid()) return SYNC_LOST_SURFACE_REWARD_IF_FOUND;
        if (surface.meglerImageReader != null)
            return phoneReadback(surface.meglerImageReader, root);
        Canvas canvas;
        try {
            canvas = surface.lockCanvas(null);
        } catch (IllegalArgumentException | IllegalStateException lost) {
            return SYNC_LOST_SURFACE_REWARD_IF_FOUND;
        } catch (Surface.OutOfResourcesException busy) {
            return SYNC_FRAME_DROPPED;
        }
        if (canvas == null) return SYNC_FRAME_DROPPED;
        boolean posted = false;
        try {
            phoneDraw(canvas, root);
        } finally {
            try {
                surface.unlockCanvasAndPost(canvas);
                posted = true;
            } catch (IllegalArgumentException | IllegalStateException lost) {
                // Detached after lock. Never signal a commit for this frame.
            }
        }
        return posted && surface.isValid() ? SYNC_OK : SYNC_LOST_SURFACE_REWARD_IF_FOUND;
    }

    public static final class FrameRenderRequest {
        HardwareRenderer phoneOwner;
        private Executor phoneExecutor;
        private Runnable phoneCommit;

        public FrameRenderRequest setFrameCommitCallback(Executor executor, Runnable callback) {
            if (executor == null || callback == null) throw new NullPointerException();
            phoneExecutor = executor;
            phoneCommit = callback;
            return this;
        }

        public int syncAndDraw() {
            Executor executor = phoneExecutor;
            Runnable callback = phoneCommit;
            phoneExecutor = null;
            phoneCommit = null;
            if (phoneOwner == null) return SYNC_CONTEXT_IS_STOPPED;
            int result = phoneOwner.phonePost();
            if (result == SYNC_OK && callback != null) executor.execute(callback);
            return result;
        }
    }
}
