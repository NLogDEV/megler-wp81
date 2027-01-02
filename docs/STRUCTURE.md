# Repository map

[Home](../README.md) · [Build and sign](BUILD.md) · [Phone guide](WP81.md)

Start in [App.cpp](../app/WP81/App.cpp) for the phone UI or [megler.h](../core/include/megler.h) for the callbacks between the UI and the Android runtime. The [ARM build script](../tools/build-wp81.py) lists the sources that ship on WP8.1.

## Where to make a change

| Area | Start here |
| --- | --- |
| Native launcher | [XAML pages](../app/WP81/xaml) define the controls. [NativeLauncher.inl](../app/WP81/NativeLauncher.inl) handles row recycling and actions. [XamlHost.inl](../app/WP81/XamlHost.inl) owns activation, dispatcher scheduling and the switch to the player. |
| Library and installs | [Library.h](../app/WP81/Library.h) scans on a worker. [Launcher.inl](../app/WP81/Launcher.inl) handles app and tile actions. [Import.inl](../app/WP81/Import.inl) handles the file picker. [ImportCopy.h](../app/WP81/ImportCopy.h) streams selections to private storage. [Store.h](../app/WP81/Store.h) stages and installs packages. |
| Keyboard and system bars | [NativeKeyboard.inl](../app/WP81/NativeKeyboard.inl) bridges XAML controls and InputPane events to Android. [PhoneText.h](../app/WP81/PhoneText.h) computes text replacements and screen insets. [Keyboard.h](../app/WP81/Keyboard.h) handles requests and the fallback keyboard. |
| Selection and clipboard | [PhoneSelection.java](../app/WP81/ui/PhoneSelection.java) extends Android selections. [ClipboardManager.java](../app/WP81/ui/ClipboardManager.java) holds the session clip. [Keyboard.h](../app/WP81/Keyboard.h) exports plain text on the UI thread with the WinRT text range copy command. |
| Phone pictures | [Gallery.inl](../app/WP81/Gallery.inl) uses Windows Storage to list albums, request thumbnails and open originals. [mg_host_common.c](../core/src/host/mg_host_common.c) routes Android directory queries to the active library. |
| Recording | [Microphone.inl](../app/WP81/Microphone.inl) tracks session consent and starts WinRT MediaCapture. [SessionUI.inl](../app/WP81/SessionUI.inl) draws the permission prompt. [PhonePcm.h](../app/WP81/PhonePcm.h) extracts PCM frames for the [shared audio ring](../core/src/ndk/mg_mic.c). |
| APKs, splits and bundles | [core/src/apk](../core/src/apk) reads manifests, resources, icons and archives. |
| Session and Start tiles | [PhoneSession.h](../app/WP81/PhoneSession.h) holds session rules. [SessionUI.inl](../app/WP81/SessionUI.inl) shows the manual close prompt when another app is already running. |
| Android startup | [mg_run.c](../core/src/run/mg_run.c) selects the driver. [mg_java.c](../core/src/drivers/mg_java.c) loads the phone overrides and starts Java apps. |
| Android views and text | [UI overlay](../app/WP81/ui/build.py) adjusts the pinned framework. [PhoneLayout.java](../app/WP81/ui/PhoneLayout.java) handles single-pointer moves and character bounds. [PhoneAttributes.java](../app/WP81/ui/PhoneAttributes.java) reuses temporary values for style lookups. [gl_touch.smali](../app/WP81/ui/gl_touch.smali) scales game input using buffer dimensions from [mg_java_gl.c](../core/src/drivers/mg_java_gl.c). |
| Android frame requests | [HardwareRenderer.java](../app/WP81/ui/HardwareRenderer.java) posts a RenderNode to a surface or an RGBA plane in the [image queue](../app/WP81/ui/reader.smali). Posting is synchronous. Lighting inputs are checked but shadows are unavailable. |
| SQLite | [The Java bridge](../core/src/drivers/mg_java_sqlite.c) keeps up to four [idle writes](../core/src/drivers/mg_wp81_sqlite.h) per connection. [The VFS](../core/src/sqlite/mg_sqlite.c) uses explicit file offsets. |
| Android message queue | [UI overlay](../app/WP81/ui/build.py) exposes the pending queue and polling state. [message.smali](../app/WP81/ui/message.smali) handles message flags and recycling. |
| Java speed and memory | [core/src/dvm](../core/src/dvm) contains the interpreter, JIT, heap and garbage collector. |
| Native libraries | [elf](../core/src/elf) and [ld](../core/src/ld) load libraries. [arm](../core/src/arm) handles ARM code. [bionic](../core/src/bionic) and [ndk](../core/src/ndk) implement Android interfaces. |
| Settings | [Settings.inl](../app/WP81/Settings.inl) saves [PhoneSettings.h](../app/WP81/PhoneSettings.h) values in LocalSettings. [DnsOverHttps.inl](../app/WP81/DnsOverHttps.inl) sends HTTPS requests. [PhoneDns.h](../app/WP81/PhoneDns.h) checks DNS replies. |
| Device state | [DeviceState.inl](../app/WP81/DeviceState.inl) reads the calendar and battery. [PhoneBattery.h](../app/WP81/PhoneBattery.h) maps discharge estimates to Android status values. |
| Windows services | [mg_host_win32.c](../core/src/host/mg_host_win32.c) implements memory, threads and files. [mg_host_win32_sockets.inc](../core/src/host/mg_host_win32_sockets.inc) handles sockets. |

