# Camera input stays in the pinned NV21 format.
.method public meglerDequeue()Ljava/nio/ByteBuffer;
    .locals 2
    iget v0, p0, Landroid/media/ImageReader;->mFormat:I
    const/16 v1, 0x23
    if-eq v0, v1, :yuv
    const/16 v1, 0x11
    if-eq v0, v1, :yuv
    const/4 v0, 0x0
    return-object v0
    :yuv
    iget v0, p0, Landroid/media/ImageReader;->mWidth:I
    iget v1, p0, Landroid/media/ImageReader;->mHeight:I
    mul-int/2addr v0, v1
    mul-int/lit8 v0, v0, 0x3
    div-int/lit8 v0, v0, 0x2
    invoke-direct {p0, v0}, Landroid/media/ImageReader;->phoneDequeue(I)Ljava/nio/ByteBuffer;
    move-result-object v0
    return-object v0
.end method

# A packed RGBA_8888 plane, four bytes per pixel. Reject overflow before
# taking a slot or allocating a buffer.
.method public phoneDequeueRgba()Ljava/nio/ByteBuffer;
    .locals 4
    iget v0, p0, Landroid/media/ImageReader;->mFormat:I
    const/4 v1, 0x1
    if-ne v0, v1, :reject
    iget v0, p0, Landroid/media/ImageReader;->mWidth:I
    iget v1, p0, Landroid/media/ImageReader;->mHeight:I
    int-to-long v2, v1
    int-to-long v0, v0
    mul-long/2addr v0, v2
    const-wide/32 v2, 0x1fffffff
    cmp-long v2, v0, v2
    if-gtz v2, :reject
    long-to-int v0, v0
    mul-int/lit8 v0, v0, 0x4
    invoke-direct {p0, v0}, Landroid/media/ImageReader;->phoneDequeue(I)Ljava/nio/ByteBuffer;
    move-result-object v0
    return-object v0
    :reject
    const/4 v0, 0x0
    return-object v0
.end method
