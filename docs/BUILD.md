# Build the ARM packages

[Home](../README.md) · [Deploy](WP81.md#first-run)

## Toolchain

- Python 3.10+, Bash, curl, unzip, tar and sha256sum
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
for file in build/wp81/*_WP81_ARM.appx; do
  python app/WP81/verify.py "$file" || exit 1
done
```

The [packager](../app/WP81/package.py) checks hashes before extracting the upstream runtime, demos and ANGLE. The unsigned outputs are `Megler_WP81_ARM.appx` and `MeglerSwitch_WP81_ARM.appx` under `build/wp81`.

## Test DNS and video

Run these checks from the repository root after building. The ARM tests use the matching linker map and mock Windows responses. Check actual provider connectivity, video output and frame timing on the phone.

```bash
g++ -std=c++17 -Icore/include app/WP81/test_dns.cpp -o build/wp81/test_dns
build/wp81/test_dns
python -m pip install unicorn pefile
for test in dns_runtime 420o; do
  python "app/WP81/test_$test.py" build/wp81/Megler_WP81_ARM.appx build/wp81/Megler.map || exit 1
done
```

## Framework overlays

The framework overlays ship prebuilt. If you edit [build_overlays.py](../app/WP81/build_overlays.py), regenerate them with Java, smali and baksmali 2.5.2 and their dependencies. Update the corresponding hashes in `verify.py` and rebuild the packages.

```bash
python app/WP81/build_overlays.py build/wp81/Megler_0.1.0.957_ARM.appx '/path/to/smali-jars/*'
```

For [Java EGL changes](../core/framework-overlay/javax/microedition/khronos/egl/MeglerEGL.java), point `ECJ`, `R8` and `ANDROID_JAR` at ECJ 3.40.0, R8 8.3.37 and an Android SDK platform jar. Run `sh app/WP81/egl/build.sh` to rebuild `phone-egl.dex`. The [reader overlay](../app/WP81/reader/build.sh) uses the same ECJ and R8 jars.

## Signing

Use a trusted development certificate matching the [manifest](../app/WP81/AppxManifest.xml) publisher `CN=Megler Phone 81 Development`. Keep its private key outside the checkout. Changing the publisher can prevent an in-place upgrade.

Example with osslsigncode 2.16 and a self-signed development certificate. Set `CERT` and `KEY` to the PEM file paths.

```bash
for file in build/wp81/*_WP81_ARM.appx; do
  out="${file%.appx}-signed.appx"
  osslsigncode sign -certs "$CERT" -key "$KEY" -in "$file" -out "$out" || exit 1
  osslsigncode verify -CAfile "$CERT" -in "$out" || exit 1
done
```

[Deploy to a phone](WP81.md#first-run) and try **demos → Hello**.
