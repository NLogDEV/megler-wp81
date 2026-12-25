#pragma once
// Included inside namespace phone. The Android main thread only posts a
// request. All WinRT operations and continuation handling run on the view.
struct GuestPicker {
    enum Stage : LONG { Idle, Posting, Requested, Waiting, OpeningFolder, CopyingFile };
    volatile LONG stage = Idle;
    unsigned id = 0;
    UINT32 limit = 0, count = 0;
    bool multiple = false;
    int start = 0;
    string types;
    wstring folder;
    std::vector<string> names;
    ComPtr<F::Collections::IVectorView<S::StorageFile*>> files;
    ComPtr<F::IAsyncOperation<S::StorageFolder*>> opening;
    ComPtr<S::IStorageFolder> destination;
    ComPtr<F::IAsyncOperation<S::StorageFile*>> copying;
    using Properties = F::Collections::IMap<HSTRING, IInspectable*>;

    static bool MEGLER_CB post(void* context, const megler_pick_request* req) {
        if (!req || req->kind != MEGLER_PICK_FILES || !req->folder || !*req->folder) return false;
        auto& g = *static_cast<GuestPicker*>(context);
        if (InterlockedCompareExchange(&g.stage, Posting, Idle) != Idle) return false;
        g.id = req->id;
        g.types = req->types ? req->types : "";
        g.start = req->start;
        g.folder = wide(req->folder);
        std::replace(g.folder.begin(), g.folder.end(), L'/', L'\\');
        while (g.folder.size() > 3 && g.folder.back() == L'\\') g.folder.pop_back();
        g.multiple = req->multiple && req->max != 1;
        g.limit = g.multiple ? UINT32(std::max(0,req->max)) : 1;
        InterlockedExchange(&g.stage, Requested);
        return true;
    }
    LONG current() { return InterlockedCompareExchange(&stage, Idle, Idle); }

