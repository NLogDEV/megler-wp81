    // The launcher is the only writer. Persist the choices together, so
    // a tile launch can read them before the runtime or file log starts.
    enum class Page { Library, Settings, Dns, Log, Font, Graphics };
    Page page = Page::Library;
    using SettingsMap = F::Collections::IMap<HSTRING, IInspectable*>;
    ComPtr<SettingsMap> preferences;

    int renderWidth = 480;
    int phoneWidth() {
        using namespace ABI::Windows::Graphics::Display;
        ComPtr<IDisplayInformationStatics> factory;
        ComPtr<IDisplayInformation> display;
        ComPtr<IDisplayInformation2> raw;
        F::Rect bounds{};
        double scale = 0;
        if (SUCCEEDED(window->get_Bounds(&bounds)) &&
            SUCCEEDED(RoGetActivationFactory(HS(L"Windows.Graphics.Display.DisplayInformation"), IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->GetForCurrentView(&display)) && display) {
            if (FAILED(display.As(&raw)) || FAILED(raw->get_RawPixelsPerViewPixel(&scale)) || scale <= 0) {
                float dpi = 0;
                if (SUCCEEDED(display->get_LogicalDpi(&dpi))) scale = dpi / 96.0;
            }
            if (scale * bounds.Width >= 479 && scale * bounds.Height <= 4096 && bounds.Height >= bounds.Width)
                return int(bounds.Width * scale + 0.5);
        }
        logLine(MEGLER_LOG_WARN, "phone: native display scale unavailable, using 480 pixels", nullptr);
        return 480;
    }

    void applySettings(PhoneSettings next) {
        AcquireSRWLockExclusive(&logLock);
        settings = next;
        if (settings.writes(MEGLER_LOG_ERROR) && logFile == INVALID_HANDLE_VALUE) {
            logFile = CreateFile2((dataDir + L"\\megler.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, CREATE_ALWAYS, nullptr);
            logBytes = 0;
        } else if (!settings.writes(MEGLER_LOG_ERROR) && logFile != INVALID_HANDLE_VALUE) {
            CloseHandle(logFile);
            logFile = INVALID_HANDLE_VALUE;
        }
        ReleaseSRWLockExclusive(&logLock);
        // Info lines drive the startup and crash reports even with file logging off.
        mg_log_set_level(next.log == MEGLER_LOG_DEBUG ? MEGLER_LOG_DEBUG : MEGLER_LOG_INFO);
        dns::reset(next.provider);
        renderWidth = next.nativeResolution ? phoneWidth() : 480;
        session->store.density = androidDensity(renderWidth);
    }

    void loadSettings(S::IApplicationData* data) {
        ComPtr<S::IApplicationDataContainer> localSettings;
        ComPtr<F::Collections::IPropertySet> props;
        ComPtr<IInspectable> boxed;
        ComPtr<F::IPropertyValue> number;
        UINT32 value = 0;
        if (SUCCEEDED(data->get_LocalSettings(&localSettings)) && localSettings &&
            SUCCEEDED(localSettings->get_Values(&props)) && props && SUCCEEDED(props.As(&preferences)) &&
            SUCCEEDED(preferences->Lookup(HS(L"MeglerSettings"), &boxed)) && boxed &&
            SUCCEEDED(boxed.As(&number))) number->GetUInt32(&value);
        applySettings(PhoneSettings::decode(value));
    }

    HRESULT saveSettings(PhoneSettings next) {
        if (!preferences) return E_FAIL;
        ComPtr<F::IPropertyValueStatics> factory;
        ComPtr<IInspectable> boxed;
        boolean replaced = false;
        CHECK(RoGetActivationFactory(HS(L"Windows.Foundation.PropertyValue"), IID_PPV_ARGS(&factory)));
        CHECK(factory->CreateUInt32(next.encode(), &boxed));
        CHECK(preferences->Insert(HS(L"MeglerSettings"), boxed.Get(), &replaced));
        applySettings(next);
        return S_OK;
    }

    void settingsBack() {
        page = page == Page::Settings ? Page::Library : Page::Settings;
        message.clear();
        tracking = false;
        ui.dirty = true;
    }

    void settingRow(const wchar_t* label, const wchar_t* value, float y) {
        ui.label(label,18,y,17,ui.muted(),324);
        command(value,18,y+30,324);
        ui.label(L"›",311,y+30,30,ui.highlight(),26);
    }

    void drawSettings() {
        if (page == Page::Settings) {
            ui.label(L"settings",15,40,46,ui.ink());
            settingRow(L"DNS resolver",providers[settings.provider].label,112);
            settingRow(L"Log level",logLevels[settings.log],219);
            settingRow(L"App font",settings.segoe ? L"Segoe WP" : L"Android default",326);
            settingRow(L"Graphics", settings.nativeResolution ? L"Native resolution" : L"Standard resolution",433);
        } else if (page == Page::Graphics) {
            ui.label(L"graphics",15,40,46,ui.ink());
            settingRow(L"Adaptive composition",settings.adaptive ? L"On" : L"Off",112);
            settingRow(L"Native resolution",settings.nativeResolution ? L"On" : L"Off",200);
            settingRow(L"Limit OpenGL resolution",settings.limitGL ? L"On" : L"Off",288);
            settingRow(L"Adaptive OpenGL resolution",settings.adaptiveGL ? L"On" : L"Off",376);
            ui.label(L"Limit fixes the cap at 480 px. Adaptive adjusts game resolution as load changes.",18,457,15,ui.muted(),324,3);
        } else {
            bool dnsPage = page == Page::Dns;
            bool fontPage = page == Page::Font;
            ui.label(fontPage ? L"app font" : dnsPage ? L"DNS resolver" : L"log level",15,40,43,ui.ink(),340);
            unsigned count = fontPage ? 2 : dnsPage ? PhoneSettings::providerCount : PhoneSettings::levelCount;
            for (unsigned i = 0; i < count; ++i) {
                float y = 117 + 58*i;
                bool chosen = i == (fontPage ? unsigned(settings.segoe) : dnsPage ? settings.provider : settings.log);
                auto dot = D2D1::Ellipse(D2D1::Point2F(33,y+25),12,12);
                ui.brush->SetColor(D2D1::ColorF(ui.ink()));
                ui.target->DrawEllipse(dot,ui.brush.Get(),2);
                if (chosen) {
                    ui.brush->SetColor(D2D1::ColorF(ui.highlight()));
                    ui.target->FillEllipse(D2D1::Ellipse(dot.point,7,7),ui.brush.Get());
                }
                ui.label(fontPage ? (i ? L"Segoe WP" : L"Android default") : dnsPage ? providers[i].label : logLevels[i],61,y+9,22,chosen ? ui.highlight() : ui.ink(),280);
            }
            ui.label(fontPage ? L"Use the phone’s Segoe font for standard sans-serif text. Apps can still use their own fonts."
                     : dnsPage ? L"Providers receive public names over HTTPS. Windows resolves local names and the provider’s hostname."
                             : L"Choose the least detail to save. Info includes performance reports. Debug adds extra detail.",
                     18,119+58*count,16,ui.muted(),324,5);
        }
        if (!message.empty()) ui.label(message,18,ui.height-111,16,ui.highlight(),324);
        command(L"back",18,ui.height-77,324);
    }

    void settingsTap(float x, float y) {
        if (x<18 || x>=342) return;
        if (y>=ui.height-77 && y<ui.height-29) { settingsBack(); return; }
        if (page == Page::Settings) {
            if (y>=142 && y<190) page = Page::Dns;
            if (y>=249 && y<297) page = Page::Log;
            if (y>=356 && y<404) page = Page::Font;
            if (y>=463 && y<511) page = Page::Graphics;
        } else if (page == Page::Graphics) {
            PhoneSettings next = settings;
            if (y>=142 && y<190) next.adaptive = !next.adaptive;
            else if (y>=230 && y<278) next.nativeResolution = !next.nativeResolution;
            else if (y>=318 && y<366) {
                next.limitGL = !next.limitGL;
                if (next.limitGL) next.adaptiveGL = false;
            } else if (y>=406 && y<454) {
                next.adaptiveGL = !next.adaptiveGL;
                if (next.adaptiveGL) next.limitGL = false;
            } else return;
            message = FAILED(saveSettings(next)) ? L"Could not save settings. Try again." : L"";
            ui.dirty = true;
        } else if (y>=117) {
            unsigned index = unsigned((y-117)/58);
            bool dnsPage = page == Page::Dns;
            if (index >= (page == Page::Font ? 2 : dnsPage ? PhoneSettings::providerCount : PhoneSettings::levelCount)) return;
            PhoneSettings next = settings;
            if (page == Page::Font) next.segoe = index != 0;
            else if (dnsPage) next.provider = index;
            else next.log = index;
            if (FAILED(saveSettings(next))) message = L"Could not save settings. Try again.";
            else settingsBack();
        }
    }
