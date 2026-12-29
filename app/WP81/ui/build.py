"""Build the WP8.1 UI overlay from the same two checked DEX files as package.py."""
import os
import sys
from hashlib import sha256
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
# DEX descriptor used by the single-line layout overloads.
BORING = 'Landroid/text/BoringLayout;'


def change(src, signature, transform):
    start = src.index('.method ' + signature + '\n')
    end = src.index('.end method', start)
    return src[:start] + transform(src[start:end]) + src[end:]


def once(body, old, new):
    if body.count(old) != 1:
        raise ValueError('Review UI overlay at ' + old)
    return body.replace(old, new)


def replace_body(src, sig, body):
    return change(src, sig, lambda _: '.method ' + sig + '\n' + body + '\n')


def message(src):
    src = once(src, '.field next:Landroid/os/Message;', '''.field next:Landroid/os/Message;
.field flags:I''')
    src = change(src, 'public copyFrom(Landroid/os/Message;)V',
                 lambda s: once(s, '    .line 55', '''    iget v0, p1, Landroid/os/Message;->flags:I
    and-int/lit8 v0, v0, -0x2
    iput v0, p0, Landroid/os/Message;->flags:I
    .line 55'''))
    src = replace_body(src, 'public isAsynchronous()Z', '''    .locals 1
    iget v0, p0, Landroid/os/Message;->flags:I
    and-int/lit8 v0, v0, 0x2
    ushr-int/lit8 v0, v0, 0x1
    return v0''')
    src = replace_body(src, 'public setAsynchronous(Z)V', '''    .locals 1
    iget v0, p0, Landroid/os/Message;->flags:I
    and-int/lit8 v0, v0, -0x3
    shl-int/lit8 p1, p1, 0x1
    or-int/2addr v0, p1
    iput v0, p0, Landroid/os/Message;->flags:I
    return-void''')
    src = replace_body(src, 'public recycle()V', '''    .locals 1
    invoke-virtual {p0}, Landroid/os/Message;->isInUse()Z
    move-result v0
    if-nez v0, :done
    invoke-virtual {p0}, Landroid/os/Message;->recycleUnchecked()V
    :done
    return-void''')
    return src + '\n' + (HERE / 'message.smali').read_text()


def message_queue(src):
    # Facebook Lite looks up the actual linked list through Android's field
    # name. Keep a single head for enqueue, removal, polling and reflection.
    src = once(src, '.field private head:Landroid/os/Message;', '''.field private mMessages:Landroid/os/Message;
.field private volatile phonePolling:Z''')
    src = src.replace('Landroid/os/MessageQueue;->head:', 'Landroid/os/MessageQueue;->mMessages:')
    src = change(src, 'declared-synchronized enqueue(Landroid/os/Message;J)Z',
                 lambda s: once(s, '    :try_start_8', '''    :try_start_8
    invoke-virtual {p1}, Landroid/os/Message;->markInUse()V'''))

    # Track the actual waits. Both timeout and interrupt return via goto_a5.
    # Keep Object.wait in next so the core can still detect an idle looper.
    def polling(body):
        body = once(body, '    :goto_96', '''    :goto_96
    const/4 v5, 0x1
    iput-boolean v5, p0, Landroid/os/MessageQueue;->phonePolling:Z''')
        return once(body, '    :try_start_a5', '''    :try_start_a5
    iput-boolean v0, p0, Landroid/os/MessageQueue;->phonePolling:Z''')
    src = change(src, 'next(Z)Landroid/os/Message;', polling)
    src = replace_body(src, 'public isPolling()Z', '''    .locals 1
    iget-boolean v0, p0, Landroid/os/MessageQueue;->phonePolling:Z
    if-eqz v0, :done
    iget-boolean v0, p0, Landroid/os/MessageQueue;->quitting:Z
    xor-int/lit8 v0, v0, 0x1
    :done
    return v0''')
    return src + '''
.method private isIdling()Z
    .locals 1
    invoke-virtual {p0}, Landroid/os/MessageQueue;->isPolling()Z
    move-result v0
    return v0
.end method
'''


