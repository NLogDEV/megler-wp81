#pragma once
// Included inside namespace phone. No WinRT UI work on Android threads.
static bool directory(const wstring& dir) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    return GetFileAttributesExW(dir.c_str(),GetFileExInfoStandard,&a) &&
        (a.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))==FILE_ATTRIBUTE_DIRECTORY;
}
static bool folder(const wstring& dir) {
    return CreateDirectoryW(dir.c_str(),nullptr)||directory(dir);
}
static bool moveFile(const wstring& from,const wstring& to,DWORD flags=0) {
    return MoveFileExW(from.c_str(),to.c_str(),flags)!=0;
}
// Only used below known private roots, never on a path supplied by the guest.
static bool eraseTree(const wstring& path,unsigned depth=0) {
    if(depth>48)return false;
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if(!GetFileAttributesExW(path.c_str(),GetFileExInfoStandard,&a))
        return GetLastError()==ERROR_FILE_NOT_FOUND||GetLastError()==ERROR_PATH_NOT_FOUND;
    if(a.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)return false;
    if(!(a.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY))return DeleteFileW(path.c_str())!=0;
    WIN32_FIND_DATAW item{};
    HANDLE it=FindFirstFileExW((path+L"\\*").c_str(),FindExInfoBasic,&item,FindExSearchNameMatch,nullptr,0);
    if(it!=INVALID_HANDLE_VALUE){
        do{
            wstring leaf=item.cFileName;
            if(leaf!=L"."&&leaf!=L"..")eraseTree(path+L"\\"+leaf,depth+1);
        }while(FindNextFileW(it,&item));
        FindClose(it);
    }
    return RemoveDirectoryW(path.c_str())!=0;
}
static bool replaceText(const wstring& path,const string& text) {
    auto tmp=path+L"~new";
    if(!Entry::save(tmp,text.data(),DWORD(text.size())))return false;
    if(moveFile(tmp,path,MOVEFILE_REPLACE_EXISTING))return true;
    DeleteFileW(tmp.c_str());return false;
}
static wstring pkgOf(const string& line){
    auto pos=line.find('\t');
    return pos==string::npos?L"":wide(line.substr(0,pos).c_str());
}
// A hit also identifies the same source for the launcher's package icon.
static bool describe(const wstring& dir,const wstring& pkg,const wstring& apk,const wstring& splits,const string& stamp){
    if(!packageId(pkg))return false;
    auto dst=dir+L"\\"+pkg;
    auto source=dst+L"\\source.txt";
    auto bytes=Entry::read(source,4096);
    auto path=utf8(apk);
    string value="description 4\n"+path+"\n"+stamp+"\n";
    if(string(bytes.begin(),bytes.end())==value)return true;
    auto parts=utf8(splits);
    if(folder(dst)&&megler_apk_describe_activities(path.c_str(),parts.empty()?nullptr:parts.c_str(),utf8(dst).c_str()))
        replaceText(source,value);
    return false;
}
static wstring storeBase(const wstring& root,const wstring& pkg){
    return root+L"\\store\\"+pkg+L"\\"+pkg+L".apk";
}
// A directory swap commits the APK before any assets leave staging.
// Move one file at a time. A restart retries the files left behind.
static bool moveAssets(const wstring& src,const wstring& dest,bool replace,unsigned depth=0){
    if(depth>40||!directory(src)||!folder(dest))return false;
    WIN32_FIND_DATAW item{};
    HANDLE it=FindFirstFileExW((src+L"\\*").c_str(),FindExInfoBasic,&item,FindExSearchNameMatch,nullptr,0);
    if(it!=INVALID_HANDLE_VALUE){
        do{
            wstring name=item.cFileName;
            if(name==L"."||name==L".."||(item.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT))continue;
            auto from=src+L"\\"+name,to=dest+L"\\"+name;
            if(item.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)moveAssets(from,to,replace,depth+1);
            else if(!moveFile(from,to,replace?MOVEFILE_REPLACE_EXISTING:0)&&!replace){
                // Preserve app-created files when an update brings seed data.
                WIN32_FILE_ATTRIBUTE_DATA a{};
                if(GetFileAttributesExW(to.c_str(),GetFileExInfoStandard,&a)&&
                   !(a.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))DeleteFileW(from.c_str());
            }
        }while(FindNextFileW(it,&item));
        FindClose(it);
    }
    return RemoveDirectoryW(src.c_str())!=0;
}
static bool finishAssets(const wstring& root,const wstring& pkg){
    auto src=storeBase(root,pkg)+L".splits\\expansions";
    if(!directory(src))return true;
    auto dest=root;
    for(auto leaf:{wstring(L"apps"),pkg,wstring(L"sdcard"),wstring(L"Android")}){
        dest+=L"\\"+leaf;
        if(!folder(dest))return false;
    }
    for(auto sub:{L"obb",L"data"}){
        auto part=src+L"\\Android\\"+sub,parent=dest+L"\\"+sub;
        if(!directory(part))continue;
        auto files=part+L"\\"+pkg;
        if(directory(files)&&(!folder(parent)||!moveAssets(files,parent+L"\\"+pkg,wstring(sub)==L"obb")))return false;
        if(!RemoveDirectoryW(part.c_str()))return false;
    }
    RemoveDirectoryW((src+L"\\Android").c_str());
    return RemoveDirectoryW(src.c_str())!=0;
}
static void scanStore(const wstring& root,std::vector<Entry>& items){
    auto dir=root+L"\\store";
    if(!folder(dir))return;
    eraseTree(root+L"\\~import");
    eraseTree(dir+L"\\~stage");
    // Recover an interrupted directory swap before enumerating the library.
    auto marker=dir+L"\\~updating";
    auto raw=Entry::read(marker,180);
    if(!raw.empty()){
        raw.push_back(0);
        auto pkg=wide((char*)raw.data());
        if(packageId(pkg)){
            auto old=dir+L"\\~old",dest=dir+L"\\"+pkg;
            if(directory(dest))eraseTree(old);
            else if(directory(old))moveFile(old,dest);
            if(!directory(old))DeleteFileW(marker.c_str());
        }
    }
    WIN32_FIND_DATAW info{},blank{};
    HANDLE it=FindFirstFileExW((dir+L"\\*").c_str(),FindExInfoBasic,&info,FindExSearchNameMatch,nullptr,0);
    if(it==INVALID_HANDLE_VALUE)return;
    do{
        wstring pkg=info.cFileName;
        if(!packageId(pkg)||!directory(dir+L"\\"+pkg))continue;
        finishAssets(root,pkg);
        Entry e;
        e.store=true;e.subtitle=pkg+L".apk";e.title=pkg;e.path=storeBase(root,pkg);
        e.id=Entry::tileId(L"store/"+pkg,blank);
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if(GetFileAttributesExW(e.path.c_str(),GetFileExInfoStandard,&a)&&
           !(a.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))items.push_back(std::move(e));
    }while(FindNextFileW(it,&info));
    FindClose(it);
}
struct Store {
    int density = 213;
    enum Step : LONG {Idle,Posting,Preparing,Confirm,Working,Result};
    volatile LONG step=Idle;
    wstring root,source,name,current,notice;
    string apps,listing,languages="en";
    Report candidate;
    std::vector<wstring> imports;
    struct Item {
        Report report;
        wstring stage,detail;
        bool bundle=false,update=false,ready=false;
    };
    std::vector<Item> batch;
    size_t readyCount=0,updateCount=0,installedCount=0;
    wstring singleStage()const{return root+L"\\store\\~stage";}
    wstring importDir()const{return root+L"\\~import";}
    bool launcher=false,incompatible=false;
    wstring installed;
    bool accepted=false,bundle=false,update=false;
    LONG state(){return InterlockedCompareExchange(&step,0,0);}
    void publish(const Catalog& catalog){
        auto dir=root+L"\\phone-apps";
        if(!folder(dir)||!folder(dir+L"\\installs"))return;
        apps=utf8(dir);listing.clear();
        for(const auto& e:catalog.items){
            auto pkg=pkgOf(e.line);
            if(e.demo||!packageId(pkg))continue;
            listing+=e.line;
            bool cached = describe(dir,pkg,e.path,e.splits(),utf8(e.id));
            if (!e.iconBytes) continue;
            auto icon = dir + L"\\" + pkg + L".png";
            WIN32_FILE_ATTRIBUTE_DATA file{};
            if (cached && GetFileAttributesExW(icon.c_str(), GetFileExInfoStandard, &file)
                && !file.nFileSizeHigh && file.nFileSizeLow == e.iconBytes) continue;
            auto png = Entry::read(e.cache(L".png"), 256 << 10);
            if (!png.empty()) Entry::save(icon, png.data(), DWORD(png.size()));
        }
        auto index = dir + L"\\apps.txt";
        if (!listing.empty() && listing.size() <= (512u << 10)) {
            auto previous = Entry::read(index, DWORD(listing.size()));
            if (listing.size() == previous.size() && !memcmp(listing.data(), previous.data(), previous.size())) return;
        }
        if (!replaceText(index, listing)) apps.clear();
    }
    bool busy(){
        auto phase=state();
        return phase==Posting||phase==Preparing||phase==Working;
    }
    bool request(const char* file,const char* shown){
        if(!file||!shown||apps.empty())return false;
        auto path=wide(file),label=wide(shown);
        std::replace(path.begin(),path.end(),L'/',L'\\');
        auto prefix=root+L"\\";
        if(label.empty()||label.size()>166||label.find_first_of(L"\\/:*?\"<>|\t\n\r")!=wstring::npos||
           _wcsnicmp(path.c_str(),prefix.c_str(),prefix.size())||path.find(L"\\..\\")!=wstring::npos)return false;
        if(InterlockedCompareExchange(&step,Posting,Idle)!=Idle)return false;
        launcher=false;
        source=path;name=label;
        return begin();
    }
    bool importFiles(std::vector<wstring> files,const Catalog& catalog){
        if(files.empty()||state()!=Idle)return false;
        launcher=true;
        imports=std::move(files);
        source=imports.front();name=source;
        listing.clear();
        for(const auto& e:catalog.items)listing+=e.line;
        return begin();
    }
    bool begin(){
        notice.clear();installed.clear();incompatible=false;
        batch.clear();readyCount=updateCount=installedCount=0;
        // Stage a private copy first so the approval describes the exact APK
        // that will be installed, even if the sender changes its source file.
        InterlockedExchange(&step,Preparing);
        HANDLE worker=CreateThread(nullptr,2<<20,prepare,this,0,nullptr);
        if(!worker){imports.clear();InterlockedExchange(&step,Idle);return false;}
        CloseHandle(worker);
        return true;
    }
    void outcome(const string& reason){
        if(launcher)return;
        auto line=std::to_string(GetTickCount64())+"\t"+reason+"\t"+utf8(notice)+"\n";
        replaceText(root+L"\\phone-apps\\installs\\"+name+L".txt",line);
    }
    // Picker copies have private numeric filenames. Group loose APKs by
    // manifest, even if the picker returned their splits before the bases.
    // Stage each app separately so its approval refers to exactly these bytes.
    bool prepareSelection(){
        std::vector<ImportGroup> groups;
        for(const auto& path:imports){
            Report id;
            auto dot=path.rfind(L'.');
            if(dot==wstring::npos||!bundleExtension(path.substr(dot))){
                auto data=mg_wp81_apk_report(utf8(path).c_str(),nullptr,true);
                id.read(data);megler_free(data);
            }
            groupImport(groups,path,id.ok?id.package:L"");
        }
        if(groups.size()==1)return stageCandidate(singleStage());

        for(auto& group:groups){
            imports=std::move(group.files);
            source=name=imports.front();
            Item item;
            item.stage=importDir()+L"\\ready"+std::to_wstring(batch.size());
            candidate=Report{};
            notice.clear();
            item.ready=stageCandidate(item.stage);
            item.bundle=bundle;
            item.update=update;
            item.report=candidate;
            if(item.report.package.empty())item.report.package=group.package;
            for(const auto& prev:batch){
                if(item.ready&&prev.ready&&!_wcsicmp(prev.report.package.c_str(),item.report.package.c_str())){
                    item.ready=false;
                    notice=L"Already selected in this batch.";
                }
            }
            if(item.ready){
                ++readyCount;
                if(update)++updateCount;
            }else{
                item.detail=notice.empty()?L"Could not prepare this app. Check free space.":notice;
                eraseTree(item.stage);
            }
            for(const auto& path:imports)DeleteFileW(path.c_str());
            batch.push_back(std::move(item));
        }
        notice.clear();
        if(!readyCount)notice=L"No apps were ready to install.";
        return readyCount!=0;
    }
    static DWORD WINAPI prepare(void* ctx){
        auto& s=*static_cast<Store*>(ctx);
        HRESULT hr=RoInitialize(RO_INIT_MULTITHREADED);
        bool ok=SUCCEEDED(hr)&&(s.launcher?s.prepareSelection():s.stageCandidate(s.singleStage()));
        if(s.launcher){
            s.imports.clear();
            if(!ok||s.batch.empty())eraseTree(s.importDir());
        }
        if(!ok){
            if(s.notice.empty())s.notice=L"Could not prepare the APK. Check storage space.";
            s.outcome(s.incompatible?"incompatible":"failed");
            eraseTree(s.singleStage());
        }
        if(SUCCEEDED(hr))RoUninitialize();
        InterlockedExchange(&s.step,ok?Confirm:Result);
        return 0;
    }
    bool looseParts(const wstring& base,const wstring& parts){
        if(!folder(parts))return false;
        wstring package;
        unsigned version=0;
        bool foundBase=false;
        for(const auto& path:imports){
            Report part;
            auto json=mg_wp81_apk_report(utf8(path).c_str(),nullptr,true);
            part.read(json);megler_free(json);
            if(!part.ok||!packageId(part.package)){notice=L"Could not read a selected APK.";return false;}
            if(package.empty()){package=part.package;version=part.code;}
            if(package!=part.package||version!=part.code){
                notice=L"Choose APKs for the same package and version.";return false;
            }
            if(part.split.empty()){
                if(foundBase){notice=L"Select one base APK and its splits.";return false;}
                if(!moveFile(path,base))return false;
                foundBase=true;
            }else if(!splitId(part.split)||!moveFile(path,parts+L"\\split_"+part.split+L".apk")){
                notice=L"Duplicate or invalid split APK.";return false;
            }
        }
        if(!foundBase)notice=L"The base APK is missing. Select it with the splits.";
        return foundBase;
    }
    bool unpack(const wstring& file,const wstring& base,const wstring& parts){
        auto result=megler_bundle_unpack(utf8(file).c_str(),utf8(base).c_str(),utf8(parts).c_str(),
                                         density,languages.c_str(),nullptr,nullptr);
        Report unpacked;
        unpacked.read(result);megler_free(result);
        if(!unpacked.ok)notice=unpacked.error;
        return unpacked.ok;
    }
    bool stageCandidate(const wstring& stage){
        auto dir=root+L"\\store",old=dir+L"\\~old";
        if(!folder(dir)||directory(old)||!eraseTree(stage)||!folder(stage))return false;
        auto base=stage+L"\\new.apk",parts=base+L".splits";
        auto dot=name.rfind(L'.');
        auto ext=dot==wstring::npos?L"":name.substr(dot);
        bundle=imports.size()>1||bundleExtension(ext);
        if(imports.size()>1){
            if(!looseParts(base,parts))return false;
        }else if(bundle){
            if(!unpack(source,base,parts))return false;
        }else if(launcher){
            // Already a private broker copy. Do not duplicate the whole APK.
            if(!moveFile(source,base))return false;
        }else{
            COPYFILE2_EXTENDED_PARAMETERS options{};
            options.dwSize=sizeof(options);options.dwCopyFlags=COPY_FILE_FAIL_IF_EXISTS;
            if(FAILED(CopyFile2(source.c_str(),base.c_str(),&options)))return false;
        }
        auto& r=candidate;
        auto inspect=[&]{
            r=Report{};
            auto json=mg_wp81_apk_report(utf8(base).c_str(),bundle?utf8(parts).c_str():nullptr,false);
            r.read(json);megler_free(json);
        };
        inspect();
        if(!bundle&&r.archive){
            auto archive=stage+L"\\payload.apks";
            if(!moveFile(base,archive)||!unpack(archive,base,parts)||!DeleteFileW(archive.c_str()))return false;
            bundle=true;
            inspect();
        }
        auto pkg=r.package;
        if(!r.runnable&&!r.addon){incompatible=r.ok;notice=r.error;return false;}
        if(!packageId(pkg)){notice=L"Invalid Android package name.";return false;}
        if(!_wcsicmp(pkg.c_str(),current.c_str())){notice=L"Close this app before replacing it.";return false;}
        auto dest=dir+L"\\"+pkg;
        update=directory(dest);
        // Do not offer a managed update for a manually imported copy.
        string preview;
        return !launcher||nextListing(preview);
    }
    bool nextListing(string& next){
        const auto& pkg=candidate.package;
        bool matched=false;
        for(size_t i=0;i<listing.size();){
            auto j=listing.find('\n',i);
            if(j==string::npos)return false;
            auto line=listing.substr(i,j+1-i);
            if(!_wcsicmp(pkgOf(line).c_str(),pkg.c_str())){
                if(!update||matched){notice=L"Remove the imported copy first.";return false;}
                matched=true;
            }else next+=line;
            i=j+1;
        }
        next+=candidate.listing();
        return true;
    }
    bool install(const wstring& stage){
        auto& r=candidate;
        auto pkg=r.package;
        auto dir=root+L"\\store",old=dir+L"\\~old",dest=dir+L"\\"+pkg;
        auto base=stage+L"\\new.apk",parts=base+L".splits";
        if(directory(old)||update!=directory(dest))return false;
        string next;
        if(!nextListing(next))return false;
        auto staged=stage+L"\\"+pkg+L".apk";
        if(!moveFile(base,staged)||(bundle&&!moveFile(parts,staged+L".splits")))return false;
        auto marker=dir+L"\\~updating";
        if(update&&(!replaceText(marker,utf8(pkg))||!moveFile(dest,old)))return false;
        if(!moveFile(stage,dest)){
            if(update)moveFile(old,dest);
            return false;
        }
        auto appdir=root+L"\\phone-apps",apk=storeBase(root,pkg);
        if(!folder(appdir)||!replaceText(appdir+L"\\apps.txt",next)){
            if(moveFile(dest,stage)&&update)moveFile(old,dest);
            return false;
        }
        listing.swap(next);
        if(update)eraseTree(old);
        if(!directory(old))DeleteFileW(marker.c_str());
        describe(appdir,pkg,apk,bundle?apk+L".splits":L"",std::to_string(GetTickCount64()));
        installed=apk;
        notice=L"Installed "+(r.title.empty()?pkg:r.title)+L".";
        if(!finishAssets(root,pkg))notice+=L" Some assets could not be moved. Check storage and reopen Megler.";
        else if(r.addon)notice+=L" Open it from its parent app.";
        else if(!launcher)notice+=L" Reopen Megler to launch it.";
        return true;
    }
    void installBatch(){
        for(auto& item:batch){
            if(!item.ready)continue;
            candidate=item.report;
            bundle=item.bundle;
            update=item.update;
            notice.clear();
            if(install(item.stage))++installedCount;
            item.detail=notice.empty()?L"Installation failed. Check storage space.":notice;
        }
        notice=L"Installed "+std::to_wstring(installedCount)+L" of "+std::to_wstring(batch.size())+L" apps.";
    }
    static DWORD WINAPI finish(void* ctx){
        auto& s=*static_cast<Store*>(ctx);
        HRESULT hr=RoInitialize(RO_INIT_MULTITHREADED);
        if(!s.accepted){
            s.notice=L"Installation cancelled.";s.outcome("declined");
        }else if(SUCCEEDED(hr)&&!s.batch.empty()){
            s.installBatch();
        }else if(FAILED(hr)||!s.install(s.singleStage())){
            if(s.notice.empty())s.notice=L"Installation failed. Check the APK and storage space.";
            s.outcome("failed");
        }
        eraseTree(s.singleStage());
        if(s.launcher)eraseTree(s.importDir());
        if(SUCCEEDED(hr))RoUninitialize();
        InterlockedExchange(&s.step,Result);
        return 0;
    }
    void answer(bool yes){
        accepted=yes;
        InterlockedExchange(&step,Working);
        HANDLE worker=CreateThread(nullptr,2<<20,finish,this,0,nullptr);
        if(!worker){
            notice=L"Could not start the installer.";outcome("failed");
            eraseTree(singleStage());
            if(launcher)eraseTree(importDir());
            InterlockedExchange(&step,Result);
        }else CloseHandle(worker);
    }
};

