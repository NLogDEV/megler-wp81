package megler.test.hello;

import android.app.Activity;
import android.content.Context;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.widget.EditText;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.text.BoringLayout;
import android.text.Layout;
import android.text.StaticLayout;
import android.text.TextDirectionHeuristics;
import android.text.TextPaint;
import android.util.Log;
import android.view.View;
import android.view.MotionEvent;

public final class MainActivity extends Activity {
    private static final class Row extends View {
        int calls;
        Row(Context c) { super(c); }
        @Override protected void onMeasure(int w, int h) {
            calls++;
            setMeasuredDimension(MeasureSpec.getSize(w), MeasureSpec.getSize(h));
        }
    }

    // Chat rows can finish binding in onLayout and invalidate just the
    // window. A second draw must pick up their new text even at the same size.
    private static final class MessageRow extends View {
        String pending, text, recorded;
        int draws;
        MessageRow(Context c) { super(c); }
        @Override protected void onLayout(boolean changed, int l, int t, int r, int b) {
            text = pending;
            getRootView().invalidate();
        }
        @Override public void draw(Canvas canvas) {
            draws++;
            recorded = text;
            canvas.drawText(text, 0, 14, new Paint());
        }
    }

    private void retainedRows() {
        android.widget.FrameLayout window = new android.widget.FrameLayout(this);
        MessageRow row = new MessageRow(this);
        window.addView(row);
        int spec = View.MeasureSpec.makeMeasureSpec(100, View.MeasureSpec.EXACTLY);
        window.measure(spec, spec);
        row.pending = "";
        window.layout(0, 0, 100, 100);
        Canvas canvas = new Canvas();
        window.draw(canvas);
        window.draw(canvas);
        check(row.draws == 1 && "".equals(row.recorded), "unchanged row was not cached");

        row.pending = "hello";
        row.forceLayout();
        row.measure(spec, spec);
        row.layout(0, 0, 100, 100);
        window.draw(canvas);
        check("hello".equals(row.recorded), "stale message after forced layout");
        row.pending = "next";
        row.layout(0, 10, 100, 110);
        window.draw(canvas);
        check("next".equals(row.recorded), "stale message after row moved");
        window.invalidate();
        window.draw(canvas);
        check(row.draws == 3, "unrelated redraw re-recorded the row");

        com.discord.nativeapp.leyline.MessageHost detached = new com.discord.nativeapp.leyline.MessageHost(this);
        window.addView(detached);
        window.measure(spec, spec);
        window.layout(0, 0, 100, 100);
        window.draw(canvas);
        detached.message = "loaded";
        detached.invalidate();
        window.draw(canvas);
        check(detached.draws == 2 && "loaded".equals(detached.recorded), "detached message bind");
    }

    private static final class Recorder extends Canvas {
        int calls;
        float lastX;
        @Override public void drawText(String s, int start, int end, float x, float y, Paint p) {
            if (end > start) calls++;
            lastX = x;
        }
    }

    // The offline ARM runner has no DirectWrite backend.
    private static final class FixedPaint extends TextPaint {
        @Override public int getTextWidths(String s, int a, int b, float[] widths) {
            for (int i = a; i < b; i++) widths[i-a] = 8;
            return b-a;
        }
    }

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static void workers() {
        final java.util.concurrent.atomic.AtomicInteger finished = new java.util.concurrent.atomic.AtomicInteger();
        Thread[] group = new Thread[8];
        for (int i = 0; i < group.length; i++) {
            group[i] = new Thread(new Runnable() {
                @Override public void run() {
                    for (int j = 0; j < 256; j++) {
                        byte[] bytes = new byte[32];
                        check(bytes[0] == 0 && bytes[31] == 0, "uncleared allocation");
                        bytes[31] = 1;
                    }
                    finished.incrementAndGet();
                }
            }, "layout-probe-" + i);
            group[i].start();
        }
        try {
            for (Thread worker : group) worker.join(5000);
        } catch (InterruptedException e) {
            throw new AssertionError(e);
        }
        check(finished.get() == group.length, "worker launch or allocation failed");
    }

