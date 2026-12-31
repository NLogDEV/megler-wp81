"""Build the WP8.1 UI overlay from the same two checked DEX files as package.py."""
import os
import re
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


def popup_row(src):
    def style(body):
        title = '    invoke-virtual {v0, v1}, Landroid/widget/TextView;->setText(Ljava/lang/CharSequence;)V'
        return once(body, title, title + """
    invoke-static {p2, v0, p1}, Lmegler/PhoneLayout;->styleEditAction(Landroid/view/View;Landroid/widget/TextView;Landroid/view/MenuItem;)V""")
    return change(src, 'public getView(ILandroid/view/View;Landroid/view/ViewGroup;)Landroid/view/View;', style)


def manifest(src):
    # Resolve implied permissions once, after the base and all splits.
    def finish(body):
        done = '    sput-object v1, Lmegler/Manifest;->sSplit:Ljava/lang/String;'
        return once(body, done, done + """
    sget-object v1, Lmegler/Manifest;->permissions:Ljava/util/ArrayList;
    sget v2, Landroid/os/Build$VERSION;->SDK_INT:I
    invoke-static {v1, v2}, Lmegler/PhoneLayout;->storagePermissions(Ljava/util/ArrayList;I)V""")
    return change(src, 'public static declared-synchronized read()V', finish)


def texture_view(src):
    # Upstream ab432126c. Virtual invalidation can enter a subclass before
    # its constructor has installed the player or camera.
    for method in ('setSurfaceTexture(Landroid/graphics/SurfaceTexture;)V',
                   'setTransform(Landroid/graphics/Matrix;)V'):
        src = change(src, 'public ' + method, lambda body: once(body,
            'invoke-virtual {p0}, Landroid/view/TextureView;->invalidate()V',
            'invoke-super {p0}, Landroid/view/View;->invalidate()V'))
    src = replace_body(src, 'public setOpaque(Z)V', """
    .locals 1
    iget-boolean v0, p0, Landroid/view/TextureView;->mOpaque:Z
    if-eq v0, p1, :done
    iput-boolean p1, p0, Landroid/view/TextureView;->mOpaque:Z
    iget-object v0, p0, Landroid/view/TextureView;->mTexture:Landroid/graphics/SurfaceTexture;
    if-eqz v0, :done
    iget-boolean v0, p0, Landroid/view/TextureView;->mAvailable:Z
    if-eqz v0, :done
    invoke-virtual {p0}, Landroid/view/TextureView;->invalidate()V
    :done
    return-void""")
    return replace_body(src, 'public setLayerPaint(Landroid/graphics/Paint;)V', """
    .locals 1
    iget-object v0, p0, Landroid/view/TextureView;->mLayerPaint:Landroid/graphics/Paint;
    if-eq v0, p1, :done
    iput-object p1, p0, Landroid/view/TextureView;->mLayerPaint:Landroid/graphics/Paint;
    invoke-virtual {p0}, Landroid/view/TextureView;->invalidate()V
    :done
    return-void""")


def clip_description(src):
    src = once(src, '# instance fields', '# instance fields\n.field private phoneTimestamp:J')
    src = replace_body(src, 'public getTimestamp()J', """
    .locals 2
    iget-wide v0, p0, Landroid/content/ClipDescription;->phoneTimestamp:J
    return-wide v0""")
    return replace_body(src, 'public setTimestamp(J)V', """
    .locals 0
    iput-wide p1, p0, Landroid/content/ClipDescription;->phoneTimestamp:J
    return-void""")


def clipboard(src):
    src = replace_body(src, 'private static native stamp(Landroid/content/ClipDescription;J)V', """
    .locals 0
    invoke-virtual {p0, p1, p2}, Landroid/content/ClipDescription;->setTimestamp(J)V
    return-void""")
    src = replace_body(src, 'private static native sendText(Ljava/lang/String;)V', """
    .locals 0
    invoke-static {p0}, Lmegler/Native;->setClipboard(Ljava/lang/String;)V
    return-void""")
    return src.replace('.method private static native stamp(', '.method private static stamp(').replace(
        '.method private static native sendText(', '.method private static sendText(')


