// Native Windows Phone 8.1 XAML at the WinRT ABI. The Android session
// renders into a SwapChainPanel. XAML hosts the phone's text service.
#include "Output.h"
#include "PhoneText.h"
#include <windows.ui.xaml.input.h>
#include "PhoneSession.h"
extern "C" unsigned mg_wp81_input_polls(void);
#include "../../core/include/megler_wp81_graphics.h"
extern "C" {
#include "../../core/src/apk/mg_apk.h"
}
#include "PhoneDisplay.h"
#include "PhoneCache.h"
#include "ImportStream.h"
#include "PhoneBattery.h"
#include "PhoneDns.h"
#include "PhoneSettings.h"
#include "PhonePcm.h"
#include "../../core/src/host/mg_host.h"
#include <windows.storage.search.h>
#include <windows.system.threading.h>
#include <windows.media.capture.h>
#include <windows.web.http.h>
#include <windows.web.http.filters.h>
#include <robuffer.h>
#include <windows.globalization.h>
#include <windows.graphics.display.h>
#include <windows.ui.viewmanagement.h>
#include "PhoneMedia.h"
#include "player/MediaHost.h"
#include "player/CodecHost.h"
#include "player/PickerFilter.h"
#include "player/GfxHost.h"
#include <windows.applicationmodel.core.h>
#include <windows.applicationmodel.datatransfer.h>
#include <windows.applicationmodel.activation.h>
#include <windows.phone.ui.input.h>
#include <windows.ui.input.h>
#include <windows.ui.text.h>
#include <windows.ui.popups.h>
#include <windows.storage.pickers.h>
#include <windows.data.json.h>
#include <windows.system.h>
#include <windows.system.userprofile.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.ui.startscreen.h>
#include <windows.networking.connectivity.h>
#include <cmath>
#include <algorithm>
#include <cstdio>

namespace phone {
using namespace Microsoft::WRL;
using namespace Microsoft::WRL::Wrappers;
namespace W = ABI::Windows;
namespace A = W::ApplicationModel;
namespace F = W::Foundation;
namespace C = A::Core;
namespace S = W::Storage;
namespace U = W::UI::Core;
namespace B = W::Phone::UI::Input;
namespace J = W::Data::Json;
namespace Net = W::Networking::Connectivity;
using std::string;

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) return hr_; } while (0)
#define HS(literal) HStringReference(literal).Get()
}

#include "Xaml.h"

namespace phone {

static string utf8(const wstring& in) {
    int n = WideCharToMultiByte(CP_UTF8, 0, in.data(), int(in.size()), nullptr, 0, nullptr, nullptr);
    string s(n, 0);
    if (n) WideCharToMultiByte(CP_UTF8, 0, in.data(), int(in.size()), s.data(), n, nullptr, nullptr);
    return s;
}
static wstring wide(const char* in) {
    if (!in || !*in) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, in, -1, nullptr, 0);
    wstring s(n, 0);
    if (n) {
        MultiByteToWideChar(CP_UTF8, 0, in, -1, s.data(), n);
        s.pop_back();
    }
    return s;
}
static HRESULT path(S::IStorageFolder* folder, wstring& out) {
    ComPtr<S::IStorageItem> item;
    CHECK(folder->QueryInterface(IID_PPV_ARGS(&item)));
    HString value;
    CHECK(item->get_Path(value.GetAddressOf()));
    out = value.GetRawBuffer(nullptr);
    return out.empty() ? E_FAIL : S_OK;
}

static HANDLE logFile = INVALID_HANDLE_VALUE;
static SRWLOCK logLock = SRWLOCK_INIT;
static DWORD logBytes;
static PhoneSettings settings;
static char launchStage[96], launchMethod[240], launchStack[4096];
static unsigned mainThread;
static char lastTLS[420];
static bool collectingMain;
static void logLine(int level, const char* s, void*) {
    if (!s) return;
    AcquireSRWLockExclusive(&logLock);
    // Preserve the host and final issuer only, never request URLs or headers.
    constexpr char tlsPrefix[] = "W/Megler: TLS: ";
    if (!strncmp(s,tlsPrefix,sizeof(tlsPrefix)-1)) {
        const char* name = s+sizeof(tlsPrefix)-1;
        const char* refused = strstr(name,"'s certificates refused (");
        const char* issuer = refused ? strstr(refused,"the last issued by ") : nullptr;
        const char* end = issuer ? strstr(issuer,"): ") : nullptr;
        if (end && !strpbrk(name,"\r\n") && strcspn(name,"/?#@") >= size_t(refused-name))
            snprintf(lastTLS,sizeof(lastTLS),"%.*s",int(end-name+1),name);
    }
    if (!strncmp(s,"wp81-start: ",12)) {
        snprintf(launchStage,sizeof(launchStage),"%s",s+12);
        launchMethod[0] = 0;
    } else if (!strncmp(s,"wp81-main: ",11)) {
        snprintf(launchMethod,sizeof(launchMethod),"%s",s+11);
    }
    // Keep only the main thread's frame names from the requested stack
    // sample. Do not display arbitrary app logs or thread names.
    if (!strncmp(s,"wp81-thread: ",13)) {
        sscanf(s+13,"%u",&mainThread);
    } else if (!strncmp(s,"stacks: thread ",15)) {
        unsigned id = 0;
        collectingMain = mainThread && sscanf(s+15,"%u",&id)==1 && id==mainThread;
        if (collectingMain) launchStack[0] = 0;
    } else if (collectingMain && !strncmp(s,"stacks:   ",10)) {
        size_t used = strlen(launchStack);
        snprintf(launchStack+used,sizeof(launchStack)-used,"\n%s",s+10);
    }
    if (settings.writes(level) && logFile != INVALID_HANDLE_VALUE && logBytes < 4 * 1024 * 1024) {
        DWORD n = 0;
        WriteFile(logFile, s, DWORD(strlen(s)), &n, nullptr);
        logBytes += n;
        WriteFile(logFile, "\r\n", 2, &n, nullptr);
        logBytes += n;
    }
    ReleaseSRWLockExclusive(&logLock);
}

#include "AsyncProgress.h"
#include "DnsOverHttps.inl"
#include "DeviceState.inl"