    // Exercise the exact member names queried by Facebook Lite, then
    // check them against the order in which a real HandlerThread runs.
    private static void queueState() {
        android.os.HandlerThread worker = new android.os.HandlerThread("message-queue-probe");
        worker.start();
        try {
            android.os.Handler handler = new android.os.Handler(worker.getLooper());
            final android.os.MessageQueue queue = worker.getLooper().getQueue();
            java.lang.reflect.Field head = android.os.MessageQueue.class.getDeclaredField("mMessages");
            head.setAccessible(true);
            java.lang.reflect.Field flags = android.os.Message.class.getDeclaredField("flags");
            flags.setAccessible(true);
            java.lang.reflect.Method mark = android.os.Message.class.getDeclaredMethod("markInUse");
            mark.setAccessible(true);
            java.lang.reflect.Method recycle = android.os.Message.class.getDeclaredMethod("recycleUnchecked");
            recycle.setAccessible(true);
            final java.lang.reflect.Method idle = android.os.MessageQueue.class.getDeclaredMethod("isIdling");
            idle.setAccessible(true);
            android.os.Message later = handler.obtainMessage(9, "payload");
            android.os.Message first = handler.obtainMessage(8);
            later.setAsynchronous(true);
            handler.sendMessageDelayed(later, 60000);
            handler.sendMessageDelayed(first, 30000);
            synchronized (queue) {
                check(head.get(queue) == first, "pending head");
                handler.removeMessages(8);
                check(head.get(queue) == later && flags.getInt(later) == 3, "async head");
            }
            android.os.Message copy = android.os.Message.obtain(later);
            check(flags.getInt(copy) == 2 && copy.isAsynchronous(), "fresh copy flags");
            mark.invoke(copy);
            copy.setAsynchronous(false);
            check(flags.getInt(copy) == 1, "in-use flag");
            recycle.invoke(copy);
            check(copy.obj == null && copy.what == 0 && copy.getTarget() == null, "recycled message");
            for (int i = 0; i < 200 && !(Boolean)idle.invoke(queue); i++) Thread.sleep(5);
            check((Boolean)idle.invoke(queue), "handler should be waiting");
            final java.util.concurrent.CountDownLatch delivered = new java.util.concurrent.CountDownLatch(1);
            handler.post(new Runnable() {
                public void run() {
                    try {
                        if (!(Boolean)idle.invoke(queue)) delivered.countDown();
                    } catch (Exception e) { throw new AssertionError(e); }
                }
            });
            check(delivered.await(3, java.util.concurrent.TimeUnit.SECONDS), "handler did not wake");
            handler.removeMessages(9);
            synchronized (queue) { check(head.get(queue) == null, "pending list not empty"); }
        } catch (Exception e) {
            throw new AssertionError(e);
        } finally {
            worker.quit();
        }
    }

    private void gameTouch() {
        final android.opengl.GLSurfaceView view = new android.opengl.GLSurfaceView(this);
        final MotionEvent[] seen = {null};
        view.setOnTouchListener(new View.OnTouchListener() {
            public boolean onTouch(View v, MotionEvent event) {
                seen[0] = MotionEvent.obtain(event);
                return true;
            }
        });
        // Flappy Bird places the view 42 pixels above the screen. Android
        // offsets the event into the child before dispatch.
        android.widget.FrameLayout screen = new android.widget.FrameLayout(this);
        screen.addView(view);
        screen.layout(0, 0, 768, 1280);
        view.layout(0, -42, 768, 1323);
        view.surfaceChanged(null, 0, 768, 1365);
        view.meglerRenderSize(768, 1365, 480, 853);
        MotionEvent tap = MotionEvent.obtain(1, 1, MotionEvent.ACTION_DOWN, 384, 640.5f, 0);
        check(screen.dispatchTouchEvent(tap), "scaled down");
        check(seen[0].getX() == 240 && Math.abs(seen[0].getY() - 426.5f) < .01f, "fixed cap");
        check(tap.getX() == 384 && tap.getY() == 640.5f && seen[0].getRawY() == 640.5f, "raw position");
        tap.setAction(MotionEvent.ACTION_MOVE);
        check(screen.dispatchTouchEvent(tap) && tap.getY() == 640.5f &&
              Math.abs(seen[0].getY() - 426.5f) < .01f, "scaled move through parent");
        tap.setAction(MotionEvent.ACTION_UP);
        check(screen.dispatchTouchEvent(tap), "gesture ended");

        MotionEvent.PointerCoords a = new MotionEvent.PointerCoords(), b = new MotionEvent.PointerCoords();
        a.x = 384; a.y = 682.5f; b.x = 192; b.y = 341.25f;
        MotionEvent.PointerCoords[] coords = {a, b};
        MotionEvent move = MotionEvent.obtain(2, 2, MotionEvent.ACTION_MOVE, 2,
                new int[] {1, 4}, coords, 0, 1, 1, 0, 0, 0, 0);
        b.x = 576;
        move.addBatch(3, coords, 0);
        view.dispatchTouchEvent(move);
        check(seen[0].getPointerId(1) == 4 && seen[0].getX(1) == 360 &&
              Math.abs(seen[0].getY(0) - 426.5f) < .01f && seen[0].getHistoricalX(1, 0) == 120,
              "scaled pointers and history");
        view.meglerRenderSize(768, 1365, 480, 853);
        tap.setAction(MotionEvent.ACTION_DOWN);
        check(screen.dispatchTouchEvent(tap) && seen[0].getX() == 240 &&
              Math.abs(seen[0].getY() - 426.5f) < .01f, "repeated fixed cap");
        tap.setAction(MotionEvent.ACTION_CANCEL);
        screen.dispatchTouchEvent(tap);
        view.meglerRenderSize(768, 1365, 768, 1365);
        view.dispatchTouchEvent(move);
        check(seen[0].getX(1) == 576, "native scale restored");
    }

