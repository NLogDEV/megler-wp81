    // The list stays alive while visiting settings or app options, preserving
    // the pivot and inertial scroll position. Never retain it in a guest.
    NativePage library, options, preferencesPage, prompt;
    NativePage* currentPage = nullptr;
    size_t scrollTo = 0;
    unsigned catalogVersion = 0;
    ComPtr<F::IPropertyValueStatics> values;

    void invalidateLibrary() {
        ++catalogVersion;
        if (currentPage == &library) currentPage = nullptr;
        library = {};
        scrollTo = 0;
    }
    void releaseLauncher() {
        invalidateLibrary();
        options = {};
        preferencesPage = {};
        prompt = {};
        currentPage = nullptr;
        values.Reset();
    }
    void nativeError(const char* step, HRESULT hr) {
        char text[128];
        snprintf(text, sizeof(text), "phone: XAML %s failed (0x%08lx)", step, (unsigned long)hr);
        logLine(MEGLER_LOG_ERROR, text, nullptr);
    }
    void launcherError(HRESULT hr) {
        nativeError("launcher", hr);
        // Even a missing system resource must leave a readable diagnostic.
        NativePage error;
        if (SUCCEEDED(error.load(L"<TextBlock xmlns='http://schemas.microsoft.com/winfx/2006/xaml/presentation' "
                                 L"Margin='20,60,20,0' TextWrapping='Wrap' FontSize='20'/>"))) {
            ComPtr<XC::ITextBlock> block;
            wchar_t text[156];
            swprintf_s(text, L"Could not open the launcher (0x%08lX). Close Megler and reopen it.", (unsigned long)hr);
            if (SUCCEEDED(error.root.As(&block))) block->put_Text(HStringReference(text).Get());
            xamlWindow->put_Content(error.root.Get());
        }
        currentPage = nullptr;
    }
    HRESULT display(NativePage& target) {
        if (currentPage != &target) {
            CHECK(xamlWindow->put_Content(target.root.Get()));
            currentPage = &target;
        }
        return S_OK;
    }
    void changed() {
        ui.dirty = true;
        schedule(1);
    }
    template<class ActionFn>
    HRESULT actionButton(NativePage& screen, const wchar_t* name, ActionFn fn) {
        return screen.click(name, [this, owner = &screen, fn](IInspectable*) {
            if (panel || tileOp || currentPage != owner || ui.dirty) return;
            message.clear();
            noticeUntil = 0;
            fn();
            changed();
        });
    }
    HRESULT notice(NativePage& screen) {
        CHECK(screen.text(L"Notice", message));
        return screen.show(L"Notice", !message.empty());
    }

    // Box indices only. ListView creates the controls for the viewport and
    // recycles them as the user scrolls. No pointer into a vector crosses a
    // worker scan, deletion or import.
    static UINT32 rowIndex(IInspectable* item) {
        ComPtr<F::IPropertyValue> value;
        UINT32 index = UINT32_MAX;
        if (item && SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&value)))) value->GetUInt32(&index);
        return index;
    }
    bool inLibrary(unsigned version) const {
        return version == catalogVersion && !panel && state == Ready && page == Page::Library && !details && !tileOp;
    }
    HRESULT populateRow(XC::IContainerContentChangingEventArgs* args, unsigned version) {
        boolean recycled = false;
        CHECK(args->get_InRecycleQueue(&recycled));
        if (recycled || version != catalogVersion || state == Scanning || state == Copying || state == Deleting) return S_OK;
        ComPtr<XP::ISelectorItem> container;
        ComPtr<XC::IContentControl2> control;
        ComPtr<X::IUIElement> root;
        ComPtr<IInspectable> item;
        CHECK(args->get_Item(&item));
        UINT32 index = rowIndex(item.Get());
        if (index >= catalog.items.size()) return S_OK;
        CHECK(args->get_ItemContainer(&container));
        CHECK(container.As(&control));
        CHECK(control->get_ContentTemplateRoot(&root));
        if (!root) return S_OK;
        NativePage row;
        CHECK(row.bind(root.Get()));
        const auto& entry = catalog.items[index];
        CHECK(row.text(L"Title", entry.title));
        CHECK(row.text(L"Subtitle", entry.subtitle));
        CHECK(row.text(L"Initial", entry.title.substr(0, !entry.title.empty() && IS_HIGH_SURROGATE(entry.title[0]) ? 2 : 1)));
        CHECK(row.show(L"Options", !entry.demo));
        ComPtr<X::IFrameworkElement> button;
        ComPtr<IInspectable> old;
        CHECK(row.get(L"Options", button));
        CHECK(button->get_Tag(&old));
        if (!old) {
            CHECK(row.click(L"Options", [this, version](IInspectable* sender) {
                if (!inLibrary(version)) return;
                ComPtr<X::IFrameworkElement> source;
                ComPtr<IInspectable> tag;
                if (FAILED(sender->QueryInterface(IID_PPV_ARGS(&source))) || FAILED(source->get_Tag(&tag))) return;
                auto i = rowIndex(tag.Get());
                if (i < 3 || i >= catalog.items.size()) return;
                menu(i);
                changed();
            }));
        }
        CHECK(button->put_Tag(item.Get()));
        ComPtr<XC::IImage> image;
        CHECK(row.get(L"Icon", image));
        CHECK(image->put_Source(nullptr));
        bool shown = false;
        if (entry.iconBytes) {
            auto path = entry.cache(L".png").substr(dataDir.size()+1);
            std::replace(path.begin(), path.end(), L'\\', L'/');
            shown = SUCCEEDED(loadIcon(image.Get(), L"ms-appdata:///local/" + path));
        }
        CHECK(row.show(L"Badge", !shown));
        return args->put_Handled(true);
    }
    HRESULT fillList(const wchar_t* name, UINT32 begin, UINT32 end) {
        ComPtr<XC::IListViewBase> list;
        ComPtr<XC::IListViewBase2> recycling;
        ComPtr<ItemVector> items;
        CHECK(library.get(name, list));
        CHECK(list.As(&recycling));
        CHECK(library.items(name, items));
        EventRegistrationToken token{};
        const unsigned version = catalogVersion;
        using Changing = F::ITypedEventHandler<XC::ListViewBase*, XC::ContainerContentChangingEventArgs*>;
        CHECK(recycling->add_ContainerContentChanging(Callback<Changing>(
            [this, version](XC::IListViewBase*, XC::IContainerContentChangingEventArgs* args) -> HRESULT {
                HRESULT hr = populateRow(args, version);
                if (FAILED(hr)) nativeError("app row", hr);
                return S_OK;
            }).Get(), &token));
        CHECK(list->add_ItemClick(Callback<XC::IItemClickEventHandler>(
            [this, version](IInspectable*, XC::IItemClickEventArgs* args) -> HRESULT {
                if (!inLibrary(version)) return S_OK;
                ComPtr<IInspectable> item;
                CHECK(args->get_ClickedItem(&item));
                launch(rowIndex(item.Get()));
                changed();
                return S_OK;
            }).Get(), &token));
        for (UINT32 i = begin; i < end; ++i) {
            ComPtr<IInspectable> item;
            CHECK(values->CreateUInt32(i, &item));
            CHECK(items->Append(item.Get()));
        }
        return S_OK;
    }
    HRESULT showLibrary() {
        if (!library.root) {
            CHECK(library.load(markup::Library));
            if (!values) CHECK(RoGetActivationFactory(HS(L"Windows.Foundation.PropertyValue"), IID_PPV_ARGS(&values)));
            CHECK(fillList(L"Apps", 3, UINT32(catalog.items.size())));
            CHECK(fillList(L"Demos", 0, 3));
            CHECK(library.show(L"Empty", catalog.items.size() == 3));
            CHECK(actionButton(library, L"Add", [this] {
                if (FAILED(pick())) message = L"Could not open the file picker.";
            }));
            CHECK(actionButton(library, L"Settings", [this] { page = Page::Settings; }));
        }
        if (!message.empty() && !noticeUntil) noticeUntil = GetTickCount64() + 3500;
        CHECK(notice(library));
        CHECK(display(library));
        if (scrollTo >= 3 && scrollTo < catalog.items.size()) {
            ComPtr<ItemVector> items;
            ComPtr<IInspectable> item;
            ComPtr<XC::IListViewBase> list;
            if (SUCCEEDED(library.items(L"Apps", items)) && SUCCEEDED(library.get(L"Apps", list)) &&
                SUCCEEDED(items->GetAt(UINT32(scrollTo-3), &item))) list->ScrollIntoView(item.Get());
            scrollTo = 0;
        }
        return S_OK;
    }

    void leaveSettings() {
        page = Page::Library;
        message.clear();
        changed();
    }
    void changeSetting(PhoneSettings next) {
        if (page != Page::Settings || currentPage != &preferencesPage || settings.encode() == next.encode()) return;
        if (FAILED(saveSettings(next))) {
            message = L"Could not save settings. Try again.";
            currentPage = nullptr;
            preferencesPage = {};
        } else message.clear();
        changed();
    }
    HRESULT choices(const wchar_t* name, unsigned count, bool dnsPage) {
        ComPtr<ItemVector> items;
        ComPtr<XP::ISelector> selector;
        CHECK(preferencesPage.items(name, items));
        CHECK(preferencesPage.get(name, selector));
        for (unsigned i = 0; i < count; ++i) {
            ComPtr<IInspectable> label;
            auto text = dnsPage ? providers[i].label : logLevels[i];
            CHECK(values->CreateString(HStringReference(text).Get(), &label));
            CHECK(items->Append(label.Get()));
        }
        CHECK(selector->put_SelectedIndex(dnsPage ? settings.provider : settings.log));
        EventRegistrationToken token{};
        return selector->add_SelectionChanged(Callback<XC::ISelectionChangedEventHandler>(
            [this, count, dnsPage](IInspectable* sender, XC::ISelectionChangedEventArgs*) -> HRESULT {
                ComPtr<XP::ISelector> source;
                INT32 index = -1;
                CHECK(sender->QueryInterface(IID_PPV_ARGS(&source)));
                CHECK(source->get_SelectedIndex(&index));
                if (UINT32(index) < count) {
                    PhoneSettings next = settings;
                    (dnsPage ? next.provider : next.log) = unsigned(index);
                    changeSetting(next);
                }
                return S_OK;
            }).Get(), &token);
    }
    HRESULT toggle(const wchar_t* name, bool PhoneSettings::*field) {
        ComPtr<XC::IToggleSwitch> control;
        CHECK(preferencesPage.get(name, control));
        CHECK(control->put_IsOn(settings.*field));
        EventRegistrationToken token{};
        return control->add_Toggled(Callback<X::IRoutedEventHandler>(
            [this, field](IInspectable* sender, X::IRoutedEventArgs*) -> HRESULT {
                ComPtr<XC::IToggleSwitch> source;
                boolean on = false;
                CHECK(sender->QueryInterface(IID_PPV_ARGS(&source)));
                CHECK(source->get_IsOn(&on));
                PhoneSettings next = settings;
                next.*field = on;
                changeSetting(next);
                return S_OK;
            }).Get(), &token);
    }
    HRESULT showSettings() {
        if (!preferencesPage.root) {
            CHECK(preferencesPage.load(markup::Settings));
            CHECK(choices(L"Resolver", PhoneSettings::providerCount, true));
            CHECK(choices(L"Logging", PhoneSettings::levelCount, false));
            CHECK(toggle(L"Adaptive", &PhoneSettings::adaptive));
            CHECK(toggle(L"Native", &PhoneSettings::nativeResolution));
            CHECK(toggle(L"Limit", &PhoneSettings::limitGL));
            CHECK(actionButton(preferencesPage, L"Back", [this] { leaveSettings(); }));
        }
        CHECK(notice(preferencesPage));
        return display(preferencesPage);
    }
    HRESULT showOptions() {
        if (!options.root) {
            CHECK(options.load(markup::Options));
            CHECK(actionButton(options, L"Open", [this] { launch(selected, Inspecting, false, false, sharePictures); }));
            CHECK(actionButton(options, L"Safe", [this] { launch(selected, Inspecting, true, false, sharePictures); }));
            CHECK(actionButton(options, L"Microphone", [this] { launch(selected, Inspecting, false, true, sharePictures); }));
            CHECK(actionButton(options, L"Gallery", [this] { sharePictures = !sharePictures; }));
            CHECK(actionButton(options, L"Pin", [this] { changeTile(false); }));
            CHECK(actionButton(options, L"Cache", [this] { action = Action::Cache; launch(selected, Checking); }));
            CHECK(actionButton(options, L"Data", [this] { action = Action::Data; launch(selected, Checking); }));
            CHECK(actionButton(options, L"Remove", [this] { action = Action::Remove; confirming = true; }));
            CHECK(actionButton(options, L"Back", [this] { details = false; }));
        }
        const auto& entry = catalog.items[selected];
        CHECK(options.text(L"Title", entry.title));
        CHECK(options.text(L"Subtitle", entry.subtitle));
        CHECK(options.caption(L"Gallery", sharePictures ? L"pictures library: on" : L"pictures library: off"));
        CHECK(options.caption(L"Pin", pinned ? L"unpin from Start" : L"pin to Start"));
        CHECK(notice(options));
        return display(options);
    }

    void answerPrompt(bool accept) {
        if (state == Importing) {
            if (lastStoreState == Store::Confirm || lastStoreState == Store::Result) promptAction(accept);
        } else if (state == Ready && details && confirming) {
            if (!accept) confirming = false;
            else if (action == Action::Remove) changeTile(true);
            else clearOnStart();
        }
    }
    void reviewStep(bool next) {
        if (!reviewing()) return;
        size_t count = session->store.batch.size();
        reviewIndex = (reviewIndex + (next ? 1 : count-1)) % count;
    }

    struct PromptText {
        wstring heading, summary, package, detail, warning, accept;
        bool cancel = false, review = false;
    };
    PromptText installerText() const {
        PromptText text;
        const auto& s = session->store;
        bool confirm = lastStoreState == Store::Confirm;
        if (!confirm && lastStoreState != Store::Result) {
            text.heading = lastStoreState == Store::Working ? L"installing…" : L"checking apps…";
            return text;
        }
        text.heading = confirm ? L"install app?" : L"app installer";
        text.accept = confirm ? (s.update ? L"update" : L"install") : L"done";
        text.cancel = confirm;
        if (confirm) {
            text.package = s.candidate.package;
            text.warning = L"Only install trusted apps. Android apps share Megler’s files and permissions. "
                           L"Updates keep app data. Megler does not check whether signers match.";
        } else text.summary = s.notice;
        if (reviewing()) {
            const auto& item = s.batch[reviewIndex];
            text.review = s.batch.size() > 1;
            if (confirm) {
                text.heading = L"install apps?";
                text.accept = L"install all";
                text.summary = std::to_wstring(s.readyCount) + L" ready";
                if (s.updateCount) text.summary += L" · " + std::to_wstring(s.updateCount) + L" to update";
            }
            text.summary += L"\n" + std::to_wstring(reviewIndex+1) + L" of " + std::to_wstring(s.batch.size());
            if (!item.ready) text.summary += L" · skipped";
            else if (confirm) text.summary += item.update ? L" · update" : L" · install";
            text.package = item.report.package.empty() ? L"Unknown package" : item.report.package;
            text.detail = item.detail.empty() ? item.report.title : item.detail;
        }
        return text;
    }
    PromptText promptText() const {
        PromptText text;
        if (tileOp) text.heading = L"waiting for Start…";
        else if (state == Importing) return installerText();
        else if (state == Ready && confirming) {
            bool remove = action == Action::Remove, data = action == Action::Data;
            text.heading = remove ? L"delete app?" : data ? L"clear data?" : L"clear cache?";
            text.package = catalog.items[selected].title;
            text.detail = remove ? catalog.items[selected].subtitle : session->report.package;
            text.accept = remove ? L"delete" : data ? L"clear data" : L"clear cache";
            text.cancel = true;
            text.warning = remove ?
                L"Delete this copy and its tile? Removing the last copy erases the app’s accounts, settings, files and cache. Your original APK stays. This cannot be undone." :
                data ? L"Next launch will erase accounts, settings, databases, cache and files for every copy of this package. This cannot be undone." :
                L"Next launch will clear temporary files for every copy of this package. Accounts, settings and databases will stay.";
        } else if (state == Copying) {
            text.heading = L"adding apps…";
            text.summary = copyProgress();
        } else text.heading = state == Scanning ? L"loading apps…" : state == Deleting ? L"removing app…" : L"reading APK…";
        return text;
    }
    HRESULT showPrompt() {
        if (!prompt.root) {
            CHECK(prompt.load(markup::Prompt));
            CHECK(actionButton(prompt, L"Accept", [this] { answerPrompt(true); }));
            CHECK(actionButton(prompt, L"Cancel", [this] { answerPrompt(false); }));
            CHECK(actionButton(prompt, L"Previous", [this] { reviewStep(false); }));
            CHECK(actionButton(prompt, L"Next", [this] { reviewStep(true); }));
        }
        auto text = promptText();
        CHECK(prompt.text(L"Heading", text.heading));
        CHECK(prompt.text(L"Summary", text.summary));
        CHECK(prompt.text(L"Package", text.package));
        CHECK(prompt.text(L"Detail", text.detail));
        CHECK(prompt.text(L"Warning", text.warning));
        CHECK(prompt.show(L"Progress", text.accept.empty()));
        CHECK(prompt.show(L"Review", text.review));
        CHECK(prompt.show(L"Cancel", text.cancel));
        CHECK(prompt.show(L"Accept", !text.accept.empty()));
        if (!text.accept.empty()) CHECK(prompt.caption(L"Accept", text.accept));
        return display(prompt);
    }
    HRESULT renderLauncher() {
        if (state != Ready || tileOp || confirming) return showPrompt();
        if (page == Page::Settings) return showSettings();
        return details ? showOptions() : showLibrary();
    }