## Follow a frame

- **Canvas and text** pass through [mg_java_gfx.c](../core/src/drivers/mg_java_gfx.c) to [GfxHost.cpp](../app/Megler/player/GfxHost.cpp) for Direct2D and DirectWrite. Recorded glyphs share small immutable bitmap pages.
- **OpenGL ES** uses [mg_java_gl.c](../core/src/drivers/mg_java_gl.c) and [mg_egl.c](../core/src/ndk/mg_egl.c). TextureView and SurfaceView can share ANGLE textures. For SurfaceView, the shell combines the last GL frame and Android views on the GPU. Without sharing, [the phone upload callback](../core/include/megler_wp81_graphics.h) copies the completed layer into a reusable GPU bitmap. Managed ES2 can use up to three readback buffers. The core can switch to CPU blending after timing uploads and saving the Android view layer.
- **Video** uses [MediaHost.cpp](../app/Megler/player/MediaHost.cpp) for MediaPlayer files and [CodecHost.cpp](../app/Megler/player/CodecHost.cpp) for MediaCodec packets. [PhoneVideoBudget.h](../app/WP81/PhoneVideoBudget.h) sets the converted texture limit. [PhoneAvc.h](../app/WP81/PhoneAvc.h) provides the software H.264 fallback. [PhoneAvcRecovery.h](../app/WP81/PhoneAvcRecovery.h) bounds the compressed data retained for recovery if GPU conversion fails.
- **Display** ends in [Output.cpp](../app/WP81/Output.cpp). A completed picture wakes the worker in [Presenter.inl](../app/WP81/Presenter.inl). [XamlHost.inl](../app/WP81/XamlHost.inl) parks it before the UI thread draws an overlay, resizes the panel or rebuilds the swap chain. [PhoneDisplay.h](../app/WP81/PhoneDisplay.h) handles rotation and repairs partial CPU frames. Never assume a newly flipped buffer holds the previous screen.

## What ships

