    Watchdog watchdog;
    bool tileNotice = false;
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
    bool modal()const{return tileNotice || ((active()||state==Importing)&&(watchdog.alert||lastStoreState>=Store::Preparing));}
    void updatePrompt(){
        auto now=GetTickCount64();
        auto st=session->store.state();
        bool prior=watchdog.alert;
        watchdog.check(now,ui.frames,mg_wp81_input_polls(),
            tileNotice||st>=Store::Preparing||session->guestPicker.current()!=GuestPicker::Idle||showingStartup);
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
        if(lastStoreState==Store::Confirm){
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
        if(reviewing()&&y>=ui.height-137&&y<ui.height-89){
            if(x<174)return 2;
            if(x>=186)return 3;
        }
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
            if(button<2)promptAction(button==0);
            else if(reviewing()){
                auto n=session->store.batch.size();
                reviewIndex=(reviewIndex+(button==2?n-1:1))%n;
                ui.dirty=true;
            }
        }
    }
    void drawBatch(){
        const auto& s=session->store;
        const auto& item=s.batch[reviewIndex];
        bool confirm=lastStoreState==Store::Confirm;
        auto count=std::to_wstring(s.batch.size());
        auto summary=std::to_wstring(s.readyCount)+L" of "+count+L" ready";
        if(s.updateCount)summary+=L"  ·  "+std::to_wstring(s.updateCount)+L" to update";
        ui.label(confirm?L"install apps?":L"app installer",15,42,39,ui.ink(),334);
        ui.label(confirm?summary:s.notice,18,102,17,ui.ink(),324,2);
        auto status=!item.ready?L"skipped":confirm?(item.update?L"update":L"install"):L"result";
        ui.label(std::to_wstring(reviewIndex+1)+L" of "+count+L"  ·  "+status,18,161,16,ui.muted(),324);
        const auto& pkg=item.report.package;
        ui.label(pkg.empty()?L"Unknown package":pkg,18,190,16,ui.highlight(),324,5);
        auto detail=item.detail;
        if(detail.empty()&&confirm)detail=item.report.title;
        ui.label(detail,18,305,16,ui.ink(),324,confirm?3:6);
        if(confirm){
            ui.label(L"Only install trusted apps. Apps share files and permissions. Update signers are not checked.",18,ui.height-222,15,ui.muted(),324,4);
            command(L"install all",18,ui.height-77,156,true);
            command(L"cancel",186,ui.height-77,156);
        }else command(L"done",18,ui.height-77,324);
        command(L"previous",18,ui.height-137,156);
        command(L"next",186,ui.height-137,156);
    }
    void drawPrompt(){
        auto& s=session->store;
        if (tileNotice) {
            ui.label(L"session open",15,46,38,ui.ink(),334);
            ui.label(L"Only one app can run at a time. End this session manually by closing Megler in the phone’s app switcher, then tap the new tile again.",
                     18,148,20,ui.ink(),324,10);
            command(L"ok",18,ui.height-77,324);
        } else if(watchdog.alert){
            ui.label(L"not responding",15,46,39,ui.ink(),334);
            ui.label(session->report.title,18,120,23,ui.highlight(),324,2);
            ui.label(watchdog.seen?L"The app stopped responding. Wait a little longer or close Megler. Unsaved changes may be lost.":
                     L"The app hasn’t drawn its first screen yet. Wait a little longer or close Megler.",18,198,20,ui.ink(),322,7);
            command(L"wait",18,ui.height-77,156);
            command(L"close",186,ui.height-77,156);
        }else if(reviewing()){
            drawBatch();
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
