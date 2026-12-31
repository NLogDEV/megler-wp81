package megler;

import android.util.TypedValue;

/** Bounded scratch objects for the phone framework's TypedArray.set(). */
public final class PhoneAttributes {
    private PhoneAttributes() {}

    // One batch per common length. The caller takes exclusive ownership,
    // so the lookup loop needs no locks and never reads a cached theme.
    private static final TypedValue[][] batches = new TypedValue[65][];

    public static synchronized TypedValue[] take(int length) {
        if (length <= 0 || length >= batches.length) return null;
        TypedValue[] batch = batches[length];
        batches[length] = null;
        return batch;
    }

    // Only private slots may be returned here, never a peekValue result.
    // Retain no strings, indices, Resources, Theme or application context.
    public static synchronized void give(TypedValue[] batch, TypedValue[] values, int[] indices, int count) {
        int length = values.length;
        if (count == 0 || length >= batches.length || batches[length] != null) return;
        if (batch == null) batch = new TypedValue[length];
        for (int i = 0; i < count; i++) {
            int slot = indices[i];
            TypedValue value = values[slot];
            value.string = null;
            batch[slot] = value;
            values[slot] = null;
        }
        batches[length] = batch;
    }
}
