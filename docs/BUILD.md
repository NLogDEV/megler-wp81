# Build the ARM package

[Home](../README.md) · [Deploy](WP81.md#first-run)

## Toolchain

- Python 3.10+, Bash, curl, unzip, tar, patch and sha256sum
- LLVM with ARM support, clang and lld-link
- Visual Studio 2022 MSVC 14.44 ARM32 headers and libraries
- Windows SDK 10.0.22621.0 with ARM libraries and the Windows Mobile extension

The tested build cross-compiles on Linux. Use a case-compatible SDK tree and set these variables with absolute paths. Separate multiple paths with semicolons.

| Variable | Paths in order |
| --- | --- |
| `INCLUDE` | MSVC include, SDK ucrt, um, shared and winrt |
| `LIB` | MSVC lib/arm, SDK ucrt/arm and SDK um/arm |
| `MOBILE` | WindowsMobile extension’s Include/WinRT directory |

On Windows, start Git Bash from an ARM developer prompt to inherit `INCLUDE` and `LIB`. Set `MOBILE` separately. This route is untested.

## Compile and verify

```bash
git clone --branch wp81 https://github.com/NLogDEV/megler-wp81.git
cd megler-wp81
bash tools/sqlite-fetch.sh
bash tools/webp-fetch.sh
bash tools/openh264-fetch.sh
python tools/build-wp81.py --mobile "$MOBILE" -j 6
python -m pip install pefile
python app/WP81/verify.py build/wp81/Megler_WP81_ARM.appx
```

The build script embeds the [XAML pages](../app/WP81/xaml) in the ARM executable as UTF-16. Windows Phone loads the controls with its native XAML reader. Recompile after editing markup. A package-only build reuses the previous executable.

The [ANGLE builder](../tools/build-wp81-angle.py) checks the source hash for Microsoft’s WindowsStore 2.1.1 revision, applies the [Phone patch](../angle/wp81.patch) and builds both ARM DLLs. The first build takes longer. To rebuild just the graphics libraries, run `python tools/build-wp81-angle.py --force` and then `python tools/build-wp81.py --package-only`.

The [packager](../app/WP81/package.py) checks the pinned Android runtime archive and writes `build/wp81/Megler_WP81_ARM.appx` unsigned.

## Test the ARM build

Run these checks from the repository root after building. The ARM tests use the matching linker map and mock Windows responses. The runtime test simulates GPU loss and checks touch ordering in the packaged executable. Check actual provider connectivity, video output and frame timing on the phone.

```bash
g++ -std=c++17 -Icore/include app/WP81/test_dns.cpp -o build/wp81/test_dns
build/wp81/test_dns
g++ -std=c++17 -O2 app/WP81/test_import.cpp -o build/wp81/test_import
build/wp81/test_import
g++ -std=c++17 -Icore/include app/WP81/test_display.cpp -o build/wp81/test_display
build/wp81/test_display
gcc -O1 -DSQLITE_OMIT_LOAD_EXTENSION=1 -Ibuild/sqlite app/WP81/test_sqlite.c build/sqlite/sqlite3.c -pthread -lm -o build/wp81/test_sqlite
build/wp81/test_sqlite
g++ -std=c++17 app/WP81/test_pcm.cpp -o build/wp81/test_pcm
build/wp81/test_pcm
gcc -O2 app/WP81/test_mic.c -o build/wp81/test_mic
build/wp81/test_mic
gcc -O2 app/WP81/test_start.c -o build/wp81/test_start
build/wp81/test_start
gcc -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections app/WP81/test_readback.c -o build/wp81/test_readback
build/wp81/test_readback
python -m pip install unicorn pefile
gcc -O2 app/WP81/test_strings.c -o build/wp81/test_strings
build/wp81/test_strings
python app/WP81/test_translate.py
for test in runtime start_runtime launcher division dns_runtime 420o video_pool retry_runtime; do
  python "app/WP81/test_$test.py" build/wp81/Megler_WP81_ARM.appx build/wp81/Megler.map || exit 1
done
```

The display and readback tests check scaling, delayed release of scratch memory, partial overlays and GPU recovery. On a phone, try a game both fullscreen and below the status bar. Open and dismiss an overlay, then rotate and check touch alignment. The offline tests cannot measure frame pacing on the phone.

The launcher test runs compiled ARM code with simulated WinRT and DXGI objects. It checks delayed presentation, UI handoff, GPU failure and separate counts for produced and submitted frames. To check control availability as well, install `dnfile` and pass a phone’s `Windows.WinMD` as its third argument. On a device, check cold launch, row recycling, Start tiles, file picker return, hardware Back, resume and a rotating game.

For [library and microphone access](WP81.md#pictures-and-microphone), open a nested album with over 64 entries from a normal launch and a Start tile. Verify that originals open read-only and Camera Roll appears once in an in-app gallery. Use a recording test app to check denial, a later grant, suspension and a fresh session.

In a text-field test app, try a phone number, a password, Vietnamese suggestions, emoji, Backspace and Enter. Long-press a word, drag and copy it. Paste into another Android field, then into a phone app. Check that both receive the selection without an extra newline. Check the top of the screen with the status bar shown and hidden. Repeat with the keyboard open and check that the focused field stays visible.

## Framework overlays

The packager generates `megler-stubs.hash` from the pinned framework’s signature list with [list-stubs.py](../tools/list-stubs.py). It also checks the original DEX before applying the scrolling, text size and keyboard fixes.

The framework overlays ship prebuilt. If you edit [build_overlays.py](../app/WP81/build_overlays.py), regenerate them with Java, smali and baksmali 2.5.2 and their dependencies. Update the corresponding hashes in `verify.py` and rebuild the package.

```bash
python app/WP81/build_overlays.py build/wp81/Megler_0.1.0.957_ARM.appx '/path/to/smali-jars/*'
```

For [Java EGL changes](../core/framework-overlay/javax/microedition/khronos/egl/MeglerEGL.java), point `ECJ`, `R8` and `ANDROID_JAR` at ECJ 3.40.0, R8 8.3.37 and an Android SDK platform jar. Run `sh app/WP81/egl/build.sh` to rebuild `phone-egl.dex`. The [reader overlay](../app/WP81/reader/build.sh) uses the same ECJ and R8 jars.

### Phone UI overlay

The prebuilt [phone-ui.dex](../app/WP81/phone-ui.dex) loads before the pinned framework. Use the same exported `ECJ`, `R8` and `ANDROID_JAR` variables as the EGL overlay. Rebuild after changing the [UI overlay](../app/WP81/ui). The compiler uses [stubs](../app/WP81/ui/stubs) for missing SDK signatures. Only the renderer methods and phone fields are merged into the two pinned renderer classes.

```bash
python app/WP81/ui/build.py build/wp81/Megler_0.1.0.957_ARM.appx '/path/to/smali-jars/*'
sha256sum app/WP81/phone-ui.dex
```

Update the UI digest in `verify.py` and repackage. To test MediaStore, selection, clipboard, redraws, touch, surface posts and RGBA and YUV images with an offline ARM runner, extract the package's `android` folder and `hello.apk` and run the probe. The runner must load the WP8.1 overlays and support the Android 7.1 profile for Facebook Lite. The probe also checks legacy photo permissions, text menu contrast and theme value reuse.

```bash
python app/WP81/ui/test_ui.py /path/to/runner /path/to/android /path/to/hello.apk
```

## Signing

Use a trusted development certificate matching the [manifest](../app/WP81/AppxManifest.xml) publisher `CN=Megler Phone 81 Development`. Keep its private key outside the checkout. Changing the publisher can prevent an in-place upgrade.

Example with osslsigncode 2.16 and a self-signed development certificate. Set `CERT` and `KEY` to the PEM file paths.

```bash
file=build/wp81/Megler_WP81_ARM.appx
out="${file%.appx}-signed.appx"
osslsigncode sign -certs "$CERT" -key "$KEY" -in "$file" -out "$out" || exit 1
osslsigncode verify -CAfile "$CERT" -in "$out"
```

[Deploy to a phone](WP81.md#first-run) and try **demos → Hello**.
