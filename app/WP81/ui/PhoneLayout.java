package megler;

import android.graphics.RectF;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.text.Layout;
import android.text.Spanned;
import android.text.TextPaint;
import android.text.style.MetricAffectingSpan;
import android.text.style.ReplacementSpan;

/** Helpers for the pinned framework's view and text classes. */
public final class PhoneLayout {
    private PhoneLayout() {}

    // A popup can inherit a dark window and a light theme's black text.
    // Pair both colors for the system editing commands only.
    public static void styleEditAction(View row, android.widget.TextView label, android.view.MenuItem item) {
        switch (item.getItemId()) {
            case android.R.id.copy:
            case android.R.id.cut:
            case android.R.id.paste:
            case android.R.id.pasteAsPlainText:
            case android.R.id.selectAll:
                android.graphics.drawable.StateListDrawable background = new android.graphics.drawable.StateListDrawable();
                background.addState(new int[] {android.R.attr.state_pressed},
                        new android.graphics.drawable.ColorDrawable(0xff385675));
                background.addState(new int[0], new android.graphics.drawable.ColorDrawable(0xff252525));
                row.setBackground(background);
                label.setBackgroundColor(0x00000000);
                label.setTextColor(0xffffffff);
                break;
        }
    }

    // Old Android versions imply read access for storage writers. Lite
    // checks the implied permission before it ever queries MediaStore.
    public static void storagePermissions(java.util.ArrayList<String> requested, int sdk) {
        if (sdk <= 28 && requested.contains("android.permission.WRITE_EXTERNAL_STORAGE")
                && !requested.contains("android.permission.READ_EXTERNAL_STORAGE"))
            requested.add("android.permission.READ_EXTERNAL_STORAGE");
    }

    // Messenger's gesture observer can throw before the activity passes
    // UP to its views. Decline this tap inside the detector so it can
    // cancel its hold timer and let normal view dispatch finish.
    public static boolean dispatchTap(android.view.GestureDetector.OnGestureListener listener,
                                      MotionEvent event, String packageName) {
        try {
            return listener.onSingleTapUp(event);
        } catch (NoClassDefFoundError missing) {
            if (!"X/XcF".equals(missing.getMessage()) ||
                !"com.facebook.orca".equals(packageName)) throw missing;
            android.util.Log.w("Megler", "Messenger tap observer unavailable, continuing touch dispatch");
            return false;
        }
    }

    public static void dispatchLongPress(android.view.GestureDetector.OnGestureListener listener,
                                         MotionEvent event, String packageName) {
        try {
            listener.onLongPress(event);
        } catch (NoClassDefFoundError missing) {
            if (!"X/XcF".equals(missing.getMessage()) ||
                !"com.facebook.orca".equals(packageName)) throw missing;
            android.util.Log.w("Megler", "Messenger long press ignored, missing feature class X/XcF");
        }
    }

    // The UI overlay binds this to View's internal list invalidation. Do
    // not call invalidate() during recording, which requests another frame.
    private static native void refreshMessage(View view);

    private static boolean leyline(View view) {
        return view.getClass().getName().startsWith("com.discord.nativeapp.leyline.");
    }

    // Phoenix can publish message contents after layout, invalidating
    // only the container. Refresh its text and custom drawing nodes once
    // per recording. Ordinary windows keep the normal child-list cache.
    public static void refreshMessages(ViewGroup host) {
        if (!leyline(host) && !("megler.DecorView".equals(host.getClass().getName()) &&
                "com.discord.phoenix".equals(host.getContext().getPackageName()))) return;
        refreshChildren(host, !host.isAttachedToWindow());
    }

    private static boolean refreshChildren(ViewGroup group, boolean detached) {
        boolean changed = false;
        for (int i = 0, n = group.getChildCount(); i < n; i++) {
            View child = group.getChildAt(i);
            if (child == null || child.getVisibility() != View.VISIBLE) continue;
            if (child instanceof android.webkit.WebView || child instanceof android.view.SurfaceView ||
                    child instanceof android.view.TextureView) continue;
            boolean message = child instanceof android.widget.TextView || leyline(child);
            // Without a ViewRoot there is no second update pass. Refresh
            // the intervening wrappers only along a detached message path.
            if (child instanceof ViewGroup && refreshChildren((ViewGroup)child, detached) && detached)
                message = true;
            if (message) {
                refreshMessage(child);
                changed = true;
            }
        }
        return changed;
    }