    private void scrollingTouch() {
        android.widget.FrameLayout screen = new android.widget.FrameLayout(this);
        android.widget.FrameLayout inner = new android.widget.FrameLayout(this);
        View row = new View(this);
        screen.addView(inner);
        inner.addView(row);
        screen.layout(0, 0, 768, 1280);
        inner.layout(5, 10, 765, 1200);
        inner.scrollTo(0, 7);
        row.layout(10, 20, 600, 360);
        final MotionEvent event = MotionEvent.obtain(1, 1, MotionEvent.ACTION_DOWN, 100, 200, 0);
        final int[] moves = {0};
        row.setOnTouchListener(new View.OnTouchListener() {
            public boolean onTouch(View v, MotionEvent e) {
                if (e.getAction() == MotionEvent.ACTION_MOVE) {
                    if (++moves[0] == 2) {
                        check(e != event && e.getX() == 80 && e.getY() == 182, "translated child");
                        return true;
                    }
                    check(e == event, "simple move copied");
                    check(e.getX() == 90 && e.getY() == 182 && e.getRawY() == 205, "nested move");
                    check(e.getHistoricalY(0) == 177, "local move history");
                    e.setAction(MotionEvent.ACTION_CANCEL);
                }
                return true;
            }
        });
        check(screen.dispatchTouchEvent(event), "scroll target");
        event.setAction(MotionEvent.ACTION_MOVE);
        event.addBatch(2, 105, 205, 1, 1, 0);
        check(screen.dispatchTouchEvent(event), "scroll move");
        check(event.getAction() == MotionEvent.ACTION_MOVE && event.getX() == 105 &&
              event.getY() == 205 && event.getHistoricalY(0) == 200, "parent move restored");
        row.setTranslationX(10);
        check(screen.dispatchTouchEvent(event) && moves[0] == 2 && event.getX() == 105,
              "transformed move fallback");
        event.setAction(MotionEvent.ACTION_CANCEL);
        screen.dispatchTouchEvent(event);
    }