    void finish(int status) {
        const unsigned request = id;
        std::vector<string> result;
        result.swap(names);
        std::vector<const char*> values;
        if (status == MEGLER_PICK_OK)
            for (auto& name : result) values.push_back(name.c_str());
        else for (auto& name : result) DeleteFileW((folder + L"\\" + wide(name.c_str())).c_str());
        files.Reset(); opening.Reset(); copying.Reset(); destination.Reset();
        count = 0;
        InterlockedExchange(&stage, Idle);
        megler_pick_done(request, status, int(values.size()), values.empty() ? nullptr : values.data());
    }
    void failed(HRESULT hr) {
        char line[100];
        snprintf(line,sizeof(line),"picker: request %u failed (0x%08lx)",id,(unsigned long)hr);
        logLine(1,line,nullptr);
        finish(hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) ? MEGLER_PICK_CANCELED : MEGLER_PICK_FAILED);
    }
    // Mark guest continuations so an APK selected for upload can never
    // become an import when Windows terminates the suspended process.
    static bool tagged(A::Activation::IActivatedEventArgs* args, UINT32& request) {
        ComPtr<A::Activation::IContinuationActivatedEventArgs> event;
        ComPtr<F::Collections::IPropertySet> props;
        ComPtr<Properties> map;
        boolean has = false;
        if (!(SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&event))) &&
               SUCCEEDED(event->get_ContinuationData(&props)) && props && SUCCEEDED(props.As(&map)) &&
               SUCCEEDED(map->HasKey(HS(L"MeglerGuest"), &has)) && has)) return false;
        // Even a malformed guest tag must never fall through to APK import.
        ComPtr<IInspectable> value;
        ComPtr<F::IPropertyValue> number;
        if (FAILED(map->Lookup(HS(L"MeglerGuest"), &value)) || !value ||
            FAILED(value.As(&number)) || FAILED(number->GetUInt32(&request))) request = 0;
        return true;
    }
    HRESULT show() {
        ComPtr<IInspectable> raw;
        ComPtr<S::Pickers::IFileOpenPicker> picker;
        ComPtr<S::Pickers::IFileOpenPicker2> continuation;
        CHECK(RoActivateInstance(HS(L"Windows.Storage.Pickers.FileOpenPicker"), &raw));
        CHECK(raw.As(&picker));
        CHECK(raw.As(&continuation));
        ComPtr<F::Collections::IPropertySet> props;
        ComPtr<Properties> map;
        ComPtr<F::IPropertyValueStatics> values;
        ComPtr<IInspectable> number;
        boolean replaced;
        CHECK(continuation->get_ContinuationData(&props));
        if (!props) return E_FAIL;
        CHECK(props.As(&map));
        CHECK(RoGetActivationFactory(HS(L"Windows.Foundation.PropertyValue"), IID_PPV_ARGS(&values)));
        CHECK(values->CreateUInt32(id, &number));
        CHECK(map->Insert(HS(L"MeglerGuest"), number.Get(), &replaced));
        auto filter = megler::app::pickerHost::filterFor(types,start);
        picker->put_ViewMode(filter.thumbnails ? S::Pickers::PickerViewMode_Thumbnail : S::Pickers::PickerViewMode_List);
        picker->put_SuggestedStartLocation(start == MEGLER_PICK_START_PICTURES ? S::Pickers::PickerLocationId_PicturesLibrary :
            start == MEGLER_PICK_START_VIDEOS ? S::Pickers::PickerLocationId_VideosLibrary :
            start == MEGLER_PICK_START_MUSIC ? S::Pickers::PickerLocationId_MusicLibrary : S::Pickers::PickerLocationId_DocumentsLibrary);
        ComPtr<F::Collections::IVector<HSTRING>> extensions;
        CHECK(picker->get_FileTypeFilter(&extensions));
        for (auto& ext : filter.extensions) CHECK(extensions->Append(HStringReference(ext.c_str()).Get()));
        InterlockedExchange(&stage, Waiting);
        return multiple ? continuation->PickMultipleFilesAndContinue() : continuation->PickSingleFileAndContinue();
    }
    HRESULT selected(A::Activation::IFileOpenPickerContinuationEventArgs* picked) {
        CHECK(picked->get_Files(&files));
        if (files) CHECK(files->get_Size(&count));
        if (!count) { finish(MEGLER_PICK_CANCELED); return S_OK; }
        if (limit && count > limit) count = limit;
        ComPtr<S::IStorageFolderStatics> folders;
        CHECK(RoGetActivationFactory(HS(L"Windows.Storage.StorageFolder"), IID_PPV_ARGS(&folders)));
        CHECK(folders->GetFolderFromPathAsync(HStringReference(folder.c_str()).Get(), &opening));
        InterlockedExchange(&stage, OpeningFolder);
        return S_OK;
    }
    HRESULT copyNext() {
        ComPtr<S::IStorageFile> file;
        ComPtr<S::IStorageItem> item;
        HString name;
        CHECK(files->GetAt(UINT32(names.size()), &file));
        if (!file) return E_FAIL;
        CHECK(file.As(&item));
        CHECK(item->get_Name(name.GetAddressOf()));
        CHECK(file->CopyOverload(destination.Get(),name.Get(),S::NameCollisionOption_GenerateUniqueName,&copying));
        InterlockedExchange(&stage, CopyingFile);
        return S_OK;
    }
    HRESULT poll() {
        LONG step = current();
        if (step == Requested) return show();
        if (step != OpeningFolder && step != CopyingFile) return S_OK;
        ComPtr<IAsyncInfo> info;
        CHECK(step == OpeningFolder ? opening.As(&info) : copying.As(&info));
        AsyncStatus status{};
        CHECK(info->get_Status(&status));
        if (status == AsyncStatus::Started) return S_OK;
        if (status == AsyncStatus::Canceled) { finish(MEGLER_PICK_CANCELED); return S_OK; }
        if (step == OpeningFolder) {
            CHECK(opening->GetResults(&destination));
            opening.Reset();
            if (!destination) return E_FAIL;
        } else {
            ComPtr<S::IStorageFile> file;
            ComPtr<S::IStorageItem> item;
            HString name;
            CHECK(copying->GetResults(&file));
            copying.Reset();
            if (!file) return E_FAIL;
            CHECK(file.As(&item));
            CHECK(item->get_Name(name.GetAddressOf()));
            names.push_back(utf8(name.GetRawBuffer(nullptr)));
            if (names.size() == count) { finish(MEGLER_PICK_OK); return S_OK; }
        }
        return copyNext();
    }
};
