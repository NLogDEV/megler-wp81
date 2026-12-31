    // XAML owns the UI loop. A stopped timer costs nothing on an idle
    // library. Guest frames wake the presenter independently of this timer.
    unsigned interval = 0;
    bool pumping = false, stopped = false;
    FramePresenter presenter;
    F::Size pendingSize{};
    bool resizePending = false, trimPending = false, resetTiming = false;

    void schedule(unsigned ms) {
        if (!timer || interval == ms || stopped) return;
        if (interval) timer->Stop();
        interval = ms;
        if (ms) {
            timer->put_Interval(F::TimeSpan{INT64(ms) * 10000});
            timer->Start();
        }
    }
    void shutdown() {
        if (stopped) return;
        session->mic.foreground(false);
        if (!presenter.park()) {
            schedule(1);
            return;
        }
        schedule(0);
        stopped = true;
        session->keyboard.close(ui, false);
        session->keyboard.native.detach();
        presenter.stop();
        network.stop();
        if (initialized && megler_running()) megler_stop();
        if (logFile != INVALID_HANDLE_VALUE) FlushFileBuffers(logFile);
    }
    void pump() {
        if (pumping || stopped) return;
        pumping = true;
        if (visible && !suspended && !closed) {
            if (panel) {
                playerTick();
            } else {
                tick();
                if (ui.dirty && !panel) {
                    ui.dirty = false;
                    HRESULT hr = renderLauncher();
                    if (FAILED(hr)) launcherError(hr);
                }
            }
        }
        pumping = false;
        if (closed) {
            shutdown();
            if (!stopped) return;
            ComPtr<X::IApplication> current;
            if (SUCCEEDED(QueryInterface(IID_PPV_ARGS(&current)))) current->Exit();
        } else if (suspended || !visible) {
            schedule(0);
        } else if (panel) {
            schedule(!presenter.assigned && ui.retries ? presentDelay(ui.retries) : state == Finished ? 50 : 16);
        } else if (state != Ready || tileOp || ui.dirty) {
            schedule(25);
        } else if (noticeUntil && !details) {
            auto now = GetTickCount64();
            schedule(noticeUntil > now ? unsigned(noticeUntil - now) : 1);
        } else {
            schedule(0);
        }
    }
    void playerTick() {
        ui.frames += presenter.drain();
        if (rebuildAt || ui.needsRebuild()) {
            if (!presenter.park() || GetTickCount64() < rebuildAt) return;
            rebuildDisplay(presenter.error());
            return;
        }

        tick();
        if (!panel) return;
        // Leave the worker alone on normal game ticks. UI state, input,
        // the watchdog and the keyboard always stay on the window thread.
        bool game = state == Playing && !modal() && !session->keyboard.custom();
        if (presenter.active() && game && !ui.dirty && !resizePending && !showingStartup) return;
        if (!presenter.park()) return;
        HRESULT failed = presenter.error();
        if (FAILED(failed)) {
            rebuildDisplay(failed);
            return;
        }
        if (resetTiming) {
            presenter.stats = {};
            presenter.stats.frames.last = ui.frameSerial;
            presenter.stats.produced = Output::producedCount();
            resetTiming = false;
        }
        if (trimPending) {
            ui.trim();
            trimPending = false;
        }
        if (resizePending) {
            resizePending = false;
            HRESULT hr = ui.sizePanel(pendingSize.Width, pendingSize.Height);
            if (FAILED(hr)) nativeError("panel resize", hr);
            measureBars();
            publishInsets();
        }
        if (state == Playing && ui.takeFrame(false)) {
            ++ui.frames;
            ui.dirty = true;
        }
        if (ui.frames && showingStartup) closeStartup();
        if (ui.dirty) {
            paint();
        } else if (ui.retries) {
            HRESULT hr = state == Playing && ui.frames && !modal() ? presentGame(true) : ui.submit();
            if (FAILED(hr)) rebuildDisplay(hr);
        }
        if (game && ui.frames && !showingStartup && !session->safeStart &&
            !rebuildAt && !ui.dirty && !ui.retries && ui.nonblocking)
            presenter.resume(ui);
    }
    void fullWindow(bool full) {
        namespace VM = W::UI::ViewManagement;
        ComPtr<VM::IApplicationViewStatics2> statics;
        ComPtr<VM::IApplicationView> current;
        ComPtr<VM::IApplicationView2> bounds;
        boolean ok = false;
        if (SUCCEEDED(RoGetActivationFactory(HS(L"Windows.UI.ViewManagement.ApplicationView"), IID_PPV_ARGS(&statics))) &&
            SUCCEEDED(statics->GetForCurrentView(&current)) && SUCCEEDED(current.As(&bounds)))
            bounds->SetDesiredBoundsMode(full ? VM::ApplicationViewBoundsMode_UseCoreWindow :
                                               VM::ApplicationViewBoundsMode_UseVisible, &ok);
        edgeToEdge = full && ok;
    }
    HRESULT attachPlayer() {
        ComPtr<XC::ISwapChainPanelFactory> factory;
        ComPtr<XC::ISwapChainPanel> surface;
        ComPtr<IInspectable> inner;
        ComPtr<X::IUIElement> element;
        ComPtr<ISwapChainPanelNative> target;
        CHECK(RoGetActivationFactory(HS(L"Windows.UI.Xaml.Controls.SwapChainPanel"), IID_PPV_ARGS(&factory)));
        CHECK(factory->CreateInstance(nullptr, &inner, &surface));
        CHECK(surface.As(&element));
        CHECK(surface.As(&target));
        ComPtr<X::IFrameworkElement> layout;
        CHECK(surface.As(&layout));
        EventRegistrationToken token{};
        CHECK(layout->add_SizeChanged(Callback<X::ISizeChangedEventHandler>(
            [this](IInspectable*, X::ISizeChangedEventArgs* args) -> HRESULT {
                F::Size size{};
                if (SUCCEEDED(args->get_NewSize(&size))) {
                    pendingSize = size;
                    resizePending = true;
                    ui.dirty = true;
                }
                return S_OK;
            }).Get(), &token));
        fullWindow(true);
        ui.widthPx = renderWidth;
        HRESULT hr = ui.create(window.Get(), target.Get(), session->safeStart, tripleBuffer());
        if (SUCCEEDED(hr)) hr = xamlWindow->put_Content(element.Get());
        if (FAILED(hr)) {
            fullWindow(false);
            ui = Output();
            ui.readTheme();
            return hr;
        }
        panel = target;
        auto& keyboard = session->keyboard.native;
        if (FAILED(keyboard.attach(surface.Get()))) {
            keyboard.detach();
            logLine(MEGLER_LOG_WARN, "phone: native input unavailable, using the built-in keyboard", nullptr);
        }
        presenter.stats = {};
        return S_OK;
    }
    void detachPlayer() {
        session->keyboard.native.detach();
        presenter.stop();
        panel->SetSwapChain(nullptr);
        panel.Reset();
        fullWindow(false);
        ui = Output();
        ui.readTheme();
        currentPage = nullptr;
    }

    HRESULT openWindow() {
        ComPtr<X::IWindowStatics> windows;
        CHECK(RoGetActivationFactory(HS(L"Windows.UI.Xaml.Window"), IID_PPV_ARGS(&windows)));
        CHECK(windows->get_Current(&xamlWindow));
        CHECK(xamlWindow->get_CoreWindow(&window));
        fullWindow(false); // XAML lays out the launcher below the system bar.
        // The Phone metadata exposes a composable constructor for the
        // timer and panel. Only BitmapImage has a plain activation factory.
        ComPtr<X::IDispatcherTimerFactory> timers;
        ComPtr<IInspectable> inner;
        CHECK(RoGetActivationFactory(HS(L"Windows.UI.Xaml.DispatcherTimer"), IID_PPV_ARGS(&timers)));
        CHECK(timers->CreateInstance(nullptr, &inner, &timer));
        EventRegistrationToken t{};
        CHECK(timer->add_Tick(Callback<F::IEventHandler<IInspectable*>>(
            [this](IInspectable*, IInspectable*) -> HRESULT {
                pump();
                return S_OK;
            }).Get(), &t));
        CHECK(listenApp());
        CHECK(listen());
        CHECK(setup());
        // Put a real visual in the Window before the first Activate, even
        // on a cold tile launch or a file picker continuation.
        HRESULT hr = renderLauncher();
        if (FAILED(hr)) launcherError(hr);
        return S_OK;
    }
    HRESULT activated(IInspectable* event) {
        ComPtr<A::Activation::IActivatedEventArgs> args;
        CHECK(event->QueryInterface(IID_PPV_ARGS(&args)));
        if (!initialized) CHECK(openWindow());
        if (FAILED(activation(args.Get()))) {
            message = L"Could not open that APK.";
            ui.dirty = true;
        }
        schedule(1);
        return S_OK;
    }