def text_view(src):
    # Keep framework word selection, password checks and app long-click
    # handlers. Delay the popup only for an actual finger on the text.
    src = once(src, '# instance fields', """# instance fields
.field private phoneSelection:Lmegler/PhoneSelection;""")
    def press(body):
        menu = '    invoke-direct {p0}, Landroid/widget/TextView;->showTextMenu()Z'
        return once(body, menu + '\n\n    move-result v0', """
    invoke-virtual {p0}, Landroid/view/View;->isPressed()Z
    move-result v0
    if-eqz v0, :phone_menu
    invoke-virtual {p0}, Landroid/widget/TextView;->canCopy()Z
    move-result v0
    if-eqz v0, :phone_menu
    new-instance v0, Lmegler/PhoneSelection;
    iget v1, p0, Landroid/widget/TextView;->mDownX:F
    iget v2, p0, Landroid/widget/TextView;->mDownY:F
    invoke-direct {v0, p0, v1, v2}, Lmegler/PhoneSelection;-><init>(Landroid/widget/TextView;FF)V
    iput-object v0, p0, Landroid/widget/TextView;->phoneSelection:Lmegler/PhoneSelection;
    const/4 v0, 0x1
    goto :phone_pressed
    :phone_menu
""" + menu + """
    move-result v0
    :phone_pressed""")

    def touch(body):
        # Let View finish its press/ripple bookkeeping on UP and CANCEL.
        mark = '    iget-boolean v3, p0, Landroid/widget/TextView;->mTextLongPress:Z'
        return once(body, mark, """    iget-object v3, p0, Landroid/widget/TextView;->phoneSelection:Lmegler/PhoneSelection;
    if-eqz v3, :phone_normal
    const/4 v4, 0x2
    if-ne v0, v4, :phone_finish
    invoke-virtual {v3, p0, p1}, Lmegler/PhoneSelection;->move(Landroid/widget/TextView;Landroid/view/MotionEvent;)V
    const/4 v4, 0x1
    return v4

    :phone_finish
    iput-object v1, p0, Landroid/widget/TextView;->phoneSelection:Lmegler/PhoneSelection;
    const/4 v4, 0x1
    if-ne v0, v4, :phone_normal
    invoke-virtual {v3, p0, p1}, Lmegler/PhoneSelection;->move(Landroid/widget/TextView;Landroid/view/MotionEvent;)V
    invoke-direct {p0}, Landroid/widget/TextView;->showTextMenu()Z
    return v4

    :phone_normal
""" + mark)
    src = change(src, 'public performLongClick()Z', press)
    return change(src, 'public onTouchEvent(Landroid/view/MotionEvent;)Z', touch)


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
.field private volatile phoneScale:Landroid/graphics/Matrix;''')
    return src + '\n' + (HERE / 'gl_touch.smali').read_text()


def gesture_handler(src):
    return once(src,
        "    invoke-interface {p1, v0}, Landroid/view/GestureDetector$OnGestureListener;->onLongPress(Landroid/view/MotionEvent;)V",
        """    invoke-static {}, Landroid/app/ActivityThread;->currentPackageName()Ljava/lang/String;

    move-result-object v1

    invoke-static {p1, v0, v1}, Lmegler/PhoneLayout;->dispatchLongPress(Landroid/view/GestureDetector$OnGestureListener;Landroid/view/MotionEvent;Ljava/lang/String;)V""")


def gesture_detector(src):
    # v5 is reassigned immediately after the callback in the pinned DEX.
    return once(src,
        "    invoke-interface {v1, p1}, Landroid/view/GestureDetector$OnGestureListener;->onSingleTapUp(Landroid/view/MotionEvent;)Z",
        """    invoke-static {}, Landroid/app/ActivityThread;->currentPackageName()Ljava/lang/String;

    move-result-object v5

    invoke-static {v1, p1, v5}, Lmegler/PhoneLayout;->dispatchTap(Landroid/view/GestureDetector$OnGestureListener;Landroid/view/MotionEvent;Ljava/lang/String;)Z""")


def decor(src):
    # Record just the normal screen path. A RecordingCanvas re-enters draw
    # here, as do screenshots and software canvases, and must draw directly.
    src = change(src, 'public draw(Landroid/graphics/Canvas;)V', lambda s: once(s,
        '    :cond_16', '''    :cond_16
    instance-of v0, p1, Lmegler/ViewRoot$ScreenCanvas;
    if-eqz v0, :direct
    invoke-virtual {p1}, Landroid/graphics/Canvas;->isHardwareAccelerated()Z
    move-result v0
    if-eqz v0, :direct
    invoke-virtual {p0, p1}, Landroid/view/View;->phoneDrawWindow(Landroid/graphics/Canvas;)Z
    move-result v0
    if-eqz v0, :direct
    return-void
    :direct'''))
    # Avoid collecting a stack trace from the layout loop.
    return replace_body(src, 'public invalidate()V', '''    .locals 0
    invoke-super {p0}, Landroid/widget/FrameLayout;->invalidate()V
    return-void''')


def damage(body):
    # Only lend the main thread its scratch box. Restore it at every exit
    # after checkout. A nested or background invalidation gets its own box.
    start = body.index('    new-instance p5, Landroid/graphics/RectF;')
    end = body.index('    move-object p1, p0', start)
    return body[:start] + '''    invoke-static {p1, p2, p3, p4}, Lmegler/PhoneLayout;->damageBox(FFFF)Landroid/graphics/RectF;
    move-result-object p5
    :box_start
