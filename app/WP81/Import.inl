    // Picker continuations and file associations can each deliver a set.
    // Copy through the broker, one file at a time. Keep loose APKs out of
    // the library until their manifest identities have been checked.
    std::vector<ComPtr<S::IStorageFile>> selection;
    std::vector<wstring> copied;
    ComPtr<F::IAsyncOperation<S::StorageFolder*>> openingImport;
    ComPtr<S::IStorageFolder> importFolder;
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
        tracking=details=confirming=false;
        ui.dirty=true;
        return S_OK;
    }
    void clearImport(){
        selection.clear();copied.clear();importExtensions.clear();
        openingImport.Reset();importFolder.Reset();copy.Reset();
    }
    HRESULT advanceImport(){
        // tick() waits for any startup scan before entering this method.
        if(copy||openingImport){
            ComPtr<IAsyncInfo> info;
            AsyncStatus status{};
            CHECK(copy?copy.As(&info):openingImport.As(&info));
            CHECK(info->get_Status(&status));
            if(status==Started)return S_OK;
            if(openingImport){
                CHECK(openingImport->GetResults(&importFolder));
                openingImport.Reset();
                if(!importFolder)return E_FAIL;
            }else{
                ComPtr<S::IStorageFile> file;
                ComPtr<S::IStorageItem> item;
                HString path;
                CHECK(copy->GetResults(&file));
                copy.Reset();
                CHECK(file.As(&item));
                CHECK(item->get_Path(path.GetAddressOf()));
                if(!path.Get())return E_FAIL;
                copied.emplace_back(path.GetRawBuffer(nullptr));
                if(copied.size()==selection.size()){
                    auto paths=std::move(copied);
                    clearImport();
                    if(standalone)refresh(paths.front());
                    else{
                        if(!session->store.importFiles(std::move(paths),catalog))return E_FAIL;
                        state=Importing;
                        updatePrompt();
                    }
                    return S_OK;
                }
                ui.dirty=true;
            }
        }
        auto& file=selection[copied.size()];
        if(standalone){
            ComPtr<S::IStorageItem> source;
            HString name;
            CHECK(file.As(&source));
            CHECK(source->get_Name(name.GetAddressOf()));
            return file->CopyOverload(local.Get(),name.Get(),S::NameCollisionOption_GenerateUniqueName,&copy);
        }
        if(!importFolder){
            auto dir=dataDir+L"\\~import";
            if(!folder(dir))return E_FAIL;
            ComPtr<S::IStorageFolderStatics> folders;
            CHECK(RoGetActivationFactory(HS(L"Windows.Storage.StorageFolder"),IID_PPV_ARGS(&folders)));
            return folders->GetFolderFromPathAsync(HStringReference(dir.c_str()).Get(),&openingImport);
        }
        auto name=std::to_wstring(copied.size())+importExtensions[copied.size()];
        return file->CopyOverload(importFolder.Get(),HStringReference(name.c_str()).Get(),S::NameCollisionOption_FailIfExists,&copy);
    }