// Delete on a worker. Re-read the APK identity instead of trusting cached labels.
// A second copy (including an imported older version) shares the private data.
struct DeleteTask {
    Catalog* catalog=nullptr;
    size_t index=0;
    wstring root,result;
    bool removed=false;
    static DWORD WINAPI run(void* arg){
        HRESULT hr=RoInitialize(RO_INIT_MULTITHREADED);
        auto& task=*static_cast<DeleteTask*>(arg);
        task.remove();
        if(SUCCEEDED(hr))RoUninitialize();
        return 0;
    }
    void remove(){
        const auto& e=catalog->items[index];
        auto apk=utf8(e.path);
        auto json=mg_wp81_apk_report(apk.c_str(),nullptr,true);
        Report report;report.read(json);megler_free(json);
        auto pkg=report.package;
        bool shared=false;
        if(packageId(pkg))for(const auto& other:catalog->items){
            if(&other==&e||other.demo)continue;
            auto id=pkgOf(other.line);
            if(id.empty()){
                // An incompatible APK may still own data from an earlier build.
                Report copy;
                auto data=mg_wp81_apk_report(utf8(other.path).c_str(),nullptr,true);
                copy.read(data);megler_free(data);
                id=copy.package;
            }
            if(!_wcsicmp(id.c_str(),pkg.c_str())){shared=true;break;}
        }
        if(e.demo||(e.store?(!packageId(pkg)||e.path!=storeBase(root,pkg)):e.path!=root+L"\\"+e.subtitle)||
           !DeleteFileW(e.path.c_str())){result=L"Could not remove the app.";return;}
        removed=true;
        DeleteFileW(e.cache(L".name").c_str());DeleteFileW(e.cache(L".png").c_str());DeleteFileW(e.cache(L".pkg").c_str());
        DeleteFileW((root+L"\\"+e.id+L".png").c_str());
        if(utf8(e.subtitle).size()<=100)clearDexFiles(root,e.subtitle);
        bool ok=true;
        if(e.store)ok=eraseTree(root+L"\\store\\"+pkg);
        if(!packageId(pkg)){result=L"APK removed. Could not identify app data.";return;}
        if(shared){result=L"Copy removed. Another copy still uses the data.";return;}
        auto own=root+L"\\apps\\"+pkg;
        // Preserve other apps and shared storage. Never follow reparse points.
        if(directory(root+L"\\apps")&&directory(own)){
            ok=eraseTree(own+L"\\data")&&ok;
            ok=eraseTree(own+L"\\jit-cache")&&ok;
            auto sd=own+L"\\sdcard";
            if(directory(sd)&&directory(sd+L"\\Android")){
                for(auto sub:{L"data",L"obb"}){
                    auto parent=sd+L"\\Android\\"+sub;
                    if(directory(parent))ok=eraseTree(parent+L"\\"+pkg)&&ok;
                }
            }
        }
        if(pkg==L"com.google.android.gms"||pkg==L"com.google.android.gsf"){
            for(auto sub:{L"data",L"data-microg"}){
                auto parent=root+L"\\services\\"+sub;
                if(directory(root+L"\\services")&&directory(parent))ok=eraseTree(parent+L"\\"+pkg)&&ok;
            }
        }
        for(auto sub:{L"clear-data",L"clear-cache"}){
            auto dir=root+L"\\"+sub;
            if(directory(dir))DeleteFileW((dir+L"\\"+pkg).c_str());
        }
        auto dir=root+L"\\phone-apps";
        if(directory(dir)){
            ok=eraseTree(dir+L"\\"+pkg)&&ok;
            ok=eraseTree(dir+L"\\"+pkg+L".png")&&ok;
            auto installs=dir+L"\\installs";
            if(directory(installs))for(auto ext:{L".apk.txt",L".apks.txt",L".xapk.txt",L".apkm.txt",L".uninstall.txt"})
                ok=eraseTree(installs+L"\\"+pkg+ext)&&ok;
            string text;
            for(const auto& other:catalog->items)if(&other!=&e)text+=other.line;
            ok=replaceText(dir+L"\\apps.txt",text)&&ok;
        }
        result=ok?L"App, data and cache removed.":L"App removed. Some files could not be deleted.";
    }
};