def gl_surface(src):
    src = once(src, '.field private volatile surfaceH:I', '''.field private volatile surfaceH:I
.field private volatile phoneScale:Landroid/graphics/Matrix;
.field private volatile phoneTouch:Z''')
    # Reserve bit 5 of the frame flags while a gesture owns the view.
    src = change(src, 'public final meglerFrame()J', lambda s: once(s, '    :cond_86', '''    :cond_86
    iget-boolean v4, p0, Landroid/opengl/GLSurfaceView;->phoneTouch:Z
    if-eqz v4, :no_touch
    or-int/lit8 v0, v0, 0x20
    :no_touch'''))
    src = change(src, 'public surfaceDestroyed(Landroid/view/SurfaceHolder;)V',
                 lambda s: once(s, '    const/4 p1, 0x0', '''    const/4 p1, 0x0
    iput-boolean p1, p0, Landroid/opengl/GLSurfaceView;->phoneTouch:Z'''))
    return src + '\n' + (HERE / 'gl_touch.smali').read_text()


def view(src):
    # Mark the recorded commands AND the pixels they cover. Re-recording
    # alone leaves the frame walk unaware of a change inside a stationary
    # view. Let the walk compare old and new content without requesting a
    # second frame during traversal. A valid list always has a RenderNode.
    src += '''
.method private phoneRefreshList()V
    .locals 1
    invoke-static {}, Lmegler/ViewRoot;->meglerNodeDamage()Z
    move-result v0
    if-eqz v0, :explicit
    invoke-virtual {p0}, Landroid/view/View;->meglerListInvalid()V
    iget-object v0, p0, Landroid/view/View;->mMeglerNode:Landroid/graphics/RenderNode;
    invoke-virtual {v0}, Landroid/graphics/RenderNode;->meglerDefer()V
    return-void
    :explicit
    invoke-direct {p0}, Landroid/view/View;->invalidateMegler()V
    return-void
.end method
'''
    src = change(src, 'public requestLayout()V', lambda s: once(s, '    :try_start_1e', '''    :try_start_1e
    if-eqz v0, :phone_parent
    iget-boolean v3, p0, Landroid/view/View;->mMeglerListValid:Z
    if-eqz v3, :phone_parent
    invoke-direct {p0}, Landroid/view/View;->phoneRefreshList()V
    :phone_parent'''))

    # A recycled view may bind in onLayout after forceLayout or a move
    # with no change in size. A window invalidate alone won't update it.
    layout_call = '    invoke-virtual/range {v0 .. v5}, Landroid/view/View;->onLayout(ZIIII)V'
    src = change(src, 'public layout(IIII)V', lambda s: once(s, layout_call, layout_call + '''
    iget-boolean v0, v10, Landroid/view/View;->mMeglerListValid:Z
    if-eqz v0, :phone_layout_done
    invoke-direct {v10}, Landroid/view/View;->phoneRefreshList()V
    :phone_layout_done'''))

    # One listener needs no collection snapshot. Hold it in a register
    # during dispatch so it can remove itself or add another listener.
    def dispatch(body):
        body = once(body, '    new-instance v1, Ljava/util/ArrayList;', """    invoke-virtual {v0}, Ljava/util/ArrayList;->size()I
    move-result v1
    if-eqz v1, :cond_54
    const/4 v2, 0x1
    if-ne v1, v2, :snapshot
    const/4 v15, 0x0
    const/4 v1, 0x0
    invoke-virtual {v0, v1}, Ljava/util/ArrayList;->get(I)Ljava/lang/Object;
    move-result-object v0
    goto :listener
    :snapshot
    new-instance v1, Ljava/util/ArrayList;""")
        cast = '    check-cast v0, Landroid/view/View$OnLayoutChangeListener;'
        body = once(body, cast, '    :listener\n' + cast)
        return once(body, '    goto :goto_36', '    if-nez v15, :goto_36')
    src = change(src, 'public layout(IIII)V', dispatch)

    # A cached child still has to notify parents that record their own
    # layers. Follow meglerDirty's recursion guard when a parent calls super.
    return change(src, 'private meglerDefer()Z', lambda s: once(s,
        '    invoke-static {}, Lmegler/ViewRoot;->scheduleFrame()V', '''    sget-boolean v1, Landroid/view/View;->sQuiet:Z
    if-nez v1, :schedule
    invoke-static {p0, p0}, Landroid/view/View;->meglerTellParents(Landroid/view/View;Landroid/view/View;)V
    :schedule
    invoke-static {}, Lmegler/ViewRoot;->scheduleFrame()V'''))


