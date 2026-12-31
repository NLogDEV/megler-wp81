// Included inside namespace phone. The Android field remains the visual
// editor. These XAML controls give the phone's text service a focus target.
namespace XI = X::Input;
namespace VM = W::UI::ViewManagement;
struct NativeKeyboard {
    NativePage controls;
    ComPtr<XC::ITextBox> text;
    ComPtr<XC::IPasswordBox> password;
    ComPtr<VM::IInputPane> pane;
    EventRegistrationToken showing{}, hiding{};
    wstring previous;
    bool ready = false, active = false, secret = false, resetting = false;
    float covered = 0;
    ULONGLONG opened = 0, hidden = 0, measureAt = 0;

    void reset() {
        resetting = true;
        previous = L" ";
        if (secret) password->put_Password(HS(L" "));
        else {
            text->put_Text(HS(L" "));
            text->Select(1, 0);
        }
        resetting = false;
    }
    HRESULT changed(bool sensitive) {
        if (!active || secret != sensitive || resetting) return S_OK;
        HString value;
        CHECK(secret ? password->get_Password(value.GetAddressOf()) : text->get_Text(value.GetAddressOf()));
        UINT32 length = 0;
        const wchar_t* raw = value.GetRawBuffer(&length);
        wstring next(raw, length);
        if (next == previous) return S_OK;
        // PasswordBox has no Select(start, length). Some versions put
        // the caret before the spacer when Password is assigned.
        if (secret && next.size() > 1 && next.front() != L' ' && next.back() == L' ')
            next.pop_back();
        auto delta = changedTail(previous, next);
        for (unsigned i = 0; i < delta.erase; ++i) megler_text_key(MEGLER_TEXT_BACKSPACE);
        if (delta.start < next.size()) megler_text_commit(utf8(next.substr(delta.start)).c_str());
        // Keep a short tail for composition. Don't retain passwords.
        if (secret || !delta.start || next.size() > 256) reset();
        else previous = std::move(next);
        return S_OK;
    }
    HRESULT keys(const wchar_t* name) {
        ComPtr<X::IUIElement> item;
        CHECK(controls.get(name, item));
        EventRegistrationToken t{};
        return item->add_KeyDown(Callback<XI::IKeyEventHandler>(
            [this](IInspectable*, XI::IKeyRoutedEventArgs* e) -> HRESULT {
                W::System::VirtualKey key{};
                CHECK(e->get_Key(&key));
                if (!active || key != W::System::VirtualKey_Enter) return S_OK;
                megler_text_key(MEGLER_TEXT_ENTER);
                reset();
                return e->put_Handled(true);
            }).Get(), &t);
    }
    HRESULT attach(XC::ISwapChainPanel* surface) {
        ComPtr<XC::IPanel> panel;
        ComPtr<F::Collections::IVector<X::UIElement*>> children;
        CHECK(surface->QueryInterface(IID_PPV_ARGS(&panel)));
        CHECK(panel->get_Children(&children));
        CHECK(controls.load(markup::Keyboard));
        CHECK(controls.get(L"Editor", text));
        CHECK(controls.get(L"Secret", password));
        EventRegistrationToken t{};
        CHECK(text->add_TextChanged(Callback<XC::ITextChangedEventHandler>(
            [this](IInspectable*, XC::ITextChangedEventArgs*) -> HRESULT { return changed(false); }).Get(), &t));
        CHECK(password->add_PasswordChanged(Callback<X::IRoutedEventHandler>(
            [this](IInspectable*, X::IRoutedEventArgs*) -> HRESULT { return changed(true); }).Get(), &t));
        CHECK(keys(L"Editor"));
        CHECK(keys(L"Secret"));
        ComPtr<VM::IInputPaneStatics> factory;
        CHECK(RoGetActivationFactory(HS(L"Windows.UI.ViewManagement.InputPane"), IID_PPV_ARGS(&factory)));
        CHECK(factory->GetForCurrentView(&pane));
        using Handler = F::ITypedEventHandler<VM::InputPane*, VM::InputPaneVisibilityEventArgs*>;
        CHECK(pane->add_Showing(Callback<Handler>(
            [this](VM::IInputPane*, VM::IInputPaneVisibilityEventArgs* args) -> HRESULT {
                if (!active) return S_OK;
                F::Rect rect{};
                CHECK(args->get_OccludedRect(&rect));
                covered = rect.Height;
                hidden = 0;
                return args->put_EnsuredFocusedElementInView(true);
            }).Get(), &showing));
        CHECK(pane->add_Hiding(Callback<Handler>(
            [this](VM::IInputPane*, VM::IInputPaneVisibilityEventArgs*) -> HRESULT {
                covered = 0;
                if (active) hidden = GetTickCount64();
                return S_OK;
            }).Get(), &hiding));
        CHECK(children->Append(controls.root.Get()));
        ready = true;
        return S_OK;
    }
    void detach() {
        if (pane) {
            pane->remove_Showing(showing);
            pane->remove_Hiding(hiding);
        }
        *this = NativeKeyboard{};
    }
    HRESULT focus(const wchar_t* name) {
        ComPtr<XC::IControl> control;
        CHECK(controls.get(name, control));
        boolean focused = false;
        CHECK(control->Focus(X::FocusState_Programmatic, &focused));
        return focused ? S_OK : E_FAIL;
    }
    HRESULT scope(int kind, int enter) {
        XI::InputScopeNameValue value = XI::InputScopeNameValue_Default;
        if (kind == MEGLER_KEYBOARD_PHONE) value = XI::InputScopeNameValue_TelephoneNumber;
        else if (kind == MEGLER_KEYBOARD_NUMBER || kind == MEGLER_KEYBOARD_DATETIME)
            value = XI::InputScopeNameValue_Number;
        else if (kind == MEGLER_KEYBOARD_EMAIL) value = XI::InputScopeNameValue_EmailSmtpAddress;
        else if (kind == MEGLER_KEYBOARD_URL) value = XI::InputScopeNameValue_Url;
        else if (enter == MEGLER_ENTER_SEARCH) value = XI::InputScopeNameValue_Search;
        ComPtr<IInspectable> instance, item;
        ComPtr<XI::IInputScope> input;
        ComPtr<XI::IInputScopeName> name;
        ComPtr<F::Collections::IVector<XI::InputScopeName*>> names;
        CHECK(RoActivateInstance(HS(L"Windows.UI.Xaml.Input.InputScope"), &instance));
        CHECK(instance.As(&input));
        CHECK(RoActivateInstance(HS(L"Windows.UI.Xaml.Input.InputScopeName"), &item));
        CHECK(item.As(&name));
        CHECK(name->put_NameValue(value));
        CHECK(input->get_Names(&names));
        CHECK(names->Append(name.Get()));
        return text->put_InputScope(input.Get());
    }
    void measure(ULONGLONG now) {
        // A language switch or emoji panel can resize a visible pane.
        if (!active || hidden || now < measureAt) return;
        measureAt = now + 250;
        F::Rect rect{};
        if (SUCCEEDED(pane->get_OccludedRect(&rect)) && rect.Height > 0) covered = rect.Height;
    }
    void close() {
        if (!active) return;
        active = false;
        focus(L"Dismiss");
        password->put_Password(nullptr);
        text->put_Text(nullptr);
        previous.clear();
        hidden = opened = 0;
        covered = 0;
    }
    bool open(int kind, int flags, int enter) {
        if (!ready) return false;
        bool sensitive = kind == MEGLER_KEYBOARD_PASSWORD || kind == MEGLER_KEYBOARD_NUMBER_PASSWORD;
        if (active && secret != sensitive) close();
        active = false;
        secret = sensitive;
        if (!secret) {
            bool predict = kind == MEGLER_KEYBOARD_TEXT && !(flags & MEGLER_KEYBOARD_F_NO_SUGGESTIONS);
            text->put_IsSpellCheckEnabled(predict);
            text->put_IsTextPredictionEnabled(predict);
            scope(kind, enter);
        }
        reset();
        opened = GetTickCount64();
        hidden = 0;
        active = true;
        if (FAILED(focus(secret ? L"Secret" : L"Editor"))) {
            close();
            return false;
        }
        if (!secret) text->Select(1, 0);
        measureAt = 0;
        measure(opened);
        return true;
    }
};