// Deliver changes to Android's ConnectivityManager, including after resume.
// The event may arrive on any thread. Keep WinRT calls on the view thread.
static volatile LONG networkDirty = 1;
struct Network {
    ComPtr<Net::INetworkInformationStatics> info;
    EventRegistrationToken token{};
    bool watching = false;
    int access = -1;
    void start() {
        if (FAILED(RoGetActivationFactory(HS(L"Windows.Networking.Connectivity.NetworkInformation"),
                                         IID_PPV_ARGS(&info)))) return;
        watching = SUCCEEDED(info->add_NetworkStatusChanged(
            Callback<Net::INetworkStatusChangedEventHandler>([](IInspectable*) -> HRESULT {
                InterlockedExchange(&networkDirty,1);
                return S_OK;
            }).Get(), &token));
        update();
    }
    void update() {
        if (!info || !InterlockedExchange(&networkDirty,0)) return;
        dns::reset(settings.provider);
        ComPtr<Net::IConnectionProfile> profile;
        if (FAILED(info->GetInternetConnectionProfile(&profile))) return;
        megler_network state{};
        state.transport = MEGLER_NETWORK_WIFI;
        if (profile) {
            Net::NetworkConnectivityLevel level{};
            if (FAILED(profile->GetNetworkConnectivityLevel(&level))) return;
            state.access = int(level);
            ComPtr<Net::IConnectionProfile2> details;
            boolean mobile = false;
            if (SUCCEEDED(profile.As(&details))) details->get_IsWwanConnectionProfile(&mobile);
            if (mobile) state.transport = MEGLER_NETWORK_CELLULAR;
            ComPtr<Net::IConnectionCost> cost;
            Net::NetworkCostType type{};
            boolean roaming = false, over = false;
            if (SUCCEEDED(profile->GetConnectionCost(&cost)) && cost) {
                cost->get_NetworkCostType(&type);
                cost->get_Roaming(&roaming);
                cost->get_OverDataLimit(&over);
            }
            state.roaming = !!roaming;
            state.metered = roaming || over || type == Net::NetworkCostType_Fixed ||
                            type == Net::NetworkCostType_Variable || (!type && mobile);
        }
        access = state.access;
        megler_set_network(&state);
    }
    void stop() {
        if (watching) info->remove_NetworkStatusChanged(token);
    }
};

static ComPtr<W::System::IMemoryManagerStatics> memory;
static uint64_t limit() {
    UINT64 n = 0;
    if (memory) memory->get_AppMemoryUsageLimit(&n);
    return n;
}
static uint64_t usage() {
    UINT64 n = 0;
    if (memory) memory->get_AppMemoryUsage(&n);
    return n;
}

struct Report {
    wstring title, package, engine, abi, error, activity, version, split;
    unsigned code=0;
    string listing() const {
        if(!packageId(package)||(!runnable&&!addon))return {};
        auto clean=[](wstring s){
            for(auto& c:s)if(c<32)c=L' ';
            return utf8(s.substr(0,320));
        };
        return clean(package)+"\t"+clean(activity)+"\t"+clean(title.empty()?package:title)+"\t"+clean(version)+"\t"+std::to_string(code)+"\n";
    }
    bool recordAudio = false;
    bool ok = false, runnable = false, addon = false, archive = false;
    void read(const char* json) {
        error = L"Could not read the APK report.";
        if (!json) return;
        ComPtr<J::IJsonObjectStatics> parser;
        ComPtr<J::IJsonObject> obj;
        auto text = wide(json);
        HString input;
        if (FAILED(input.Set(text.c_str(), UINT32(text.size()))) ||
            FAILED(RoGetActivationFactory(HS(L"Windows.Data.Json.JsonObject"), IID_PPV_ARGS(&parser))) ||
            FAILED(parser->Parse(input.Get(), &obj))) return;
        auto field = [&](HSTRING key) -> wstring {
            HString v;
            if (FAILED(obj->GetNamedString(key, v.GetAddressOf()))) return {};
            return v.GetRawBuffer(nullptr);
        };
        auto yes = [&](HSTRING key) {
            boolean b = false;
            return SUCCEEDED(obj->GetNamedBoolean(key, &b)) && b;
        };
        title = field(HS(L"label"));
        ok = yes(HS(L"ok"));
        if(!ok){
            archive=yes(HS(L"archive"));
            auto reason=field(HS(L"error"));
            if(!reason.empty())error=reason;
            return;
        }
        recordAudio = yes(HS(L"recordAudio"));
        package = field(HS(L"package"));
        split=field(HS(L"split"));
        version=field(HS(L"versionName"));
        activity=field(HS(L"activity"));
        double v=0;
        if(SUCCEEDED(obj->GetNamedNumber(HS(L"versionCode"),&v))&&v>=-2147483648.&&v<=4294967295.)code=unsigned(int64_t(v));
        engine = field(HS(L"engine"));
        abi = field(HS(L"abi"));
        runnable = yes(HS(L"runnable"));
        addon = yes(HS(L"addon"));
        error = field(HS(L"error"));
        if (!runnable && error.empty()) error = field(HS(L"reason"));
        if (!runnable && error.empty()) error = L"This APK needs a different processor or engine.";
    }
};

#include "Library.h"
#include "GuestPicker.h"
#include "NativeKeyboard.inl"
#include "Keyboard.h"
#include "Microphone.inl"
#include "Store.h"
#include "ImportCopy.h"
#include "Gallery.inl"

