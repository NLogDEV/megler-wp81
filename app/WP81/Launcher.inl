    // The catalog worker can still be reading an APK when Back exits.
    // Use the same process lifetime as Session.
    Catalog& catalog = *new Catalog{};
    ULONGLONG noticeUntil = 0;
    wstring pendingTile, imported;
    bool demos = false, details = false, confirming = false, pinned = false;
    bool removing = false, unpinning = false;
    enum class Action { Remove, Cache, Data };
    Action action = Action::Remove;
    static constexpr float optionTop = 182, optionStep = 56;
    float scroll = 0, downX = 0, downY = 0, origin = 0;
    bool tracking = false, dragged = false;
    UINT32 finger = 0;
    ComPtr<F::IAsyncOperation<bool>> tileOp;
    ComPtr<Tiles::ISecondaryTile> tile;
    static constexpr float top = 114, row = 68;
    size_t first() const { return demos ? 0 : 3; }
    size_t last() const { return demos ? 3 : catalog.items.size(); }
    float limitScroll() const { return std::max(0.f, float(last()-first())*row - (ui.height-top-68)); }

    void refresh(const wstring& preferred) {
        imported = preferred;
        tracking = details = confirming = demos = false;
        scroll = 0;
        auto& list = catalog.items;
        list.clear();
        auto example = [&](const wchar_t* file, const wchar_t* title, const wchar_t* subtitle) {
            Entry e;
            e.path = installDir + L"\\" + file;
            e.title = title;
            e.demo = true;
            e.subtitle = subtitle;
            list.push_back(std::move(e));
        };
        example(L"megler-demo.apk", L"Megler Demo", L"Graphics, audio and multitouch");
        example(L"hello.apk", L"Hello", L"Android views and Java");
        example(L"webview-test.apk", L"WebView test", L"Local pages and JavaScript");
        WIN32_FIND_DATAW info{};
        HANDLE it = FindFirstFileExW((dataDir + L"\\*.apk").c_str(), FindExInfoBasic, &info, FindExSearchNameMatch, nullptr, 0);
        if (it != INVALID_HANDLE_VALUE) {
            do {
                if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                wstring name = info.cFileName;
                if (name.size() < 5 || _wcsicmp(name.c_str()+name.size()-4, L".apk")) continue;
                Entry e;
                e.id = Entry::tileId(name, info);
                e.path = dataDir + L"\\" + name;
                e.title = name.substr(0, name.size()-4);
                e.subtitle = name;
                list.push_back(std::move(e));
            } while (FindNextFileW(it, &info));
            FindClose(it);
        }
        catalog.storeRoot=dataDir;
        state = Ready;
        message.clear();
        ui.dirty = true;
        start(Scanning, Catalog::scan);
    }
    void launch(size_t i, State next = Inspecting, bool safeStart = false) {
        if (i >= catalog.items.size() || state != Ready || tileOp) return;
        selected = i;
        session->tile=catalog.items[i].id;
        session->splits=utf8(catalog.items[i].splits());
        session->catalog=next==Inspecting?&catalog:nullptr;
        session->apk = utf8(catalog.items[i].path);
        session->report = {};
        session->safeStart = safeStart;
        start(next, Session::inspect);
    }
    static bool validPackage(const wstring& name) {
        bool first = true;
        for (wchar_t c : name) {
            if (c == L'.' && !first) { first = true; continue; }
            if ((c < L'a' || c > L'z') && (c < L'A' || c > L'Z') &&
                (first || (c != L'_' && (c < L'0' || c > L'9')))) return false;
            first = false;
        }
        return !first;
    }
    void clearOnStart() {
        confirming = false;
        const auto& app = catalog.items[selected];
        const auto& package = session->report.package;
        if (!canRun || app.demo || session->apk != utf8(app.path) || !validPackage(package)) {
            message = L"Could not identify this app.";
            return;
        }
        auto name = utf8(package);
        bool data = action == Action::Data;
        bool ok = data ? megler_ask_clear_data(name.c_str()) : megler_ask_clear_cache(name.c_str());
        if (!ok) message = L"Could not save the request.";
        else if (data || megler_clear_data_asked(name.c_str())) message = L"Data will clear on next launch.";
        else message = L"Cache will clear on next launch.";
    }
    void openTile() {
        if (pendingTile.empty() || state != Ready || tileOp) return;
        wstring id;
        id.swap(pendingTile);
        for (size_t i = 3; i < catalog.items.size(); ++i)
            if (catalog.items[i].id == id) { launch(i); return; }
        message = L"This app is no longer in your library.";
        ui.dirty = true;
    }
    HRESULT tileExists(bool& found) {
        ComPtr<Tiles::ISecondaryTileStatics> tiles;
        CHECK(RoGetActivationFactory(HS(L"Windows.UI.StartScreen.SecondaryTile"), IID_PPV_ARGS(&tiles)));
        boolean exists = false;
        CHECK(tiles->Exists(HStringReference(catalog.items[selected].id.c_str()).Get(), &exists));
        found = !!exists;
        return S_OK;
    }
    void menu(size_t i) {
        selected = i;
        details = true;
        confirming = pinned = false;
        message.clear();
        tileExists(pinned);
        ui.dirty = true;
    }
    HRESULT requestTile(bool remove) {
        auto& e = catalog.items[selected];
        if (e.demo || tileOp) return E_FAIL;
        HStringReference id(e.id.c_str());
        tile.Reset();
        unpinning = remove;
        if (remove) {
            ComPtr<Tiles::ISecondaryTileFactory> factory;
            CHECK(RoGetActivationFactory(HS(L"Windows.UI.StartScreen.SecondaryTile"), IID_PPV_ARGS(&factory)));
            CHECK(factory->CreateWithId(id.Get(), &tile));
            return tile->RequestDeleteAsync(&tileOp);
        }
        ComPtr<Tiles::ISecondaryTileFactory2> factory;
        ComPtr<F::IUriRuntimeClassFactory> uris;
        ComPtr<F::IUriRuntimeClass> logo;
        CHECK(RoGetActivationFactory(HS(L"Windows.UI.StartScreen.SecondaryTile"), IID_PPV_ARGS(&factory)));
        CHECK(RoGetActivationFactory(HS(L"Windows.Foundation.Uri"), IID_PPV_ARGS(&uris)));
        if(e.store&&!e.pixels.empty()){
            auto png=Entry::read(e.cache(L".png"),256<<10);
            if(!png.empty())Entry::save(dataDir+L"\\"+e.id+L".png",png.data(),DWORD(png.size()));
        }
        wstring uri = e.pixels.empty() ? L"ms-appx:///Assets/Square150x150Logo.png" :
                      L"ms-appdata:///local/" + e.id + L".png";
        CHECK(uris->CreateUri(HStringReference(uri.c_str()).Get(), &logo));
        CHECK(factory->CreateMinimalTile(id.Get(), HStringReference(e.title.c_str()).Get(), id.Get(),
                                          logo.Get(), Tiles::TileSize_Square150x150, &tile));
        ComPtr<Tiles::ISecondaryTile2> extended;
        ComPtr<Tiles::ISecondaryTileVisualElements> visuals;
        if (SUCCEEDED(tile.As(&extended)) && SUCCEEDED(extended->get_VisualElements(&visuals)))
            visuals->put_ShowNameOnSquare150x150Logo(true);
        return tile->RequestCreateAsync(&tileOp);
    }
    void eraseCopy() {
        if(selected<3||selected>=catalog.items.size()||state!=Ready)return;
        confirming=false;
        session->deletion={&catalog,selected,dataDir};
        start(Deleting,DeleteTask::run);
    }
    void changeTile(bool deleting) {
        removing = deleting;
        message.clear();
        if (FAILED(tileExists(pinned))) {
            if (deleting) eraseCopy();
            else message = L"Start tiles are unavailable.";
        } else if (deleting && !pinned) eraseCopy();
        else if (FAILED(requestTile(pinned))) {
            tile.Reset();
            confirming = false;
            message = L"Could not change the Start tile.";
        }
        ui.dirty = true;
    }
    void pollTile() {
        ComPtr<IAsyncInfo> info;
        AsyncStatus status{};
        if (SUCCEEDED(tileOp.As(&info)) && SUCCEEDED(info->get_Status(&status)) && status == AsyncStatus::Started) return;
        boolean ok = false;
        HRESULT hr = tileOp->GetResults(&ok);
        tileOp.Reset();
        tile.Reset();
        confirming = false;
        if (FAILED(hr) || !ok) message = FAILED(hr) ? L"Could not change the Start tile." : L"No changes made.";
        else {
            pinned = !unpinning;
            if (removing) eraseCopy();
            else message = pinned ? L"Pinned to Start" : L"Unpinned from Start";
        }
        ui.dirty = true;
    }
    void block(float x, float y, float w, float h, UINT32 color) {
        ui.brush->SetColor(D2D1::ColorF(color));
        ui.target->FillRectangle(D2D1::RectF(x,y,x+w,y+h), ui.brush.Get());
    }
    void drawIcon(Entry& e, float y) {
        auto r = D2D1::RectF(18,y,68,y+50);
        if (!e.icon && !e.pixels.empty()) {
            auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            ui.target->CreateBitmap(D2D1::SizeU(64,64), e.pixels.data(), 256, props, &e.icon);
        }
        if (e.icon) ui.target->DrawBitmap(e.icon.Get(),r);
        else {
            block(18,y,50,50,ui.accent);
            ui.label(e.title.substr(0,1),31,y+3,30,ui.onAccent(),34,1.4f);
        }
    }
    void command(const wstring& label, float x, float y, float w, bool accent = false) {
        if (accent) block(x,y,w,48,ui.accent);
        ui.brush->SetColor(D2D1::ColorF(ui.ink()));
        if (!accent) ui.target->DrawRectangle(D2D1::RectF(x+1,y+1,x+w-1,y+47),ui.brush.Get(),2);
        ui.label(label,x+12,y+10,19,accent ? ui.onAccent() : ui.ink(),w-20);
    }
    void drawLibrary() {
        ui.label(L"MEGLER",18,24,15,ui.ink());
        if (page != Page::Library) { drawSettings(); return; }
        if (details) {
            auto& e = catalog.items[selected];
            bool remove = action == Action::Remove, data = action == Action::Data;
            ui.label(!confirming ? L"app options" : remove ? L"delete app?" :
                     data ? L"clear data?" : L"clear cache?",15,40,44,ui.ink());
            drawIcon(e,119);
            ui.label(e.title,82,115,24,ui.ink(),262);
            ui.label(e.subtitle,82,149,14,ui.muted(),262);
            if (confirming) {
                if (remove) {
                    ui.label(L"Delete this copy and its tile? Removing the last copy also erases its accounts, settings, files and cache. Your original APK stays. This cannot be undone.",18,202,19,ui.ink(),320,6);
                } else {
                    ui.label(session->report.package,18,187,15,ui.highlight(),324,3);
                    ui.label(data ?
                        L"Next launch will erase accounts, settings, databases, cache and app files for every copy of this package. The APK stays. This cannot be undone." :
                        L"Next launch will clear temporary files for every copy of this package. Accounts, settings and databases will stay.",
                        18,245,18,ui.ink(),324,9);
                }
                command(remove ? L"delete" : data ? L"clear data" : L"clear cache",18,ui.height-77,156,true);
                command(L"cancel",186,ui.height-77,156);
            } else {
                command(L"open",18,optionTop,156,true);
                command(L"safe start",186,optionTop,156);
                const wchar_t* actions[] = { pinned ? L"unpin from Start" : L"pin to Start",
                                             L"clear cache", L"clear data", L"delete app" };
                for (int i=0;i<4;++i)
                    ui.label(actions[i],18,optionTop+(i+1)*optionStep+7,23,ui.ink(),324);
                command(L"back",18,ui.height-77,324);
            }
            ui.label(tileOp ? L"Waiting for Start…" : message,18,optionTop+5*optionStep-4,16,ui.highlight(),324,2);
            return;
        }
        ui.label(L"apps",15,39,48,demos ? ui.muted() : ui.ink(),117);
        ui.label(L"demos",144,39,48,demos ? ui.ink() : ui.muted(),200);
        if (first() == last()) {
            ui.label(L"no apps yet",18,146,30,ui.ink());
            ui.label(L"Tap + to add one or more apps. Select each base APK together with its splits. Only open apps you trust.",18,204,19,ui.muted(),306,5);
        }
        ui.target->PushAxisAlignedClip(D2D1::RectF(0,top,360,ui.height-68),D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t i=first()+size_t(scroll/row); i<last(); ++i) {
            float y = top + (i-first())*row - scroll;
            if (y >= ui.height-68) break;
            auto& e = catalog.items[i];
            drawIcon(e,y+9);
            ui.label(e.title,81,y+5,23,ui.ink(),e.demo ? 264 : 218);
            ui.label(e.subtitle,82,y+37,14,ui.muted(),e.demo ? 264 : 218);
            if (!e.demo) for (int j=0;j<3;++j) {
                ui.brush->SetColor(D2D1::ColorF(ui.ink()));
                ui.target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(314+9*j,y+32),2.5f,2.5f),ui.brush.Get());
            }
        }
        ui.target->PopAxisAlignedClip();
        if (limitScroll()>0) {
            float h = ui.height-68-top, bar = h*h/(h+limitScroll());
            block(356,top+scroll*h/(h+limitScroll()),3,bar,ui.muted());
        }
        if (!message.empty()) {
            if (!noticeUntil) noticeUntil = GetTickCount64()+3500;
            block(0,ui.height-142,360,74,ui.bar());
            ui.label(message,18,ui.height-137,16,ui.ink(),324,4);
        }
        float y=ui.height-68;
        block(0,y,360,68,ui.bar());
        ui.brush->SetColor(D2D1::ColorF(ui.ink()));
        ui.target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(125,y+24),17,17),ui.brush.Get(),2);
        block(116,y+23,18,2,ui.ink());
        block(124,y+15,2,18,ui.ink());
        ui.label(L"add app",100,y+43,14,ui.ink(),80);
        ui.target->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(235,y+24),17,17),ui.brush.Get(),2);
        for (int i=0;i<3;++i) {
            block(225,y+17+6*i,20,2,ui.ink());
            block(i==1 ? 237 : 229,y+15+6*i,3,6,ui.ink());
        }
        ui.label(L"settings",210,y+43,14,ui.ink(),80);
    }
    void libraryInput(int phase, UINT32 id, float x, float y) {
        if (tileOp) return;
        if (!phase) {
            if (tracking) return;
            tracking=true; dragged=false; finger=id; downX=x; downY=y; origin=scroll;
            return;
        }
        if (!tracking || id != finger) return;
        float dx=x-downX, dy=y-downY;
        if (phase >= 2) tracking=false;
        if (phase == 3) return;
        ui.dirty=true;
        if (fabsf(dx)>9 || fabsf(dy)>9) dragged=true;
        if (dragged) {
            if (details || page != Page::Library) return;
            if (fabsf(dx)>fabsf(dy)) {
                scroll=origin;
                if (phase==2 && fabsf(dx)>52) { demos=!demos; scroll=0; message.clear(); }
            } else scroll=std::clamp(origin-dy,0.f,limitScroll());
            return;
        }
        if (phase!=2) return;
        if (page != Page::Library) {
            message.clear();
            settingsTap(x,y);
            return;
        }
        bool notice = !details && !message.empty() && y>=ui.height-142 && y<ui.height-68;
        message.clear();
        noticeUntil=0;
        if (notice) return;
        if (details) {
            if (x<18 || x>=342) return;
            if (y>=ui.height-77 && y<ui.height-29) {
                if (!confirming) details=false;
                else if (x<174) {
                    if (action == Action::Remove) changeTile(true);
                    else clearOnStart();
                }
                else if (x>=186) confirming=false;
            } else if (!confirming && y>=optionTop && y<optionTop+5*optionStep) {
                int index = int((y-optionTop)/optionStep);
                if (y >= optionTop+index*optionStep+48) return;
                if (index == 0) {
                    if (x<174 || x>=186) launch(selected, Inspecting, x>=186);
                }
                else if (index == 1) changeTile(false);
                else if (index == 4) { action = Action::Remove; confirming = true; }
                else {
                    action = index == 2 ? Action::Cache : Action::Data;
                    // Resolve the package from the APK before asking for confirmation.
                    launch(selected, Checking);
                }
            }
        } else if (y<top) {
            if (y<40) return;
            demos=x>=134; scroll=0;
        } else if (y>=ui.height-68) {
            if (x>=180 && x<290) page = Page::Settings;
            else if (x>=70 && x<180 && FAILED(pick())) message=L"Could not open the file picker.";
        } else {
            size_t i=first()+size_t((y-top+scroll)/row);
            if (i>=last()) return;
            if (!demos && x>=298) menu(i);
            else launch(i);
        }
    }
