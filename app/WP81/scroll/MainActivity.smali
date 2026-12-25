.class public Lmegler/test/hello/MainActivity;
.super Landroid/app/Activity;

.method public constructor <init>()V
    .registers 1
    invoke-direct {p0}, Landroid/app/Activity;-><init>()V
    return-void
.end method

# Fling a one-screen viewport from just inside each edge. Check the
# instantaneous offset before a spring-back can conceal an excursion.
.method private edge(II)V
    .locals 8
    new-instance v0, Landroid/widget/ScrollView;
    invoke-direct {v0,p0}, Landroid/widget/ScrollView;-><init>(Landroid/content/Context;)V
    new-instance v1, Landroid/view/View;
    invoke-direct {v1,p0}, Landroid/view/View;-><init>(Landroid/content/Context;)V
    const/16 v2, 200
    const/16 v3, 1100
    invoke-virtual {v0,v1,v2,v3}, Landroid/view/ViewGroup;->addView(Landroid/view/View;II)V
    const/4 v4, 0
    const/16 v5, 300
    invoke-virtual {v0,v4,v4,v2,v5}, Landroid/view/View;->layout(IIII)V
    invoke-virtual {v1,v4,v4,v2,v3}, Landroid/view/View;->layout(IIII)V
    invoke-virtual {v0,v4,p1}, Landroid/widget/ScrollView;->scrollTo(II)V
    invoke-virtual {v0,p2}, Landroid/widget/ScrollView;->fling(I)V
    const/4 v5, 6
    :loop
    const-wide/16 v6, 16
    invoke-static {v6,v7}, Landroid/os/SystemClock;->sleep(J)V
    invoke-virtual {v0}, Landroid/widget/ScrollView;->computeScroll()V
    invoke-virtual {v0}, Landroid/view/View;->getScrollY()I
    move-result v3
    const-string v2, "EdgeProbe"
    invoke-static {v3}, Ljava/lang/Integer;->toString(I)Ljava/lang/String;
    move-result-object v1
    invoke-static {v2,v1}, Landroid/util/Log;->i(Ljava/lang/String;Ljava/lang/String;)I
    add-int/lit8 v5,v5,-1
    if-gtz v5, :loop
    return-void
.end method

.method protected onCreate(Landroid/os/Bundle;)V
    .locals 3
    invoke-super {p0,p1}, Landroid/app/Activity;->onCreate(Landroid/os/Bundle;)V
    const/4 v0, 1
    const/16 v1, -5000
    invoke-direct {p0,v0,v1}, Lmegler/test/hello/MainActivity;->edge(II)V
    const/16 v0, 799
    const/16 v1, 5000
    invoke-direct {p0,v0,v1}, Lmegler/test/hello/MainActivity;->edge(II)V
    return-void
.end method
