// Android requests visibility on its own threads. Only the view thread
// edits the layout or draws, using the same key rectangles for hit tests.
struct Keyboard {
    NativeKeyboard native;
    bool custom() const { return visible && !native.active; }
    volatile LONG request = 0;
    bool visible = false, symbols = false, shift = false, caps = false;
    int enter = 0, pressed = -1;
    static constexpr int height = 208;
    static void show(void* user, int kind, int flags, int action) {
        auto* k = static_cast<Keyboard*>(user);
        InterlockedExchange(&k->request, 1 | (kind << 1) | (flags << 8) | (action << 16));
    }
    static void hide(void* user) {
        InterlockedExchange(&static_cast<Keyboard*>(user)->request, -1);
    }
    // Android can copy on a worker thread. Only the most recent text needs
    // to reach XAML. Never wait for the view thread or retain the guest buffer.
    SRWLOCK clipLock = SRWLOCK_INIT;
    volatile LONG clipPending = 0;
    wstring clip;
    static void writeClipboard(void* user, const uint16_t* text, int length) {
        auto& k = *static_cast<Keyboard*>(user);
        wstring next;
        if (text && length > 0 && length <= 512 * 1024)
            next.assign(reinterpret_cast<const wchar_t*>(text), length);
        AcquireSRWLockExclusive(&k.clipLock);
        k.clip.swap(next);
        InterlockedExchange(&k.clipPending, k.clip.empty() ? 0 : 1);
        ReleaseSRWLockExclusive(&k.clipLock);
    }
    static HRESULT systemClipboard(HSTRING text) {
        // The WinRT clipboard is available on newer phones. Resolve the
        // factory at runtime so the same package still loads on 8.1.
        namespace Transfer = W::ApplicationModel::DataTransfer;
        ComPtr<Transfer::IClipboardStatics> clipboard;
        CHECK(RoGetActivationFactory(HS(L"Windows.ApplicationModel.DataTransfer.Clipboard"),
                                     IID_PPV_ARGS(&clipboard)));
        ComPtr<IInspectable> object;
        ComPtr<Transfer::IDataPackage> data;
        CHECK(RoActivateInstance(HS(L"Windows.ApplicationModel.DataTransfer.DataPackage"), &object));
        CHECK(object.As(&data));
        CHECK(data->SetText(text));
        CHECK(clipboard->SetContent(data.Get()));
        clipboard->Flush(); // A successful SetContent already owns the data.
        return S_OK;
    }

