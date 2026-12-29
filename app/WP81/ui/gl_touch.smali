# Added to the pinned GLSurfaceView. Publish both axes together. Never
# change a matrix after the UI thread can see it.
.method public final meglerRenderSize(IIII)V
    .locals 1
    if-ne p1, p3, :scaled
    if-ne p2, p4, :scaled
    const/4 v0, 0x0
    goto :publish
    :scaled
    new-instance v0, Landroid/graphics/Matrix;
    invoke-direct {v0}, Landroid/graphics/Matrix;-><init>()V
    int-to-float p1, p1
    int-to-float p2, p2
    int-to-float p3, p3
    int-to-float p4, p4
    div-float/2addr p3, p1
    div-float/2addr p4, p2
    invoke-virtual {v0, p3, p4}, Landroid/graphics/Matrix;->setScale(FF)V
    :publish
    iput-object v0, p0, Landroid/opengl/GLSurfaceView;->phoneScale:Landroid/graphics/Matrix;
    return-void
.end method

# ViewGroup has already handled hit testing, scrolling and the surface's
# position. Transform only the local coordinates on a private event,
# including all pointers and historical samples. Raw coordinates stay global.
.method public dispatchTouchEvent(Landroid/view/MotionEvent;)Z
    .locals 3
    invoke-virtual {p1}, Landroid/view/MotionEvent;->getActionMasked()I
    move-result v0
    if-nez v0, :dispatch
    const/4 v1, 0x1
    iput-boolean v1, p0, Landroid/opengl/GLSurfaceView;->phoneTouch:Z
    :dispatch
    iget-object v1, p0, Landroid/opengl/GLSurfaceView;->phoneScale:Landroid/graphics/Matrix;
    if-nez v1, :scaled
    invoke-super {p0, p1}, Landroid/view/SurfaceView;->dispatchTouchEvent(Landroid/view/MotionEvent;)Z
    move-result v1
    goto :done
    :scaled
    invoke-static {p1}, Landroid/view/MotionEvent;->obtain(Landroid/view/MotionEvent;)Landroid/view/MotionEvent;
    move-result-object v2
    invoke-virtual {v2, v1}, Landroid/view/MotionEvent;->transform(Landroid/graphics/Matrix;)V
    invoke-super {p0, v2}, Landroid/view/SurfaceView;->dispatchTouchEvent(Landroid/view/MotionEvent;)Z
    move-result v1
    invoke-virtual {v2}, Landroid/view/MotionEvent;->recycle()V
    :done
    if-nez v0, :end_action
    if-nez v1, :return
    goto :clear
    :end_action
    const/4 v2, 0x1
    if-eq v0, v2, :clear
    const/4 v2, 0x3
    if-ne v0, v2, :return
    :clear
    const/4 v2, 0x0
    iput-boolean v2, p0, Landroid/opengl/GLSurfaceView;->phoneTouch:Z
    :return
    return v1
.end method
