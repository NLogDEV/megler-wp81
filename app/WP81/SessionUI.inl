    void block(float x, float y, float w, float h, UINT32 color) {
        ui.brush->SetColor(D2D1::ColorF(color));
        ui.target->FillRectangle(D2D1::RectF(x,y,x+w,y+h), ui.brush.Get());
    }
    void command(const wstring& label, float x, float y, float w, bool accent = false) {
        if (accent) block(x,y,w,48,ui.accent);
        ui.brush->SetColor(D2D1::ColorF(ui.ink()));
        if (!accent) ui.target->DrawRectangle(D2D1::RectF(x+1,y+1,x+w-1,y+47),ui.brush.Get(),2);
        ui.label(label,x+12,y+10,19,accent ? ui.onAccent() : ui.ink(),w-20);
    }
    Watchdog watchdog;
    bool tileNotice = false;
    unsigned micNotice = 0;
    ComPtr<F::IAsyncOperation<W::UI::Popups::IUICommand*>> tileDialog;

    void showSessionMessage() {
        // Keep the guest alive. Windows owns the dialog and its dismiss button.
        if (tileDialog) {
            ComPtr<IAsyncInfo> info;
            AsyncStatus status{};
            if (SUCCEEDED(tileDialog.As(&info)) && SUCCEEDED(info->get_Status(&status)) &&
                status == AsyncStatus::Started) return;
            tileDialog.Reset();
        }
        promptPress = false;
        ComPtr<W::UI::Popups::IMessageDialogFactory> factory;
        ComPtr<W::UI::Popups::IMessageDialog> dialog;
        HRESULT hr = RoGetActivationFactory(HS(L"Windows.UI.Popups.MessageDialog"), IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr)) hr = factory->CreateWithTitle(
            HS(L"End this session manually. Hold Back, close Megler in the app switcher, then tap the new tile again."),
            HS(L"One app at a time"), &dialog);
        if (SUCCEEDED(hr)) hr = dialog->ShowAsync(&tileDialog);
        // Windows can refuse a second dialog while another prompt is up.
        tileNotice = FAILED(hr);
        if (tileNotice) statusBar(false);
        ui.dirty = true;
    }
    LONG lastStoreState=Store::Idle;
    bool promptPress=false;
    UINT32 promptPointer=0;
    int promptButton=-1;
    size_t reviewIndex=0;
    bool reviewing()const{
        return state==Importing&&(lastStoreState==Store::Confirm||lastStoreState==Store::Result)
            &&!session->store.batch.empty();
    }
    bool modal()const{return tileNotice || micNotice || ((active()||state==Importing)&&(watchdog.alert||lastStoreState>=Store::Preparing));}
    void updatePrompt(){
        auto now=GetTickCount64();
        auto st=session->store.state();
        bool prior=watchdog.alert;
        unsigned question = active() && st < Store::Preparing && session->guestPicker.current() == GuestPicker::Idle
            ? session->mic.request.pending() : 0;
        if (micNotice != question) {
            micNotice = question;
            promptPress = false;
            ui.dirty = true;
            watchdog.reset(now);
            if (micNotice) {
                cancelTouches();
                session->keyboard.close(ui, true);
                statusBar(false);
            }
        }
        watchdog.check(now,ui.frames,mg_wp81_input_polls(),
            tileNotice||micNotice||st>=Store::Preparing||session->guestPicker.current()!=GuestPicker::Idle||showingStartup);
        if(st!=lastStoreState||prior!=watchdog.alert){
            lastStoreState=st;ui.dirty=true;promptPress=false;reviewIndex=0;
            if(modal()){
                if(state==Playing)cancelTouches();
                statusBar(false);
            }
        }
    }
    void waitForGuest(){
        auto now=GetTickCount64();
        watchdog.reset(now);
        watchdog.input(now,mg_wp81_input_polls());
        ui.dirty=true;
    }
    void dismissStore(){
        auto& s=session->store;
        if(state==Importing&&!s.batch.empty()){
            s.batch.clear();s.installed.clear();
        }
        InterlockedExchange(&s.step,Store::Idle);
        lastStoreState=Store::Idle;
        if(state==Importing)refresh(s.installed);
        watchdog.reset(GetTickCount64());ui.dirty=true;
    }
    void promptAction(bool left){
        promptPress=false;
        if (tileNotice) {
            tileNotice = false;
            ui.dirty = true;
            return;
        }
        if (micNotice) {
            session->mic.request.answer(micNotice, left);
            micNotice = 0;
            watchdog.reset(GetTickCount64());
        } else if(lastStoreState==Store::Confirm){
            session->store.answer(left);
            lastStoreState=Store::Working;
        }else if(lastStoreState==Store::Result)dismissStore();
        else if(watchdog.alert){
            if(left)waitForGuest();
            else closed=true;
        }
        ui.dirty=true;
    }
    int promptHit(float x,float y)const{
        if(x<18||x>=342)return -1;
        if (tileNotice) return y>=ui.height-77 && y<ui.height-29 ? 0 : -1;
        if(y<ui.height-77||y>=ui.height-29)return -1;
        if(lastStoreState==Store::Result)return 0;
        return x<174?0:x>=186?1:-1;
    }
    void promptInput(int phase,UINT32 id,float x,float y){
        int button=promptHit(x,y);
        if(phase==0){promptPointer=id;promptPress=button>=0;promptButton=button;}
        else if(id==promptPointer){
            if(button!=promptButton||phase==3)promptPress=false;
            if(phase!=2||!promptPress)return;
            promptPress=false;
            promptAction(button==0);
        }
    }
    void drawPrompt(){
        auto& s=session->store;
        if (tileNotice) {
            ui.label(L"session open",15,46,38,ui.ink(),334);
            ui.label(L"Only one app can run at a time. End this session manually by closing Megler in the phone’s app switcher, then tap the new tile again.",
                     18,148,20,ui.ink(),324,10);
            command(L"ok",18,ui.height-77,324);
        } else if (micNotice) {
            ui.label(L"microphone",15,46,38,ui.ink(),334);
            ui.label(session->report.title,18,120,23,ui.highlight(),324,2);
            ui.label(session->report.package,18,186,16,ui.muted(),324,2);
            ui.label(L"Allow this app to record audio while Megler is visible? Access ends when this session closes.",
                     18,252,20,ui.ink(),324,7);
            command(L"allow",18,ui.height-77,156,true);
            command(L"deny",186,ui.height-77,156);
        } else if(watchdog.alert){
            ui.label(L"not responding",15,46,39,ui.ink(),334);
            ui.label(session->report.title,18,120,23,ui.highlight(),324,2);
            ui.label(watchdog.seen?L"The app stopped responding. Wait a little longer or close Megler. Unsaved changes may be lost.":
                     L"The app hasn’t drawn its first screen yet. Wait a little longer or close Megler.",18,198,20,ui.ink(),322,7);
            command(L"wait",18,ui.height-77,156);
            command(L"close",186,ui.height-77,156);
        }else if(lastStoreState==Store::Confirm){
            ui.label(s.update?L"update app?":L"install app?",15,45,43,ui.ink());
            ui.label(s.candidate.package,18,116,18,ui.highlight(),324,5);
            ui.label(s.update?L"This replaces the app and keeps its data. Megler does not check that the signer matches. Only accept a trusted update.":L"Only install APKs you trust. Android apps share Megler’s files and permissions.",18,250,18,ui.ink(),322,8);
            command(s.update?L"update":L"install",18,ui.height-77,156,true);
            command(L"cancel",186,ui.height-77,156);
        }else if(lastStoreState==Store::Preparing){
            ui.label(L"checking app…",15,50,38,ui.ink());
        }else if(lastStoreState==Store::Working){
            ui.label(L"installing…",15,50,38,ui.ink());
        }else{
            ui.label(L"app installer",15,48,39,ui.ink());
            ui.label(s.notice,18,135,20,ui.ink(),324,10);
            command(L"done",18,ui.height-77,324);
        }
    }
