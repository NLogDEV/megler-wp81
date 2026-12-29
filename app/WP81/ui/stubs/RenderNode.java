// Compile-only signatures. The pinned framework supplies both classes.
package android.graphics;

public final class RenderNode {
    public RenderNode(String name) {}
    public native boolean setPosition(int l, int t, int r, int b);
    public native RecordingCanvas beginRecording(int w, int h);
    public native void endRecording();
    native void meglerDraw(Canvas canvas);
}
