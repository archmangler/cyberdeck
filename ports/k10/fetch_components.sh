#!/bin/sh
# Fetch the ESP-IDF components the K10 port needs into ports/k10/components/.
# Everything comes from GitHub, so the build needs no component registry.
set -eu
cd "$(dirname "$0")"
mkdir -p components
if [ ! -d components/esp32-camera ]; then
    git clone --depth 1 --branch v2.1.9 https://github.com/espressif/esp32-camera.git components/esp32-camera
    rm -f components/esp32-camera/idf_component.yml   # deps are provided below
    # that file also declared the esp_jpeg dependency; declare it in CMake
    sed -i.bak 's/^set(req driver)$/set(req driver esp_jpeg)/' components/esp32-camera/CMakeLists.txt
    rm -f components/esp32-camera/CMakeLists.txt.bak
fi
if [ ! -d components/esp_jpeg ]; then
    rm -rf .tmp-extra
    git clone --depth 1 --filter=blob:none --sparse https://github.com/espressif/idf-extra-components.git .tmp-extra
    (cd .tmp-extra && git sparse-checkout set esp_jpeg)
    mv .tmp-extra/esp_jpeg components/esp_jpeg
    rm -rf .tmp-extra
    rm -f components/esp_jpeg/idf_component.yml
fi
echo "components ready"
