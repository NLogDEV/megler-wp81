"""Rebuild the Phone overlays from the pinned Megler ARM APPX using smali 2.5.2."""
from hashlib import sha256
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory
from zipfile import ZipFile
import sys


def issuers(src):
    # Each app-created KeyStore has its own manager. Seed only the
    # intermediate cache. All verification methods stay unchanged.
    manager = 'android/security/net/config/NetworkSecurityTrustManager'
    delegate = 'Lcom/android/org/conscrypt/TrustManagerImpl;'
    init = f'    iput-object v2, p0, L{manager};->mDelegate:{delegate}'
    if src.count(init) != 1:
        raise ValueError('Unexpected trust manager constructor')
    src = src.replace(init, init + f'\n    invoke-static {{v2}}, L{manager};->cacheIssuers({delegate})V')
    return src + f'\n.method private static native cacheIssuers({delegate})V\n.end method\n'


def orientation(src):
    # AppRunner.relaunch: the replacement activity inherits the logical
    # activity's requested orientation before it joins the stack. Its
    # onCreate can still change it. A newly launched activity is unaffected.
    at = '    invoke-virtual {v1, v3}, Landroid/app/Activity;->meglerSetRetained(Ljava/lang/Object;)V'
    if src.count(at) != 1 or src.rsplit(at, 1)[0].rsplit('.method ', 1)[1].split('(')[0] != 'static relaunch':
        raise ValueError('Check the AppRunner.relaunch registers')
    return src.replace(at, at + """
    invoke-virtual {p0}, Landroid/app/Activity;->getRequestedOrientation()I
    move-result v2
    invoke-virtual {v1, v2}, Landroid/app/Activity;->setRequestedOrientation(I)V""")


def once(src, old, new):
    if src.count(old) != 1:
        raise ValueError('Review the motion overlay at ' + old)
    return src.replace(old, new)


def animator(src):
    # Disable property animators before the first Activity and keep apps from
    # changing the scale back. A scale of zero alone leaves repeating animators
    # stuck at iteration 1. Finish on the normal frame callback so Handler can
    # remove the animator and deliver its end listener without re-entering start.
    src = once(src, 'sDurationScale:F = 1.0f', 'sDurationScale:F = 0.0f')
    src = once(src, '    sput p0, Landroid/animation/ValueAnimator;->sDurationScale:F', '')
    begin = src.index('    :cond_2e', src.index('.method doFrame(J)Z'))
    end = src.index('.end method', begin)
    return src[:begin] + """    :cond_2e
    iget v0, p0, Landroid/animation/ValueAnimator;->mRepeatCount:I
    int-to-float v0, v0
    const/high16 v1, 0x3f800000
    add-float/2addr v0, v1
    invoke-virtual {p0, v0}, Landroid/animation/ValueAnimator;->animateValue(F)V
    const/4 v0, 0x1
    return v0
""" + src[end:]


def animator_set(src):
    # The set posts its own delayed Runnable independently of ValueAnimator.
    return once(src, '    if-lez v3, :cond_4d', '    goto :cond_4d')


def legacy_animation(src):
    # View animations have a separate clock. Sample the final transformation
    # immediately, including alternating repeats. Keep fill and listener logic.
    begin = src.index('    :cond_a', src.index('.method public getTransformation(JLandroid/view/animation/Transformation;)Z'))
    end = src.index('    :goto_26', begin)
    src = src[:begin] + """    :cond_a
    const/4 v7, 0x0
    const/high16 v8, 0x3f800000
    move p1, v8
    iget v0, p0, Landroid/view/animation/Animation;->mRepeatMode:I
    const/4 v1, 0x2
    if-ne v0, v1, :goto_26
    iget v0, p0, Landroid/view/animation/Animation;->mRepeatCount:I
    and-int/lit8 v0, v0, 0x1
    iput-boolean v0, p0, Landroid/view/animation/Animation;->mCycleFlip:Z
""" + src[end:]
    return once(src, '    if-eq p1, p2, :cond_9d', '    goto :cond_9d')


def frame_list(src):
    # One-shot drawables settle on their last frame. Looping ones stay at
    # the first frame without enqueuing an endless stream of delayed work.
    begin = src.index('.method public start()V')
    end = src.index('.end method', begin)
    return src[:begin] + """.method public start()V
    .locals 2
    invoke-virtual {p0}, Landroid/graphics/drawable/AnimationDrawable;->getNumberOfFrames()I
    move-result v0
    if-lez v0, :empty
    add-int/lit8 v0, v0, -0x1
    iget-boolean v1, p0, Landroid/graphics/drawable/AnimationDrawable;->mOneShot:Z
    if-nez v1, :select
    const/4 v0, 0x0
    :select
    iput v0, p0, Landroid/graphics/drawable/AnimationDrawable;->mFrame:I
    invoke-virtual {p0, v0}, Landroid/graphics/drawable/AnimationDrawable;->selectDrawable(I)Z
    :empty
    return-void
""" + src[end:]


def settings(src):
    # Also expose the secure reduced-motion preference to apps that ask
    # explicitly. All other keys, including the three scales, use Megler.
    method = '.method static declared-synchronized meglerGet(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;'
    return once(src, method + '\n    .registers 6', method + """
    .registers 6
    const-string v0, "reduce_motion"
    invoke-virtual {v0, p1}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :normal
    const-string v0, "secure"
    invoke-virtual {v0, p0}, Ljava/lang/String;->equals(Ljava/lang/Object;)Z
    move-result v0
    if-eqz v0, :normal
    const-string v0, "1"
    return-object v0
    :normal""")


def build(apk, classpath, name, expected, output, edits):
    data = apk.read('android/framework/' + name)
    if sha256(data).hexdigest() != expected:
        raise ValueError('Check the framework version for ' + name)
    with TemporaryDirectory() as tmp:
        dex = Path(tmp) / 'input.dex'
        dex.write_bytes(data)
        src = Path(tmp) / 'src'
        run(['java', '-cp', classpath, 'org.jf.baksmali.Main', 'd', dex, '--classes',
             ','.join(f'L{cls};' for cls in edits), '-o', src], check=True)
        for cls, edit in edits.items():
            path = src / (cls + '.smali')
            path.write_text(edit(path.read_text(encoding='utf-8')), encoding='utf-8')
        run(['java', '-cp', classpath, 'org.jf.smali.Main', 'a', src,
             '-o', Path(__file__).with_name('phone-' + output + '.dex')], check=True)


if __name__ == '__main__':
    with ZipFile(sys.argv[1]) as apk:
        build(apk, sys.argv[2], 'megler-framework.dex',
              '3b797e8ea76e19330a4224f0b51068e4e5aa5dfb18e15c1272033e50452f1b6b',
              'issuers', {'android/security/net/config/NetworkSecurityTrustManager': issuers})
        build(apk, sys.argv[2], 'megler-framework.dex',
              '3b797e8ea76e19330a4224f0b51068e4e5aa5dfb18e15c1272033e50452f1b6b',
              'motion', {
                  'android/animation/ValueAnimator': animator,
                  'android/animation/AnimatorSet': animator_set,
                  'android/view/animation/Animation': legacy_animation,
                  'android/graphics/drawable/AnimationDrawable': frame_list,
                  'android/provider/Settings': settings,
              })
        build(apk, sys.argv[2], 'megler-framework-classes2.dex',
              '8741b3233b23b9e26d888bc623dbc4d71b8255ac73eed1dbb53951653d3482e5',
              'orientation', {'megler/AppRunner': orientation})
