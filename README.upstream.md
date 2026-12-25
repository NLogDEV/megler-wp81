# Megler

**Android apps on Windows: Windows 10 Mobile phones, Windows 10 and 11 PCs, Windows RT tablets and the Xbox.**
Megler runs an Android app's own code directly on the device's processor, inside an ordinary Windows app. Nothing is
emulated and no Android system boots: Megler stands in for Android around the app -- its linker and C library, its
Java runtime and framework, its graphics, its sound, its Google services -- and answers each call with Windows' own.

<p align="center">
  <a href="https://github.com/Computershik73/megler-w10m/releases/latest"><b>⬇ Download the latest release</b></a>
  &nbsp;·&nbsp;
  <a href="https://megler-reports.github.io/"><b>Which apps work: the compatibility table</b></a>
  &nbsp;·&nbsp;
  <a href="docs/START.md"><b>First steps</b></a>
</p>

## Download

Every build is on [the latest release](https://github.com/Computershik73/megler-w10m/releases/latest) (all of them:
[Releases](https://github.com/Computershik73/megler-w10m/releases)). Take the package for your device and `Megler.cer`
from the same release:

| Your device | Package | Android code it runs |
|---|---|---|
| A Windows 10 Mobile phone (1703, 10.0.15063, and later) | `Megler_<version>_ARM.appx` | `armeabi-v7a` |
| A Lumia 950 or 950 XL on Windows 10 Mobile's ARM64 builds (15254) | `Megler_<version>_ARM64.appx` | `arm64-v8a` |
| A Windows 10 or 11 PC, x64 | `Megler_<version>_x64.appx` | `x86_64` |
| A Windows 10 or 11 PC, ARM64 (Snapdragon and others) | `Megler_<version>_ARM64.appx` | `arm64-v8a` |
| A Windows 10 or 11 PC, 32-bit x86 | `Megler_<version>_x86.appx` | `x86` |
| Windows RT's tablets and Lumias on desktop Windows 10 for ARM (10.0.15035) | `Megler_<version>_RT_ARM.appx` | `armeabi-v7a` |
| An Xbox One or Series X\|S in Developer Mode | `Megler_<version>_Xbox_x64.appx` | `x86_64` |

Each package has everything it needs: Google Play Store, Google Play services and microG included.
[docs/START.md](docs/START.md) says on one page what a phone, a PC or an Xbox needs before the first app runs (developer
mode, the interop unlock on a phone, trusting `Megler.cer`) and what each code Windows shows then means. After that,
Megler updates itself from these releases (Settings › Updates), downloading only what changed.

**Which apps work** is on the compatibility table, **https://megler-reports.github.io/**: reports sent from Megler
itself by its users, each with its log, per app and per class of device. Megler sends a report from an app's page
(**Report How It Works**), from the screen it shows after an app ended with a fault, or from the Log screen; no GitHub
account is needed, and the log is scrubbed of personal data before it goes ([docs/REPORTS.md](docs/REPORTS.md)).

## Where it runs

| Windows | State |
|---|---|
| **Windows 10 Mobile**, 32-bit ARM | Megler's home: developed and tested every day on an HP Elite x3 (Snapdragon 820) and a Lumia 650; Lumia 950 XL testers too |
| **Windows 10 Mobile's ARM64 builds** (Lumia 950 / 950 XL, 15254) | starts and runs apps such as Spotify and Minecraft with the ARM64 package; younger and less tested than the 32-bit phones ([docs/DESKTOP.md](docs/DESKTOP.md): the ARM64 package) |
| **Windows 10 and 11 on x64 and x86** | runs: 135 to 145 real APKs started in test runs without a fault, Google Play services and Play Store sign in and install apps ([docs/DESKTOP.md](docs/DESKTOP.md)) |
| **Windows 10 and 11 on ARM64** | runs `arm64-v8a` apps; Windows on ARM's own rules for the x18 register made it the hardest port, still being finished ([docs/DESKTOP.md](docs/DESKTOP.md), "A virtual x18") |
| **Windows RT 10** (10.0.15035: Surface RT, Surface 2) | the phone's build with a desktop manifest; not yet seen on such a device by the project -- reports welcome ([docs/RT.md](docs/RT.md)) |
| **Xbox** (Developer Mode) | the x64 build with the console's manifest, installs apps through the console's Device Portal; not yet run on a console by the project -- reports welcome ([docs/XBOX.md](docs/XBOX.md)) |

And on **Android itself, 4.4 and later** (new, not yet run on a phone): the same core in an ordinary Android app,
`app/MeglerDroid`, runs apps made for a later Android than the phone's -- Android 14's framework, its own Java runtime
and C library standing in for the phone's old ones, each app with a profile of its own (the Android and the device it is
told of, its resolution, its runtime's flags) ([docs/ANDROID.md](docs/ANDROID.md)).

And on **iOS 6 and later** (jailbroken, 32-bit ARM: iPhone 3GS to 5c, iPad 2 to 4, iPod touch 4 and 5): the same core
in `app/ios`, run on an iPad 2 with iOS 6.1 -- apps such as AIDA64, Cool Reader and MobiOffice, each APK an app of its
own on the home screen beside a library ([docs/IOS.md](docs/IOS.md)).

On each, Megler runs the Android code of that processor as it is: an app must carry native code for it (most apps do
for `armeabi-v7a` and `arm64-v8a`, many for `x86_64` and `x86`), while an app that is Java and Kotlin alone runs
everywhere. [docs/STATUS.md](docs/STATUS.md) says exactly what has been seen working and where;
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), [docs/JAVA.md](docs/JAVA.md) and [docs/DESKTOP.md](docs/DESKTOP.md) say
how it works.

## What it does today

- **Google Play.** The official Google Play Store and Google Play services run in Megler. You sign in with a Google
  account, find an app, and Play downloads and installs it. microG is there too, chosen per app, and on the first start
  Megler asks which you want.
- **Apps written in Java and Kotlin, and native games.** Spotify, Telegram, YouTube, Yandex Maps, Gosuslugi, WhatsApp,
  TikTok Lite and others start and are used; games built on NativeActivity or Unity (IL2CPP) run with their sound and
  films. Each app has its own state of compatibility (the table above), and some still end with errors that are being
  fixed.
- **Each app a Windows app of its own.** An APK, `.apks`, `.xapk` or `.apkm` opened on the device, or an app from Google
  Play, becomes a Windows app (`MeglerApp.<package>`): its own tile, its own process and memory, its own entry in the
  task switcher. The packages are installed the Store's way, so Windows 10 Mobile's limit of 20 developer packages does
  not stop them.
- **A modern WebView.** Android's System WebView, Chromium 128, runs inside the app and draws its pages on the graphics
  processor.
- **OpenGL ES on the graphics processor.** ANGLE over Direct3D 11 on every device; or, chosen per app in Settings ›
  Graphics, Mesa's freedreno on the phone's Adreno itself (LV's work, below). **Mesa is experimental** and tested on the
  Snapdragon 820 (Adreno 530) most; on another phone, keep ANGLE for an app that draws wrongly or ends with Mesa.
- **Music in the background.** Spotify and other players go on playing minimized and with the screen locked, show the
  track on the lock screen and in Windows' media controls, and hear the real output: headphones in and out, Bluetooth,
  the loudspeaker, as Android tells apps.
- **The device's own hardware and services.** Windows Hello answers Android's `BiometricPrompt`; text messages reach
  apps that wait for a code; cameras, gamepads, mouse and keyboard, H.264/H.265/AAC/MP3 decoding by Media Foundation
  and video drawn by the graphics processor, the device's folders as `/sdcard`, a memory card as Android's storage.
- **Android's own Settings** (AOSP Settings 9) for each app: its permissions, its storage, the default apps, developer
  options; and the first phase of an adb daemon of Megler's own (`adb shell`, `logcat`, `push`/`pull`, `install`,
  `forward`; [docs/ADB.md](docs/ADB.md)).
- **In eight languages**: English, Russian, German, Spanish, Portuguese (Brazil), French, Vietnamese and Chinese
  (Simplified) ([docs/I18N.md](docs/I18N.md)).
- **Updates over the air** from GitHub's releases, in part where only some of the package changed; or from a package
  copied into `Pictures\Megler` ([docs/RELEASES.md](docs/RELEASES.md)).

## How it works

An APK holds two kinds of code: Java bytecode (`classes.dex`) and native libraries (`lib/<abi>/*.so`). Megler runs
both on the device's processor and puts a piece of its own wherever Android would have put a piece of the system:

```mermaid
flowchart TB
    subgraph APK["The Android app (unchanged APK)"]
        DEX["Java / Kotlin bytecode<br/>classes.dex"]
        SO["Native code<br/>lib/armeabi-v7a, arm64-v8a, x86_64, x86"]
    end

    subgraph MEG["Megler, inside one Windows app (UWP)"]
        DVM["Java runtime<br/>interpreter, JIT to Thumb-2 / A64 / x86,<br/>concurrent garbage collector, JNI"]
        FW["Android framework<br/>Android 9 libcore + framework (API 34)"]
        LD["Linker and bionic<br/>libc, libm, pthreads, files, sockets"]
        GFX["Graphics<br/>views → display lists → RenderThread<br/>OpenGL ES → ANGLE or Mesa<br/>WebView → Chromium 128"]
        GMS["Google Play services and Play Store<br/>each in a class scope of its own"]
        NDK["NDK libraries<br/>libandroid, EGL, OpenSL ES, AAudio, mediandk"]
    end

    subgraph WIN["Windows: Mobile, desktop, Xbox"]
        D3D["Direct3D 11 / Direct2D / DirectWrite"]
        AUD["XAudio2, Media Foundation, Windows.Media"]
        SYS["Win32: memory, threads, files, Winsock"]
        DEV["Windows Hello, SMS, cameras, media controls"]
    end

    DEX --> DVM --> FW
    SO --> LD
    SO --> NDK
    FW --> GFX
    FW --> GMS
    FW --> DEV
    NDK --> GFX
    NDK --> AUD
    GFX --> D3D
    LD --> SYS
    FW --> AUD
```

What stands where Android would stand:

| Android has | Megler has |
|---|---|
| The Linux kernel and bionic, Android's C library | bionic written over Win32 inside the app: files, threads and futexes (`WaitOnAddress`), memory (`VirtualAlloc`), sockets (Winsock), signals; an app's own system calls led out to it |
| The dynamic linker | its own linker: loads the libraries straight out of the APK, relocates them, and rewrites the few instructions Windows does not allow an app (reading the thread pointer, ARM-mode PLT entries, on ARM64 the x18 register Windows keeps for itself) |
| ART, Android's Java runtime | on the phones' 32-bit ARM package, Android 9's own ART, built from AOSP and loaded as guest code: its JIT, apps compiled ahead of time at their first start, a boot image ([docs/ART-PLAN.md](docs/ART-PLAN.md); Starkka15's work). Elsewhere, and with an app's flag `dvm`, its own Dalvik runtime: an interpreter, a method JIT (Thumb-2, A64, x86-64 and x86), a concurrent garbage collector, JNI |
| libcore and the framework | Android 9's libcore with its native libraries built for each processor, and an Android framework that answers as API 34 (Android 14) |
| HWUI and SurfaceFlinger | views record display lists; a RenderThread plays them through Direct2D on the graphics processor; OpenGL ES runs on ANGLE over Direct3D 11, or, where an app is set to it, on Mesa's freedreno; frames of a `TextureView`, a `SurfaceView`, video and the WebView stay on the graphics processor as shared Direct3D textures |
| Separate processes and Binder | an app's other processes (`android:process`) as class scopes of its own APK, with their own statics and Application; Google Play services as a scope of its own |
| The package manager and installer | Megler's library: APK, `.apks`, `.xapk`, `.apkm`, and Google Play's `PackageInstaller` sessions; each app its own Windows package |
| The keystore, biometrics, telephony, media | an `AndroidKeyStore` provider kept in the app's data; Windows Hello; the phone's message store; XAudio2, Media Foundation, `Windows.Media.Capture`, the system media controls |

