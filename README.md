# Megler for Windows Phone 8.1

Run compatible Android APKs on an ARM Windows Phone 8.1 device. This experimental fork of [Computershik73/megler-w10m](https://github.com/Computershik73/megler-w10m) uses Megler’s Android framework and Dalvik runtime inside a Windows Phone app. It runs one Android app per session.

**[Download the signed ARM release](https://github.com/NLogDEV/megler-wp81/releases/latest)** · [Installation guide](docs/WP81.md#first-run) · [Build instructions](docs/WP81.md#build) · [Change history](docs/WP81.md)

## Install

1. Use a Windows Phone 8.1 ARM device that accepts development packages. It needs Microsoft.VCLibs.120.00.Phone for ARM, version 12.0.30113.0 or newer.
2. Download `Megler_WP81_ARM.zip` from Releases and extract it. The ZIP includes the signed APPX, public development certificate and guide. Use the Windows Phone 8.1 SDK Application Deployment tool over USB. Deploy over an earlier build to keep your library and app data.
3. Try **demos → Hello**, then reopen Megler and choose **+ add app** to import an APK. Use **… → safe start** if the screen is blank or distorted.

Only open APKs you trust. Apps share Megler’s process, local storage and internet access. There is no separate Windows sandbox per APK.

## What changed from upstream

This fork starts from [Megler 0.1.0.957](https://github.com/Computershik73/megler-w10m/commit/654e1f1b3b4a128162dd8a68e1c91e57a6abce32) and includes [selected Windows 10 Mobile backports](docs/WP81.md#what-changed-in-0195727). The `wp81` branch contains the Phone port. The `megler` branch keeps the upstream code.

| Area | Windows Phone 8.1 changes |
| --- | --- |
| Launcher | Native WinRT app list, Start tiles, APK import, file picker, hardware Back, keyboard and paged crash details |
| Display | Direct3D 11 and Direct2D presentation, pixel fallback, fullscreen rotation, phone theme and reduced motion |
| Runtime | ARM-to-Thumb fallback for WebView and native libraries, reusable translation pages, Dalvik memory tuning and faster bitmap drawing |
| Media and reading | Software H.264 fallback, XAudio 2.8 and region decoding for large images in manga readers |
| Storage | Separate actions for deleting an imported APK, clearing a package’s cache and erasing its saved data |

### Version 0.1.957.30

This release closes native event-loop descriptors and releases timer callbacks when worker threads exit. It frees per-thread resolver storage, drops launcher icons once an app starts and releases unused display buffers on suspension. Deleting an APK copy also removes matching generated DEX files. Startup clears abandoned DEX writes.

In ARM emulation, the previous build left two descriptors open after a single worker exited. The updated build reused the original descriptor number across 64 worker lifetimes. [Test details and limitations](docs/WP81.md#what-changed-in-0195730) include what still needs a real phone.

## Compatibility and support

Start with a single APK containing Java bytecode or 32-bit ARM libraries. ARM64-only apps, split APK bundles, Google Play services, ART, camera support and background playback are outside this build. Large apps may exceed the phone’s memory limit. The app list checks format and processor compatibility. A successful import does not guarantee the app will run.

For a bug report, include the phone model, OS and Megler versions, APK version, steps to reproduce and the first error page. Review screenshots and logs for personal data before sharing.

## Source and credits

The phone shell is in [app/WP81](app/WP81), the runtime in [core](core) and the build entry point in [tools/build-wp81.py](tools/build-wp81.py). The build uses pinned upstream Android assets and ANGLE dependencies. For your own signed build, use a certificate you control.

Megler was created by Computershik. See the [original README and credits](README.upstream.md), [GPL-3.0 license](LICENSE), [Android framework notice](core/framework/NOTICE) and third-party notices in the source tree.