def view_group(src):
    # After interception, a MOVE with just pointer zero and one untransformed
    # target needs neither a target list nor a split copy at each ancestor.
    # Here v0/v1 are group/event, v2 is the action, v3 and v6 are zero and one.
    return change(src, 'public dispatchTouchEvent(Landroid/view/MotionEvent;)Z',
                  lambda s: once(s, '    :cond_54\n    new-instance v9, Ljava/util/ArrayList;', '''    :cond_54
    const/4 v9, 0x2
    if-ne v2, v9, :normal
    iget v9, v0, Landroid/view/ViewGroup;->mTouchTargetBits:I
    if-ne v9, v6, :normal
    invoke-virtual {v1}, Landroid/view/MotionEvent;->getPointerCount()I
    move-result v9
    if-ne v9, v6, :normal
    invoke-virtual {v1, v3}, Landroid/view/MotionEvent;->getPointerId(I)I
    move-result v9
    if-nez v9, :normal
    iget-object v9, v0, Landroid/view/ViewGroup;->mTouchTarget:[Landroid/view/View;
    aget-object v9, v9, v3
    if-eqz v9, :normal
    invoke-virtual {v9}, Landroid/view/View;->hasIdentityMatrix()Z
    move-result v10
    if-eqz v10, :normal
    invoke-static {v0, v9, v1}, Lmegler/PhoneLayout;->dispatchMove(Landroid/view/View;Landroid/view/View;Landroid/view/MotionEvent;)Z
    move-result v9
    return v9
    :normal
    new-instance v9, Ljava/util/ArrayList;'''))


def keyboard(src):
    # The IME inset callback has its own 250 ms clock outside ValueAnimator.
    # Keep prepare/start/final-progress/end, as apps use them to place text.
    src = once(src, 'const-wide/16 v2, 0xfa', 'const-wide/16 v2, 0x0')
    src = once(src, 'const-wide/16 v1, 0xfa', 'const-wide/16 v1, 0x0')
    start = src.index('    invoke-static {}, Landroid/os/SystemClock;', src.index('.method progress()V'))
    end = src.index('    .line 685', start)
    return src[:start] + """    const/high16 v0, 0x3f800000
    move v1, v0
""" + src[end:]


def layout(src):
    src = replace_body(src, 'public getLineRangeForDraw(Landroid/graphics/Canvas;)J', """    .locals 2
    invoke-static {p0, p1}, Lmegler/PhoneLayout;->visibleLines(Landroid/text/Layout;Landroid/graphics/Canvas;)J
    move-result-wide v0
    return-wide v0""")
    src = replace_body(src, 'public fillCharacterBounds(II[FI)V', '''    .locals 0
    invoke-static/range {p0 .. p4}, Lmegler/PhoneLayout;->bounds(Landroid/text/Layout;II[FI)V
    return-void''')
    src = replace_body(src, 'public drawText(Landroid/graphics/Canvas;)V', '''    .locals 2
    const/4 v0, 0x0
    invoke-virtual {p0}, Landroid/text/Layout;->getLineCount()I
    move-result v1
    invoke-virtual {p0, p1, v0, v1}, Landroid/text/Layout;->drawText(Landroid/graphics/Canvas;II)V
    return-void''')
    # Android specifies an inclusive last line. Internally Megler passes
    # lineCount for the whole paragraph. Retain the exclusive loop limit.
    return change(src, 'public drawText(Landroid/graphics/Canvas;II)V',
                  lambda s: once(s, '    move/from16 v11, p2', '''    move/from16 v11, p2
    move/from16 v12, p3
    invoke-virtual {v13}, Landroid/text/Layout;->getLineCount()I
    move-result v0
    if-ge v12, v0, :clamp
    add-int/lit8 v12, v12, 0x1
    goto :save_limit
    :clamp
    move v12, v0
    :save_limit
    move/16 p3, v12'''))