    private static final RectF scratch = new RectF();
    private static boolean borrowed;

    public static RectF damageBox(float left, float top, float right, float bottom) {
        android.os.Looper main = android.os.Looper.getMainLooper();
        if (main == null || Thread.currentThread() != main.getThread() || borrowed)
            return new RectF(left, top, right, bottom);
        borrowed = true;
        scratch.set(left, top, right, bottom);
        return scratch;
    }

    public static void releaseBox(RectF box) {
        if (box == scratch) borrowed = false;
    }

    public static boolean flat(View[] snapshot) {
        for (View child : snapshot) if (child != null && child.getZ() != 0) return false;
        return true;
    }

    // Empty arrays are immutable. Only keep framework types, never classes
    // supplied by a guest or any span objects from a previous layout.
    private static final Object[][] empty = {
        new Object[0], new MetricAffectingSpan[0], new ReplacementSpan[0],
        new android.text.style.CharacterStyle[0], new android.text.style.LeadingMarginSpan[0],
        new android.text.style.AlignmentSpan[0]
    };

    // Reuse only immutable ID keys. Each lookup still reads the current
    // theme map, including changes made by applyStyle or setTo.
    // Separate platform attr IDs (0x0101xxxx) from APK keys. A style
    // repeatedly asking for both used to evict its own entries.
    private static final Integer[] keys = new Integer[4096];
    public static Integer attributeKey(int id) {
        int slot = (id >>> 16) == 0x0101 ? id & 2047 : 2048 + ((id ^ (id >>> 16)) & 2047);
        Integer old = keys[slot];
        if (old != null && old.intValue() == id) return old;
        Integer key = Integer.valueOf(id);
        keys[slot] = key;
        return key;
    }

    // Scan once. The common zero/one-match queries need only the typed
    // result array. For multiple matches keep indices, not boxed priorities.
    public static Object[] spans(Object[] values, int[] starts, int[] ends, int[] flags,
                                 int count, int from, int to, Class<?> type) {
        if (type == null) type = Object.class;
        int first = -1, size = 0;
        int[] order = null;
        for (int i = 0; i < count; i++) {
            int a = starts[i], b = ends[i];
            if (a > to || b < from ||
                (a != b && from != to && (a == to || b == from)) ||
                !type.isInstance(values[i])) continue;
            if (size == 0) {
                first = i;
            } else {
                if (order == null) {
                    order = new int[Math.min(8, count)];
                    order[0] = first;
                } else if (size == order.length) {
                    order = java.util.Arrays.copyOf(order, Math.min(count, size * 2));
                }
                int priority = flags[i] & Spanned.SPAN_PRIORITY;
                int at = size;
                while (at > 0 && (flags[order[at - 1]] & Spanned.SPAN_PRIORITY) < priority) {
                    order[at] = order[at - 1];
                    at--;
                }
                order[at] = i;
            }
            size++;
        }
        if (size == 0) {
            if (type == Object.class) return empty[0];
            if (type == MetricAffectingSpan.class) return empty[1];
            if (type == ReplacementSpan.class) return empty[2];
            if (type == android.text.style.CharacterStyle.class) return empty[3];
            if (type == android.text.style.LeadingMarginSpan.class) return empty[4];
            if (type == android.text.style.AlignmentSpan.class) return empty[5];
        }
        Object[] result = (Object[])java.lang.reflect.Array.newInstance(type, size);
        if (size == 1) result[0] = values[first];
        else for (int i = 0; i < size; i++) result[i] = values[order[i]];
        return result;
    }

    public static void border(android.graphics.Canvas canvas, RectF outer, float[] outside,
                              RectF inner, float[] inside, android.graphics.Paint paint) {
        if (outside.length != 8 || inside.length != 8) throw new IllegalArgumentException();
        android.graphics.Path path = new android.graphics.Path();
        path.addRoundRect(outer, outside, android.graphics.Path.Direction.CW);
        path.addRoundRect(inner, inside, android.graphics.Path.Direction.CCW);
        path.setFillType(android.graphics.Path.FillType.EVEN_ODD);
        canvas.drawPath(path, paint);
    }

