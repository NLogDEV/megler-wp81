#!/usr/bin/env bash
# OpenH264 source for the Phone software decoder. Use the BSD source
# release and build for the same app container as the rest of the host.
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build
archive=build/openh264-2.7.0.tar.gz
if [[ ! -f "$archive" ]]; then
    curl -fLsS --retry 3 https://codeload.github.com/cisco/openh264/tar.gz/refs/tags/v2.7.0 -o "$archive"
fi
echo "5178775c8b440073e70920e97d195efff721c0e56d0a78cc82c919e95d54924d  $archive" | sha256sum -c -
mkdir -p build/openh264
tar -xzf "$archive" --strip-components=1 -C build/openh264
