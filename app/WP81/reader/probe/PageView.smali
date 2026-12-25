.class public Lmegler/test/hello/PageView;
.super Lcom/davemorrissey/labs/subscaleview/SubsamplingScaleImageView;
.method public constructor <init>(Landroid/content/Context;)V
.registers 2
invoke-direct {p0,p1}, Lcom/davemorrissey/labs/subscaleview/SubsamplingScaleImageView;-><init>(Landroid/content/Context;)V
return-void
.end method
.method public onReady()V
.registers 3
const-string v0, "ReaderProbe"
const-string v1, "PASS onReady"
invoke-static {v0,v1}, Landroid/util/Log;->i(Ljava/lang/String;Ljava/lang/String;)I
invoke-super {p0}, Lcom/davemorrissey/labs/subscaleview/SubsamplingScaleImageView;->onReady()V
return-void
.end method
.method public onImageLoaded()V
.registers 3
const-string v0, "ReaderProbe"
const-string v1, "PASS onImageLoaded"
invoke-static {v0,v1}, Landroid/util/Log;->i(Ljava/lang/String;Ljava/lang/String;)I
invoke-super {p0}, Lcom/davemorrissey/labs/subscaleview/SubsamplingScaleImageView;->onImageLoaded()V
return-void
.end method