A frame of a Java app is made the way Android makes it, on two threads:

```mermaid
sequenceDiagram
    participant M as Main thread (Java)
    participant R as RenderThread
    participant W as WebView render thread
    participant G as GPU (Direct3D 11)
    M->>M: input, animations, measure and layout
    M->>M: record the changed views' display lists
    M->>R: hand the frame over (Gfx.frame)
    Note over M: goes on with the next frame
    R->>G: play the display lists through Direct2D
    W->>G: Chromium draws the page (draw functor, OpenGL ES on ANGLE)
    R->>G: draw the WebView's picture in its place
    R->>G: present the window
```

Why it is fast:

- **No emulation.** Native libraries and the JIT's code run on the device's own processor, at its full speed.
- **Everything is drawn on the graphics processor.** Views, text, bitmaps, OpenGL ES, video and the WebView all go
  through Direct3D; nothing is read back to the processor to be shown.
- **The main thread does what Android's does.** Drawing and presenting happen on a RenderThread, as on Android, so
  input and layout are not held up by the screen.
- **Hot Java code is compiled.** Methods are compiled as they get hot, small ones inlined, and the garbage collector
  marks and sweeps alongside the app.

## Megler and Project Astoria

Project Astoria ("Windows Bridge for Android") was Microsoft's own way of running Android apps on Windows 10 Mobile.
It was announced at Build 2015, appeared in Windows 10 Mobile Insider builds of 2015, was taken out of them, and was
cancelled in February 2016. It put a Linux-compatible subsystem into Windows itself (the work later became the
Windows Subsystem for Linux) and ran an Android 4.4 system on it.

