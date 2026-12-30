package com.discord.nativeapp.leyline;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.view.View;
import android.widget.FrameLayout;

/** Synthetic host for an asynchronous bind with no child layout or invalidate. */
public final class MessageHost extends FrameLayout {
    public String message = "", recorded;
    public int draws;

    public MessageHost(Context context) {
        super(context);
        FrameLayout wrapper = new FrameLayout(context);
        wrapper.addView(new View(context) {
            @Override public void draw(Canvas canvas) {
                recorded = message;
                draws++;
                if (message.length() != 0) canvas.drawText(message, 0, 14, new Paint());
            }
        });
        addView(wrapper);
    }
}