''' + body[end:].replace('    return-void', '    goto :release_box') + '''
    :box_end
    .catchall {:box_start .. :box_end} :box_error
    :release_box
    invoke-static {p5}, Lmegler/PhoneLayout;->releaseBox(Landroid/graphics/RectF;)V
    return-void
    :box_error
    move-exception v0
    invoke-static {p5}, Lmegler/PhoneLayout;->releaseBox(Landroid/graphics/RectF;)V
    throw v0
'''


def draw_children(body):
    # Keep a snapshot across callbacks that add or remove children. A single
    # child lives in v6. Ordinary flat groups need no order array or sort.
    start = body.index('    invoke-virtual {v2}, [Landroid/view/View;->clone()')
    end = body.index('    new-array v4, v1, [I', start)
    body = body[:start] + '''    const/4 v5, 0x0
    if-eqz v1, :cond_ac
    iget-boolean v3, p0, Landroid/view/ViewGroup;->mChildrenDrawingOrder:Z
    if-nez v3, :snapshot
    const/4 v6, 0x1
    if-ne v1, v6, :snapshot
    invoke-static {}, Lmegler/PhoneSettings;->debugLayout()Z
    move-result v6
    if-nez v6, :snapshot
    const/4 v4, 0x0
    goto :cond_8c

    :snapshot
    new-array v6, v1, [Landroid/view/View;
    invoke-static {v2, v5, v6, v5, v1}, Ljava/lang/System;->arraycopy(Ljava/lang/Object;ILjava/lang/Object;II)V
    move-object v2, v6
    if-nez v3, :ordered
    invoke-static {v2}, Lmegler/PhoneLayout;->flat([Landroid/view/View;)Z
    move-result v6
    if-eqz v6, :ordered
    const/4 v4, 0x0
    goto :cond_8c

    :ordered
''' + body[end:]
    return once(body, '    .line 594\n    aget v6, v4, v3', '''    move v6, v3
    if-eqz v4, :child
    aget v6, v4, v3
    :child''')


def view(src):
    src = change(src, 'final meglerDamage(FFFFZ)V', damage)
    # Coalesce repeated whole-group invalidations until recording. A
    # changed child can be blank in the old list, so looking only for
    # existing text commands would miss the first bind.
    src = once(src, '.field private mMeglerListValid:Z', """.field private mMeglerListValid:Z
.field private phoneGroupDirty:Z""")
    src = change(src, 'private invalidateMegler()V', lambda s: once(s,
        '    .line 1261', """    instance-of v0, p0, Landroid/view/ViewGroup;
    if-eqz v0, :invalidate
    iput-boolean v0, p0, Landroid/view/View;->phoneGroupDirty:Z
    :invalidate
    .line 1261"""))
    src = change(src, 'private meglerRecord(Landroid/graphics/RenderNode;II)V', lambda s: once(s,
        '    .line 1624', """    iget-boolean v1, p0, Landroid/view/View;->phoneGroupDirty:Z
    if-eqz v1, :record
    iput-boolean v0, p0, Landroid/view/View;->phoneGroupDirty:Z
    invoke-static {}, Lmegler/ViewRoot;->meglerNodeDamage()Z
    move-result v1
    if-eqz v1, :record
    move-object v1, p0
    check-cast v1, Landroid/view/ViewGroup;
    invoke-static {v1}, Lmegler/PhoneLayout;->refreshMessages(Landroid/view/ViewGroup;)V
    :record
    .line 1624"""))
    src += """
.method public final phoneRefreshMessage()V
    .locals 1
    const/4 v0, 0x0
    iput-boolean v0, p0, Landroid/view/View;->phoneGroupDirty:Z
    iget-boolean v0, p0, Landroid/view/View;->mMeglerListValid:Z
    if-eqz v0, :done
    invoke-direct {p0}, Landroid/view/View;->phoneRefreshList()V
    :done
    return-void
.end method
"""
    # Clean, identical measure requests have no work. Keep every forced
    # measure, including unchanged specs on a rebound chat row.
    src = change(src, 'public final measure(II)V', lambda s: once(s,
        '    :cond_13\n    move v1, v2', '''    :cond_13
    if-nez v0, :cond_18
    return-void'''))
    # The root normally bypasses drawFromParent. Give it the same node
    # comparison as its children so a repeated window invalidate can be
    # resolved by the frame walk, without dropping changed child lists.
    src += '''
.method public final phoneDrawWindow(Landroid/graphics/Canvas;)Z
    .locals 2
    invoke-static {}, Lmegler/ViewRoot;->meglerNodeDamage()Z
    move-result v0
    if-eqz v0, :fallback
    invoke-virtual {p0}, Landroid/view/View;->getWidth()I
    move-result v0
    if-lez v0, :fallback
    invoke-virtual {p0}, Landroid/view/View;->getHeight()I
    move-result v1
    if-lez v1, :fallback
    invoke-direct {p0, p1, v0, v1}, Landroid/view/View;->meglerDrawList(Landroid/graphics/Canvas;II)V
    const/4 v0, 0x1
    return v0
    :fallback
    const/4 v0, 0x0
    return v0
.end method
'''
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
    src = change(src, 'protected dispatchDraw(Landroid/graphics/Canvas;)V', draw_children)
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
    # Only centered and trailing alignments consume the measured width.
    # Check the effective paragraph alignment so spans still take priority.
    def position(body):
        start = body.index('    .line 181')
        end = body.index('    .line 183', start)
        return body[:start] + '''    :goto_70
    invoke-virtual {v13, v11}, Landroid/text/Layout;->getParagraphAlignment(I)Landroid/text/Layout$Alignment;
    move-result-object v1
    sget-object v0, Landroid/text/Layout$Alignment;->ALIGN_CENTER:Landroid/text/Layout$Alignment;
    if-eq v1, v0, :width
    sget-object v0, Landroid/text/Layout$Alignment;->ALIGN_OPPOSITE:Landroid/text/Layout$Alignment;
    if-eq v1, v0, :width
    sget-object v0, Landroid/text/Layout$Alignment;->ALIGN_RIGHT:Landroid/text/Layout$Alignment;
    if-eq v1, v0, :width
    const/4 v0, 0x0
    goto :positioned
    :width
    iget-object v0, v13, Landroid/text/Layout;->mPaint:Landroid/text/TextPaint;
    invoke-static {v7, v6, v5, v0}, Lmegler/TextRuns;->measure(Ljava/lang/CharSequence;IILandroid/text/TextPaint;)F
    move-result v0
    invoke-virtual {v13}, Landroid/text/Layout;->getEllipsizedWidth()I
    move-result v2
    int-to-float v2, v2
    sub-float v0, v2, v0
    sget-object v2, Landroid/text/Layout$Alignment;->ALIGN_CENTER:Landroid/text/Layout$Alignment;
    if-ne v1, v2, :positioned
    const/high16 v2, 0x40000000
    div-float/2addr v0, v2
    :positioned
''' + body[end:]
    src = change(src, 'public drawText(Landroid/graphics/Canvas;II)V', position)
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
    # API 33 also exposes a direct constructor (used by RedReader).
    src += f'''
.method public constructor <init>({base}FF{tail}Z)V
    .locals 0
    invoke-direct/range {{p0 .. p10}}, {BORING}-><init>({base}FF{tail})V
    return-void
.end method
'''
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


def typed_array(src):
    src = once(src, '# instance fields', """# instance fields
.field private phoneSpares:[Landroid/util/TypedValue;
.field private phonePeeked:Z""")
    src = change(src, 'constructor <init>(Landroid/content/res/Resources;Landroid/content/res/Resources$Theme;I)V',
                 lambda b: once(b, '    return-void', """
    invoke-static {p3}, Lmegler/PhoneAttributes;->take(I)[Landroid/util/TypedValue;
    move-result-object v0
    iput-object v0, p0, Landroid/content/res/TypedArray;->phoneSpares:[Landroid/util/TypedValue;
    return-void"""))
    # Keep the pinned copy and index insertion logic. Reuse just the
    # destination object, once, and only if this slot was present last time.
    def fill(body):
        begin = body.index('    new-instance v0, Landroid/util/TypedValue;')
        copy = body.index('    invoke-virtual {v0, p2}, Landroid/util/TypedValue;->setTo')
        return body[:begin] + """    iget-object v1, p0, Landroid/content/res/TypedArray;->phoneSpares:[Landroid/util/TypedValue;
    if-eqz v1, :fresh
    aget-object v0, v1, p1
    if-eqz v0, :fresh
    const/4 v2, 0x0
    aput-object v2, v1, p1
    goto :copy_value
    :fresh
""" + body[begin:copy] + '    :copy_value\n' + body[copy:]
    src = change(src, 'set(ILandroid/util/TypedValue;)V', fill)
    src = change(src, 'public peekValue(I)Landroid/util/TypedValue;', lambda b: once(
        b, '    return-object p1', """    if-eqz p1, :done
    const/4 v0, 0x1
    iput-boolean v0, p0, Landroid/content/res/TypedArray;->phonePeeked:Z
    :done
    return-object p1"""))
    return replace_body(src, 'public recycle()V', """
    .locals 5
    iget-boolean v0, p0, Landroid/content/res/TypedArray;->mRecycled:Z
    if-nez v0, :done
    const/4 v0, 0x1
    iput-boolean v0, p0, Landroid/content/res/TypedArray;->mRecycled:Z
    iget-boolean v0, p0, Landroid/content/res/TypedArray;->phonePeeked:Z
    if-nez v0, :done
    iget-object v0, p0, Landroid/content/res/TypedArray;->phoneSpares:[Landroid/util/TypedValue;
    iget-object v1, p0, Landroid/content/res/TypedArray;->mValues:[Landroid/util/TypedValue;
    iget-object v2, p0, Landroid/content/res/TypedArray;->mIndices:[I
    iget v3, p0, Landroid/content/res/TypedArray;->mIndexCount:I
    const/4 v4, 0x0
    iput-object v4, p0, Landroid/content/res/TypedArray;->phoneSpares:[Landroid/util/TypedValue;
    invoke-static {v0, v1, v2, v3}, Lmegler/PhoneAttributes;->give([Landroid/util/TypedValue;[Landroid/util/TypedValue;[II)V
    :done
    return-void""")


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


def reader(src):
    # Reuse the pinned queue's lock, capacity and free list. Leave the camera
    # entry point restricted to NV21/YUV. Dimensions are final on this reader.
    signature = 'public meglerDequeue()Ljava/nio/ByteBuffer;'
    def dequeue(body):
        checked = body.index('    iget v1, p0, Landroid/media/ImageReader;->mFormat:I')
        queue = body.index('    .line 146')
        body = body[:checked] + body[queue:]
        # Charge the slot only after a successful allocation. The reader
        # lock is held throughout, so an allocation failure leaks no slot.
        charge = body.index('    iget v1, p0, Landroid/media/ImageReader;->mDequeued:I', body.index('    :cond_3f'))
        free = body.index('    .line 154')
        body = body[:charge] + '''    move v1, p1
''' + body[free:]
        fresh = body.index('    :cond_3f')
        acquire = body[fresh:]
        for register in ('v1', 'v3'):
            ret = '    monitor-exit v0\n\n    return-object ' + register
            acquire = once(acquire, ret, '''    iget v2, p0, Landroid/media/ImageReader;->mDequeued:I
    add-int/lit8 v2, v2, 0x1
    iput v2, p0, Landroid/media/ImageReader;->mDequeued:I
''' + ret)
        body = body[:fresh] + acquire
        return body.replace('public meglerDequeue()', 'private phoneDequeue(I)').replace(
            '.registers 6', '.locals 5')
    src = change(src, signature, dequeue)
    return src + '\n' + (HERE / 'reader.smali').read_text()


def image(src):
    src = replace_body(src, 'public getPlaneCount()I', '''    .locals 2
    invoke-virtual {p0}, Landroid/media/ImageReader$MeglerImage;->getFormat()I
    move-result v0
    const/4 v1, 0x1
    if-eq v0, v1, :done
    const/4 v1, 0x3
    :done
    return v1''')
    return change(src, 'public getPlanes()[Landroid/media/Image$Plane;', lambda s: once(s,
        '    div-int/lit8 v2, v1, 0x2', '''    invoke-virtual {p0}, Landroid/media/ImageReader$MeglerImage;->getPlaneCount()I
    move-result v2
    const/4 v3, 0x1
    if-ne v2, v3, :yuv
    new-array v3, v3, [Landroid/media/Image$Plane;
    mul-int/lit8 v1, v1, 0x4
    mul-int/lit8 v0, v0, 0x4
    const/4 v5, 0x0
    invoke-direct {p0, v5, v1}, Landroid/media/ImageReader$MeglerImage;->part(II)Ljava/nio/ByteBuffer;
    move-result-object v6
    new-instance v4, Landroid/media/ImageReader$MeglerPlane;
    const/4 v7, 0x4
    invoke-direct {v4, v6, v0, v7}, Landroid/media/ImageReader$MeglerPlane;-><init>(Ljava/nio/ByteBuffer;II)V
    aput-object v4, v3, v5
    iput-object v3, p0, Landroid/media/ImageReader$MeglerImage;->mPlanes:[Landroid/media/Image$Plane;
    goto :cond_42
    :yuv
    div-int/lit8 v2, v1, 0x2'''))


def renderer(pinned, compiled):
    """Leave unmodified signatures, constructors and their property maps intact."""
    fields = re.findall(r'^\.field (?:.*? )?phone\w+:.*$', compiled, re.M)
    pinned = once(pinned, '# instance fields', '# instance fields\n' + '\n'.join(fields))
    for method in re.findall(r'^\.method .*?^\.end method', compiled, re.M | re.S):
        signature = method.split('\n', 1)[0][len('.method '):]
        if 'constructor ' in signature:
            continue
        if signature.startswith('phone') or signature.startswith('private phone'):
            pinned += '\n' + method + '\n'
        else:
            pinned = change(pinned, signature, lambda _: method[:-len('.end method')])
    return pinned


def build(apk, cp, tmp):
    src = tmp / 'smali'
    renderers = ['android/graphics/HardwareRenderer', 'android/graphics/HardwareRenderer$FrameRenderRequest']
    def unpack(dex, *args):
        run(['java', '-cp', cp, 'org.jf.baksmali.Main', 'd', dex, '-o', src, *args], check=True)
    for suffix, digest, edits in [
        ('', '3b797e8ea76e19330a4224f0b51068e4e5aa5dfb18e15c1272033e50452f1b6b',
         {'android/media/ImageReader': reader, 'android/media/ImageReader$MeglerImage': image,
          'android/content/ClipDescription': clip_description, 'android/view/TextureView': texture_view,
          'android/os/Message': message, 'android/os/MessageQueue': message_queue,
          'android/opengl/GLSurfaceView': gl_surface, 'android/view/View': view, 'android/view/ViewGroup': view_group,
          'android/view/GestureDetector': gesture_detector, 'android/view/GestureDetector$1': gesture_handler,
          'android/text/Layout': layout, 'android/text/BoringLayout': boring,
          'android/content/res/TypedArray': typed_array,
          'android/text/SpannableStringInternal': spans, 'android/content/res/Resources$Theme': theme,
          'android/graphics/Canvas': border, 'android/graphics/BaseRecordingCanvas': border}),
        ('-classes2', '8741b3233b23b9e26d888bc623dbc4d71b8255ac73eed1dbb53951653d3482e5',
         {'android/widget/TextView': text_view, 'android/widget/PopupMenu$1': popup_row,
          'megler/Manifest': manifest,
          'megler/DecorView': decor, 'megler/TextRuns': text_runs, 'megler/ViewRoot$ImeAnimation': keyboard})
    ]:
        data = apk.read('android/framework/megler-framework' + suffix + '.dex')
        if sha256(data).hexdigest() != digest:
            raise ValueError('Review the pinned framework')
        dex = tmp / 'framework.dex'
        dex.write_bytes(data)
        if not suffix:
            edits.update({key: lambda s: s for key in renderers})
        unpack(dex, '--classes', ','.join(f'L{x};' for x in edits))
        for name, edit in edits.items():
            path = src / (name + '.smali')
            path.write_text(edit(path.read_text(encoding='utf8')), encoding='utf8')
    run(['java', '-jar', os.environ['ECJ'], '-8', '-g:none', '-proc:none', '-cp',
         os.environ['ANDROID_JAR'], '-d', tmp, *sorted(HERE.glob('*.java')), *sorted((HERE / 'stubs').glob('*.java'))], check=True)
    run(['java', '-cp', os.environ['R8'], 'com.android.tools.r8.D8', '--min-api', '21',
         '--lib', os.environ['ANDROID_JAR'], '--output', tmp, tmp / 'megler/PhoneLayout.class', tmp / 'megler/PhoneSelection.class',
         tmp / 'megler/PhoneAttributes.class',
         *sorted((tmp / 'android/content').glob('ClipboardManager*.class')),
         *sorted((tmp / 'android/graphics').glob('HardwareRenderer*.class'))], check=True)
    pinned = {key: (src / (key + '.smali')).read_text() for key in renderers}
    unpack(tmp / 'classes.dex')
    manager = src / 'android/content/ClipboardManager.smali'
    manager.write_text(clipboard(manager.read_text()))
    helper = src / 'megler/PhoneLayout.smali'
    helper.write_text(once(helper.read_text(),
        '.method private static native refreshMessage(Landroid/view/View;)V',
        """.method private static refreshMessage(Landroid/view/View;)V
    .locals 0
    invoke-virtual {p0}, Landroid/view/View;->phoneRefreshMessage()V
    return-void"""))
    for key, original in pinned.items():
        path = src / (key + '.smali')
        path.write_text(renderer(original, path.read_text()))
    out = tmp / 'ui.dex'
    run(['java', '-cp', cp, 'org.jf.smali.Main', 'a', src, '-o', out], check=True)
    (HERE.parent / 'phone-ui.dex').write_bytes(out.read_bytes())


if __name__ == '__main__':
    with ZipFile(sys.argv[1]) as apk, TemporaryDirectory() as tmp:
        build(apk, sys.argv[2], Path(tmp))