| | Project Astoria (2015) | Megler |
|---|---|---|
| Today | cancelled; only in old Insider builds | developed; runs on the builds phones have now (1703 and later), and on PCs, Windows RT and the Xbox |
| What it is | a subsystem built into Windows | an ordinary Windows app (developer mode; on a phone, an interop unlock for code generation) |
| Android | 4.4 KitKat (API 19) | Android 9's libcore, a framework that answers as API 34 |
| Google Play services and Play Store | none: apps were to be changed to use Microsoft's services | the official ones; apps are installed from Google Play |
| WebView | KitKat's | Chromium 128, drawn on the graphics processor |
| Getting an app | sideloaded from a PC with adb | an APK, `.apks`, `.xapk` or `.apkm` opened on the device, or Google Play |
| An app on the phone | inside the Android system | a Windows app of its own: its tile, its process, its task-switcher entry |
| Phones | a few Lumia models | any Windows 10 Mobile phone, ARM and ARM64 builds |
| The phone's features | -- | Windows Hello, text messages, cameras, lock-screen media controls, hardware video decoding |
| Source | closed | open (GPL-3.0) |

In short: Astoria needed Microsoft's operating system to carry Android and was never finished. Megler asks the system
for no more than developer mode (and an interop unlock on a phone), runs today's apps with Google's own services, and
keeps improving.