    private void inlineIcon() {
        android.text.SpannableString text = new android.text.SpannableString("abcX");
        final int[] draws = {0};
        text.setSpan(new android.text.style.ReplacementSpan() {
            @Override public int getSize(Paint paint, CharSequence s, int a, int b, Paint.FontMetricsInt fm) {
                return 24;
            }
            @Override public void draw(Canvas c, CharSequence s, int a, int b, float x,
                                       int top, int y, int bottom, Paint p) {
                draws[0]++;
            }
        }, 0, 3, android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        text.setSpan(new android.text.style.ForegroundColorSpan(0xff009900), 1, 2,
                     android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        Recorder recorder = new Recorder();
        Layout line = new StaticLayout(text, new FixedPaint(), 300, Layout.Alignment.ALIGN_NORMAL, 1, 0, true);
        line.drawText(recorder);
        check(draws[0] == 1 && recorder.calls == 1 && recorder.lastX == 24, "inline icon advance");
    }

    private static int frontPixel(android.graphics.SurfaceTexture texture) {
        try {
            android.graphics.Bitmap front = (android.graphics.Bitmap)
                texture.getClass().getMethod("meglerFront").invoke(texture);
            return front.getPixel(1, 1);
        } catch (Exception e) {
            throw new AssertionError(e);
        }
    }

    private static void renderer() {
        android.graphics.HardwareRenderer renderer = new android.graphics.HardwareRenderer();
        renderer.setLightSourceGeometry(-2, 10, 100, 5);
        renderer.setLightSourceAlpha(0.3f, 0.4f);
        try {
            renderer.setLightSourceAlpha(Float.NaN, 1);
            throw new AssertionError("accepted invalid light");
        } catch (IllegalArgumentException expected) {}
        check(renderer.createRenderRequest().syncAndDraw() == 2, "missing surface");
        android.graphics.SurfaceTexture texture = new android.graphics.SurfaceTexture(0);
        texture.setDefaultBufferSize(8, 8);
        android.view.Surface surface = new android.view.Surface(texture);
        renderer.setSurface(surface);
        android.graphics.RenderNode node = new android.graphics.RenderNode("probe");
        node.setPosition(0, 0, 8, 8);
        node.beginRecording(8, 8).drawColor(0xff00ff00);
        node.endRecording();
        renderer.setContentRoot(node);
        final int[] commits = {0};
        java.util.concurrent.Executor executor = new java.util.concurrent.Executor() {
            public void execute(Runnable task) { task.run(); }
        };
        Runnable callback = new Runnable() {
            public void run() { commits[0]++; }
        };
        android.graphics.HardwareRenderer.FrameRenderRequest request =
                renderer.createRenderRequest().setFrameCommitCallback(executor, callback);
        check(request.syncAndDraw() == 0 && commits[0] == 1, "post callback");
        check(frontPixel(texture) == 0xff00ff00, "posted pixels");
        renderer.setContentRoot(null);
        check(request.syncAndDraw() == 0 && request.syncAndDraw() == 0 && commits[0] == 1, "callback reused");
        check(frontPixel(texture) == 0, "stale back buffer");
        renderer.stop();
        check(request.syncAndDraw() == 4, "stopped renderer");
        renderer.start();
        renderer.destroy();
        check(surface.isValid() && request.syncAndDraw() == 4, "destroy released caller surface");
        renderer.setSurface(surface);
        surface.release();
        check(request.setFrameCommitCallback(executor, callback).syncAndDraw() == 2 &&
              commits[0] == 1, "released surface");
        texture.release();

        android.media.ImageReader reader = android.media.ImageReader.newInstance(8, 4, 1, 1);
        renderer.setSurface(reader.getSurface());
        renderer.setContentRoot(node);
        node.beginRecording(8, 8).drawColor(0xffff0000);
        node.endRecording();
        check(request.syncAndDraw() == 0, "offscreen render");
        android.media.Image image = reader.acquireLatestImage();
        check(image != null && image.getPlanes().length == 1, "missing RGBA plane");
        android.media.Image.Plane plane = image.getPlanes()[0];
        java.nio.ByteBuffer bytes = plane.getBuffer();
        check(plane.getPixelStride() == 4 && plane.getRowStride() == 32 && bytes.remaining() == 128 &&
              bytes.get(0) == -1 && bytes.get(2) == 0 && bytes.get(3) == -1, "offscreen RGBA bytes");
        renderer.setContentRoot(null);
        check(request.syncAndDraw() == 0 && request.syncAndDraw() == 0 &&
              bytes.get(0) == -1, "overwrote an acquired plane");
        image.close();
        image = reader.acquireLatestImage();
        check(image.getPlanes()[0].getBuffer().getInt(0) == 0, "offscreen stale pixels");
        image.close();
        reader.close();
        check(request.syncAndDraw() == 2, "closed reader");
        checkCameraQueue();
        renderer.destroy();
    }

    private static void checkCameraQueue() {
        android.media.ImageReader yuv = android.media.ImageReader.newInstance(8, 4, 35, 2);
        java.nio.ByteBuffer data = yuv.meglerDequeue();
        check(data != null && data.capacity() == 48 && yuv.phoneDequeueRgba() == null, "camera format");
        yuv.meglerQueue(data, 1234);
        android.media.Image frame = yuv.acquireLatestImage();
        check(frame.getPlanes().length == 3 && frame.getTimestamp() == 1234, "camera planes");
        frame.close();
        yuv.close();
    }

    private View testRow;
    private com.discord.nativeapp.leyline.MessageHost host;

    private void checkWindow() {
        View decor = getWindow().getDecorView();
        try {
            java.lang.reflect.Field node = View.class.getDeclaredField("mMeglerNode");
            node.setAccessible(true);
            check(node.get(decor) != null, "decor did not record a display list");
            decor.invalidate();
            decor.invalidate();
            java.lang.reflect.Field valid = View.class.getDeclaredField("mMeglerListValid");
            valid.setAccessible(true);
            check(!valid.getBoolean(decor), "window invalidation dropped");
            final android.view.ViewTreeObserver observer = decor.getViewTreeObserver();
            observer.addOnDrawListener(new android.view.ViewTreeObserver.OnDrawListener() {
                int step, draws;
                public void onDraw() {
                    if (step < 2) checkRedraw(step == 1);
                    switch (step++) {
                    case 0:
                        testRow.setBackgroundColor(0xff00ff00);
                        getWindow().getDecorView().invalidate();
                        break;
                    case 1:
                        check("".equals(host.recorded), "initial blank message");
                        draws = host.draws;
                        host.message = "arrived";
                        host.invalidate();
                        host.invalidate();
                        break;
                    case 2:
                        check(host.draws == draws + 1 && "arrived".equals(host.recorded),
                              "stale or repeated container-only bind: " + host.recorded + " " + host.draws);
                        host.message = "";
                        host.invalidate();
                        break;
                    default:
                        check(host.draws == draws + 2 && "".equals(host.recorded), "recycled message still visible");
                        observer.removeOnDrawListener(this);
                        Log.i("PhoneUIProbe", "PASS");
                    }
                }
            });
        } catch (Exception e) {
            throw new AssertionError(e);
        }
    }

    private void checkRedraw(boolean changed) {
        try {
            java.lang.reflect.Field valid = View.class.getDeclaredField("mMeglerListValid");
            valid.setAccessible(true);
            check(valid.getBoolean(getWindow().getDecorView()), "window list not refreshed");
            java.lang.reflect.Field pixels = Class.forName("megler.ViewRoot").getDeclaredField("sRedrawn");
            pixels.setAccessible(true);
            int count = pixels.getInt(null);
            check(changed ? count > 0 : count == 0, "changed=" + changed + " redrew " + count + " pixels");
        } catch (Exception e) {
            throw new AssertionError(e);
        }
    }

    private void styledRows() {
        android.text.SpannableString text = new android.text.SpannableString("abcdef");
        int flags = android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE;
        String[] empty = text.getSpans(0, 6, String.class);
        check(empty.length == 0, "typed empty result");
        for (int i = 0; i < 12; i++)
            text.setSpan(Integer.valueOf(i), 1, 3, flags | ((i % 3) << 16));
        text.setSpan("other", 1, 4, flags);
        Integer[] many = text.getSpans(1, 2, Integer.class);
        check(many.length == 12 && many[0] == 2 && many[1] == 5 && many[11] == 9, "span priority");
        check(text.getSpans(3, 4, Integer.class).length == 0 &&
              text.getSpans(3, 3, Integer.class).length == 12, "span boundaries");
        check(text.getSpans(1, 2, String.class).length == 1, "single span");
        int[] ids = {android.R.attr.textColor, android.R.attr.textSize};
        for (int i = 0; i < 2; i++) {
            android.content.res.TypedArray attrs = getTheme().obtainStyledAttributes(ids);
            check(attrs.length() == 2, "style attributes");
            attrs.recycle();
        }
    }

    private String absent;
    private int taps, holds, clicks, realHolds;

    private void missingFeature() {
        android.view.GestureDetector.OnGestureListener listener =
            new android.view.GestureDetector.SimpleOnGestureListener() {
                @Override public boolean onSingleTapUp(MotionEvent e) {
                    ++taps;
                    throw new NoClassDefFoundError(absent);
                }
                @Override public void onLongPress(MotionEvent e) {
                    ++holds;
                    throw new NoClassDefFoundError(absent);
                }
            };
        android.view.GestureDetector detector = new android.view.GestureDetector(this, listener);
        long now = android.os.SystemClock.uptimeMillis();
        MotionEvent event = MotionEvent.obtain(now, now, MotionEvent.ACTION_DOWN, 5, 5, 0);
        try {
            // Use the real detector and timer in the pinned framework. An
            // unhandled UP must reach the pressed view, with no later hold.
            absent = "X/XcF";
            View button = new View(this);
            button.setOnClickListener(new View.OnClickListener() {
                public void onClick(View view) { ++clicks; }
            });
            button.layout(0, 0, 40, 40);
            detector.onTouchEvent(event);
            button.dispatchTouchEvent(event);
            check(button.isPressed(), "button did not receive DOWN");
            event.setAction(MotionEvent.ACTION_UP);
            check(!detector.onTouchEvent(event) && taps == 1, "observer consumed UP");
            check(button.dispatchTouchEvent(event), "button missed UP");
            megler.PhoneLayout.dispatchLongPress(listener, event, "com.facebook.orca");
            for (int i = 0; i < 2; ++i) {
                absent = i == 1 ? "X/Other" : "X/XcF";
                String pkg = i == 0 ? "megler.test.hello" : "com.facebook.orca";
                try {
                    megler.PhoneLayout.dispatchLongPress(listener, event, pkg);
                    check(false, "ignored unrelated long press error");
                } catch (NoClassDefFoundError expected) {
                    check(absent.equals(expected.getMessage()), "unexpected long press error");
                }
                try {
                    megler.PhoneLayout.dispatchTap(listener, event, pkg);
                    check(false, "swallowed unrelated class failure");
                } catch (NoClassDefFoundError expected) {
                    check(absent.equals(expected.getMessage()), "wrong linkage error");
                }
            }
            final int expectedHolds = holds;
            // A working observer still owns its tap. A held finger should
            // still trigger once, and a cancelled one should not trigger.
            android.view.GestureDetector.SimpleOnGestureListener normal =
                new android.view.GestureDetector.SimpleOnGestureListener() {
                    @Override public boolean onSingleTapUp(MotionEvent e) { return true; }
                    @Override public void onLongPress(MotionEvent e) { ++realHolds; }
                };
            android.view.GestureDetector held = new android.view.GestureDetector(this, normal);
            held.setOnDoubleTapListener(null);
            event.setAction(MotionEvent.ACTION_DOWN);
            held.onTouchEvent(event);
            event.setAction(MotionEvent.ACTION_UP);
            check(held.onTouchEvent(event), "working observer lost UP");
            android.view.GestureDetector cancelled = new android.view.GestureDetector(this, normal);
            event.setAction(MotionEvent.ACTION_DOWN);
            held.onTouchEvent(event);
            cancelled.onTouchEvent(event);
            event.setAction(MotionEvent.ACTION_CANCEL);
            cancelled.onTouchEvent(event);
            new android.os.Handler().postDelayed(new Runnable() {
                public void run() {
                    check(clicks == 1 && !button.isPressed(), "button click or release missing");
                    check(holds == expectedHolds, "spurious long press after UP");
                    check(realHolds == 1, "real or cancelled hold misrouted");
                    Log.i("GestureProbe", "PASS");
                }
            }, android.view.ViewConfiguration.getLongPressTimeout() + 100);
        } finally {
            absent = null;
            event.recycle();
        }
    }

    private void appNames() {
        try {
            java.lang.reflect.Method list = Class.forName("dalvik.system.DexFile")
                    .getDeclaredMethod("getClassNameList", Object.class);
            list.setAccessible(true);
            for (int round = 0; round < 2; ++round) {
                String[] names = (String[])list.invoke(null, new Object[] { null });
                boolean found = false;
                for (String name : names) {
                    check(name.indexOf('/') < 0 && !"java.lang.String".equals(name), "non-app class");
                    if (name.equals(getClass().getName())) found = true;
                }
                check(found, "activity missing from app classes");
            }
        } catch (Exception e) {
            throw new AssertionError(e);
        }
    }

    private void primitiveOperations() {
        byte[] a = new byte[8193], b = new byte[a.length];
        java.util.Arrays.fill(a, (byte)-3);
        java.util.Arrays.fill(b, (byte)-3);
        check(a[0] == -3 && a[a.length-1] == -3 && java.util.Arrays.equals(a, b), "byte fill");
        b[8192] = 0;
        check(!java.util.Arrays.equals(a, b) && !java.util.Arrays.equals(a, null)
                && java.util.Arrays.equals((byte[])null, null), "byte comparison");
        int[] ints = new int[3];
        java.util.Arrays.fill(ints, 0x1234abcd);
        check(ints[2] == 0x1234abcd && !java.util.Arrays.equals(ints, new int[2]), "int fill");
        char[] units = new char[33];
        java.util.Arrays.fill(units, 'ề');
        String s = new String(units) + "🌎!";
        check(s.indexOf("ề🌎", 1) == 32 && s.indexOf("🌎", 34) == -1
                && s.indexOf("", 99) == s.length(), "UTF-16 search");
        try { java.util.Arrays.fill((int[])null, 123); throw new AssertionError("null fill"); }
        catch (NullPointerException expected) {}
    }

    private void typedSlots() {
        try {
            Class<android.content.res.TypedArray> type = android.content.res.TypedArray.class;
            java.lang.reflect.Constructor<android.content.res.TypedArray> ctor =
                    type.getDeclaredConstructor(android.content.res.Resources.class,
                            android.content.res.Resources.Theme.class, int.class);
            java.lang.reflect.Method set = type.getDeclaredMethod("set", int.class, android.util.TypedValue.class);
            java.lang.reflect.Field values = type.getDeclaredField("mValues");
            ctor.setAccessible(true);
            set.setAccessible(true);
            values.setAccessible(true);
            android.util.TypedValue input = new android.util.TypedValue();
            input.type = android.util.TypedValue.TYPE_STRING;
            input.string = "old text";
            android.content.res.TypedArray first = ctor.newInstance(getResources(), getTheme(), 19);
            set.invoke(first, 3, input);
            android.util.TypedValue slot = ((android.util.TypedValue[]) values.get(first))[3];
            first.recycle();
            first.recycle();
            check(slot.string == null, "recycled style released text");
            android.content.res.TypedArray next = ctor.newInstance(getResources(), getTheme(), 19);
            check(next.getIndexCount() == 0 && !next.hasValue(3), "empty style after recycle");
            input.string = null;
            input.type = android.util.TypedValue.TYPE_INT_DEC;
            input.data = 71;
            set.invoke(next, 3, input);
            check(next.getIndexCount() == 1 && next.getIndex(0) == 3, "style index");
            android.util.TypedValue exposed = next.peekValue(3);
            check(exposed == slot && exposed.data == 71, "reuse style slot with current value");
            next.recycle();
            android.content.res.TypedArray last = ctor.newInstance(getResources(), getTheme(), 19);
            input.data = 19;
            set.invoke(last, 3, input);
            check(exposed.data == 71 && last.getInt(3, 0) == 19, "preserve peeked value");
            last.recycle();
        } catch (ReflectiveOperationException e) { throw new AssertionError(e); }
    }

    private void editMenu() {
        try {
            android.widget.PopupMenu popup = new android.widget.PopupMenu(this, new EditText(this));
            java.util.ArrayList<android.view.MenuItem> items = new java.util.ArrayList<>();
            for (int id : new int[] {android.R.id.cut, android.R.id.copy, android.R.id.paste, android.R.id.selectAll})
                items.add(popup.getMenu().add(0, id, 0, "action"));
            java.lang.reflect.Constructor<?> ctor = Class.forName("android.widget.PopupMenu$1")
                    .getDeclaredConstructor(java.util.ArrayList.class, Context.class, float.class);
            ctor.setAccessible(true);
            android.widget.ListAdapter adapter = (android.widget.ListAdapter) ctor.newInstance(items, this, 1f);
            for (int i = 0; i < items.size(); i++) {
                android.view.ViewGroup row = (android.view.ViewGroup) adapter.getView(i, null, null);
                android.widget.TextView label = (android.widget.TextView) row.getChildAt(0);
                check(label.getCurrentTextColor() == 0xffffffff, "edit popup foreground");
                android.graphics.drawable.Drawable bg = row.getBackground().getCurrent();
                check(((android.graphics.drawable.ColorDrawable) bg).getColor() == 0xff252525, "edit popup background");
            }
        } catch (ReflectiveOperationException e) { throw new AssertionError(e); }
    }

    public static void gallery(Context context) {
        android.net.Uri images = android.provider.MediaStore.Images.Media.EXTERNAL_CONTENT_URI;
        String[] columns = {"_id", "_display_name", "_data", "bucket_display_name", "_size"};
        try (android.database.Cursor rows = context.getContentResolver().query(images, columns,
                null, null, "date_modified DESC")) {
            check(rows != null, "MediaStore cursor");
            check(rows.getCount() == 2, "expected two photos across albums, got " + rows.getCount());
            boolean camera = false, album = false;
            while (rows.moveToNext()) {
                String path = rows.getString(2);
                if (path.endsWith("/DCIM/Camera/ảnh.png")) camera = "Camera".equals(rows.getString(3));
                if (path.endsWith("/Pictures/Album/other.png")) album = "Album".equals(rows.getString(3));
                android.net.Uri photo = android.content.ContentUris.withAppendedId(images, rows.getLong(0));
                try (java.io.InputStream stream = context.getContentResolver().openInputStream(photo)) {
                    check(rows.getLong(4) > 0 && stream.read() == 137, "open indexed image by content URI");
                }
            }
            check(camera && album, "MediaStore buckets");
            Log.i("GalleryProbe", "PASS");
        } catch (java.io.IOException e) { throw new AssertionError(e); }
    }

    private void textureRedraw() {
        final int[] count = {0};
        android.view.TextureView view = new android.view.TextureView(this) {
            @Override public void invalidate() { count[0]++; }
        };
        count[0] = 0;
        view.setOpaque(false);
        view.setTransform(new android.graphics.Matrix());
        view.setOpaque(true);
        view.setOpaque(true);
        view.setLayerPaint(null);
        check(view.isOpaque() && count[0] == 0, "no early virtual TextureView redraws");
        Paint paint = new Paint();
        view.setLayerPaint(paint);
        view.setLayerPaint(paint);
        check(count[0] == 1, "only redraw on layer paint change");
    }

    private void dragSelection() {
        EditText edit = new EditText(this) {
            @Override public int getOffsetForPosition(float x, float y) { return x > 50 ? 7 : 1; }
        };
        edit.setText("abc def ghi");
        edit.setSelection(0, 3);
        edit.setPressed(true);
        check(edit.performLongClick(), "begin selection");
        android.view.MotionEvent move = android.view.MotionEvent.obtain(1, 500, 2, 90, 0, 0);
        try {
            check(edit.onTouchEvent(move), "drag selection");
            check(edit.getSelectionStart() == 0 && edit.getSelectionEnd() == 7, "extend word selection");
            move.setAction(android.view.MotionEvent.ACTION_CANCEL);
            edit.onTouchEvent(move);
        } finally { move.recycle(); }
    }

    private void clipboard() {
        final ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
        final int[] changes = {0};
        final ClipboardManager.OnPrimaryClipChangedListener listener =
                new ClipboardManager.OnPrimaryClipChangedListener() {
                    @Override public void onPrimaryClipChanged() { changes[0]++; }
                };
        cm.clearPrimaryClip();
        cm.addPrimaryClipChangedListener(listener);
        EditText edit = new EditText(this);
        String sample = "Xin chào 🌏!";
        edit.setText(sample);
        edit.setSelection(sample.length() - 1, 4);
        check(edit.onTextContextMenuItem(android.R.id.copy), "copy reverse selection");
        check(cm.hasText() && "chào 🌏".contentEquals(cm.getText()), "copy Unicode");
        check(cm.getPrimaryClipDescription().getTimestamp() > 0, "clipboard time");
        check("chào 🌏".equals(megler.Native.getClipboard()), "Unicode sent to the host");
        check(edit.onTextContextMenuItem(android.R.id.cut) && "Xin !".contentEquals(edit.getText()), "cut");
        check(edit.onTextContextMenuItem(android.R.id.paste) && sample.contentEquals(edit.getText()), "paste");
        edit.setTransformationMethod(android.text.method.PasswordTransformationMethod.getInstance());
        edit.selectAll();
        check(!edit.onTextContextMenuItem(android.R.id.copy), "password copy blocked");
        ClipData data = ClipData.newPlainText("title", "first");
        data.addItem(new ClipData.Item("second"));
        cm.setPrimaryClip(data);
        data.addItem(new ClipData.Item("third"));
        ClipData copy = cm.getPrimaryClip();
        check(copy.getItemCount() == 2 && "second".contentEquals(copy.getItemAt(1).getText()), "sender snapshot");
        copy.addItem(new ClipData.Item("receiver"));
        check(cm.getPrimaryClip().getItemCount() == 2, "receiver snapshot");
        check("first\nsecond".equals(megler.Native.getClipboard()), "multi-item export");
        cm.setPrimaryClip(ClipData.newHtmlText("title", "bold", "<b>bold</b>"));
        ClipboardManager app = (ClipboardManager) getApplicationContext().getSystemService(CLIPBOARD_SERVICE);
        check("<b>bold</b>".equals(app.getPrimaryClip().getItemAt(0).getHtmlText()) &&
                "bold".equals(megler.Native.getClipboard()), "HTML stays local, export text only");
        ClipData sensitive = ClipData.newPlainText(null, "private");
        android.os.PersistableBundle flags = new android.os.PersistableBundle();
        flags.putBoolean("android.content.extra.IS_SENSITIVE", true);
        sensitive.getDescription().setExtras(flags);
        cm.setPrimaryClip(sensitive);
        check("private".contentEquals(cm.getText()) && "".equals(megler.Native.getClipboard()), "sensitive clip stays local");
        cm.setPrimaryClip(ClipData.newRawUri("photo", android.net.Uri.parse("content://media/external/images/media/1")));
        check("".equals(megler.Native.getClipboard()), "URI stays local");
        check(cm.hasPrimaryClip() && !cm.hasText() && cm.getPrimaryClip().getItemAt(0).getUri() != null, "URI clip");
        cm.clearPrimaryClip();
        check(!cm.hasPrimaryClip() && cm.getPrimaryClipDescription() == null, "clipboard clear");
        new android.os.Handler().post(new Runnable() {
            public void run() {
                cm.removePrimaryClipChangedListener(listener);
                check(changes[0] == 7, "copy, cut, multi, HTML, sensitive, URI, clear notifications");
                Log.i("ClipboardProbe", "PASS");
            }
        });
    }

    @Override public void onCreate(android.os.Bundle state) {
        super.onCreate(state);
        clipboard();
        appNames();
        primitiveOperations();
        typedSlots();
        editMenu();
        gallery(this);
        dragSelection();
        textureRedraw();
        missingFeature();
        renderer();
        workers();
        queueState();
        retainedRows();
        gameTouch();
        scrollingTouch();
        styledRows();
        inlineIcon();
        Row row = new Row(this);
        int spec = View.MeasureSpec.makeMeasureSpec(100, View.MeasureSpec.EXACTLY);
        row.measure(spec, spec);
        row.layout(0, 0, 100, 100);
        row.measure(spec, spec);
        check(row.calls == 1, "duplicate measure");
        row.requestLayout();
        row.measure(spec, spec);
        row.measure(spec, spec);
        check(row.calls == 3, "forced measurement on unchanged specs");
        row.forceLayout();
        row.measure(spec, spec);
        row.measure(spec + 1, spec);
        check(row.calls == 5, "layout invalidation");
        final int[] listeners = {0};
        row.addOnLayoutChangeListener(new View.OnLayoutChangeListener() {
            public void onLayoutChange(View v, int l, int t, int r, int b, int ol, int ot, int or, int ob) {
                listeners[0]++;
                v.removeOnLayoutChangeListener(this);
                v.addOnLayoutChangeListener(this);
            }
        });
        row.layout(0, 0, 101, 100);
        check(listeners[0] == 1, "listener changed during dispatch");
        android.widget.FrameLayout group = new android.widget.FrameLayout(this);
        group.addView(row);
        group.measure(spec, spec);
        int before = row.calls;
        row.requestLayout();
        group.measure(spec, spec);
        check(row.calls > before, "changed child of forced group");
        testRow = row;
        host = new com.discord.nativeapp.leyline.MessageHost(this);
        group.addView(host);
        setContentView(group);

        TextPaint paint = new FixedPaint();
        paint.setTextSize(14f);
        Layout l = new StaticLayout("ab\ncd", paint, 300, Layout.Alignment.ALIGN_NORMAL, 1, 0, true);
        float[] box = new float[18];
        box[0] = box[17] = -1;
        l.fillCharacterBounds(1, 5, box, 1);
        check(box[0] == -1 && box[17] == -1 && box[1] == 8 && box[3] == 16 &&
              box[9] == 0 && box[11] == 8 && box[15] == 16, "wrapped bounds");
        final int line = l.getLineTop(1);
        Canvas clipped = new Canvas() {
            @Override public boolean getClipBounds(android.graphics.Rect out) {
                out.set(0, line, 300, line + 1);
                return true;
            }
        };
        check(l.getLineRangeForDraw(clipped) == 0x100000001L, "second line clip");
        Recorder recorder = new Recorder();
        check(l.getLineRangeForDraw(recorder) == 0xffffffffL, "empty clip");
        l.drawText(recorder, 0, 0);
        check(recorder.calls == 1, "single line");
        l.drawText(recorder);
        check(recorder.calls == 3, "paragraph");
        BoringLayout.Metrics m = BoringLayout.isBoring("hello", paint, TextDirectionHeuristics.LTR, false, null);
        check(m != null, "missing metrics");
        BoringLayout direct = new BoringLayout("hello", paint, 300, Layout.Alignment.ALIGN_NORMAL,
                1f, 0f, m, true, android.text.TextUtils.TruncateAt.END, 300, true);
        check(direct.getLineCount() == 1 && "hello".contentEquals(direct.getText()), "API 33 constructor");
        check(BoringLayout.make("hello", paint, 300, Layout.Alignment.ALIGN_NORMAL, m, true, null, 300, false) != null, "missing layout");
        Layout center = new StaticLayout("ab", paint, 300, Layout.Alignment.ALIGN_CENTER, 1, 0, true);
        center.drawText(recorder);
        float centered = recorder.lastX;
        Layout right = new StaticLayout("ab", paint, 300, Layout.Alignment.ALIGN_OPPOSITE, 1, 0, true);
        right.drawText(recorder);
        check(centered > 0 && recorder.lastX == centered * 2, "aligned line offsets");
        getWindow().getDecorView().postDelayed(new Runnable() {
            public void run() { checkWindow(); }
        }, 150);
    }
}
