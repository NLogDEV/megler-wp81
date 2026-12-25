> [!WARNING]
> This fork is 100% VIBE-CODED. Use with caution.

# Megler for Windows Phone 8.1

Run compatible Android APKs on an ARM Windows Phone 8.1 device. This experimental fork of [Computershik73/megler-w10m](https://github.com/Computershik73/megler-w10m) uses Megler’s Android framework and Dalvik runtime inside a Windows Phone app. It runs one Android app per session.
<table>
  <tr>
    <td align="center">
      <img src="https://github.com/user-attachments/assets/0d5573a1-06a1-4e45-bdae-90360f96084c" width="200" alt="Screenshot 1" />
    </td>
    <td align="center">
      <img src="https://github.com/user-attachments/assets/564ae3cf-a497-4792-8c84-0889f81d4039" width="200" alt="Screenshot 2" />
    </td>
    <td align="center">
      <img src="https://github.com/user-attachments/assets/05525807-42f0-44ab-a3e6-6d5be7760af1" width="200" alt="Screenshot 3" />
    </td>
    <td align="center">
      <img src="https://github.com/user-attachments/assets/8c017b53-e475-4be3-a268-4d023027fc13" width="200" alt="Screenshot 4" />
    </td>
  </tr>
</table>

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
| Media and reading | Software H.264 fallback, XAudio 2.8 and region decoding for large images |
| Storage | Separate actions for deleting an imported APK, clearing a package’s cache and erasing its saved data |

## Bugs & limitations
- Webview still crashing
- Extreme occurence of Out-Of-Memory crashes (even with a 1GB RAM device)
- No Google Play Services
- Numerous APIs and ARM instruction sets are missing.
- Only a limited number of applications are supported (due to the aforementioned issues).

## Source and credits

The phone shell is in [app/WP81](app/WP81), the runtime in [core](core) and the build entry point in [tools/build-wp81.py](tools/build-wp81.py). The build uses pinned upstream Android assets and ANGLE dependencies. For your own signed build, use a certificate you control.

Megler was created by Computershik. See the [original README and credits](README.upstream.md), [GPL-3.0 license](LICENSE), [Android framework notice](core/framework/NOTICE) and third-party notices in the source tree.