// megler_run owns its threads until process exit. Give callbacks process
// lifetime too, and never recycle the runtime for a second APK.
struct Session {
    Keyboard keyboard;
    GuestPicker guestPicker;
    PhoneMicrophone mic;
    static int MEGLER_CB permission(void* ctx, const char* group, bool ask) {
        if (!group || strcmp(group, "microphone")) return MEGLER_PERMISSION_GRANTED;
        auto& s = *static_cast<Session*>(ctx);
        return s.report.recordAudio ? s.mic.request.permission(ask) : MEGLER_PERMISSION_DENIED_FIXED;
    }
    string apk,splits;
    wstring tile;
    Catalog* catalog=nullptr;
    Store store;
    ImportCopy importCopy;
    DeleteTask deletion;
    static bool MEGLER_CB pick(void* ctx,const megler_pick_request* req){
        return GuestPicker::post(&static_cast<Session*>(ctx)->guestPicker,req);
    }
    static bool MEGLER_CB install(void* ctx,const char* path,const char* name){
        return static_cast<Session*>(ctx)->store.request(path,name);
    }
    Report report;
    bool safeStart = false;
    Gallery gallery;
    int width, height, rotation = 0;
    volatile LONG orientation = MEGLER_ORIENTATION_UNSPECIFIED, bars = 0;
    static void orient(void* ctx, int request) {
        InterlockedExchange(&static_cast<Session*>(ctx)->orientation, request);
    }
    static void systemBars(void* ctx, int requested) {
        InterlockedExchange(&static_cast<Session*>(ctx)->bars, requested);
    }
    HANDLE worker = nullptr;
    volatile LONG ended = 0;
    char endText[4096]{};
    static void exited(void* ctx, int code, const char* reason) {
        auto* s = static_cast<Session*>(ctx);
        if (reason && *reason) snprintf(s->endText, sizeof(s->endText), "%s\n\nExit code %d", reason, code);
        else if (code) snprintf(s->endText, sizeof(s->endText), "Exit code %d", code);
        InterlockedExchange(&s->ended, 1);
    }
    static DWORD WINAPI inspect(void* ctx) {
        auto* s = static_cast<Session*>(ctx);
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        char* data = mg_wp81_apk_report(s->apk.c_str(),s->splits.empty()?nullptr:s->splits.c_str(),false);
        s->report.read(data);
        if(s->catalog&&s->report.runnable)s->store.publish(*s->catalog);
        megler_free(data);
        if (SUCCEEDED(hr)) RoUninitialize();
        return 0;
    }
    static DWORD WINAPI launch(void* ctx) {
        auto* s = static_cast<Session*>(ctx);
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        megler_run_config cfg{};
        cfg.apk_path = s->apk.c_str();
        cfg.splits_dir=s->splits.empty()?nullptr:s->splits.c_str();
        s->store.current=s->report.package;
        cfg.apps_dir=s->store.apps.empty()?nullptr:s->store.apps.c_str();
        cfg.wp81_safe_start = s->safeStart;
        cfg.width = s->width;
        cfg.height = s->height;
        cfg.density_dpi = s->store.density;
        mg_wp81_set_adaptive(settings.adaptive);
        mg_wp81_limit_gl(settings.limitGL);
        cfg.user = s;
        cfg.on_exit = exited;
        cfg.display.user = s;
        cfg.display.orientation = orient;
        cfg.bars = {s, systemBars};
        cfg.window.present_pixels = Output::pixels;
        cfg.window.present_pixels_part = Output::pixelsPart;
        cfg.audio = audio();
        cfg.storage = s->gallery.callbacks();
        if (s->report.recordAudio)
            cfg.microphone = {&s->mic.request, CaptureRequest::start, CaptureRequest::stop};
        cfg.system.permission = Session::permission;
        cfg.media = megler::app::MediaHost::shared().callbacks();
        megler::app::platform::preferSoftwareAvc = s->safeStart || s->report.package == L"com.facebook.lite";
        cfg.codec = megler::app::CodecHost::shared().callbacks();
        cfg.system.user = s;
        cfg.system.pick = Session::pick;
        cfg.system.install_apk=Session::install;
        cfg.keyboard = {&s->keyboard, Keyboard::show, Keyboard::hide, Keyboard::writeClipboard, nullptr};
        auto& gfx = megler::app::GfxHost::shared();
        gfx.setDrawing(megler::app::GfxHost::Drawing::graphicsProcessor);
        gfx.setLog([](const char* line, void*) { logLine(1, line, nullptr); }, nullptr);
        cfg.gfx = gfx.callbacks();
        // Video stays inside its view. A standalone native window does
        // not participate in SurfaceView composition.
        gfx.setVideoUnder(false);
        cfg.gfx.window_frame = nullptr;
        if (s->safeStart) {
            cfg.gfx.present = nullptr;
            cfg.gfx.gl_frame = nullptr;
        } else {
            Output::connect(cfg.gfx, [](unsigned trimmed) {
                return trimGraphics(trimmed, usage(), limit());
            });
        }
        bool ok = megler_run(&cfg);
        if (!ok) exited(s, -1, megler_last_error());
        if (SUCCEEDED(hr)) RoUninitialize();
        return 0;
    }
};

static bool tripleBuffer() {
    const auto cap = limit(), used = usage();
    return cap && used < cap && cap - used >= (128ull << 20);
}

#include "Presenter.inl"