What Megler cannot do (yet): run an app whose native code is only for another processor (on a 32-bit phone, an APK with
only `arm64-v8a` code); use Vulkan; give an app more than the 2 GB of addresses a 32-bit process has on the 32-bit
phones; run apps that check for a real Android device or for root and refuse otherwise. Each app's own state is on
[the compatibility table](https://megler-reports.github.io/) and in [docs/STATUS.md](docs/STATUS.md).

## Layout

```
core/             the layer, portable C11
  include/megler.h  what the shell sees
  src/host/       the OS (Win32 app container; POSIX for the tests)
  src/ld/ arm/    the dynamic linker; what is rewritten in guest code
  src/bionic/     libc, libm, libdl, liblog, pthreads, files, the network
  src/ndk/ jni/   libandroid, EGL/GLES over ANGLE, AAudio, OpenSL ES, mediandk; JNI
  src/dvm/        the Java runtime: interpreter, JIT, garbage collector (docs/JAVA.md, docs/JIT.md)
  src/drivers/    the Java side of each kind of app: graphics, GL, WebView, media, camera
  src/apk/ zip/   APKs, manifests, resources
  src/adb/        Megler's own adb daemon (docs/ADB.md)
  framework/      the Java framework; framework-overlay/ what Megler changes in it
  tests/          the tests, and guest/ and app/: Android libraries and apps for them
app/Megler/       the C++/WinRT shell: library, player, Direct2D drawing, sound, codecs, updates, reports
app/MeglerDroid/  the Android shell: Megler on Android 4.4 and later (docs/ANDROID.md)
drivers/          Mesa's freedreno DLLs for 32-bit ARM and ARM64 (LV's work)
tools/            build-appx.sh, build-desktop.sh, build-tests.sh, build-framework.sh, phone.py
docs/             START.md, STATUS.md, ARCHITECTURE.md, JAVA.md, JIT.md, DESKTOP.md, RT.md, XBOX.md,
                  LUMIA-950XL.md, PER-APP-PACKAGES.md, RELEASES.md, REPORTS.md, I18N.md, ADB.md, MICROG.md
```

## Build

Requirements: Visual Studio 2022 17.14 (MSVC 14.44 with the ARM and ARM64 build tools), Windows SDK 10.0.22621
(headers, tools) and 10.0.15063 (ARM and ARM64 libraries), LLVM (clang and ld.lld, for the guest test libraries and
the desktop core), Git Bash, Python 3, a JDK and the Android SDK's d8 (for the framework). For the tests that execute
Android code: WSL Ubuntu with `gcc-arm-linux-gnueabihf` and `qemu-user`. ANGLE comes from a
[gecko-w10m](https://github.com/Computershik73/gecko-w10m) build (`C:\rw-obj\dist\bin`, or `MEGLER_ANGLE`).

```bash
bash tools/build-guest.sh          # the Android test libraries and apps (clang, no NDK)
bash tools/build-tests.sh arm      # the core's tests under qemu-arm: guest code really runs
bash tools/build-tests.sh arm --quick         # the core's run alone; --only data,play some jobs, --list them all
bash tools/build-tests.sh win      # the Win32 host layer and the shell's parts on this PC
bash tools/build-framework.sh      # the Java framework
bash tools/dvm-android-root.sh     # the Android root: libcore, the framework, fonts, the WebView
bash tools/build-appx.sh arm --java          # → app/Megler/AppPackages/Megler_<ver>_ARM.appx (the phones)
bash tools/build-appx.sh arm --rt --java     # → Megler_<ver>_RT_ARM.appx (Windows RT)
bash tools/build-desktop.sh x64 app && bash tools/build-appx.sh x64 --java   # a PC; also arm64, x86
bash tools/build-appx.sh x64 --xbox --java   # → Megler_<ver>_Xbox_x64.appx
MEGLER_INTEGRITY_TOOLS=1 bash tools/build-appx.sh arm --java   # one's own, with the integrity tools (docs/DROIDGUARD-PROGRESS.md)
```

[docs/DESKTOP.md](docs/DESKTOP.md) says what the desktop builds need besides (the core as an ELF of Android's ABI, the
Android root of that processor: `tools/dvm-android-root.sh --abi`), and [docs/RELEASES.md](docs/RELEASES.md) how a
release's packages are named.

## On the phone

The phone must be fully interop-unlocked, in Developer mode, and trust the package's certificate (`Megler.cer`).
Fully: the basic unlock grants `codeGeneration`, without which no Android code runs; the capability part of it -- in
Interop Tools › Unlock, **Interop/Cap Unlock** and **New Capability Engine Unlock**, then a restart -- grants
`packageManagement`, without which Windows refuses every package Megler installs, the apps' own and its own updates
(0x80070005, access denied; Megler then says so and what to do).

The first time, open the package in the phone's file manager, which hands it to Windows's App Installer, or install it
from a PC through the phone's Device Portal (`python tools/phone.py install`). After that Megler updates itself: from
GitHub (Settings › Updates), or from a newer package copied with its `Megler.cer` into the phone's `Pictures\Megler`
folder, which it installs when it starts. Megler installs its updates and the apps' packages through Windows's
deployment engine and asks the Device Portal nothing. Then, in Megler:

1. **Add APK** (or open an APK, `.apks`, `.xapk` or `.apkm` from the phone's file manager), or open Google Play from the
   library and install from there.
2. **Play**, or start the app from its own tile.
3. **Update All** after Megler itself is updated: each app's own package is rebuilt.

**Device › Probe** and **Device › Self-test** check what this phone allows and run the core's tests on it; the **Log**
says what each app does, and its **Save All Logs** puts Megler's and every app's logs into one ZIP in
`Pictures\Megler\logs`, for a problem report: the phone's file manager and a PC over USB find it there, and Share
sends it ([docs/STATUS.md](docs/STATUS.md), "Logs"). **Send All Logs** beside it, or **Report How It Works** on an
app's page, sends a report to [the compatibility table](https://megler-reports.github.io/).

## On a PC

Developer mode (or Sideload apps), then `Megler.cer` trusted for the machine once, as an administrator:

```powershell
Import-Certificate -FilePath .\Megler.cer -CertStoreLocation Cert:\LocalMachine\TrustedPeople
```

Then open the `.appx` (App Installer) or `Add-AppxPackage .\Megler_<version>_x64.appx`. The first time Megler installs
an app of its own, Windows asks for the apps' certificate that Megler makes on this PC to be trusted too: the app's page
offers the command. [docs/START.md](docs/START.md) has every step and error code, [docs/DESKTOP.md](docs/DESKTOP.md) the
details; Windows RT's tablets are in [docs/RT.md](docs/RT.md).

## On an Xbox

An Xbox in Developer Mode takes `Megler_<version>_Xbox_x64.appx`, installed from a PC through the console's Device
Portal. There Megler installs the apps' packages and its own updates through that portal, as DesktopMode_uwp's
installer does on a console, and has to be let reach it after every start of the console:
[docs/XBOX.md](docs/XBOX.md) says how, and what is not checked on a console yet.

## Author

Megler is made by Computershik. The Java framework in `core/framework` comes from another project (GPL-2.0-or-later)
and is licensed here under the GPL-3.0, as [core/framework/NOTICE](core/framework/NOTICE) says.

- [Profile on 4pda](https://4pda.to/forum/index.php?showuser=4458524)
- [Telegram channel @cmplog](https://t.me/cmplog)
- [Donate](https://pay.cloudtips.ru/p/83821e32) (within the CIS for now; from outside the CIS, send a message to the
  Telegram channel)

## Thanks

- **LV**: Mesa's freedreno on the
  Adreno of Windows 10 Mobile through D3DKMT, without ANGLE. Megler's Mesa DLLs
  ([drivers/mesa-arm32](drivers/mesa-arm32), and for the ARM64 package [drivers/mesa-arm64](drivers/mesa-arm64))
  are built from their D3DKMT core and their patches to Mesa. Their [pull request #34](https://github.com/Computershik73/megler-w10m/pull/34) also brought
  the build with Visual Studio 2017, sound fixes, Install Data from ZIP and app fixes found with Mesa, and their
  later work brought Asphalt 9 to run on Mesa: its shaders' and buffers' memory, glthread, Install ZIP to SD Card, and
  the flags fast-cores and device-midrange; then to 30-50 frames a second: GMEM with hardware binning, the threaded
  context, a shader cache, Mesa's frames shown without copies, NEON copies for small memcpy, fast cores by default.
- **mayconus**: video and streaming apps on a Lumia 950 XL
  ([docs/LUMIA-950XL.md](docs/LUMIA-950XL.md)).
- **zemonkamin**, WinArchive's developer: installing apps the Store's way, so Windows 10 Mobile's limit of 20
  developer packages doesn't stop them.
- **a7ex-turcan**: TikTok Lite on a Lumia 830 -- video an app decodes itself handed over in one NEON pass, and its
  crash reporter's thread no longer spins ([#116](https://github.com/Computershik73/megler-w10m/pull/116),
  [#117](https://github.com/Computershik73/megler-w10m/pull/117)).
- **airisu-dev**: Megler on ARM64 PCs with pointer authentication, where a C++ exception ended it
  ([#120](https://github.com/Computershik73/megler-w10m/pull/120)).
- **Starkka15** ([Anuwp](https://github.com/Starkka15/anuwp)): Android 9's own runtime, ART, under Megler in place of
  its own VM -- built from AOSP for 32-bit ARM, Megler's framework natives bridged to it, its JIT, apps and the
  framework compiled ahead of time ([docs/ART-PLAN.md](docs/ART-PLAN.md)).
- Everyone who reports what goes wrong on GitHub (wukenadela, DimaSWE, JOHN-decm, Jevil7452,
  Xaker-USSR, dascaluvlad01-ux, msydh, sur-f0x) and everyone who sends logs and compatibility reports from their devices.

## License

Megler is licensed under the GNU General Public License version 3 (LICENSE). The vendored zlib is under the zlib license; ANGLE is
BSD; Android's libcore and framework are under the Apache License 2.0, and so is Ittiam's libxaac, Android's xHE-AAC
decoder, with which the core decodes the AAC that Windows' decoder does not
([core/third_party/libxaac](core/third_party/libxaac): its LICENSE and NOTICE).
