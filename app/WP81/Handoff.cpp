// Windows Phone 8.1 has no CoreApplication.RequestRestartAsync. This
// independent app returns control after the old runtime process exits.
#include <windows.h>
#include <windows.applicationmodel.core.h>
#include <windows.applicationmodel.activation.h>
#include <windows.system.h>
#include <windows.ui.core.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
using namespace Microsoft::WRL;
namespace F=ABI::Windows::Foundation;
namespace U=ABI::Windows::UI::Core;
namespace A=ABI::Windows::ApplicationModel;
namespace C=A::Core;
#define CHECK(x) do{HRESULT hr_=(x);if(FAILED(hr_))return hr_;}while(0)
#define HS(x) Wrappers::HStringReference(x).Get()
#include "LaunchUri.h"
class ReturnView final: public RuntimeClass<RuntimeClassFlags<WinRt|InhibitRoOriginateError>,C::IFrameworkView>{
    InspectableClass(L"Megler.Handoff.View",BaseTrust)
    ComPtr<U::ICoreWindow> window;
    bool activated=false;
public:
    HRESULT STDMETHODCALLTYPE Initialize(C::ICoreApplicationView* view)override{
        EventRegistrationToken token{};
        return view->add_Activated(Callback<F::ITypedEventHandler<C::CoreApplicationView*,A::Activation::IActivatedEventArgs*>>(
            [this](C::ICoreApplicationView*,A::Activation::IActivatedEventArgs*)->HRESULT{
                activated=true;return window->Activate();
            }).Get(),&token);
    }
    HRESULT STDMETHODCALLTYPE SetWindow(U::ICoreWindow* w)override{window=w;return S_OK;}
    HRESULT STDMETHODCALLTYPE Load(HSTRING)override{return S_OK;}
    HRESULT STDMETHODCALLTYPE Run()override{
        ComPtr<U::ICoreDispatcher> d;
        CHECK(window->get_Dispatcher(&d));
        while(!activated)CHECK(d->ProcessEvents(U::CoreProcessEventsOption_ProcessOneAndAllPending));
        auto until=GetTickCount64()+950;
        while(GetTickCount64()<until){
            CHECK(d->ProcessEvents(U::CoreProcessEventsOption_ProcessAllIfPresent));Sleep(20);
        }
        UriLaunch op;
        CHECK(launchUri(L"megler81return:resume",op));
        ComPtr<IAsyncInfo> info;
        CHECK(op.As(&info));
        until=GetTickCount64()+4000;
        AsyncStatus status=Started;
        while(GetTickCount64()<until&&SUCCEEDED(info->get_Status(&status))&&status==Started){
            CHECK(d->ProcessEvents(U::CoreProcessEventsOption_ProcessAllIfPresent));Sleep(20);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Uninitialize()override{return S_OK;}
};
class ReturnSource final:public RuntimeClass<RuntimeClassFlags<WinRt|InhibitRoOriginateError>,C::IFrameworkViewSource>{
    InspectableClass(L"Megler.Handoff.App",BaseTrust)
public:
    HRESULT STDMETHODCALLTYPE CreateView(C::IFrameworkView** view)override{return Make<ReturnView>().CopyTo(view);}
};
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int){
    CHECK(RoInitialize(RO_INIT_MULTITHREADED));
    ComPtr<C::ICoreApplication> app;
    CHECK(RoGetActivationFactory(HS(L"Windows.ApplicationModel.Core.CoreApplication"),IID_PPV_ARGS(&app)));
    return app->Run(Make<ReturnSource>().Get());
}