class View final : public RuntimeClass<RuntimeClassFlags<WinRt | InhibitRoOriginateError>, X::IApplicationOverrides, ComposableBase<X::IApplicationFactory>> {
    InspectableClass(L"Megler.Phone.App", BaseTrust)
    // During CreateInstance, the XAML factory may probe the outer object.
    // WRL's ComposableBase would forward unknown IIDs through a null inner.
    bool composed = false;
    HRESULT CustomQueryInterface(REFIID iid, void** result, bool* handled) {
        *handled = false;
        if (composed || iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) ||
            iid == __uuidof(IWeakReferenceSource) || iid == __uuidof(X::IApplicationOverrides))
            return S_OK;
        *result = nullptr;
        *handled = true;
        return E_NOINTERFACE;
    }
    ComPtr<U::ICoreWindow> window;
    ComPtr<X::IWindow> xamlWindow;
    ComPtr<X::IDispatcherTimer> timer;
    ComPtr<ISwapChainPanelNative> panel;
    bool tracking = false;
    UINT32 finger = 0;
    float downX = 0, downY = 0;
    ComPtr<C::ICoreApplication> app;
    ComPtr<S::IStorageFolder> local;
    ComPtr<B::IHardwareButtonsStatics> buttons;
    Output ui;
    Network network;
    DeviceState device;
    ULONGLONG startedAt = 0;
    unsigned elapsed = 0;
    bool sampled = false, showingStartup = false;
    Session* session = new Session{};
    wstring dataDir, installDir, message;
    size_t selected = 0;
    UINT32 errorPage = 0, errorPages = 1;
    enum State { Ready, Copying, Importing, Scanning, Deleting, Checking, Inspecting, Starting, Playing, Finished } state = Ready;
    bool closed = false, visible = true, initialized = false, canRun = false, suspended = false;
    bool active() const { return state == Playing || state == Starting; }

    bool barHidden = false, edgeToEdge = false;
    float windowHeight = 0;
    int topPixels = 0, lastKeyboard = -1, lastRotation = -1;
    ULONGLONG measureAgain = 0;

    void measureBars() {
        F::Rect bounds{}, barRect{};
        if (FAILED(window->get_Bounds(&bounds)) || bounds.Height <= 0) return;
        windowHeight = bounds.Height;
        topPixels = 0;
        if (!barHidden && edgeToEdge) {
            ComPtr<VM::IStatusBarStatics> factory;
            ComPtr<VM::IStatusBar> bar;
            if (SUCCEEDED(RoGetActivationFactory(HS(L"Windows.UI.ViewManagement.StatusBar"), IID_PPV_ARGS(&factory))) &&
                SUCCEEDED(factory->GetForCurrentView(&bar)) && bar &&
                SUCCEEDED(bar->get_OccludedRect(&barRect)) && barRect.Height < bounds.Height / 3)
                topPixels = coveredPixels(barRect.Height, bounds.Height, ui.heightPx);
            if (!topPixels) {
                ComPtr<VM::IApplicationViewStatics2> views;
                ComPtr<VM::IApplicationView> current;
                ComPtr<VM::IApplicationView2> view;
                F::Rect rect{};
                if (SUCCEEDED(RoGetActivationFactory(HS(L"Windows.UI.ViewManagement.ApplicationView"), IID_PPV_ARGS(&views))) &&
                    SUCCEEDED(views->GetForCurrentView(&current)) && SUCCEEDED(current.As(&view)) &&
                    SUCCEEDED(view->get_VisibleBounds(&rect)))
                    topPixels = coveredPixels(rect.Y - bounds.Y, bounds.Height, ui.heightPx);
            }
        }
        lastRotation = -1;
    }
    void publishInsets() {
        auto& keyboard = session->keyboard;
        int px = coveredPixels(keyboard.native.covered, windowHeight, ui.heightPx);
        if (lastRotation == session->rotation && lastKeyboard == px) return;
        lastRotation = session->rotation;
        lastKeyboard = px;
        auto in = inputInsets(lastRotation, topPixels, px);
        megler_set_insets(in.left, in.top, in.right, 0);
        if (!keyboard.custom()) megler_keyboard_height(in.keyboard);
    }
    void statusBar(bool hide) {
        if (barHidden == hide) return;
        namespace VM = W::UI::ViewManagement;
        ComPtr<VM::IStatusBarStatics> factory;
        ComPtr<VM::IStatusBar> bar;
        ComPtr<F::IAsyncAction> action;
        if (SUCCEEDED(RoGetActivationFactory(HS(L"Windows.UI.ViewManagement.StatusBar"), IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->GetForCurrentView(&bar)) && bar) {
            if (hide) bar->HideAsync(&action);
            else bar->ShowAsync(&action);
        }
        barHidden = hide;
        measureBars();
        measureAgain = GetTickCount64() + 350; // ShowAsync may still be animating.
    }
    void updateDisplay() {
        int turn = requestedTurn(InterlockedCompareExchange(&session->orientation,0,0), session->rotation);
        int bars = InterlockedCompareExchange(&session->bars,0,0);
        statusBar(turn || (bars & (MEGLER_BAR_STATUS | MEGLER_BAR_NAVIGATION)));
        if (turn == session->rotation || !presenter.park()) return;
        cancelTouches();
        session->rotation = turn;
        session->width = turn & 1 ? ui.heightPx : ui.widthPx;
        session->height = turn & 1 ? ui.widthPx : ui.heightPx;
        Output::turnTo(turn);
        megler_set_surface(session->width, session->height, session->store.density, turn);
        ui.dirty = true;
    }
    HRESULT setup() {
        ComPtr<S::IApplicationDataStatics> store;
        ComPtr<S::IApplicationData> data;
        CHECK(RoGetActivationFactory(HS(L"Windows.Storage.ApplicationData"), IID_PPV_ARGS(&store)));
        CHECK(store->get_Current(&data));
        CHECK(data->get_LocalFolder(&local));
        CHECK(path(local.Get(), dataDir));
        ComPtr<A::IPackageStatics> packages;
        ComPtr<A::IPackage> package;
        ComPtr<S::IStorageFolder> root;
        CHECK(RoGetActivationFactory(HS(L"Windows.ApplicationModel.Package"), IID_PPV_ARGS(&packages)));
        CHECK(packages->get_Current(&package));
        CHECK(package->get_InstalledLocation(&root));
        CHECK(path(root.Get(), installDir));
        RoGetActivationFactory(HS(L"Windows.System.MemoryManager"), IID_PPV_ARGS(&memory));
        loadSettings(data.Get());
        megler::app::platform::dataDir = dataDir;
        megler::app::shellLog::sink = [](const char* line) { logLine(1,line,nullptr); };
        auto dataPath = utf8(dataDir), packagePath = utf8(installDir);
        megler_config cfg{};
        cfg.data_dir = dataPath.c_str();
        cfg.package_dir = packagePath.c_str();
        cfg.log = logLine;
        cfg.memory_limit = memory ? limit : nullptr;
        cfg.memory_usage = memory ? usage : nullptr;
        canRun = megler_init(&cfg);
        if (canRun) { ui.readTheme(); network.start(); }
        initialized = true;
        session->store.root=dataDir;
        ComPtr<W::System::UserProfile::IGlobalizationPreferencesStatics> prefs;
        ComPtr<F::Collections::IVectorView<HSTRING>> languages;
        UINT32 count=0;
        if(SUCCEEDED(RoGetActivationFactory(HS(L"Windows.System.UserProfile.GlobalizationPreferences"),IID_PPV_ARGS(&prefs))) &&
           SUCCEEDED(prefs->get_Languages(&languages))&&languages&&SUCCEEDED(languages->get_Size(&count))){
            for(UINT32 i=0;i<count&&i<15;i++){
                HString tag;
                if(SUCCEEDED(languages->GetAt(i,tag.GetAddressOf()))&&tag.Get())
                    session->store.languages+=","+utf8(tag.GetRawBuffer(nullptr));
            }
        }
        catalog.startupRoot = dataDir;
        refresh(L"");
        return S_OK;
    }
#include "Settings.inl"
#include "Launcher.inl"
#include "SessionUI.inl"
    void start(State next, LPTHREAD_START_ROUTINE fn) {
        state = next;
        page = Page::Library;
        ui.dirty = true;
        message.clear();
        session->worker = CreateThread(nullptr, 0, fn, next == Scanning ? (void*)&catalog : next==Deleting ? (void*)&session->deletion : (void*)session, 0, nullptr);
        if (!session->worker) {
            state = Ready;
            message = L"Could not start a worker thread.";
        }
    }
#include "Import.inl"
#include "NativeLauncher.inl"
    HRESULT activation(A::Activation::IActivatedEventArgs* args) {
        CHECK(xamlWindow->Activate());
        visible = true;
        ui.dirty = true;
        ComPtr<A::Activation::IFileOpenPickerContinuationEventArgs> picked;
        args->QueryInterface(IID_PPV_ARGS(&picked));
        UINT32 request = 0;
        bool tagged = picked && GuestPicker::tagged(args,request);
        if (picked && session->guestPicker.current() == GuestPicker::Waiting) {
            auto& guest = session->guestPicker;
            HRESULT hr = tagged && request == guest.id ? guest.selected(picked.Get()) : E_UNEXPECTED;
            if (FAILED(hr)) guest.failed(hr);
            if (state == Playing) {
                megler_set_paused(suspended);
                megler_set_focused(!suspended);
            }
            return S_OK;
        }
        if (tagged) {
            message = L"Windows closed the Android session. Reopen the app to pick again.";
            return S_OK;
        }
        ComPtr<A::Activation::ILaunchActivatedEventArgs> launched;
        if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&launched)))) {
            HString id;
            CHECK(launched->get_TileId(id.GetAddressOf()));
            wstring key = id.Get() ? id.GetRawBuffer(nullptr) : L"";
            if(tileKey(key)){
                if (active() || state == Finished) {
                    if (state == Finished || key != session->tile) {
                        if (state == Playing) cancelTouches();
                        showSessionMessage();
                    }
                    return S_OK;
                }
                pendingTile = key;
                openTile();
            }
            return S_OK;
        }
        if(tileOp||(state!=Ready&&state!=Scanning))return S_OK;
        ComPtr<A::Activation::IFileActivatedEventArgs> opened;
        if(!picked&&FAILED(args->QueryInterface(IID_PPV_ARGS(&opened))))return S_OK;
        if(FAILED(queueImport(picked.Get(),opened.Get()))){
            message=L"Select up to "+std::to_wstring(1+MG_APK_MAX_SPLITS)+L" Android APK or bundle files.";
            noticeUntil=0;ui.dirty=true;
        }
        return S_OK;
    }
    void tick() {
        if (active() && session->report.recordAudio) session->mic.update();
        if (networkDirty) network.update();
        if (active() && device.battery && GetTickCount64() >= device.nextSample) device.sample();
        if(state==Importing){updatePrompt();return;}
        if(active()){
            updatePrompt();
        }
        if (active() && !ui.frames&&!watchdog.seen) {
            unsigned seconds = unsigned((GetTickCount64()-startedAt)/1000);
            if (seconds != elapsed) { elapsed = seconds; ui.dirty = true; }
            if (!sampled && state == Playing && elapsed >= 15 && megler_running()) {
                sampled = true;
                logLine(1,"No first frame after 15 seconds. Collecting thread stacks.",nullptr);
                megler_say_stacks();
            }
        }
        if (state == Ready && !details && noticeUntil && GetTickCount64() >= noticeUntil) {
            noticeUntil = 0;
            message.clear();
            ui.dirty = true;
        }
        if (tileOp) {
            pollTile();
            if (!tileOp) openTile();
            return;
        }
        if (session->worker) {
            if (WaitForSingleObjectEx(session->worker, 0, FALSE) != WAIT_OBJECT_0) {
                if (state == Copying && copyRunning) {
                    unsigned mib = session->importCopy.mib.load();
                    if (mib != copiedMiB) { copiedMiB = mib; ui.dirty = true; }
                }
                return;
            }
            CloseHandle(session->worker);
            session->worker = nullptr;
            if(state==Deleting){
                auto& d=session->deletion;
                if(d.removed)catalog.items.erase(catalog.items.begin()+d.index);
                state=Ready;details=confirming=false;
                message=d.result;noticeUntil=GetTickCount64()+5500;
                invalidateLibrary();ui.dirty=true;
                openTile();return;
            }
            if (state == Scanning) {
                state = Ready;
                for (size_t i=3; i<catalog.items.size(); ++i)
                    if (catalog.items[i].path == imported) {
                        scrollTo = i;
                        message = L"Added " + catalog.items[i].title;
                    }
                imported.clear();
                ui.dirty = true;
                openTile();
                return;
            }
            if (state == Checking) {
                state = Ready;
                confirming = validPackage(session->report.package);
                if (!confirming) message = L"Could not identify this app.";
                else if (megler_clear_data_asked(utf8(session->report.package).c_str())) {
                    confirming = false;
                    message = L"Data is already set to clear on next launch.";
                }
                ui.dirty = true;
                return;
            }
            if (state == Inspecting) {
                state = Ready;
                if (!canRun || !session->report.runnable) {
                    message = canRun ? session->report.error : L"Guest code is unavailable on this phone.";
                    ui.dirty = true;
                    return;
                }
                if (!pendingTile.empty()){openTile();return;}
                HRESULT hr = attachPlayer();
                if (FAILED(hr)) {
                    nativeError("attach player", hr);
                    message = L"Could not prepare the display. Try standard resolution.";
                    ui.dirty = true;
                    return;
                }
                session->width = ui.widthPx;
                session->height = ui.heightPx;
                measureBars();
                publishInsets();
                startedAt = GetTickCount64();
                watchdog.reset(startedAt);
                device.start();
                session->gallery.tempRoot = dataDir;
                session->mic.foreground(visible && !suspended);
                start(Starting, Session::launch);
                // The guest owns its APK path and report. There is no return to
                // the library in this process once launching has succeeded.
                if (state == Starting) {
                    releaseLauncher();
                    std::vector<Entry>().swap(catalog.items);
                } else {
                    detachPlayer();
                }
                return;
            }
            if (state == Starting) {
                state = Playing;
                if (InterlockedCompareExchange(&session->ended, 0, 0)) return;
                megler_set_paused(!visible || suspended);
                megler_set_focused(visible && !suspended);
            }
            ui.dirty = true;
        }
        if(state==Copying){
            HRESULT hr = advanceImport();
            if (FAILED(hr)) {
                message = copyError(hr);
                clearImport();
                eraseTree(dataDir+L"\\~import");
                state=Ready;
                noticeUntil=0;ui.dirty=true;
            }
            return;
        }
        if (state == Playing && InterlockedCompareExchange(&session->ended, 0, 0)) {
            session->mic.foreground(false);
            session->keyboard.close(ui, false);
            micNotice = 0;
            state = Finished;
            statusBar(false);
            closeStartup();
            message = wide(session->endText);
            const wstring separator = L" | caused by ";
            auto cause = message.rfind(separator);
            if (cause != wstring::npos)
                message = message.substr(cause + separator.size()) + L"\n\n" + message.substr(0, cause);
            char tls[sizeof(lastTLS)];
            AcquireSRWLockShared(&logLock);
            memcpy(tls,lastTLS,sizeof(tls));
            ReleaseSRWLockShared(&logLock);
            if (*tls) message += L"\n\nLast TLS rejection\n" + wide(tls);
            if (!message.empty()) message += L"\n\n";
            message += L"Reopen Megler to start another app.";
            ui.dirty = true;
        }
        if (state == Playing) {
            if(!modal())updateDisplay();
            auto& guest = session->guestPicker;
            if (guest.current() == GuestPicker::Requested) {
                cancelTouches();
                session->keyboard.close(ui,true);
            }
            HRESULT hr = guest.poll();
            if (FAILED(hr)) guest.failed(hr);
            if(modal())return;
            session->keyboard.update(ui);
            if (measureAgain && GetTickCount64() >= measureAgain) {
                measureAgain = 0;
                measureBars();
            }
            publishInsets();
        }
    }
    void closeStartup() {
        tracking = false;
        showingStartup = false;
        errorPage = 0;
        errorPages = 1;
        ui.dirty = true;
    }
    void showStartup() {
        // Freeze the text while the user pages through it. Reopen to refresh.
        char stage[sizeof(launchStage)], method[sizeof(launchMethod)], stack[sizeof(launchStack)];
        AcquireSRWLockShared(&logLock);
        memcpy(stage,launchStage,sizeof(stage));
        memcpy(method,launchMethod,sizeof(method));
        memcpy(stack,launchStack,sizeof(stack));
        ReleaseSRWLockShared(&logLock);
        message = session->report.title + (session->safeStart ? L" (safe start)" : L"") +
                  L"  " + std::to_wstring(elapsed) + L" s\n" + wide(stage) + L"\n\n" + wide(method);
        if (stack[0]) message += L"\n\nMain thread at startup" + wide(stack);
        else message += L"\n\nNo stack available yet. Go back and reopen to refresh.";
        if (!session->safeStart) message += L"\n\nIf startup stays here, reopen Megler and choose … then safe start. This keeps app data.";
        showingStartup = true;
        errorPage = 0;
        ui.dirty = true;
    }
    void showExit() {
        // Page by measured lines rather than guessing how many characters fit.
        const float top = 122, bottom = ui.height - 88;
        ui.label(showingStartup ? L"startup" : L"app closed",15,40,42,ui.ink(),324);
        ui.label(session->report.title,18,96,15,ui.highlight(),222);
        ComPtr<IDWriteTextFormat> format;
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(ui.fonts->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 16, L"en-US", &format)) &&
            SUCCEEDED(format->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, 21, 16)) &&
            SUCCEEDED(ui.fonts->CreateTextLayout(message.data(), UINT32(message.size()), format.Get(),
                                               320, 65536, &layout))) {
            DWRITE_TEXT_METRICS metrics{};
            layout->GetMetrics(&metrics);
            UINT32 lines = std::max(1u, UINT32((bottom - top) / 21));
            errorPages = std::max(1u, (metrics.lineCount + lines - 1) / lines);
            errorPage %= errorPages;
            ui.target->PushAxisAlignedClip(D2D1::RectF(20, top, 340, top + 21 * lines), D2D1_ANTIALIAS_MODE_ALIASED);
            ui.brush->SetColor(D2D1::ColorF(ui.ink()));
            ui.target->DrawTextLayout(D2D1::Point2F(20, top - 21.0f * lines * errorPage), layout.Get(), ui.brush.Get());
            ui.target->PopAxisAlignedClip();
        } else ui.label(message, 20, top, 17, ui.ink(), 320, (bottom - top) / 17);
        if (errorPages > 1) {
            ui.label(std::to_wstring(errorPage+1)+L" of "+std::to_wstring(errorPages),255,96,15,ui.muted(),90);
            command(L"previous",18,ui.height-77,108);
            command(L"next",134,ui.height-77,94);
        }
        command(showingStartup ? L"back" : L"close",errorPages>1?236:18,ui.height-77,errorPages>1?106:324);
    }
    void reportInput(int phase, UINT32 id, float x, float y) {
        if (!phase) {
            if (!tracking) { tracking=true; finger=id; downX=x; downY=y; }
            return;
        }
        if (!tracking || id!=finger || phase<2) return;
        tracking=false;
        if (phase!=2) return;
        float dx=x-downX, dy=y-downY;
        bool report = showingStartup || state==Finished;
        int step=0;
        if (report && errorPages>1 && fabsf(dx)>52 && fabsf(dx)>fabsf(dy))
            step=dx<0 ? 1 : -1;
        else if (fabsf(dx)<12 && fabsf(dy)<12 && x>=18 && x<342 && y>=ui.height-77 && y<ui.height-29) {
            if (!report) { showStartup(); return; }
            if (errorPages==1 || x>=236) {
                if (showingStartup) closeStartup();
                else closed=true;
                return;
            }
            if (x<126) step=-1;
            else if (x>=134 && x<228) step=1;
        }
        if (step) {
            errorPage = step>0 ? (errorPage+1)%errorPages : (errorPage+errorPages-1)%errorPages;
            ui.dirty=true;
        }
    }
    // Only the view thread releases the CoreWindow chain. The producer
    // detaches its target under the frame lock inside Output::create.
    ULONGLONG rebuildAt = 0;
    unsigned rebuildFailures = 0;
    void rebuildDisplay(HRESULT failure) {
        if (FAILED(failure) && ui.deviceLock)
            megler::app::GfxHost::shared().deviceFailed("phone present", failure, ui.device.Get());
        // A flip could finish between the tick's counter read and park().
        // Do not paint a new, empty chain using the retired frame count.
        presenter.drain();
        presenter.stats = {};
        HRESULT hr = ui.create(window.Get(), panel.Get(), session->safeStart, tripleBuffer());
        if (FAILED(hr)) {
            // The XAML compositor may still be releasing the retired chain.
            logLine(MEGLER_LOG_WARN, "phone: retrying display creation", nullptr);
            if (++rebuildFailures >= 5) closed = true;
            rebuildAt = GetTickCount64() + 50 * rebuildFailures;
            return;
        }
        rebuildAt = rebuildFailures = 0;
        mg_wp81_redraw();
        logLine(MEGLER_LOG_INFO, ui.deviceLock ? "phone: restored shared display" :
                                               "phone: restored separate display", nullptr);
    }
    HRESULT presentGame(bool retry) {
        using Path = PresentLog::Path;
        return presenter.stats.present(ui, retry ? Path::Retry :
            session->keyboard.custom() ? Path::Keyboard : Path::Game);
    }
    void paint() {
        if (state == Playing && ui.frames && !modal()) {
            if (session->safeStart) ui.nonblocking = false;
            ui.uploadFrame();
            if (session->keyboard.custom()) {
                ui.target->BeginDraw();
                // The keyboard's coordinate system is the same as hit testing below.
                float ratio = ui.height / 360;
                D2D1::Matrix3x2F m = D2D1::Matrix3x2F::Identity();
                switch (session->rotation) {
                    case 1: m = {0, ratio, -1, 0, 360, 0}; break;
                    case 2: m = {-1, 0, 0, -1, 360, ui.height}; break;
                    case 3: m = {0, -ratio, 1, 0, 0, ui.height}; break;
                }
                ui.target->SetTransform(m);
                session->keyboard.draw(ui, session->rotation & 1 ? 360 : ui.height);
                ui.target->SetTransform(D2D1::Matrix3x2F::Identity());
            }
            HRESULT hr = presentGame(false);
            if (FAILED(hr)) rebuildDisplay(hr);
            return;
        }
        ui.target->BeginDraw();
        ui.target->Clear(D2D1::ColorF(ui.paper()));
        {
            ui.label(L"MEGLER",18,24,15,ui.ink());
            ui.label(L"0.2.0.26",253,24,14,ui.muted(),90);
            if(modal())drawPrompt();
            else if(active()&&watchdog.seen&&!ui.frames)ui.label(L"Waiting for the app…",18,140,24,ui.ink());
            else if (state == Finished || showingStartup) {
                showExit();
            } else if (active()) {
                char stage[sizeof(launchStage)], method[sizeof(launchMethod)];
                AcquireSRWLockShared(&logLock);
                memcpy(stage,launchStage,sizeof(stage));
                memcpy(method,launchMethod,sizeof(method));
                ReleaseSRWLockShared(&logLock);
                ui.label(session->report.title,15,42,38,ui.ink(),324);
                ui.label(stage[0] ? wide(stage) : L"Starting app…",18,118,19,ui.ink(),324,4);
                ui.label(std::to_wstring(elapsed) + (session->safeStart ? L" s   Safe start" : L" s"),18,210,17,ui.highlight(),230);
                if (network.access == MEGLER_NETWORK_NONE) ui.label(L"Offline",250,210,17,ui.muted(),90);
                if (elapsed >= 10 && method[0]) ui.label(wide(method),18,252,16,ui.muted(),324,12);
                if (sampled) command(L"startup details",18,ui.height-77,324);
            }
        }
        HRESULT hr = ui.present();
        if (FAILED(hr)) rebuildDisplay(hr);
    }
    struct Sample { UINT64 time; F::Point pt; };
    std::vector<Sample> history;
    struct Contact {
        bool active = false, keyboard = false;
        UINT32 id = 0;
        UINT64 stamp = 0;
        F::Point last{};
        int key = -1;
    } fingers[10];
    void cancelTouches() {
        for (int i = 0; i < 10; ++i) {
            auto& f = fingers[i];
            if (f.active && !f.keyboard) megler_touch(3, i, 0, 0);
            f.active = false;
        }
        session->keyboard.pressed = -1;
    }
    void input(U::IPointerEventArgs* args, int phase, UINT32 id, UINT64 stamp, F::Point pos, F::Rect bounds) {
        auto& kb = session->keyboard;
        int i = 0;
        while (i < 10 && (!fingers[i].active || fingers[i].id != id)) ++i;
        float x = pos.X / bounds.Width, y = pos.Y / bounds.Height;
        guestPoint(session->rotation, x, y);
        float keyboardBottom = session->rotation & 1 ? 360 : ui.height;
        x *= 360;
        y *= keyboardBottom;
        if (phase == 0) {
            if (i != 10) return;
            for (i = 0; i < 10 && fingers[i].active; ++i) {}
            if (i == 10) return;
            bool onKeys = kb.custom() && y >= keyboardBottom - Keyboard::height;
            fingers[i] = {true, onKeys, id, stamp, pos, onKeys ? kb.hit(x, y) : -1};
            if (onKeys) { kb.pressed = fingers[i].key; ui.dirty = true; }
        }
        if (i == 10) return; // hover or capture lost after release
        auto& f = fingers[i];
        if (f.keyboard) {
            if (phase >= 2) {
                int key = f.key;
                f.active = false;
                kb.pressed = -1;
                if (phase == 2 && kb.custom() && key == kb.hit(x, y)) kb.type(ui, key);
                ui.dirty = true;
            }
            return;
        }
        auto send = [&](int action, F::Point pt) {
            if (action == 1 && f.last.X == pt.X && f.last.Y == pt.Y) return;
            float u = pt.X / bounds.Width, v = pt.Y / bounds.Height;
            guestPoint(session->rotation, u, v);
            megler_touch(action, i, u * session->width, v * session->height);
            f.last = pt;
        };
        if (phase == 1 || phase == 2) {
            // Windows may batch an entire swipe between two display refreshes.
            ComPtr<F::Collections::IVector<W::UI::Input::PointerPoint*>> points;
            UINT32 n = 0;
            if (SUCCEEDED(args->GetIntermediatePoints(&points)) && points && SUCCEEDED(points->get_Size(&n)) && n > 1) {
                history.clear();
                history.reserve(n);
                for (UINT32 j = 0; j < n; ++j) {
                    ComPtr<W::UI::Input::IPointerPoint> q;
                    UINT32 other; Sample s;
                    if (SUCCEEDED(points->GetAt(j, &q)) && q && SUCCEEDED(q->get_PointerId(&other)) && other == id &&
                        SUCCEEDED(q->get_Timestamp(&s.time)) && s.time > f.stamp && s.time < stamp &&
                        SUCCEEDED(q->get_Position(&s.pt))) history.push_back(s);
                }
                std::sort(history.begin(), history.end(), [](const Sample& a, const Sample& b) { return a.time < b.time; });
                for (auto& s : history) send(1, s.pt);
            }
            if (stamp > f.stamp) f.stamp = stamp;
            send(1, pos);
        }
        if (phase != 1) send(phase, pos);
        if (phase >= 2) f.active = false;
    }
    HRESULT pointer(U::IPointerEventArgs* args, int phase) {
        if (!panel) return S_OK;
        ComPtr<W::UI::Input::IPointerPoint> p;
        CHECK(args->get_CurrentPoint(&p));
        F::Point pos{};
        F::Rect bounds{};
        UINT32 id = 0;
        CHECK(p->get_Position(&pos));
        CHECK(p->get_PointerId(&id));
        CHECK(window->get_Bounds(&bounds));
        if (bounds.Width <= 0 || bounds.Height <= 0) return S_OK;
        float x = pos.X * 360 / bounds.Width, y = pos.Y * ui.height / bounds.Height;
        if(modal())promptInput(phase,id,x,y);
        else if (state == Finished || (state==Playing && !ui.frames && sampled)) {
            reportInput(phase,id,x,y);
        } else if (state == Playing && ui.frames && megler_running()) {
            UINT64 stamp = 0;
            p->get_Timestamp(&stamp);
            if(phase==0&&!session->keyboard.visible)watchdog.input(GetTickCount64(),mg_wp81_input_polls());
            input(args, phase, id, stamp, pos, bounds);
        }
        return S_OK;
    }
    HRESULT listen() {
        EventRegistrationToken t{};
        using Pointer = F::ITypedEventHandler<U::CoreWindow*, U::PointerEventArgs*>;
        auto handler = [this](int phase) {
            return Callback<Pointer>([this, phase](U::ICoreWindow*, U::IPointerEventArgs* e) { return pointer(e, phase); });
        };
        CHECK(window->add_PointerPressed(handler(0).Get(), &t));
        CHECK(window->add_PointerMoved(handler(1).Get(), &t));
        CHECK(window->add_PointerReleased(handler(2).Get(), &t));
        CHECK(window->add_PointerCaptureLost(handler(3).Get(), &t));
        CHECK(window->add_VisibilityChanged(Callback<F::ITypedEventHandler<U::CoreWindow*, U::VisibilityChangedEventArgs*>>(
            [this](U::ICoreWindow*, U::IVisibilityChangedEventArgs* e) -> HRESULT {
                boolean shown = false;
                e->get_Visible(&shown);
                visible = shown;
                session->mic.foreground(shown && !suspended);
                schedule(shown ? 1 : 0);
                watchdog.reset(GetTickCount64());
                if (shown && canRun) ui.readTheme();
                if (shown && panel) measureBars();
                if (!shown) {
                    session->keyboard.close(ui, true);
                    tracking = false;
                    presenter.park();
                    resetTiming = true;
                }
                if (!shown && state == Playing) cancelTouches();
                ui.dirty = true;
                if (state == Playing) {
                    megler_set_paused(!visible || suspended);
                    megler_set_focused(visible && !suspended);
                }
                return S_OK;
            }).Get(), &t));
        CHECK(window->add_Closed(Callback<F::ITypedEventHandler<U::CoreWindow*, U::CoreWindowEventArgs*>>(
            [this](U::ICoreWindow*, U::ICoreWindowEventArgs*) -> HRESULT { closed = true; shutdown(); return S_OK; }).Get(), &t));
        CHECK(RoGetActivationFactory(HS(L"Windows.Phone.UI.Input.HardwareButtons"), IID_PPV_ARGS(&buttons)));
        CHECK(buttons->add_BackPressed(Callback<F::IEventHandler<B::BackPressedEventArgs*>>(
            [this](IInspectable*, B::IBackPressedEventArgs* e) -> HRESULT {
                schedule(1);
                if (tileOp||state==Deleting) return e->put_Handled(true);
                if(modal()){promptAction(!micNotice && watchdog.alert);return e->put_Handled(true);}
                if (showingStartup) {
                    closeStartup();
                    return e->put_Handled(true);
                }
                if (state == Ready && page != Page::Library) {
                    leaveSettings();
                    return e->put_Handled(true);
                }
                if (state == Ready && details) {
                    if (confirming) confirming = false;
                    else details = false;
                    message.clear();
                    ui.dirty = true;
                    return e->put_Handled(true);
                }
                if (state == Finished && errorPage) {
                    --errorPage;
                    ui.dirty = true;
                    return e->put_Handled(true);
                }
                if (state == Playing && session->keyboard.visible) {
                    session->keyboard.close(ui, true);
                    return e->put_Handled(true);
                }
                if (state == Playing && megler_back(80, 300) != MEGLER_BACK_LEAVE) return e->put_Handled(true);
                closed = true;
                return e->put_Handled(true);
            }).Get(), &t));
        return S_OK;
    }
    HRESULT listenApp() {
        EventRegistrationToken t{};
        CHECK(RoGetActivationFactory(HS(L"Windows.ApplicationModel.Core.CoreApplication"), IID_PPV_ARGS(&app)));
        CHECK(app->add_Suspending(Callback<F::IEventHandler<A::SuspendingEventArgs*>>(
            [this](IInspectable*, A::ISuspendingEventArgs*) -> HRESULT {
                suspended = true;
                session->keyboard.close(ui, true);
                session->mic.foreground(false);
                presenter.park();
                resetTiming = true;
                schedule(0);
                if (state == Playing) {
                    cancelTouches();
                    megler_set_paused(true);
                    megler_set_focused(false);
                    megler_settle_databases(250);
                    megler_settle_files();
                }
                if (logFile != INVALID_HANDLE_VALUE) FlushFileBuffers(logFile);
                trimPending = !presenter.park();
                if (!trimPending) ui.trim();
                return S_OK;
            }).Get(), &t));
        return app->add_Resuming(Callback<F::IEventHandler<IInspectable*>>(
            [this](IInspectable*, IInspectable*) -> HRESULT {
                suspended = false;
                session->mic.foreground(visible);
                if (panel) measureBars();
                schedule(1);
                watchdog.reset(GetTickCount64());
                if (canRun) ui.readTheme();
                if (active()) device.sample();
                InterlockedExchange(&networkDirty,1);
                ui.dirty = true;
                if (state == Playing) {
                    megler_resume_databases();
                    megler_set_paused(!visible);
                    megler_set_focused(visible);
                }
                return S_OK;
            }).Get(), &t);
    }
#include "XamlHost.inl"
};

int run() {
    ComPtr<X::IApplicationStatics> application;
    CHECK(RoGetActivationFactory(HS(L"Windows.UI.Xaml.Application"), IID_PPV_ARGS(&application)));
    ComPtr<View> view;
    return application->Start(Callback<X::IApplicationInitializationCallback>(
        [&view](X::IApplicationInitializationCallbackParams*) -> HRESULT {
            view = Make<View>();
            return view ? view->initialize() : E_OUTOFMEMORY;
        }).Get());
}
}
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(hr)) return hr;
    int result = phone::run();
    RoUninitialize();
    return result;
}
