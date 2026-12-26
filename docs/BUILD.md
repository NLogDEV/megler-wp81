# Build Megler for Windows Phone 8.1 ARM

[README](../README.md) · [Deploy to a phone](WP81.md#first-run)

The [build script](../tools/build-wp81.py) compiles the runtime and phone shell, then creates an **unsigned** ARM APPX. Allow about 1 GB of working space in addition to the toolchain.

## Prepare the toolchain

- Visual Studio 2022 17.14 with MSVC 14.44 ARM32 headers and static libraries.
- Windows SDK 10.0.22621.0 with ARM libraries and Windows Mobile extension headers.
- LLVM with the ARM target, `clang` and `lld-link` on PATH.
- Python 3.10 or later, Git Bash, curl, unzip, tar and sha256sum.

The Windows SDK supplies headers and libraries. The package targets Windows Phone 8.1. The Windows shell steps below are untested. The verified build used a Linux cross-compiler.

## Compile and package

On Windows, open a Visual Studio developer command prompt targeting ARM and launch Git Bash from it so the shell inherits `INCLUDE` and `LIB`. Run these commands from a new checkout.

```bash
git clone --branch wp81 https://github.com/NLogDEV/megler-wp81.git
cd megler-wp81
bash tools/sqlite-fetch.sh
bash tools/webp-fetch.sh
bash tools/openh264-fetch.sh
MOBILE='C:\Program Files (x86)\Windows Kits\10\Extension SDKs\WindowsMobile\10.0.22621.0\Include\WinRT'
python tools/build-wp81.py --mobile "$MOBILE" -j 6
```

Adjust `MOBILE` to your SDK location. Lower `-j` on machines with limited memory. The [packager](../app/WP81/package.py) downloads the pinned upstream ARM APPX and ANGLE.WindowsStore 2.1.1, checks their SHA-256 digests and extracts the runtime, WebView, demos and graphics libraries.

Each build overwrites `build/wp81/Megler_WP81_ARM.appx`. Use `--compile-only` to stop after linking or `--package-only` to reuse a built executable after a manifest edit. Generated Dalvik headers are included. If you change their inputs, regenerate them with `bash tools/build-dvm-fixtures.sh`.

## Cross-compile on Linux

The tested environment used LLVM 23.1.8, lld-link, MSVC 14.44.35207 and SDK 10.0.22621.0. Provide a Windows-compatible include tree that resolves differences in filename case. Use semicolon-separated paths for the Windows-targeting tools.

| Variable | Directories in order |
| --- | --- |
| `INCLUDE` | MSVC include, then SDK ucrt, um, shared and winrt |
| `LIB` | MSVC lib/arm, SDK ucrt/arm and SDK um/arm |
| `MOBILE` | Absolute path to the WindowsMobile extension’s Include/WinRT directory |

Run the same fetch and build commands with your Linux paths. Keep the Linux value of `MOBILE` in place of the Windows assignment.

## Verify and sign

Run the package checks from the repository root. A successful check ends with `Package checks passed`. It does not verify a signature or prove that an app runs on the phone.

```bash
python -m pip install pefile
python app/WP81/verify.py build/wp81/Megler_WP81_ARM.appx
```

Use your own code-signing certificate and private key. The certificate subject must match the publisher in the [manifest](../app/WP81/AppxManifest.xml), currently `CN=Megler Phone 81 Development`. If the subject differs, update the Identity publisher and repackage. The public CER in the release cannot sign a build.

For a self-signed development certificate, use osslsigncode 2.16 with PEM files stored outside the checkout. Save the signed copy under a separate name.

```bash
osslsigncode sign -certs ../dev.pem -key ../dev.key -in build/wp81/Megler_WP81_ARM.appx -out build/wp81/signed.appx
osslsigncode verify -CAfile ../dev.pem -in build/wp81/signed.appx
python app/WP81/verify.py build/wp81/signed.appx
```

[Deploy the signed package](WP81.md#first-run) and test **demos → Hello**. For background on the shared runtime, see the [upstream technical documentation](https://github.com/Computershik73/megler-w10m/tree/654e1f1b3b4a128162dd8a68e1c91e57a6abce32/docs).
