// Included inside namespace phone. Android DNS workers run off the WinRT
// dispatcher. Only Windows resolves the HTTPS provider's own hostname.
namespace dns {
namespace Http = W::Web::Http;
namespace Streams = S::Streams;
using Access = ::Windows::Storage::Streams::IBufferByteAccess;
using Request = F::IAsyncOperationWithProgress<Http::HttpResponseMessage*, Http::HttpProgress>;
using Body = F::IAsyncOperationWithProgress<Streams::IBuffer*, UINT64>;

static std::atomic<unsigned> provider{0};
static std::mutex lock;
static ComPtr<Http::IHttpClient> client;
static std::map<std::pair<string, unsigned>, std::pair<ULONGLONG, Answer>> cache;
static unsigned generation;

static void reset(unsigned index) {
    std::lock_guard<std::mutex> guard(lock);
    provider = index;
    ++generation;
    cache.clear();
    client.Reset();
}

static HRESULT createClient(ComPtr<Http::IHttpClient>& result) {
    ComPtr<IInspectable> raw;
    ComPtr<Http::Filters::IHttpBaseProtocolFilter> options;
    ComPtr<Http::Filters::IHttpFilter> filter;
    ComPtr<Http::IHttpClientFactory> factory;
    ComPtr<Http::Headers::IHttpRequestHeaderCollection> headers;
    CHECK(RoActivateInstance(HS(L"Windows.Web.Http.Filters.HttpBaseProtocolFilter"), &raw));
    CHECK(raw.As(&options));
    CHECK(options->put_AllowAutoRedirect(false));
    CHECK(options->put_AllowUI(false));
    CHECK(raw.As(&filter));
    CHECK(RoGetActivationFactory(HS(L"Windows.Web.Http.HttpClient"), IID_PPV_ARGS(&factory)));
    ComPtr<Http::IHttpClient> made;
    CHECK(factory->Create(filter.Get(), &made));
    CHECK(made->get_DefaultRequestHeaders(&headers));
    boolean added = false;
    CHECK(headers->TryAppendWithoutValidation(HS(L"Accept"), HS(L"application/dns-message"), &added));
    if (!added) return E_FAIL;
    result = made;
    return S_OK;
}

static HRESULT submit(Http::IHttpClient* http, const wchar_t* url, const Bytes& q, Request** request) {
    ComPtr<F::IUriRuntimeClassFactory> uris;
    ComPtr<F::IUriRuntimeClass> endpoint;
    ComPtr<Streams::IBufferFactory> buffers;
    ComPtr<Streams::IBuffer> bytes;
    ComPtr<Access> access;
    ComPtr<Http::IHttpBufferContentFactory> contents;
    ComPtr<Http::IHttpContent> content;
    ComPtr<Http::Headers::IHttpContentHeaderCollection> headers;
    CHECK(RoGetActivationFactory(HS(L"Windows.Foundation.Uri"), IID_PPV_ARGS(&uris)));
    CHECK(uris->CreateUri(HStringReference(url).Get(), &endpoint));
    CHECK(RoGetActivationFactory(HS(L"Windows.Storage.Streams.Buffer"), IID_PPV_ARGS(&buffers)));
    CHECK(buffers->Create(UINT32(q.size()), &bytes));
    CHECK(bytes.As(&access));
    BYTE* data = nullptr;
    CHECK(access->Buffer(&data));
    memcpy(data, q.data(), q.size());
    CHECK(bytes->put_Length(UINT32(q.size())));
    CHECK(RoGetActivationFactory(HS(L"Windows.Web.Http.HttpBufferContent"), IID_PPV_ARGS(&contents)));
    CHECK(contents->CreateFromBuffer(bytes.Get(), &content));
    CHECK(content->get_Headers(&headers));
    boolean added = false;
    CHECK(headers->TryAppendWithoutValidation(HS(L"Content-Type"), HS(L"application/dns-message"), &added));
    if (!added) return E_FAIL;
    return http->PostAsync(endpoint.Get(), content.Get(), request);
}

static HRESULT receive(Request* request, ULONGLONG deadline, const string& name, unsigned type, Answer& out) {
    ComPtr<Http::IHttpResponseMessage> response;
    ComPtr<Http::IHttpContent> content;
    ComPtr<Http::Headers::IHttpContentHeaderCollection> headers;
    ComPtr<Http::Headers::IHttpMediaTypeHeaderValue> mime;
    ComPtr<Body> read;
    ComPtr<Streams::IBuffer> buffer;
    ComPtr<Access> access;
    HString media;
    Http::HttpStatusCode code{};
    CHECK(request->GetResults(response.GetAddressOf()));
    CHECK(response->get_StatusCode(&code));
    if (int(code) != 200) return E_FAIL;
    CHECK(response->get_Content(&content));
    if (!content) return E_FAIL;
    CHECK(content->get_Headers(&headers));
    CHECK(headers->get_ContentType(&mime));
    if (!mime) return E_FAIL;
    CHECK(mime->get_MediaType(media.GetAddressOf()));
    if (_wcsicmp(media.GetRawBuffer(nullptr), L"application/dns-message")) return E_FAIL;
    CHECK(content->ReadAsBufferAsync(&read));
    CHECK(finishProgress(read.Get(), deadline, buffer.GetAddressOf()));
    UINT32 size = 0;
    BYTE* data = nullptr;
    CHECK(buffer->get_Length(&size));
    CHECK(buffer.As(&access));
    CHECK(access->Buffer(&data));
    out = parse(name, type, data, size);
    return out.status == MEGLER_DNS_FAILED ? E_FAIL : S_OK;
}

using Handler = F::IAsyncOperationWithProgressCompletedHandler<Http::HttpResponseMessage*, Http::HttpProgress>;
struct Query {
    uint8_t type;
    bool needed;
    Answer answer;
    ComPtr<Request> request;
    ComPtr<IAsyncInfo> info;

