package megler;

import android.graphics.RectF;
import android.text.Layout;
import android.text.Spanned;
import android.text.TextPaint;
import android.text.style.MetricAffectingSpan;
import android.text.style.ReplacementSpan;

/** Helpers for the pinned framework's view and text classes. */
public final class PhoneLayout {
    private PhoneLayout() {}

    // A damage walk may call back into a view. Lend the rectangle only
    // until the walk returns, never sharing it with a nested invalidation.
    private static final ThreadLocal<RectF> spare = new ThreadLocal<>();
    public static RectF take(float l, float t, float r, float b) {
        RectF box = spare.get();
        if (box == null) return new RectF(l, t, r, b);
        spare.set(null);
        box.set(l, t, r, b);
        return box;
    }
    public static void give(RectF box) { spare.set(box); }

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
