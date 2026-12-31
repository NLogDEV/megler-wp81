    // The catalog worker can still be reading an APK when Back exits.
    // Use the same process lifetime as Session.
    Catalog& catalog = *new Catalog{};
    ULONGLONG noticeUntil = 0;
    wstring pendingTile, imported;
    bool details = false, confirming = false, pinned = false;
    bool removing = false, unpinning = false;
    enum class Action { Remove, Cache, Data };
    Action action = Action::Remove;
    ComPtr<F::IAsyncOperation<bool>> tileOp;
    ComPtr<Tiles::ISecondaryTile> tile;
    void refresh(const wstring& preferred) {
        imported = preferred;
        details = confirming = false;
        invalidateLibrary();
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
        catalog.storeRoot=dataDir;
        state = Ready;
        message.clear();
        ui.dirty = true;
        start(Scanning, Catalog::scan);
    }
    bool sharePictures = false;
    void launch(size_t i, State next = Inspecting, bool safeStart = false, bool microphone = false, bool pictures = false) {
        if (i >= catalog.items.size() || state != Ready || tileOp) return;
        selected = i;
        session->tile=catalog.items[i].id;
        session->splits=utf8(catalog.items[i].splits());
        session->catalog=next==Inspecting?&catalog:nullptr;
        session->apk = utf8(catalog.items[i].path);
        session->report = {};
        session->safeStart = safeStart;
        session->allowMic = microphone;
        session->allowPictures = pictures;
        sharePictures = false;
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
        sharePictures = false;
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
        if(e.store&&e.iconBytes){
            auto png=Entry::read(e.cache(L".png"),256<<10);
            if(!png.empty())Entry::save(dataDir+L"\\"+e.id+L".png",png.data(),DWORD(png.size()));
        }
        wstring uri = !e.iconBytes ? L"ms-appx:///Assets/Square150x150Logo.png" :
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
