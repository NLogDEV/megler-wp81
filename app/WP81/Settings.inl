    // The launcher is the only writer. Persist the choices together, so
    // a tile launch can read them before the runtime or file log starts.
    enum class Page { Library, Settings };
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
