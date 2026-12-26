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

**[Download the ARM release](https://github.com/NLogDEV/megler-wp81/releases/latest)** · [Install and troubleshoot](docs/WP81.md) · [Build from source](docs/BUILD.md)

## Try it on your phone

1. Use an ARM phone running Windows Phone 8.1 that accepts development packages. Check the [runtime requirement](docs/WP81.md#first-run) before deploying.
2. Extract `Megler_WP81_ARM.zip` and deploy the APPX over USB with the Windows Phone 8.1 SDK Application Deployment tool.
3. Open **demos → Hello** to test Android widgets. Reopen Megler, select **+ add app** and choose a trusted APK.

> [!IMPORTANT]
> Android apps share Megler’s process, storage and internet access. Only import APKs you trust.

## What the fork adds

- A native Windows Phone launcher with Start tiles, a file picker, hardware Back support and paged crash details.
- Phone theme, reduced motion and rotation-lock settings for Android apps, plus fullscreen video rotation.
- Direct3D 11 and Direct2D rendering with a software fallback, H.264 software decoding and XAudio 2.8 audio.
- ARM-to-Thumb translation for native code, Dalvik memory tuning and region decoding for large images.

See [what changed in 0.1.957.30](docs/WP81.md#version-0195730) for memory and storage fixes.

## Known issues

WebView still crashes in some apps. Out-of-memory crashes are frequent even on phones with 1 GB of RAM. Compatibility is limited by missing Android APIs, unsupported ARM instructions and the absence of Google Play Services. Start with a single APK containing Java code or 32-bit ARM libraries.

[Report a problem](https://github.com/NLogDEV/megler-wp81/issues) with your device and app details. The [troubleshooting guide](docs/WP81.md#report-a-crash) explains what to capture before restarting.

## Source and credits

The [Windows Phone shell](app/WP81) uses the [Megler runtime](core) created by [Computershik](https://github.com/Computershik73/megler-w10m). This fork is based on upstream version 0.1.0.957.

[Upstream credits](https://github.com/Computershik73/megler-w10m/blob/654e1f1b3b4a128162dd8a68e1c91e57a6abce32/README.md) · [GPL-3.0 license](LICENSE) · [Android framework notice](core/framework/NOTICE)
