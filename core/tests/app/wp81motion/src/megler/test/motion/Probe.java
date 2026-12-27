package megler.test.motion;

import android.animation.*;
import android.graphics.drawable.AnimationDrawable;
import android.graphics.drawable.ColorDrawable;
import android.provider.Settings;
import android.util.Log;
import android.view.animation.AlphaAnimation;
import android.view.animation.Animation;
import android.view.animation.Transformation;
import android.widget.TextView;

/** Run through the launcher or a store. Both routes must complete in one animation frame. */
public class Probe extends android.app.Activity {
    private void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
        Log.i("MotionProbe", "PASS " + what);
    }

    @Override protected void onCreate(android.os.Bundle state) {
        super.onCreate(state);
        final TextView view = new TextView(this);
        view.setText("Checking animations");
        setContentView(view);
        try {
            for (String key : new String[]{"window_animation_scale", "transition_animation_scale", "animator_duration_scale"})
                check(Settings.Global.getFloat(getContentResolver(), key, -1f) == 0, key);
            check(Settings.Secure.getInt(getContentResolver(), "reduce_motion", 0) == 1, "secure");
            check(!ValueAnimator.areAnimatorsEnabled(), "animators disabled");
            ValueAnimator.class.getMethod("setDurationScale", float.class).invoke(null, 2f);
            check(!ValueAnimator.areAnimatorsEnabled(), "override ignored");

            AnimationDrawable frames = new AnimationDrawable();
            frames.setOneShot(true);
            frames.addFrame(new ColorDrawable(0xff6600ff), 5000);
            frames.addFrame(new ColorDrawable(0xffff6600), 5000);
            frames.start();
            check(!frames.isRunning() && frames.getCurrent() == frames.getFrame(1), "drawables");

            AlphaAnimation a = new AlphaAnimation(0, 1);
            a.setDuration(60000);
            a.setStartOffset(60000);
            a.setRepeatCount(Animation.INFINITE);
            a.initialize(10, 10, 10, 10);
            Transformation t = new Transformation();
            check(!a.getTransformation(1000, t) && a.hasEnded() && t.getAlpha() == 1, "legacy");

            final ValueAnimator v = ValueAnimator.ofInt(0, 47);
            v.setDuration(60000);
            v.setStartDelay(60000);
            v.setRepeatCount(3);
            ValueAnimator loop = ValueAnimator.ofFloat(1f, 0f);
            loop.setRepeatCount(ValueAnimator.INFINITE);
            AnimatorSet set = new AnimatorSet();
            set.playTogether(v, loop);
            set.setStartDelay(60000);
            set.addListener(new AnimatorListenerAdapter() {
                @Override public void onAnimationEnd(Animator anim) {
                    check(Integer.valueOf(47).equals(v.getAnimatedValue()), "final value and callbacks");
                    view.setText("Motion checks passed");
                }
            });
            set.start();
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }
}