    void clear(bool cancel) {
        if (cancel && info) info->Cancel();
        info.Reset();
        request.Reset();
    }

    void start(Http::IHttpClient* http, const wchar_t* url, const string& name, Handler* done) {
        if (!needed || answer.status != MEGLER_DNS_FAILED) return;
        if (FAILED(submit(http, url, question(name, type), &request)) ||
            FAILED(request.As(&info)) || FAILED(request->put_Completed(done))) clear(true);
    }
};

static void remember(const string& name, const Query& q, unsigned epoch, ULONGLONG start) {
    if (!q.answer.ttl) return;
    std::lock_guard<std::mutex> guard(lock);
    if (generation != epoch) return;
    auto key = std::make_pair(name, unsigned(q.type));
    if (cache.size() >= 64 && !cache.count(key)) {
        auto oldest = std::min_element(cache.begin(), cache.end(), [](const auto& a, const auto& b) {
            return a.second.first < b.second.first;
        });
        cache.erase(oldest);
    }
    cache[key] = {start + q.answer.ttl * 1000, q.answer};
}

// One auto-reset event wakes the resolver for either family. Status is
// authoritative, so simultaneous completions cannot be lost. Late callbacks
// own only the event, never the stack or DNS results.
static bool resolve(Http::IHttpClient* http, const wchar_t* url, const string& name,
                    Query (&queries)[2], unsigned epoch, ULONGLONG start) {
    HANDLE raw = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (!raw) return false;
    std::shared_ptr<void> signal(raw, CloseHandle);
    auto done = Callback<Handler>([signal](Request*, AsyncStatus) -> HRESULT {
        SetEvent(signal.get());
        return S_OK;
    });
    if (!done) return false;

    ULONGLONG first = 0;
    for (auto& q : queries) if (q.answer.status == MEGLER_DNS_OK) first = start;
    for (unsigned pass = 0; pass < 2; ++pass) {
        bool timedOut = false;
        for (auto& q : queries) q.start(http, url, name, done.Get());
        for (;;) {
            bool pending = false;
            for (auto& q : queries) {
                if (!q.info) continue;
                AsyncStatus state{};
                if (FAILED(q.info->get_Status(&state))) {
                    q.clear(true);
                    continue;
                }
                if (state == AsyncStatus::Started) {
                    pending = true;
                    continue;
                }
                if (state == AsyncStatus::Completed) {
                    auto hr = receive(q.request.Get(), lookupDeadline(start, pass, first), name, q.type, q.answer);
                    if (hr == E_ABORT) timedOut = true;
                    if (SUCCEEDED(hr) && q.answer.status == MEGLER_DNS_OK) {
                        if (!first) first = GetTickCount64();
                        remember(name, q, epoch, start);
                    }
                }
                q.clear(false);
            }
            if (!pending) break;
            const auto until = lookupDeadline(start, pass, first), now = GetTickCount64();
            if (now < until && WaitForSingleObjectEx(signal.get(), DWORD(until-now), FALSE) == WAIT_OBJECT_0) continue;
            for (auto& q : queries) q.clear(true);
            timedOut = true;
            break;
        }
        if (first || !timedOut || GetTickCount64() >= start + 5000) break;
        std::lock_guard<std::mutex> guard(lock);
        if (generation != epoch) return false;
    }
    return true;
}

// Start A and AAAA together. Do not hold the cache lock over network I/O.
static int lookup(const string& name, bool v4, bool v6, megler_dns_result& out) {
    ComPtr<Http::IHttpClient> http;
    const wchar_t* url;
    unsigned epoch;
    Query queries[] = {{A, v4}, {AAAA, v6}};
    const auto start = GetTickCount64();
    {
        std::lock_guard<std::mutex> guard(lock);
        url = providers[provider.load()].url;
        if (!url) return MEGLER_DNS_DEFAULT;
        epoch = generation;
        for (auto& q : queries) {
            if (!q.needed) continue;
            auto it = cache.find({name, q.type});
            if (it != cache.end() && it->second.first > start) q.answer = it->second.second;
        }
        for (auto& q : queries) if (q.needed && q.answer.status == MEGLER_DNS_FAILED) {
            if (!client && FAILED(createClient(client))) return MEGLER_DNS_FAILED;
            http = client;
            break;
        }
    }
    if (http && !resolve(http.Get(), url, name, queries, epoch, start)) return MEGLER_DNS_FAILED;
    int status = MEGLER_DNS_EMPTY;
    for (auto& q : queries) {
        if (!q.needed) continue;
        auto& a = q.answer;
        if (a.status == MEGLER_DNS_OK) {
            if (q.type == A) {
                out.count4 = int(a.addresses.size()/4);
                memcpy(out.v4, a.addresses.data(), a.addresses.size());
            } else {
                out.count6 = int(a.addresses.size()/16);
                memcpy(out.v6, a.addresses.data(), a.addresses.size());
            }
            memcpy(out.canonical, a.canonical.c_str(), a.canonical.size()+1);
        } else if (a.status == MEGLER_DNS_MISSING || status == MEGLER_DNS_EMPTY) status = a.status;
    }
    return out.count4 || out.count6 ? MEGLER_DNS_OK : status;
}
}

extern "C" int mg_wp81_doh_enabled() { return dns::provider.load() != 0; }

extern "C" int mg_wp81_dns_lookup(const char* host, int ipv4, int ipv6, megler_dns_result* out) {
    if (!mg_wp81_doh_enabled()) return MEGLER_DNS_DEFAULT;
    if (!host || !out) return MEGLER_DNS_FAILED;
    *out = {};
    string name(host);
    if (!dns::normalize(name)) return MEGLER_DNS_MISSING;
    if (dns::local(name)) return MEGLER_DNS_DEFAULT;
    if (!ipv4 && !ipv6) return MEGLER_DNS_EMPTY;
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(hr)) return MEGLER_DNS_FAILED;
    int result = dns::lookup(name, ipv4 != 0, ipv6 != 0, *out);
    RoUninitialize();
    if (result == MEGLER_DNS_FAILED)
        logLine(MEGLER_LOG_WARN, "DNS over HTTPS failed. Check the connection and DNS setting.", nullptr);
    return result;
}
