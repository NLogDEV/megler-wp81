// Windows Phone 8.1 brokers access to the library through StorageFolder.
// Walk one child at a time, never interpreting app paths as Windows paths.
struct Gallery {
    wstring tempRoot;
    using Item = S::IStorageItem;
    using Properties = S::FileProperties::BasicProperties;
    using Items = F::Collections::IVectorView<Item*>;

    struct Apartment {
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        ~Apartment() { if (SUCCEEDED(hr)) RoUninitialize(); }
    };
    template<class T, class I>
    static HRESULT wait(const ComPtr<F::IAsyncOperation<T>>& op, ComPtr<I>& value) {
        using Done = F::IAsyncOperationCompletedHandler<T>;
        HANDLE handle = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
        if (!handle) return E_OUTOFMEMORY;
        std::shared_ptr<void> event(handle, CloseHandle);
        auto done = Callback<Done>([event](F::IAsyncOperation<T>*, AsyncStatus) -> HRESULT {
            SetEvent(event.get());
            return S_OK;
        });
        if (!done) return E_OUTOFMEMORY;
        CHECK(op->put_Completed(done.Get()));
        if (WaitForSingleObjectEx(handle, 15000, FALSE) != WAIT_OBJECT_0) {
            ComPtr<IAsyncInfo> info;
            if (SUCCEEDED(op.As(&info))) info->Cancel();
            return E_ABORT;
        }
        return op->GetResults(value.ReleaseAndGetAddressOf());
    }
    static HRESULT resolve(const char* relative, ComPtr<Item>& item) {
        ComPtr<S::IKnownFoldersStatics> known;
        ComPtr<S::IStorageFolder> dir;
        CHECK(RoGetActivationFactory(HS(L"Windows.Storage.KnownFolders"), IID_PPV_ARGS(&known)));
        // A phone may store its roll on the SD card. Resolve that known
        // folder directly, keeping the library walk as a fallback.
        constexpr char roll[] = "Camera Roll";
        constexpr size_t len = sizeof(roll) - 1;
        if (!std::strncmp(relative, roll, len) && (!relative[len] || relative[len] == '/')) {
            ComPtr<S::IKnownFoldersCameraRollStatics> camera;
            if (SUCCEEDED(known.As(&camera)) && SUCCEEDED(camera->get_CameraRoll(&dir)) && dir)
                relative += len + (relative[len] == '/');
            else dir.Reset();
        }
        if (!dir) CHECK(known->get_PicturesLibrary(&dir));
        if (!dir) return E_ACCESSDENIED;
        if (!*relative) return dir.As(&item);
        wstring path = wide(relative);
        for (size_t first = 0;;) {
            size_t end = path.find(L'/', first);
            auto name = path.substr(first, end-first);
            if (name.empty() || name == L"." || name == L".." ||
                name.find_first_of(L"\\:") != wstring::npos) return E_INVALIDARG;
            ComPtr<F::IAsyncOperation<Item*>> find;
            CHECK(dir->GetItemAsync(HStringReference(name.c_str()).Get(), &find));
            CHECK(wait(find, item));
            if (!item) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
            if (end == wstring::npos) return S_OK;
            dir.Reset();
            CHECK(item.As(&dir));
            first = end + 1;
        }
    }
    using Metadata = F::IAsyncOperation<Properties*>;
    static HRESULT properties(Item* item, mg_stat& st, ComPtr<Metadata> op = {}) {
        ComPtr<S::FileProperties::IBasicProperties> info;
        F::DateTime date{};
        boolean folder = false;
        CHECK(item->IsOfType(S::StorageItemTypes_Folder, &folder));
        st = {};
        st.read_only = true;
        st.is_dir = folder;
        // The virtual library root need not have a filesystem timestamp.
        if (!op && FAILED(item->GetBasicPropertiesAsync(&op))) return folder ? S_OK : E_FAIL;
        HRESULT hr = wait(op, info);
        if (FAILED(hr)) return folder ? S_OK : hr;
        CHECK(info->get_Size(&st.size));
        CHECK(info->get_DateModified(&date));
        if (date.UniversalTime > 116444736000000000LL)
            st.mtime_ns = st.atime_ns = st.ctime_ns = (date.UniversalTime - 116444736000000000LL) * 100;
        return S_OK;
    }
    struct Scan {
        unsigned files = 0, folders = 0, skipped = 0;
    };
    static HRESULT list(Item* item, mg_dir_cb names, mg_dir_stat_cb entries, void* user, Scan& scan) {
        ComPtr<S::Search::IStorageFolderQueryOperations> folder;
        CHECK(item->QueryInterface(IID_PPV_ARGS(&folder)));
        if (entries) {
            mg_stat self{};
            CHECK(properties(item, self));
            entries(".", &self, user);
        }
        for (UINT32 offset = 0;;) {
            ComPtr<F::IAsyncOperation<Items*>> page;
            ComPtr<Items> children;
            UINT32 count = 0;
            CHECK(folder->GetItemsAsync(offset, 64, &page));
            CHECK(wait(page, children));
            CHECK(children->get_Size(&count));
            if (!count) break;
            // Keep a small window of metadata requests in flight so the
            // MediaStore scanner does not pay a round trip per photo.
            ComPtr<Item> batch[8];
            ComPtr<Metadata> metadata[8];
            for (UINT32 i = 0; i < count; ++i) {
                if (!(i % 8)) {
                    for (UINT32 j = 0; j < 8 && i + j < count; ++j) {
                        batch[j].Reset();
                        metadata[j].Reset();
                        if (SUCCEEDED(children->GetAt(i + j, &batch[j])) && batch[j] && entries)
                            batch[j]->GetBasicPropertiesAsync(&metadata[j]);
                    }
                }
                auto& child = batch[i % 8];
                HString name;
                boolean dir = false;
                if (!child || FAILED(child->get_Name(name.GetAddressOf()))) {
                    scan.skipped++;
                    continue;
                }
                string leaf = utf8(name.GetRawBuffer(nullptr));
                if (leaf.empty() || leaf.find_first_of("/\\:") != string::npos) continue;
                mg_name_from_host(leaf.data());
                leaf.resize(std::strlen(leaf.c_str()));
                if (leaf == "." || leaf == ".." || leaf.find('/') != string::npos) continue;
                if (entries) {
                    mg_stat st{};
                    if (FAILED(properties(child.Get(), st, metadata[i % 8]))) {
                        scan.skipped++;
                        continue;
                    }
                    entries(leaf.c_str(), &st, user);
                    dir = st.is_dir;
                } else if (names) {
                    if (FAILED(child->IsOfType(S::StorageItemTypes_Folder, &dir))) {
                        scan.skipped++;
                        continue;
                    }
                    names(leaf.c_str(), dir, user);
                }
                if (dir) scan.folders++;
                else scan.files++;
            }
            offset += count;
            if (count < 64) break;
        }
        return S_OK;
    }
    static int result(HRESULT hr) {
        if (SUCCEEDED(hr)) return MG_E_OK;
        if (hr == E_ACCESSDENIED) return MG_E_ACCESS;
        if (hr == HRESULT_FROM_WIN32(ERROR_DISK_FULL)) return MG_E_NOSPC;
        if (hr == E_INVALIDARG) return MG_E_INVAL;
        if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
            hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) return MG_E_NOENT;
        return MG_E_IO;
    }
    static int query(const char* path, mg_stat* st, mg_dir_cb names, mg_dir_stat_cb entries, void* user) {
        Apartment apartment;
        ComPtr<Item> item;
        const auto start = st ? 0 : GetTickCount64();
        HRESULT hr = resolve(path, item);
        if (st) return result(FAILED(hr) ? hr : properties(item.Get(), *st));

        Scan scan;
        if (SUCCEEDED(hr)) hr = list(item.Get(), names, entries, user, scan);
        // Bound diagnostic traffic even if a picker polls a broken album.
        // Never log user folder names, file names or content URIs.
        static volatile LONG reports, failures;
        const bool problem = FAILED(hr) || scan.skipped != 0;
        if (InterlockedIncrement(problem ? &failures : &reports) <= 12) {
            char line[192];
            const char* kind = !*path ? "library" : !strcmp(path, "Camera Roll") ? "camera" : "album";
            snprintf(line, sizeof(line), "phone: gallery %s %s, %u files, %u folders, %u skipped, %lu ms, hr 0x%08lx",
                     kind, entries ? "index" : "list", scan.files, scan.folders, scan.skipped,
                     static_cast<unsigned long>(GetTickCount64() - start), static_cast<unsigned long>(hr));
            logLine(problem ? MEGLER_LOG_WARN : MEGLER_LOG_INFO, line, nullptr);
        }
        return result(hr);
    }

    // Newer phone builds can supply a read-only handle directly. On 8.1
    // stream just the opened file into a delete-on-close seekable handle.
    struct __declspec(uuid("5CA296B2-2C25-4D22-B785-B885C8201E6A")) Access : ::IUnknown {
        virtual HRESULT __stdcall Create(DWORD, DWORD, DWORD, ::IUnknown*, HANDLE*) = 0;
    };
    HRESULT read(const char* path, HANDLE& h) {
        ComPtr<Item> item;
        ComPtr<S::IStorageFile> file;
        CHECK(resolve(path, item));
        CHECK(item.As(&file));
        ComPtr<Access> access;
        if (SUCCEEDED(file.As(&access)) && SUCCEEDED(access->Create(0x120089, 7, 0, nullptr, &h)) &&
            h && h != INVALID_HANDLE_VALUE) return S_OK;
        ComPtr<F::IAsyncOperation<Streams::IRandomAccessStream*>> opening;
        ImportCopy copy;
        CHECK(file->OpenAsync(S::FileAccessMode_Read, &opening));
        CHECK(wait(opening, copy.stream));
        UINT64 size = 0;
        ComPtr<Streams::IInputStream> input;
        CHECK(copy.stream->get_Size(&size));
        CHECK(copy.stream->GetInputStreamAt(0, &input));
        CREATEFILE2_EXTENDED_PARAMETERS params{};
        params.dwSize = sizeof(params);
        params.dwFileFlags = FILE_FLAG_DELETE_ON_CLOSE;
        params.dwFileAttributes = FILE_ATTRIBUTE_TEMPORARY;
        static volatile LONG sequence;
        wstring tmp = tempRoot + L"\\~photo-" + std::to_wstring(GetTickCount64()) +
                      L"-" + std::to_wstring(InterlockedIncrement(&sequence));
        h = CreateFile2(tmp.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0, CREATE_NEW, &params);
        if (h == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        HRESULT hr = size ? copy.transfer(h, input.Get(), size) : S_OK;
        LARGE_INTEGER start{};
        if (SUCCEEDED(hr) && !SetFilePointerEx(h, start, nullptr, FILE_BEGIN)) hr = HRESULT_FROM_WIN32(GetLastError());
        if (FAILED(hr)) CloseHandle(h);
        return hr;
    }
    static void* MEGLER_CB open(void* ctx, int link, const char* path, int flags, int kind, int* error) {
        if (link || kind != MEGLER_STORAGE_FILE || (flags & ~(MEGLER_STORAGE_READ | MG_O_POSITIONED))) {
            *error = MEGLER_STORAGE_DENIED;
            return nullptr;
        }
        Apartment apartment;
        HANDLE h = nullptr;
        *error = result(static_cast<Gallery*>(ctx)->read(path, h));
        return *error ? nullptr : h;
    }
    static HRESULT preview(const string& path, int size, int mode, ComPtr<Streams::IBuffer>& result) {
        using namespace S::FileProperties;
        using namespace Streams;
        ComPtr<Item> item;
        ComPtr<S::IStorageItemProperties> props;
        CHECK(resolve(path.c_str(), item));
        CHECK(item.As(&props));
        ThumbnailMode how = mode == MEGLER_THUMBNAIL_SQUARE ? ThumbnailMode_ListView :
                            mode == MEGLER_THUMBNAIL_PICTURES ? ThumbnailMode_PicturesView :
                            mode == MEGLER_THUMBNAIL_VIDEOS ? ThumbnailMode_VideosView : ThumbnailMode_SingleItem;
        ComPtr<F::IAsyncOperation<StorageItemThumbnail*>> op;
        ComPtr<IRandomAccessStreamWithContentType> thumb;
        CHECK(props->GetThumbnailAsync(how, size > 0 ? size : 256, ThumbnailOptions_ResizeThumbnail, &op));
        CHECK(wait(op, thumb));
        if (!thumb) return E_FAIL;
        ComPtr<IThumbnailProperties> details;
        ThumbnailType type{};
        CHECK(thumb.As(&details));
        CHECK(details->get_Type(&type));
        if (type != ThumbnailType_Image) return E_FAIL;
        ComPtr<IRandomAccessStream> stream;
        ComPtr<IInputStream> input;
        UINT64 bytes = 0;
        CHECK(thumb.As(&stream));
        CHECK(stream->get_Size(&bytes));
        if (!bytes || bytes > 2 * 1024 * 1024) return E_FAIL;
        CHECK(stream->GetInputStreamAt(0, &input));
        ComPtr<IBufferFactory> factory;
        ComPtr<IBuffer> buffer;
        ComPtr<F::IAsyncOperationWithProgress<IBuffer*, UINT32>> read;
        CHECK(RoGetActivationFactory(HS(L"Windows.Storage.Streams.Buffer"), IID_PPV_ARGS(&factory)));
        CHECK(factory->Create(UINT32(bytes), &buffer));
        CHECK(input->ReadAsync(buffer.Get(), UINT32(bytes), InputStreamOptions_None, &read));
        CHECK(finishProgress(read.Get(), GetTickCount64()+5000, result.GetAddressOf()));
        UINT32 length = 0;
        return result && SUCCEEDED(result->get_Length(&length)) && length == bytes ? S_OK : E_FAIL;
    }
    static bool MEGLER_CB thumbnail(void*, int link, const char* path, int size, int mode,
                                    megler_storage_thumbnail_done done, void* core) {
        using namespace W::System::Threading;
        if (link || !path || !*path || !done) return false;
        Apartment apartment;
        ComPtr<IThreadPoolStatics> pool;
        if (FAILED(RoGetActivationFactory(HS(L"Windows.System.Threading.ThreadPool"), IID_PPV_ARGS(&pool))))
            return false;
        static volatile LONG pending;
        if (InterlockedIncrement(&pending) > 4) {
            InterlockedDecrement(&pending);
            return false;
        }
        auto work = Callback<IWorkItemHandler>([=, name = string(path)](F::IAsyncAction*) -> HRESULT {
            ComPtr<Streams::IBuffer> bytes;
            ComPtr<::Windows::Storage::Streams::IBufferByteAccess> access;
            BYTE* data = nullptr;
            UINT32 n = 0;
            HRESULT hr = preview(name, size, mode, bytes);
            if (SUCCEEDED(hr)) hr = bytes.As(&access);
            if (SUCCEEDED(hr)) hr = access->Buffer(&data);
            if (SUCCEEDED(hr)) hr = bytes->get_Length(&n);
            done(core, result(hr), data, n);
            InterlockedDecrement(&pending);
            return S_OK;
        });
        ComPtr<F::IAsyncAction> task;
        if (work && SUCCEEDED(pool->RunAsync(work.Get(), &task))) return true;
        InterlockedDecrement(&pending);
        return false;
    }
    megler_storage_host callbacks() {
        static const megler_storage_link pictures{"Pictures", false};
        mg_wp81_gallery_set(query);
        return {this, &pictures, 1, open, nullptr, nullptr, nullptr, thumbnail};
    }
};