    // The caller has checked the pointer set and child matrix. As in Android,
    // lend the event to the child in local coordinates, then put it back
    // even if the listener throws or changes the action.
    public static boolean dispatchMove(View parent, View child, MotionEvent event) {
        float x = event.getX(), y = event.getY();
        int action = event.getAction();
        event.offsetLocation(parent.getScrollX() - child.getLeft(), parent.getScrollY() - child.getTop());
        try {
            return child.dispatchTouchEvent(event);
        } finally {
            event.setLocation(x, y);
            event.setAction(action);
        }
    }

    // Android packs the first visible line in the high word and the
    // inclusive last line in the low word. An empty range ends at -1.
    public static long visibleLines(Layout layout, android.graphics.Canvas canvas) {
        android.graphics.Rect clip = new android.graphics.Rect();
        int count = layout.getLineCount();
        if (count == 0 || !canvas.getClipBounds(clip)) return 0xffffffffL;
        int top = Math.max(0, clip.top);
        int bottom = Math.min(layout.getLineTop(count), clip.bottom);
        if (top >= bottom) return 0xffffffffL;
        return ((long)layout.getLineForVertical(top) << 32) |
               (layout.getLineForVertical(bottom - 1) & 0xffffffffL);
    }

    // Use one native width query per metric run. Calling getPrimaryHorizontal
    // for every character would measure each prefix again. Follow the pinned
    // Layout's left-to-right run positioning, including wrapped line ends.
    public static void bounds(Layout layout, int start, int end, float[] out, int offset) {
        CharSequence text = layout.getText();
        if (start < 0 || end < start || end > text.length() || offset < 0 ||
                offset > out.length || end - start > (out.length - offset) / 4)
            throw new IllegalArgumentException("Invalid character bounds range");
        if (start == end) return;
        String value = text.toString();
        Spanned spans = text instanceof Spanned ? (Spanned)text : null;
        TextPaint paint = layout.getPaint();
        TextPaint work = null;
        float[] widths = null;
        for (int line = layout.getLineForOffset(start); line < layout.getLineCount(); line++) {
            int first = layout.getLineStart(line);
            int limit = Math.min(end, layout.getLineEnd(line));
            int visible = Math.min(limit, layout.getLineVisibleEnd(line));
            float x = layout.getLineLeft(line);
            int top = layout.getLineTop(line), bottom = layout.getLineBottom(line);
            for (int i = first; i < limit;) {
                boolean hidden = i >= visible;
                int next = hidden ? limit : visible;
                TextPaint style = paint;
                ReplacementSpan replacement = null;
                if (!hidden && spans != null) {
                    next = spans.nextSpanTransition(i, next, MetricAffectingSpan.class);
                    MetricAffectingSpan[] styles = spans.getSpans(i, next, MetricAffectingSpan.class);
                    if (styles.length > 0) {
                        if (work == null) work = new TextPaint();
                        work.set(paint);
                        for (MetricAffectingSpan s : styles) {
                            if (s instanceof ReplacementSpan) replacement = (ReplacementSpan)s;
                            else s.updateMeasureState(work);
                        }
                        style = work;
                    }
                }
                float advance = 0;
                if (replacement != null) {
                    int a = spans.getSpanStart(replacement), b = spans.getSpanEnd(replacement);
                    if (i == a || i == first) advance = replacement.getSize(style, text, a, b, null);
                } else if (!hidden) {
                    if (widths == null || widths.length < next - i) widths = new float[next - i];
                    style.getTextWidths(value, i, next, widths);
                }
                for (int j = i; j < next; j++) {
                    float right = x + (hidden ? 0 : replacement == null ? widths[j-i] : j == i ? advance : 0);
                    if (j >= start) {
                        out[offset++] = x;
                        out[offset++] = top;
                        out[offset++] = right;
                        out[offset++] = bottom;
                    }
                    x = right;
                }
                i = next;
            }
            if (limit == end) break;
        }
    }
}
