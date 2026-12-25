.class public Lmegler/test/hello/MainActivity;
.super Landroid/app/Activity;
.method public constructor <init>()V
.registers 1
invoke-direct {p0}, Landroid/app/Activity;-><init>()V
return-void
.end method
.method protected onCreate(Landroid/os/Bundle;)V
.registers 7
invoke-super {p0,p1}, Landroid/app/Activity;->onCreate(Landroid/os/Bundle;)V
new-instance v0, Lmegler/test/hello/PageView;
invoke-direct {v0,p0}, Lmegler/test/hello/PageView;-><init>(Landroid/content/Context;)V
invoke-virtual {p0,v0}, Landroid/app/Activity;->setContentView(Landroid/view/View;)V
sget-object v1,Lcom/davemorrissey/labs/subscaleview/ImageSource;->Companion:Lcom/davemorrissey/labs/subscaleview/ImageSource$Companion;
const-string v2,"file:///sdcard/Download/page.webp"
invoke-static {v2}, Landroid/net/Uri;->parse(Ljava/lang/String;)Landroid/net/Uri;
move-result-object v2
invoke-virtual {v1,v2}, Lcom/davemorrissey/labs/subscaleview/ImageSource$Companion;->uri(Landroid/net/Uri;)Lcom/davemorrissey/labs/subscaleview/ImageSource$Uri;
move-result-object v3
invoke-virtual {v0,v3}, Lcom/davemorrissey/labs/subscaleview/SubsamplingScaleImageView;->setImage(Lcom/davemorrissey/labs/subscaleview/ImageSource;)V
const-string v0,"ReaderProbe"
const-string v1,"Preparing"
invoke-static {v0,v1}, Landroid/util/Log;->i(Ljava/lang/String;Ljava/lang/String;)I
return-void
.end method
