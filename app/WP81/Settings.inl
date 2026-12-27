    // The launcher is the only writer. Persist both choices together, so
    // a tile launch can read them before the runtime or file log starts.
    enum class Page { Library, Settings, Dns, Log };
    Page page = Page::Library;
    using SettingsMap = F::Collections::IMap<HSTRING, IInspectable*>;
    ComPtr<SettingsMap> preferences;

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
            settingRow(L"DNS resolver",providers[settings.provider].label,122);
            ui.label(settings.provider ? L"Public names use DNS over HTTPS. If the provider fails, the lookup fails."
                                       : L"Uses the phone’s network settings. Choose a provider to use DNS over HTTPS.",
                     18,210,16,ui.muted(),324,4);
            settingRow(L"Log level",logLevels[settings.log],300);
            ui.label(settings.log > MEGLER_LOG_ERROR ? L"File logging is off. Existing logs stay on the phone."
                                                  : L"Saved in LocalState\\megler.log. Logs can contain private app details.",
                     18,388,16,ui.muted(),324,4);
        } else {
            bool dnsPage = page == Page::Dns;
            ui.label(dnsPage ? L"DNS resolver" : L"log level",15,40,43,ui.ink(),340);
            unsigned count = dnsPage ? PhoneSettings::providerCount : PhoneSettings::levelCount;
            for (unsigned i = 0; i < count; ++i) {
                float y = 117 + 58*i;
                bool chosen = i == (dnsPage ? settings.provider : settings.log);
                auto dot = D2D1::Ellipse(D2D1::Point2F(33,y+25),12,12);
                ui.brush->SetColor(D2D1::ColorF(ui.ink()));
                ui.target->DrawEllipse(dot,ui.brush.Get(),2);
                if (chosen) {
                    ui.brush->SetColor(D2D1::ColorF(ui.highlight()));
                    ui.target->FillEllipse(D2D1::Ellipse(dot.point,7,7),ui.brush.Get());
                }
                ui.label(dnsPage ? providers[i].label : logLevels[i],61,y+9,22,chosen ? ui.highlight() : ui.ink(),280);
            }
            ui.label(dnsPage ? L"Providers receive public names over HTTPS. Windows resolves local names and the provider’s hostname."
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
            if (y>=152 && y<200) page = Page::Dns;
            if (y>=330 && y<378) page = Page::Log;
        } else if (y>=117) {
            unsigned index = unsigned((y-117)/58);
            bool dnsPage = page == Page::Dns;
            if (index >= (dnsPage ? PhoneSettings::providerCount : PhoneSettings::levelCount)) return;
            PhoneSettings next = settings;
            if (dnsPage) next.provider = index;
            else next.log = index;
            if (FAILED(saveSettings(next))) message = L"Could not save settings. Try again.";
            else settingsBack();
        }
    }
