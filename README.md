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

[Downloads](https://github.com/NLogDEV/megler-wp81/releases) · [Phone guide](docs/WP81.md) · [DNS and logs](docs/WP81.md#dns-and-logs) · [Build and sign](docs/BUILD.md) · [Repository map](docs/STRUCTURE.md) · [Changelog](CHANGELOG.md)

## Get started

1. Use an ARM phone with Windows Phone 8.1 and [VCLibs 12](docs/WP81.md#first-run) with developer & bootloader unlocked.
2. Deploy the Megler APPX using CMDInjector or Windows Phone Application Deployment.
3. Open Megler and select **+ add app** to import an APK.

To change apps, hold Back, close Megler in the app switcher and tap the other tile. Tapping a different tile during a session leaves your app running.

> [!IMPORTANT]
> Only use trusted APKs. Apps share Megler’s storage and permissions. Deleting the last copy of an app now erases its private data.

## What works

- Windows Phone launcher, Start tiles, file picker, hardware Back and paged crash reports
- System theme, optional [Segoe WP app font](docs/WP81.md#app-font), reduced motion and fullscreen video rotation
- Experimental store installs, including split APKs, with a confirmation prompt
- [Install multiple APKs, split sets and bundles](docs/WP81.md#import-from-your-phone) from **+ add app** since 0.2.0.1

## Limitations

Use Java or 32-bit ARM apps. WebView and memory-heavy apps can crash even on 1 GB phones. Some Android APIs and ARM instructions are missing. Google Play Services aren’t included.

[Report a crash](docs/WP81.md#report-a-crash) · [Upstream credits](https://github.com/Computershik73/megler-w10m/blob/654e1f1b3b4a128162dd8a68e1c91e57a6abce32/README.md) · [GPL-3.0](LICENSE) · [Android notice](core/framework/NOTICE)
