// MediaCapture is created on the window thread for the phone's consent UI.
// Guest calls only request a format. A stop invalidates the sink immediately.
namespace Capture = W::Media::Capture;
namespace Encoding = W::Media::MediaProperties;
namespace Streams = S::Streams;

struct CaptureRequest {
    SRWLOCK lock = SRWLOCK_INIT;
    unsigned generation = 0, rate = 0, channels = 0;
    bool visible = false;
    CONDITION_VARIABLE answered = CONDITION_VARIABLE_INIT;
    int decision = MEGLER_PERMISSION_UNDECIDED;
    unsigned question = 0, serial = 0;

    // A check never prompts. Android requests run on guest workers, while
    // the XAML thread remains free to show the choice and handle Back.
    int permission(bool ask) {
        AcquireSRWLockExclusive(&lock);
        if (ask && visible && decision != MEGLER_PERMISSION_GRANTED &&
            decision != MEGLER_PERMISSION_DENIED_FIXED) {
            if (!question) question = ++serial;
            const unsigned id = question;
            const auto deadline = GetTickCount64() + 60000;
            while (question == id) {
                auto now = GetTickCount64();
                if (now >= deadline || !SleepConditionVariableSRW(&answered, &lock, DWORD(deadline - now), 0)) {
                    if (question == id) cancelLocked();
                    break;
                }
            }
        }
        int result = decision;
        ReleaseSRWLockExclusive(&lock);
        return result;
    }
    unsigned pending() {
        AcquireSRWLockShared(&lock);
        unsigned id = question;
        ReleaseSRWLockShared(&lock);
        return id;
    }
    void cancelLocked() {
        question = 0;
        WakeAllConditionVariable(&answered);
    }
    void answer(unsigned id, bool grant) {
        AcquireSRWLockExclusive(&lock);
        if (visible && id && id == question) {
            decision = grant ? MEGLER_PERMISSION_GRANTED : decision == MEGLER_PERMISSION_DENIED ?
                       MEGLER_PERMISSION_DENIED_FIXED : MEGLER_PERMISSION_DENIED;
            cancelLocked();
        }
        ReleaseSRWLockExclusive(&lock);
    }
    static bool MEGLER_CB start(void* ptr, int rate, int channels) {
        auto& r = *static_cast<CaptureRequest*>(ptr);
        if (rate < 4000 || rate > 192000 || (channels != 1 && channels != 2)) return false;
        // Legacy Android apps and OpenSL may start without a permission request.
        if (r.permission(false) == MEGLER_PERMISSION_UNDECIDED) r.permission(true);
        AcquireSRWLockExclusive(&r.lock);
        bool ok = r.visible && r.decision == MEGLER_PERMISSION_GRANTED;
        if (ok) {
            ++r.generation;
            r.rate = rate;
            r.channels = channels;
        }
        ReleaseSRWLockExclusive(&r.lock);
        return ok;
    }
    static void MEGLER_CB stop(void* ptr) {
        auto& r = *static_cast<CaptureRequest*>(ptr);
        AcquireSRWLockExclusive(&r.lock);
        ++r.generation;
        r.rate = 0;
        ReleaseSRWLockExclusive(&r.lock);
    }
};

// An output-only stream. A Windows in-memory stream supplies real async
// write completions, always at offset zero, retaining at most one packet.
class MicrophoneStream final : public RuntimeClass<RuntimeClassFlags<WinRtClassicComMix | InhibitRoOriginateError>,
    Streams::IRandomAccessStream, Streams::IOutputStream, Streams::IInputStream, F::IClosable, FtmBase> {
    InspectableClass(L"Megler.Phone.AudioStream", BaseTrust)
    WavePcm pcm;
    UINT64 position = 0, size = 0;
    ComPtr<Streams::IRandomAccessStream> scratch;
    CaptureRequest* request = nullptr;
    unsigned generation = 0;
public:
    HRESULT init(CaptureRequest* owner, unsigned epoch) {
        request = owner;
        generation = epoch;
        ComPtr<IInspectable> obj;
        CHECK(RoActivateInstance(HS(L"Windows.Storage.Streams.InMemoryRandomAccessStream"), &obj));
        return obj.As(&scratch);
    }
    IFACEMETHOD(Close)() override { return S_OK; }
    IFACEMETHOD(get_Size)(UINT64* v) override { *v = size; return S_OK; }
    IFACEMETHOD(put_Size)(UINT64 v) override { size = v; return S_OK; }
    IFACEMETHOD(get_Position)(UINT64* v) override { *v = position; return S_OK; }
    IFACEMETHOD(Seek)(UINT64 pos) override { position = pos; return S_OK; }
    IFACEMETHOD(get_CanRead)(boolean* v) override { *v = false; return S_OK; }
    IFACEMETHOD(get_CanWrite)(boolean* v) override { *v = true; return S_OK; }
    IFACEMETHOD(CloneStream)(Streams::IRandomAccessStream**) override { return E_NOTIMPL; }
    IFACEMETHOD(GetInputStreamAt)(UINT64, Streams::IInputStream**) override { return E_NOTIMPL; }
    IFACEMETHOD(ReadAsync)(Streams::IBuffer*, UINT32, Streams::InputStreamOptions,
        F::IAsyncOperationWithProgress<Streams::IBuffer*, UINT32>**) override { return E_NOTIMPL; }
    IFACEMETHOD(GetOutputStreamAt)(UINT64 pos, Streams::IOutputStream** out) override {
        position = pos;
        return QueryInterface(IID_PPV_ARGS(out));
    }
    IFACEMETHOD(WriteAsync)(Streams::IBuffer* data, F::IAsyncOperationWithProgress<UINT32, UINT32>** op) override {
        ComPtr<::Windows::Storage::Streams::IBufferByteAccess> access;
        ComPtr<Streams::IOutputStream> sink;
        BYTE* bytes = nullptr;
        UINT32 length = 0;
        CHECK(data->get_Length(&length));
        if (length > (1u << 20)) return E_INVALIDARG;
        CHECK(data->QueryInterface(IID_PPV_ARGS(&access)));
        CHECK(access->Buffer(&bytes));
        CHECK(scratch->GetOutputStreamAt(0, &sink));
        AcquireSRWLockExclusive(&request->lock);
        bool ok = request->visible && request->generation == generation &&
            pcm.write(position, bytes, length, request->channels, megler_microphone_push);
        ReleaseSRWLockExclusive(&request->lock);
        if (!ok) return E_ABORT;
        position += length;
        size = std::max(size, position);
        return sink->WriteAsync(data, op);
    }
    IFACEMETHOD(FlushAsync)(F::IAsyncOperation<bool>** op) override {
        ComPtr<Streams::IOutputStream> sink;
        CHECK(scratch->GetOutputStreamAt(0, &sink));
        return sink->FlushAsync(op);
    }
};

