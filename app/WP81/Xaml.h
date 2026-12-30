#pragma once

#include <windows.ui.xaml.h>
#include <windows.ui.xaml.markup.h>
#include <windows.ui.xaml.controls.h>
#include <windows.ui.xaml.controls.primitives.h>
#include <windows.ui.xaml.media.imaging.h>
#include <windows.ui.xaml.media.dxinterop.h>
#include "LauncherMarkup.h"

// WP8.1 has the native XAML reader and controls. Only trusted, built-in
// markup reaches Load. APK labels and file names always go through put_Text.
namespace phone {
namespace X = W::UI::Xaml;
namespace XC = X::Controls;
namespace XP = XC::Primitives;
using ItemVector = F::Collections::IVector<IInspectable*>;

struct NativePage {
    ComPtr<X::IUIElement> root;
    ComPtr<X::IFrameworkElement> names;

    HRESULT bind(IUnknown* object) {
        CHECK(object->QueryInterface(IID_PPV_ARGS(&root)));
        return root.As(&names);
    }
    HRESULT load(const wchar_t* markup) {
        ComPtr<X::Markup::IXamlReaderStatics> reader;
        ComPtr<IInspectable> element;
        CHECK(RoGetActivationFactory(HS(L"Windows.UI.Xaml.Markup.XamlReader"), IID_PPV_ARGS(&reader)));
        CHECK(reader->Load(HStringReference(markup).Get(), &element));
        return bind(element.Get());
    }
    template<class T>
    HRESULT get(const wchar_t* name, ComPtr<T>& result) const {
        ComPtr<IInspectable> object;
        CHECK(names->FindName(HStringReference(name).Get(), &object));
        return object ? object.As(&result) : E_BOUNDS;
    }
    HRESULT show(const wchar_t* name, bool visible) const {
        ComPtr<X::IUIElement> item;
        CHECK(get(name, item));
        return item->put_Visibility(visible ? X::Visibility_Visible : X::Visibility_Collapsed);
    }
    HRESULT text(const wchar_t* name, const wstring& value) const {
        ComPtr<XC::ITextBlock> item;
        CHECK(get(name, item));
        return item->put_Text(HStringReference(value.c_str()).Get());
    }
    HRESULT caption(const wchar_t* name, const wstring& value) const {
        ComPtr<XC::IContentControl> control;
        ComPtr<F::IPropertyValueStatics> box;
        ComPtr<IInspectable> label;
        CHECK(get(name, control));
        CHECK(RoGetActivationFactory(HS(L"Windows.Foundation.PropertyValue"), IID_PPV_ARGS(&box)));
        CHECK(box->CreateString(HStringReference(value.c_str()).Get(), &label));
        return control->put_Content(label.Get());
    }
    HRESULT items(const wchar_t* name, ComPtr<ItemVector>& target) const {
        ComPtr<XC::IItemsControl> list;
        ComPtr<F::Collections::IObservableVector<IInspectable*>> collection;
        CHECK(get(name, list));
        CHECK(list->get_Items(&collection));
        return collection.As(&target);
    }
    template<class Fn>
    HRESULT click(const wchar_t* name, Fn fn) const {
        ComPtr<XP::IButtonBase> button;
        EventRegistrationToken t{};
        CHECK(get(name, button));
        return button->add_Click(Callback<X::IRoutedEventHandler>(
            [fn](IInspectable* sender, X::IRoutedEventArgs*) -> HRESULT {
                fn(sender);
                return S_OK;
            }).Get(), &t);
    }
};

inline HRESULT loadIcon(XC::IImage* image, const wstring& path) {
    namespace Imaging = X::Media::Imaging;
    ComPtr<F::IUriRuntimeClassFactory> factory;
    ComPtr<F::IUriRuntimeClass> uri;
    ComPtr<IInspectable> instance;
    ComPtr<Imaging::IBitmapImage> bitmap;
    ComPtr<X::Media::IImageSource> source;
    CHECK(RoGetActivationFactory(HS(L"Windows.Foundation.Uri"), IID_PPV_ARGS(&factory)));
    CHECK(factory->CreateUri(HStringReference(path.c_str()).Get(), &uri));
    CHECK(RoActivateInstance(HS(L"Windows.UI.Xaml.Media.Imaging.BitmapImage"), &instance));
    CHECK(instance.As(&bitmap));
    CHECK(instance.As(&source));
    bitmap->put_DecodePixelWidth(96);
    CHECK(bitmap->put_UriSource(uri.Get()));
    return image->put_Source(source.Get());
}
}
