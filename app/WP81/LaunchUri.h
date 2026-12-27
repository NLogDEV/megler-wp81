#pragma once
// Call only on the foreground view thread. Both ends use fixed URIs. No
// external parameters or file names are accepted from protocol activations.
using UriLaunch = Microsoft::WRL::ComPtr<ABI::Windows::Foundation::IAsyncOperation<bool>>;
static HRESULT launchUri(const wchar_t* text,UriLaunch& op) {
    Microsoft::WRL::ComPtr<ABI::Windows::Foundation::IUriRuntimeClassFactory> uris;
    Microsoft::WRL::ComPtr<ABI::Windows::Foundation::IUriRuntimeClass> uri;
    Microsoft::WRL::ComPtr<ABI::Windows::System::ILauncherStatics> launcher;
    CHECK(RoGetActivationFactory(HS(L"Windows.Foundation.Uri"),IID_PPV_ARGS(&uris)));
    CHECK(uris->CreateUri(Microsoft::WRL::Wrappers::HStringReference(text).Get(),&uri));
    CHECK(RoGetActivationFactory(HS(L"Windows.System.Launcher"),IID_PPV_ARGS(&launcher)));
    return launcher->LaunchUriAsync(uri.Get(),&op);
}