[package.py](../app/WP81/package.py) pulls the pinned 0.1.0.957 ARM runtime, then adds locally built ANGLE libraries, the phone binaries and `phone-*.dex` overrides. Editing [framework sources](../core/framework-overlay) alone does not change the installed app. [Rebuild the affected overlay](BUILD.md#framework-overlays) and verify its hash.

The fork reuses three hosts from [app/Megler/player](../app/Megler/player). The [Phone ANGLE build](../tools/build-wp81-angle.py) applies only [wp81.patch](../angle/wp81.patch). Other platform shells, the numbered ANGLE patches and [Mesa drivers](../drivers) are upstream resources. Generated ARM objects and the unsigned APPX go in `build/wp81/`.

## Upstream changes

Test build 0.2.0.26 includes selected changes reviewed through [Megler 0.1.0.1064](https://github.com/Computershik73/megler-w10m/commit/a254e0e99). The packaged Android runtime stays at 0.1.0.957. Newer ART, process and video recording features require host APIs or framework changes outside this port.

| Change | WP8.1 status |
| --- | --- |
| [Clipboard](https://github.com/Computershik73/megler-w10m/commit/a021a541e) | Adapted clip snapshots and listeners to the pinned DEX. Outbound copy tries the WinRT clipboard, then a RichEditBox text range on Phone 8.1. |
| [Video memory](https://github.com/Computershik73/megler-w10m/commit/dd00d6f8f) and [GPU readback](https://github.com/Computershik73/megler-w10m/commit/c9e958649) | Refuse oversized frame allocations gracefully and return staging bitmaps after readback. |
| [TextureView](https://github.com/Computershik73/megler-w10m/commit/ab432126c) and [startup input](https://github.com/Computershik73/megler-w10m/commit/b62c0314f) | Avoid premature redraw callbacks and discard touches before the first app frame. |
| [Path growth](https://github.com/Computershik73/megler-w10m/commit/7a71418e) and [paint](https://github.com/Computershik73/megler-w10m/commit/bd8a5f73) | Allocate space for the entire appended path. Honor zero-width fills and zero-size text. |
| [WebView](https://github.com/Computershik73/megler-w10m/commit/d4d5abb2) | Refresh fullscreen content when Chromium redraws into the same texture. |
| [Signature index](https://github.com/Computershik73/megler-w10m/commit/07340cb4) | Load precomputed hashes at startup, falling back to the text list. |
| [File copies](https://github.com/Computershik73/megler-w10m/commit/ce9c3635) and [discarded pages](https://github.com/Computershik73/megler-w10m/commit/b75628ae) | Limit file updates to file-backed copies. Skip mapping scans for reads into unaffected memory. |
| [Wide formats](https://github.com/Computershik73/megler-w10m/commit/ae9bc174) | Reject invalid wide format strings in the existing formatter. |
| [Thread exit](https://github.com/Computershik73/megler-w10m/commit/46648d30) | Release Android thread state and remove ended Java threads from collector scans. |
| [DNS server list](https://github.com/Computershik73/megler-w10m/commit/2be71c19) | Cache the Windows server list for one second. The Android framework stays pinned. |
| [TextureView](https://github.com/Computershik73/megler-w10m/commit/31458352) | The phone EGL overlay shares GPU frames when possible and keeps a CPU fallback. |
| [Video textures](https://github.com/Computershik73/megler-w10m/commit/848fece1) | The existing hardware buffer and external texture paths request a single level from ANGLE to avoid unused mipmaps. |
| [VP8 and VP9](https://github.com/Computershik73/megler-w10m/commit/6d5c42c2) | Deferred pending an ARM libvpx build and Android codec registration. |
| [Chromium video layers](https://github.com/Computershik73/megler-w10m/commit/3a7a21ec) | Deferred until the image reader, SurfaceControl and Direct3D hosts can share the same buffers. |

## Check a change

- [app/WP81](../app/WP81) has phone tests for display, caches, installation, H.264 and packaged ARM code.
- [core/tests](../core/tests) has the runtime tests and [Android test apps](../core/tests/app). Use [build-tests.sh](../tools/build-tests.sh) to list jobs or run selected groups.
- For renderer changes, test scrolling, rotation, fullscreen video and resume on a phone. The test graphics driver can compare pixels but cannot measure device frame pacing.
