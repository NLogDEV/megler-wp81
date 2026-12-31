package megler;

import android.text.Selection;
import android.text.Spannable;
import android.view.MotionEvent;
import android.view.ViewConfiguration;
import android.widget.TextView;

/** Extend the word selected by a long press before the framework shows Copy. */
public final class PhoneSelection {
    private final int start, end, slop;
    private final float x, y;
    private boolean dragging;

    public PhoneSelection(TextView view, float x, float y) {
        this.x = x;
        this.y = y;
        start = Math.min(view.getSelectionStart(), view.getSelectionEnd());
        end = Math.max(view.getSelectionStart(), view.getSelectionEnd());
        slop = ViewConfiguration.get(view.getContext()).getScaledTouchSlop();
        if (view.getParent() != null) view.getParent().requestDisallowInterceptTouchEvent(true);
    }

    public void move(TextView view, MotionEvent event) {
        if (!dragging && Math.abs(event.getX() - x) <= slop && Math.abs(event.getY() - y) <= slop) return;
        CharSequence text = view.getText();
        if (!(text instanceof Spannable) || start < 0 || end > text.length()) return;
        int at = view.getOffsetForPosition(event.getX(), event.getY());
        if (at < 0 || at > text.length()) return;
        dragging = true;
        if (at > 0 && at < text.length() && Character.isSurrogatePair(text.charAt(at - 1), text.charAt(at)))
            at += at < start ? -1 : 1;
        int lo = Math.min(start, at), hi = Math.max(end, at);
        if (lo == view.getSelectionStart() && hi == view.getSelectionEnd()) return;
        Selection.setSelection((Spannable) text, lo, hi);
        view.invalidate();
    }
}