def boring(src):
    # Forward modern single-line overloads to the existing span-aware
    # implementation. The pinned renderer has no separate fallback spacing.
    metrics = 'Landroid/text/BoringLayout$Metrics;'
    args = 'Ljava/lang/CharSequence;Landroid/text/TextPaint;'
    base = args + 'Landroid/text/TextDirectionHeuristic;'
    for extra, last in [('', 'p4'), ('Landroid/graphics/Paint$FontMetrics;', 'p5')]:
        sig = f'public static isBoring({base}Z{extra}{metrics}){metrics}'
        src = replace_body(src, sig, f'''    .locals 0
    invoke-static {{p0, p1, p2, {last}}}, {BORING}->isBoring({base}{metrics}){metrics}
    move-result-object p0
    return-object p0''')
    base = args + 'ILandroid/text/Layout$Alignment;'
    tail = metrics + 'ZLandroid/text/TextUtils$TruncateAt;I'
    sig = f'public static make({base}{tail}Z){BORING}'
    src = replace_body(src, sig, f'''    .locals 2
    move-object v0, p0
    move-object v1, p1
    move p0, p2
    move-object p1, p3
    const/high16 p2, 0x3f800000
    const/4 p3, 0x0
    invoke-static/range {{v0 .. p7}}, {BORING}->make({base}FF{tail}){BORING}
    move-result-object v0
    return-object v0''')
    sig = f'public replaceOrMake({base}{tail}Z){BORING}'
    return replace_body(src, sig, f'''    .locals 0
    invoke-static/range {{p1 .. p9}}, {BORING}->make({base}{tail}Z){BORING}
    move-result-object p0
    return-object p0''')


def theme(src):
    sig = 'obtainStyledAttributes(Landroid/util/AttributeSet;[IIIZ)Landroid/content/res/TypedArray;'
    def keys(body):
        old = 'Ljava/lang/Integer;->valueOf(I)Ljava/lang/Integer;'
        if body.count(old) != 2:
            raise ValueError('Review theme attribute keys')
        return body.replace(old, 'Lmegler/PhoneLayout;->attributeKey(I)Ljava/lang/Integer;')
    return change(src, sig, keys)


def spans(src):
    # Preserve the generic signature. v0..v4 hold the parallel span
    # arrays and count, v5..v7 are the original three query arguments.
    def query(body):
        return body[:body.index('    if-nez p3,')] + '''    iget-object v0, p0, Landroid/text/SpannableStringInternal;->mSpans:[Ljava/lang/Object;
    iget-object v1, p0, Landroid/text/SpannableStringInternal;->mStarts:[I
    iget-object v2, p0, Landroid/text/SpannableStringInternal;->mEnds:[I
    iget-object v3, p0, Landroid/text/SpannableStringInternal;->mFlags:[I
    iget v4, p0, Landroid/text/SpannableStringInternal;->mSpanCount:I
    move v5, p1
    move v6, p2
    move-object v7, p3
    invoke-static/range {v0 .. v7}, Lmegler/PhoneLayout;->spans([Ljava/lang/Object;[I[I[IIIILjava/lang/Class;)[Ljava/lang/Object;
    move-result-object v0
    return-object v0
'''
    return change(src, 'public getSpans(IILjava/lang/Class;)[Ljava/lang/Object;', query)


def border(src):
    args = 'Landroid/graphics/RectF;[FLandroid/graphics/RectF;[FLandroid/graphics/Paint;'
    return replace_body(src, f'public drawDoubleRoundRect({args})V', f'''    .locals 0
    invoke-static/range {{p0 .. p5}}, Lmegler/PhoneLayout;->border(Landroid/graphics/Canvas;{args})V
    return-void''')