    static HRESULT copyToPhone(const wstring& value, XC::IRichEditBox* box) {
        HString text;
        CHECK(text.Set(value.c_str(), static_cast<UINT32>(value.size())));
        HRESULT hr = systemClipboard(text.Get());
        if (SUCCEEDED(hr) || !box) return hr;

        // Phone 8.1 exposes Copy on a live XAML text range. Use a separate
        // editor in the window, without changing keyboard focus or the
        // user's selection. Explicitly exclude the final paragraph mark.
        ComPtr<W::UI::Text::ITextDocument> doc;
        ComPtr<W::UI::Text::ITextRange> range;
        CHECK(box->get_Document(&doc));
        CHECK(doc->SetText(W::UI::Text::TextSetOptions_None, text.Get()));
        INT32 end = static_cast<INT32>(value.size());
        for (size_t i = 1; i < value.size(); ++i)
            if (value[i-1] == L'\r' && value[i] == L'\n') --end;
        hr = doc->GetRange(0, end, &range);
        if (SUCCEEDED(hr)) hr = range->Copy();
        doc->SetText(W::UI::Text::TextSetOptions_None, nullptr);
        return hr;
    }
    void flushClipboard() {
        if (!clipPending) return;
        wstring value;
        AcquireSRWLockExclusive(&clipLock);
        value.swap(clip);
        InterlockedExchange(&clipPending, 0);
        ReleaseSRWLockExclusive(&clipLock);
        if (value.empty()) return;
        ComPtr<XC::IRichEditBox> box;
        if (native.ready) native.controls.get(L"CopyBuffer", box);
        HRESULT hr = copyToPhone(value, box.Get());
        if (hr != S_OK) {
            char line[128];
            snprintf(line, sizeof(line), "phone: clipboard copy returned 0x%08lx, text remains in Android",
                     static_cast<unsigned long>(hr));
            logLine(MEGLER_LOG_WARN, line, nullptr);
        }
    }
    void close(Output& ui, bool byUser) {
        if (!visible) return;
        native.close();
        visible = false;
        pressed = -1;
        megler_keyboard_height(0);
        if (byUser) megler_keyboard_closed();
        ui.dirty = true;
    }
    void update(Output& ui) {
        flushClipboard();
        LONG r = InterlockedExchange(&request, 0);
        if (native.active && !r) {
            const auto now = GetTickCount64();
            native.measure(now);
            if (native.hidden && now - native.hidden > 200) {
                close(ui, true);
                return;
            }
            // Some phone images accept focus without opening the input pane.
            if (!native.hidden && native.covered <= 0 && now - native.opened >= 1500) {
                native.close();
                megler_keyboard_height(int(height * ui.heightPx / ui.height + 0.5f));
                ui.dirty = true;
            }
        }
        if (!r) return;
        if (r < 0) { close(ui, false); return; }
        int kind = (r >> 1) & 127, flags = (r >> 8) & 255;
        if (visible && (flags & MEGLER_KEYBOARD_F_AGAIN)) return;
        symbols = kind == MEGLER_KEYBOARD_PHONE || kind == MEGLER_KEYBOARD_NUMBER ||
                  kind == MEGLER_KEYBOARD_NUMBER_PASSWORD || kind == MEGLER_KEYBOARD_DATETIME;
        enter = r >> 16;
        caps = (flags & MEGLER_KEYBOARD_F_CAP_ALL) != 0;
        shift = caps;
        pressed = -1;
        if (!native.open(kind, flags, enter)) {
            native.close();
            megler_keyboard_height(int(height * ui.heightPx / ui.height + 0.5f));
        }
        visible = true;
        ui.dirty = true;
    }
    struct Key { float x, y, width; char code; };
    static constexpr char mode = 1, change = 2, erase = 3, submit = 4, dismiss = 5;
    Key keys[34]{};
    int count = 0;
    void layout(float top) {
        count = 0;
        auto add = [&](float x, int row, float w, char c) {
            keys[count++] = {x, top + 52 * row, w, c};
        };
        auto row = [&](int r, float x, const char* chars) {
            while (*chars) { add(x, r, 36, *chars++); x += 36; }
        };
        row(0, 0, symbols ? "1234567890" : shift ? "QWERTYUIOP" : "qwertyuiop");
        row(1, 18, symbols ? (shift ? "*'~^\\`%&@" : "@#$%&-+()") : shift ? "ASDFGHJKL" : "asdfghjkl");
        add(0, 2, 54, change);
        row(2, 54, symbols ? (shift ? "[]{}<>|" : "!?/:;_\"") : shift ? "ZXCVBNM" : "zxcvbnm");
        add(306, 2, 54, erase);
        add(0, 3, 58, mode);
        add(58, 3, 42, dismiss);
        add(100, 3, 36, symbols ? '=' : ',');
        add(136, 3, 110, ' ');
        add(246, 3, 36, '.');
        add(282, 3, 78, submit);
    }
    int hit(float x, float y) const {
        for (int i = 0; i < count; ++i) {
            auto k = keys[i];
            if (x >= k.x && x < k.x + k.width && y >= k.y && y < k.y + 52) return i;
        }
        return -1;
    }
    void type(Output& ui, int index) {
        if (index < 0 || index >= count) return;
        char c = keys[index].code;
        switch (c) {
        case dismiss: close(ui, true); break;
        case change: shift = !shift; break;
        case mode: symbols = !symbols; shift = false; break;
        case erase: megler_text_key(MEGLER_TEXT_BACKSPACE); break;
        case submit: megler_text_key(MEGLER_TEXT_ENTER); break;
        default: {
            char text[] = {c, 0};
            megler_text_commit(text);
            if (!symbols) shift = caps;
        }}
        layout(keys[0].y);
        ui.dirty = true;
    }
    wstring caption(char c) const {
        static const wchar_t* actions[] = {L"done", L"enter", L"go", L"search", L"send", L"next", L"prev"};
        switch (c) {
        case mode: return symbols ? L"abc" : L"123";
        case change: return symbols ? (shift ? L"1/2" : L"2/2") : L"↑";
        case erase: return L"←";
        case submit: return actions[enter >= 0 && enter < 7 ? enter : 0];
        case dismiss: return L"↓";
        case ' ': return L"space";
        default: return wstring(1, wchar_t(c));
        }
    }
    ComPtr<IDWriteTextFormat> normal, compactFont;
    void draw(Output& ui, float bottom) {
        layout(bottom - height);
        auto fill = [&](D2D1_RECT_F r, UINT32 color) {
            ui.brush->SetColor(D2D1::ColorF(color));
            ui.target->FillRectangle(r, ui.brush.Get());
        };
        fill(D2D1::RectF(0, bottom - height, 360, bottom), ui.bar());
        auto font = [&](float size, ComPtr<IDWriteTextFormat>& f) {
            if (f) return;
            if (FAILED(ui.fonts->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-US", &f))) return;
            f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        };
        font(23, normal); font(16, compactFont);
        for (int i = 0; i < count; ++i) {
            auto k = keys[i];
            auto r = D2D1::RectF(k.x+2, k.y+3, k.x+k.width-2, k.y+49);
            bool active = pressed == i || k.code == submit || (k.code == change && shift);
            fill(r, active ? ui.accent : k.code < 32 ? (ui.night ? 0x333333 : 0xcccccc) :
                 (ui.night ? 0x505050 : 0xffffff));
            auto s = caption(k.code);
            auto f = s.size() == 1 ? normal.Get() : compactFont.Get();
            ui.brush->SetColor(D2D1::ColorF(active ? ui.onAccent() : ui.ink()));
            if (f) ui.target->DrawText(s.c_str(), UINT32(s.size()), f, r, ui.brush.Get());
        }
    }
};
