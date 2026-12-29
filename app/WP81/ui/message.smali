# A queued message holds FLAG_IN_USE (1). FLAG_ASYNCHRONOUS (2) is
# independent and survives a copy. Megler doesn't pool Message objects.
.method isInUse()Z
    .locals 1
    iget v0, p0, Landroid/os/Message;->flags:I
    and-int/lit8 v0, v0, 0x1
    return v0
.end method

.method markInUse()V
    .locals 1
    iget v0, p0, Landroid/os/Message;->flags:I
    or-int/lit8 v0, v0, 0x1
    iput v0, p0, Landroid/os/Message;->flags:I
    return-void
.end method

.method recycleUnchecked()V
    .locals 2
    const/4 v0, 0x1
    iput v0, p0, Landroid/os/Message;->flags:I
    const/4 v0, -0x1
    iput v0, p0, Landroid/os/Message;->sendingUid:I
    iput v0, p0, Landroid/os/Message;->workSourceUid:I
    const/4 v0, 0x0
    iput v0, p0, Landroid/os/Message;->what:I
    iput v0, p0, Landroid/os/Message;->arg1:I
    iput v0, p0, Landroid/os/Message;->arg2:I
    iput-object v0, p0, Landroid/os/Message;->obj:Ljava/lang/Object;
    iput-object v0, p0, Landroid/os/Message;->target:Landroid/os/Handler;
    iput-object v0, p0, Landroid/os/Message;->callback:Ljava/lang/Runnable;
    iput-object v0, p0, Landroid/os/Message;->next:Landroid/os/Message;
    iput-object v0, p0, Landroid/os/Message;->data:Landroid/os/Bundle;
    iput-object v0, p0, Landroid/os/Message;->replyTo:Landroid/os/Messenger;
    const-wide/16 v0, 0x0
    iput-wide v0, p0, Landroid/os/Message;->when:J
    return-void
.end method
