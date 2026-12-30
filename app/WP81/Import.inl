    // Picker continuations and file associations can each deliver a set.
    // Copy through the broker, one file at a time. Keep loose APKs out of
    // the library until their manifest identities have been checked.
    std::vector<ComPtr<S::IStorageFile>> selection;
    std::vector<wstring> copied;
    ComPtr<F::IAsyncOperation<S::Streams::IRandomAccessStream*>> openingImport;
    bool copyRunning = false;
    unsigned copiedMiB = 0;
    std::vector<wstring> importExtensions;
    bool standalone=false;

    HRESULT pick(){
        ComPtr<IInspectable> raw;
        ComPtr<S::Pickers::IFileOpenPicker> picker;
        ComPtr<S::Pickers::IFileOpenPicker2> continuation;
        CHECK(RoActivateInstance(HS(L"Windows.Storage.Pickers.FileOpenPicker"), &raw));
        CHECK(raw.As(&picker));
        CHECK(raw.As(&continuation));
        ComPtr<F::Collections::IVector<HSTRING>> types;
        CHECK(picker->get_FileTypeFilter(&types));
        for(auto ext:{L".apk",L".apks",L".xapk",L".apkm"})
            CHECK(types->Append(HStringReference(ext).Get()));
        return continuation->PickMultipleFilesAndContinue();
    }
    HRESULT queueImport(A::Activation::IFileOpenPickerContinuationEventArgs* picked,
                        A::Activation::IFileActivatedEventArgs* opened){
        ComPtr<F::Collections::IVectorView<S::StorageFile*>> files;
        ComPtr<F::Collections::IVectorView<S::IStorageItem*>> items;
        UINT32 n=0;
        if(picked){
            CHECK(picked->get_Files(&files));
            if(files)CHECK(files->get_Size(&n));
        }else{
            CHECK(opened->get_Files(&items));
            if(items)CHECK(items->get_Size(&n));
        }
        if(!n)return S_OK;
        if(n>1+MG_APK_MAX_SPLITS)return E_INVALIDARG;
        std::vector<ComPtr<S::IStorageFile>> next(n);
        std::vector<wstring> extensions(n);
        for(UINT32 i=0;i<n;++i){
            if(files)CHECK(files->GetAt(i,&next[i]));
            else{
                ComPtr<S::IStorageItem> item;
                CHECK(items->GetAt(i,&item));
                CHECK(item.As(&next[i]));
            }
            HString type;
            CHECK(next[i]->get_FileType(type.GetAddressOf()));
            if(!type.Get())return E_INVALIDARG;
            auto& importExt=extensions[i];
            importExt=type.GetRawBuffer(nullptr);
            bool apk=!_wcsicmp(importExt.c_str(),L".apk");
            if(!apk&&!bundleExtension(importExt))return E_INVALIDARG;
            standalone=apk&&n==1;
        }
        selection.swap(next);
        importExtensions.swap(extensions);
        state=Copying;
        page=Page::Library;
        details=confirming=false;
        ui.dirty=true;
        return S_OK;
    }
    wstring copyProgress() const {
        return L"Copying " + std::to_wstring(copied.size()+1) + L" of " +
               std::to_wstring(selection.size()) + L" · " + std::to_wstring(copiedMiB) + L" MiB";
    }

    wstring copyError(HRESULT hr) const {
        wchar_t code[16];
        swprintf_s(code, L"0x%08X", unsigned(hr));
        auto& job = session->importCopy;
        wstring detail = L"File " + std::to_wstring(copied.size()+1) + L" · " + job.step +
                         L" · " + code;
        logLine(MEGLER_LOG_ERROR, utf8(L"import: " + detail + L" after " +
                std::to_wstring(job.mib.load()) + L" MiB").c_str(), nullptr);
        if (hr == HRESULT_FROM_WIN32(ERROR_DISK_FULL) || hr == HRESULT_FROM_WIN32(ERROR_HANDLE_DISK_FULL))
            return L"Not enough space in phone storage. " + detail;
        if (hr == E_ACCESSDENIED) return L"Access denied. " + detail;
        if (hr == HRESULT_FROM_WIN32(ERROR_HANDLE_EOF)) return L"Incomplete file. " + detail;
        if (hr == E_ABORT) return L"Read timed out. " + detail;
        return L"Import failed. " + detail;
    }

    void clearImport() {
        selection.clear();
        copied.clear();
        importExtensions.clear();
        openingImport.Reset();
        session->importCopy.stream.Reset();
        copyRunning = false;
        copiedMiB = 0;
    }

    HRESULT publishApk(const wstring& staged, wstring& path) {
        ComPtr<S::IStorageItem> item;
        HString name;
        CHECK(selection.front().As(&item));
        CHECK(item->get_Name(name.GetAddressOf()));
        // A broker display name is never a path. Leave room for sidecars
        // and a collision suffix even when the original name was very long.
        wstring leaf = name.Get() ? name.GetRawBuffer(nullptr) : L"";
        if (leaf.size() <= 4 || _wcsicmp(leaf.c_str()+leaf.size()-4,L".apk") ||
            leaf.find_first_of(L"\\/:*?\"<>|") != wstring::npos || dataDir.size()+leaf.size()+24 >= MAX_PATH)
            leaf = L"Imported.apk";
        auto base = dataDir + L"\\" + leaf.substr(0,leaf.size()-4);
        for (unsigned i = 1; i <= 10000; ++i) {
            path = base + (i == 1 ? L"" : L" (" + std::to_wstring(i) + L")") + L".apk";
            if (moveFile(staged, path)) return S_OK;
            DWORD error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) return HRESULT_FROM_WIN32(error);
        }
        return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
    }

    HRESULT advanceImport() {
        // tick() waits for the startup scan and any outstanding copy worker.
        auto& job = session->importCopy;
        const auto dir = dataDir + L"\\~import";
        if (copyRunning) {
            copyRunning = false;
            job.stream.Reset();
            CHECK(job.result);
            job.step = L"add to library";
            if (standalone) {
                wstring path;
                CHECK(publishApk(job.staged, path));
                clearImport();
                refresh(path);
                return S_OK;
            }
            copied.push_back(job.staged);
            if (copied.size() == selection.size()) {
                if (!session->store.importFiles(std::move(copied), catalog)) return E_FAIL;
                clearImport();
                state = Importing;
                updatePrompt();
                return S_OK;
            }
            copiedMiB = 0;
            ui.dirty = true;
        }
        if (openingImport) {
            ComPtr<IAsyncInfo> info;
            AsyncStatus status{};
            CHECK(openingImport.As(&info));
            CHECK(info->get_Status(&status));
            if (status == Started) return S_OK;
            CHECK(openingImport->GetResults(&job.stream));
            openingImport.Reset();
            if (!job.stream) return E_FAIL;
            job.step = L"start copy";
            session->worker = CreateThread(nullptr, 0, ImportCopy::run, &job, 0, nullptr);
            if (!session->worker) return HRESULT_FROM_WIN32(GetLastError());
            copyRunning = true;
            return S_OK;
        }
        job.mib.store(0);
        job.step = L"create staging folder";
        if (!folder(dir)) return HRESULT_FROM_WIN32(GetLastError());
        size_t i = copied.size();
        job.staged = dir + L"\\" + std::to_wstring(i) + importExtensions[i];
        job.step = L"open source";
        return selection[i]->OpenAsync(S::FileAccessMode_Read, &openingImport);
    }