struct PhoneMicrophone {
    CaptureRequest request;
    unsigned epoch = 0;
    ComPtr<Capture::IMediaCapture> capture;
    ComPtr<F::IAsyncAction> action;
    ComPtr<MicrophoneStream> stream;
    void close() {
        ComPtr<F::IClosable> handle;
        if (capture && SUCCEEDED(capture.As(&handle))) handle->Close();
        action.Reset();
        stream.Reset();
        capture.Reset();
    }
    void foreground(bool visible) {
        AcquireSRWLockExclusive(&request.lock);
        request.visible = visible;
        if (!visible) {
            if (request.question) request.cancelLocked();
            request.rate = 0;
            ++request.generation;
        }
        ReleaseSRWLockExclusive(&request.lock);
        if (!visible) close();
    }
    HRESULT poll() {
        AcquireSRWLockShared(&request.lock);
        unsigned current = request.generation, rate = request.rate, channels = request.channels;
        ReleaseSRWLockShared(&request.lock);
        if (epoch != current) {
            close();
            epoch = current;
            if (!rate) return S_OK;
            ComPtr<IInspectable> object, raw;
            ComPtr<Capture::IMediaCaptureInitializationSettings> settings;
            CHECK(RoActivateInstance(HS(L"Windows.Media.Capture.MediaCapture"), &object));
            CHECK(object.As(&capture));
            CHECK(RoActivateInstance(HS(L"Windows.Media.Capture.MediaCaptureInitializationSettings"), &raw));
            CHECK(raw.As(&settings));
            CHECK(settings->put_StreamingCaptureMode(Capture::StreamingCaptureMode_Audio));
            return capture->InitializeWithSettingsAsync(settings.Get(), &action);
        }
        if (!action) return S_OK;
        ComPtr<IAsyncInfo> info;
        AsyncStatus status{};
        CHECK(action.As(&info));
        CHECK(info->get_Status(&status));
        if (status == AsyncStatus::Started) return S_OK;
        CHECK(action->GetResults());
        action.Reset();
        if (stream) return S_OK;
        ComPtr<Encoding::IMediaEncodingProfileStatics2> profiles;
        ComPtr<Encoding::IMediaEncodingProfile> profile;
        ComPtr<Encoding::IAudioEncodingPropertiesStatics> formats;
        ComPtr<Encoding::IAudioEncodingProperties> audio;
        CHECK(RoGetActivationFactory(HS(L"Windows.Media.MediaProperties.MediaEncodingProfile"), IID_PPV_ARGS(&profiles)));
        CHECK(profiles->CreateWav(Encoding::AudioEncodingQuality_Medium, &profile));
        CHECK(RoGetActivationFactory(HS(L"Windows.Media.MediaProperties.AudioEncodingProperties"), IID_PPV_ARGS(&formats)));
        CHECK(formats->CreatePcm(rate, channels, 16, &audio));
        CHECK(profile->put_Audio(audio.Get()));
        stream = Make<MicrophoneStream>();
        if (!stream) return E_OUTOFMEMORY;
        CHECK(stream->init(&request, epoch));
        return capture->StartRecordToStreamAsync(profile.Get(), stream.Get(), &action);
    }
    void update() {
        HRESULT hr = poll();
        if (FAILED(hr)) {
            close();
            if (hr == E_ACCESSDENIED) {
                AcquireSRWLockExclusive(&request.lock);
                request.decision = MEGLER_PERMISSION_DENIED_FIXED;
                ReleaseSRWLockExclusive(&request.lock);
            }
            char line[96];
            snprintf(line, sizeof(line), "phone: microphone unavailable (0x%08lx)", (unsigned long)hr);
            logLine(MEGLER_LOG_WARN, line, nullptr);
        }
    }
};
