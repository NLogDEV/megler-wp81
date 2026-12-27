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

// Keep callback storage alive after a timeout, even if the HTTP operation
// delivers its completion while the app is shutting down.
template<class T, class P, class I>
static HRESULT finish(F::IAsyncOperationWithProgress<T,P>* op, ULONGLONG until, I** value) {
    using Handler = F::IAsyncOperationWithProgressCompletedHandler<T,P>;
    HANDLE raw = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (!raw) return E_OUTOFMEMORY;
    std::shared_ptr<void> event(raw, CloseHandle);
    auto done = Callback<Handler>([event](F::IAsyncOperationWithProgress<T,P>*, AsyncStatus) -> HRESULT {
        SetEvent(event.get());
        return S_OK;
    });
    if (!done) return E_OUTOFMEMORY;
    CHECK(op->put_Completed(done.Get()));
    auto now = GetTickCount64();
    if (WaitForSingleObjectEx(event.get(), now >= until ? 0 : DWORD(until-now), FALSE) != WAIT_OBJECT_0) {
        ComPtr<IAsyncInfo> info;
        if (SUCCEEDED(op->QueryInterface(IID_PPV_ARGS(&info)))) info->Cancel();
        return E_ABORT;
    }
    return op->GetResults(value);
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
    CHECK(finish(request, deadline, response.GetAddressOf()));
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
    CHECK(finish(read.Get(), deadline, buffer.GetAddressOf()));
    UINT32 size = 0;
    BYTE* data = nullptr;
    CHECK(buffer->get_Length(&size));
    CHECK(buffer.As(&access));
    CHECK(access->Buffer(&data));
    out = parse(name, type, data, size);
    return out.status == MEGLER_DNS_FAILED ? E_FAIL : S_OK;
}

// Start A and AAAA together. Do not hold the cache lock over network I/O.
static int lookup(const string& name, bool v4, bool v6, megler_dns_result& out) {
    ComPtr<Http::IHttpClient> http;
    const wchar_t* url;
    unsigned epoch;
    struct Query {
        uint8_t type;
        bool needed;
        Answer answer;
        ComPtr<Request> request;
    } queries[] = {{A, v4}, {AAAA, v6}};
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
        if (!client && FAILED(createClient(client))) return MEGLER_DNS_FAILED;
        http = client;
    }
    for (auto& q : queries)
        if (q.needed && q.answer.status == MEGLER_DNS_FAILED)
            submit(http.Get(), url, question(name, q.type), &q.request);
    int status = MEGLER_DNS_EMPTY;
    for (auto& q : queries) {
        if (!q.needed) continue;
        auto& a = q.answer;
        if (q.request && SUCCEEDED(receive(q.request.Get(), start + 5000, name, q.type, a)) &&
            a.status == MEGLER_DNS_OK && a.ttl) {
            std::lock_guard<std::mutex> guard(lock);
            if (generation == epoch) {
                if (cache.size() >= 64) cache.erase(cache.begin());
                cache[{name,q.type}] = {start + a.ttl*1000, a};
            }
        }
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
