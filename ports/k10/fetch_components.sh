#!/bin/sh
# Fetch the third-party ESP-IDF components the K10 build uses into
# ports/k10/components/ (not committed). Run once before idf.py build.
# Fetched from GitHub directly, so the IDF component registry isn't needed.
#   esp32-camera v2.1.9   camera driver (GC2145)         Apache-2.0
#   esp_jpeg              JPEG helper used by the camera  Apache-2.0
#   esp-sr v2.0.0         wake word + speech commands     Espressif licence (ESP chips only)
#   esp-dsp v1.4.14       DSP routines used by esp-sr     Apache-2.0
set -e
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
if [ ! -d components/esp-sr ]; then
    # Only the models DeckOS uses ("Computer" wake word, English commands),
    # which keeps the download small.
    git clone --depth 1 --branch v2.0.0 --filter=blob:none --no-checkout https://github.com/espressif/esp-sr.git components/esp-sr
    (cd components/esp-sr &&
        git sparse-checkout set --no-cone '/*' '!/docs/' '!/test_apps/' \
            '!/model/wakenet_model/*' '/model/wakenet_model/wn9_computer_tts/' \
            '!/model/multinet_model/*' '/model/multinet_model/mn7_en/' '/model/multinet_model/fst/' \
            '!/model/nsnet_model/*' '!/model/vadnet_model/*' &&
        git checkout -q)
    rm -f components/esp-sr/idf_component.yml
fi
if [ ! -d components/espressif__esp-dsp ]; then
    # esp-sr looks this component up by its registry name
    git clone --depth 1 --branch v1.4.14 https://github.com/espressif/esp-dsp.git components/espressif__esp-dsp
    rm -f components/espressif__esp-dsp/idf_component.yml
fi
echo "components ready"