public:
    HRESULT initialize() {
        ComPtr<X::IApplicationFactory> factory;
        ComPtr<IInspectable> inner;
        ComPtr<X::IApplication> application;
        CHECK(RoGetActivationFactory(HS(L"Windows.UI.Xaml.Application"), IID_PPV_ARGS(&factory)));
        CHECK(factory->CreateInstance(static_cast<X::IApplicationOverrides*>(this), &inner, &application));
        CHECK(SetComposableBasePointers(inner.Get(), factory.Get()));
        composed = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnWindowCreated(X::IWindowCreatedEventArgs* args) override {
        if (!composed) return S_OK;
        ComPtr<X::IApplicationOverrides> base;
        CHECK(GetComposableBase().As(&base));
        return base->OnWindowCreated(args);
    }
    HRESULT STDMETHODCALLTYPE OnLaunched(A::Activation::ILaunchActivatedEventArgs* e) override { return activated(e); }
    HRESULT STDMETHODCALLTYPE OnFileActivated(A::Activation::IFileActivatedEventArgs* e) override { return activated(e); }
    HRESULT STDMETHODCALLTYPE OnActivated(A::Activation::IActivatedEventArgs* e) override { return activated(e); }
    // These contracts are not registered by the phone manifest.
    HRESULT STDMETHODCALLTYPE OnSearchActivated(A::Activation::ISearchActivatedEventArgs*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnShareTargetActivated(A::Activation::IShareTargetActivatedEventArgs*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnFileOpenPickerActivated(A::Activation::IFileOpenPickerActivatedEventArgs*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnFileSavePickerActivated(A::Activation::IFileSavePickerActivatedEventArgs*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnCachedFileUpdaterActivated(A::Activation::ICachedFileUpdaterActivatedEventArgs*) override { return S_OK; }
