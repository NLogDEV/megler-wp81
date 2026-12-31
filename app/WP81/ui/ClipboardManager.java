// Adapted from Megler's Android clipboard service (a021a541e).
package android.content;

import android.os.Handler;
import android.os.Looper;
import android.os.PersistableBundle;
import android.text.TextUtils;
import java.util.ArrayList;
import java.util.Objects;

/** One clipboard across all contexts of the running phone app. */
@SuppressWarnings("deprecation")
public class ClipboardManager extends android.text.ClipboardManager {
    public static final String DEVICE_CONFIG_ALLOW_VIRTUALDEVICE_SILOS = "allow_virtualdevice_silos";
    public static final boolean DEVICE_CONFIG_DEFAULT_ALLOW_VIRTUALDEVICE_SILOS = true;
    public static final boolean DEVICE_CONFIG_DEFAULT_SHOW_ACCESS_NOTIFICATIONS = true;
    public static final String DEVICE_CONFIG_SHOW_ACCESS_NOTIFICATIONS = "show_access_notifications";

    public interface OnPrimaryClipChangedListener { void onPrimaryClipChanged(); }

    private static final ArrayList<ClipboardManager> subscribed = new ArrayList<>();
    private static ClipData current;
    private static String source;
    private final ArrayList<OnPrimaryClipChangedListener> listeners = new ArrayList<>();
    private final Handler handler;
    private final Context context;

    public ClipboardManager() { this(null, null); }
    public ClipboardManager(Context context, Handler handler) {
        this.context = context;
        this.handler = handler != null ? handler : new Handler(Looper.getMainLooper());
    }

    // The pinned framework parcels ClipData by reference. Snapshot the items
    // explicitly so edits to the sender's or receiver's list stay local.
    private static CharSequence freeze(CharSequence s) {
        return s == null ? null : TextUtils.stringOrSpannedString(s);
    }

    private static ClipData.Item copy(ClipData.Item item) {
        Intent intent = item.getIntent();
        return new ClipData.Item(freeze(item.getText()), item.getHtmlText(),
                intent == null ? null : new Intent(intent), item.getUri());
    }

    // build.py binds this to the framework-only ClipDescription.setTimestamp.
    private static native void sendText(String text);
    private static native void stamp(ClipDescription description, long time);

    private static ClipDescription describe(ClipDescription from, long time) {
        String[] types = new String[from.getMimeTypeCount()];
        for (int i = 0; i < types.length; i++) types[i] = from.getMimeType(i);
        ClipDescription to = new ClipDescription(freeze(from.getLabel()), types);
        if (from.getExtras() != null) to.setExtras(new PersistableBundle(from.getExtras()));
        stamp(to, time);
        return to;
    }

    private static ClipData snapshot(ClipData clip, long time) {
        if (clip.getItemCount() == 0) throw new IllegalArgumentException("Empty clip");
        ClipData result = new ClipData(describe(clip.getDescription(), time), copy(clip.getItemAt(0)));
        for (int i = 1; i < clip.getItemCount(); i++) result.addItem(copy(clip.getItemAt(i)));
        return result;
    }

    public void setPrimaryClip(ClipData clip) {
        put(snapshot(Objects.requireNonNull(clip), System.currentTimeMillis()),
                context == null ? null : context.getPackageName());
    }

    public void setPrimaryClipAsPackage(ClipData clip, String packageName) {
        put(snapshot(Objects.requireNonNull(clip), System.currentTimeMillis()), Objects.requireNonNull(packageName));
    }

    public void clearPrimaryClip() { put(null, null); }

    private static void put(ClipData clip, String packageName) {
        // Only explicit text is public. Never dereference a content URI or
        // send private intent data, HTML markup or a sensitive clip to XAML.
        String text = "";
        if (clip != null) {
            PersistableBundle extras = clip.getDescription().getExtras();
            if (extras == null || !extras.getBoolean("android.content.extra.IS_SENSITIVE")) {
                StringBuilder lines = null;
                for (int i = 0; i < clip.getItemCount(); i++) {
                    CharSequence item = clip.getItemAt(i).getText();
                    if (TextUtils.isEmpty(item)) continue;
                    int length = lines != null ? lines.length() : text.length();
                    if (item.length() > 512 * 1024 - length - (length > 0 ? 1 : 0)) {
                        text = "";
                        lines = null;
                        break;
                    }
                    if (length == 0) text = item.toString();
                    else {
                        if (lines == null) lines = new StringBuilder(text);
                        lines.append('\n').append(item);
                    }
                }
                if (lines != null) text = lines.toString();
            }
        }
        final ClipboardManager[] targets;
        synchronized (subscribed) {
            if (clip == null && current == null) return;
            current = clip;
            source = packageName;
            sendText(text);
            targets = subscribed.toArray(new ClipboardManager[subscribed.size()]);
        }
        for (final ClipboardManager target : targets) {
            target.handler.post(new Runnable() {
                @Override public void run() { target.notifyListeners(); }
            });
        }
    }

    private void notifyListeners() {
        final OnPrimaryClipChangedListener[] targets;
        synchronized (subscribed) {
            targets = listeners.toArray(new OnPrimaryClipChangedListener[listeners.size()]);
        }
        for (OnPrimaryClipChangedListener listener : targets) listener.onPrimaryClipChanged();
    }

    public void addPrimaryClipChangedListener(OnPrimaryClipChangedListener listener) {
        Objects.requireNonNull(listener);
        synchronized (subscribed) {
            if (listeners.isEmpty()) subscribed.add(this);
            if (!listeners.contains(listener)) listeners.add(listener);
        }
    }

    public void removePrimaryClipChangedListener(OnPrimaryClipChangedListener listener) {
        synchronized (subscribed) {
            if (listeners.remove(listener) && listeners.isEmpty()) subscribed.remove(this);
        }
    }

    private static ClipData peek() { synchronized (subscribed) { return current; } }
    public ClipData getPrimaryClip() {
        ClipData clip = peek();
        return clip == null ? null : snapshot(clip, clip.getDescription().getTimestamp());
    }
    public ClipDescription getPrimaryClipDescription() {
        ClipData clip = peek();
        if (clip == null) return null;
        ClipDescription desc = clip.getDescription();
        return describe(desc, desc.getTimestamp());
    }
    public boolean hasPrimaryClip() { return peek() != null; }
    public String getPrimaryClipSource() { synchronized (subscribed) { return source; } }
    public boolean areClipboardAccessNotificationsEnabled() { return false; }
    public void setClipboardAccessNotificationsEnabled(boolean enabled) {}

    @Override public CharSequence getText() {
        ClipData clip = peek();
        return clip == null ? null : clip.getItemAt(0).coerceToText(context);
    }
    @Override public void setText(CharSequence text) { setPrimaryClip(ClipData.newPlainText(null, text)); }
    @Override public boolean hasText() {
        ClipData clip = peek();
        return clip != null && !TextUtils.isEmpty(clip.getItemAt(0).getText());
    }
}