def text_runs(src):
    def draw(body):
        # A colour or link may divide a single replacement (e.g. an emoji)
        # into multiple runs. Only its first segment owns the advance,
        # matching TextRuns.measure. Look up the attached wrapper's range.
        body = once(body, '    aget-object v1, v2, v0', '''    aget-object v1, v2, v0
    move-object/from16 v17, v1''')
        body = once(body, '    move-object v5, v1\n\n    check-cast v5, Landroid/text/style/ReplacementSpan;',
                    '''    move-object v5, v1
    move-object/from16 v10, v17''')
        start = body.index('    invoke-interface {v15, v5}')
        end = body.index('    float-to-int v6, v13', start)
        body = body[:start] + '''    invoke-interface {v15, v10}, Landroid/text/Spanned;->getSpanStart(Ljava/lang/Object;)I
    move-result v3
    if-eq v6, v3, :draw_replacement
    if-eq v6, v11, :draw_replacement
    move v10, v8
    goto :goto_e6
    :draw_replacement
    invoke-interface {v15, v10}, Landroid/text/Spanned;->getSpanEnd(Ljava/lang/Object;)I
    move-result v4
    move-object v7, v5
    check-cast v7, Landroid/text/style/ReplacementSpan;
    move-object v0, v7
    move-object v1, v9
    move-object/from16 v2, p1
    const/4 v5, 0x0
    invoke-virtual/range {v0 .. v5}, Landroid/text/style/ReplacementSpan;->getSize(Landroid/graphics/Paint;Ljava/lang/CharSequence;IILandroid/graphics/Paint$FontMetricsInt;)I
    move-result v0
    int-to-float v5, v0

''' + body[end:]
        # No background and no following run means no width is needed.
        return once(body, '    invoke-virtual {v7, v14, v6, v10}', '''    if-ne v10, v12, :measure
    iget v0, v7, Landroid/text/TextPaint;->bgColor:I
    if-nez v0, :measure
    const/4 v8, 0x0
    goto :cond_d1
    :measure
    invoke-virtual {v7, v14, v6, v10}''')
    return change(src, 'public static draw(Landroid/graphics/Canvas;Ljava/lang/CharSequence;IIFFIILandroid/text/TextPaint;)V', draw)


def build(apk, cp, tmp):
    src = tmp / 'smali'
    def unpack(dex, *args):
        run(['java', '-cp', cp, 'org.jf.baksmali.Main', 'd', dex, '-o', src, *args], check=True)
    for suffix, digest, edits in [
        ('', '3b797e8ea76e19330a4224f0b51068e4e5aa5dfb18e15c1272033e50452f1b6b',
         {'android/os/Message': message, 'android/os/MessageQueue': message_queue,
          'android/opengl/GLSurfaceView': gl_surface, 'android/view/View': view, 'android/view/ViewGroup': view_group,
          'android/text/Layout': layout, 'android/text/BoringLayout': boring,
          'android/text/SpannableStringInternal': spans, 'android/content/res/Resources$Theme': theme,
          'android/graphics/Canvas': border, 'android/graphics/BaseRecordingCanvas': border}),
        ('-classes2', '8741b3233b23b9e26d888bc623dbc4d71b8255ac73eed1dbb53951653d3482e5',
         {'megler/TextRuns': text_runs, 'megler/ViewRoot$ImeAnimation': keyboard})
    ]:
        data = apk.read('android/framework/megler-framework' + suffix + '.dex')
        if sha256(data).hexdigest() != digest:
            raise ValueError('Review the pinned framework')
        dex = tmp / 'framework.dex'
        dex.write_bytes(data)
        unpack(dex, '--classes', ','.join(f'L{x};' for x in edits))
        for name, edit in edits.items():
            path = src / (name + '.smali')
            path.write_text(edit(path.read_text(encoding='utf8')), encoding='utf8')
    run(['java', '-jar', os.environ['ECJ'], '-8', '-g:none', '-proc:none', '-cp',
         os.environ['ANDROID_JAR'], '-d', tmp, HERE / 'PhoneLayout.java'], check=True)
    run(['java', '-cp', os.environ['R8'], 'com.android.tools.r8.D8', '--min-api', '21',
         '--output', tmp, tmp / 'megler/PhoneLayout.class'], check=True)
    unpack(tmp / 'classes.dex')
    out = tmp / 'ui.dex'
    run(['java', '-cp', cp, 'org.jf.smali.Main', 'a', src, '-o', out], check=True)
    (HERE.parent / 'phone-ui.dex').write_bytes(out.read_bytes())


if __name__ == '__main__':
    with ZipFile(sys.argv[1]) as apk, TemporaryDirectory() as tmp:
        build(apk, sys.argv[2], Path(tmp))
