#!/bin/sh
# Fetch the third-party ESP-IDF components the K10 build uses into
# ports/k10/components/ (not committed). Run once before idf.py build.
# Fetched from GitHub directly, so the IDF component registry isn't needed.
#   esp32-camera v2.1.9   camera driver (GC2145)         Apache-2.0
#   esp_jpeg              JPEG helper used by the camera  Apache-2.0
#   esp-sr v2.0.0         wake word + speech commands     Espressif licence (ESP chips only)
#   esp-dsp v1.4.14       DSP routines used by esp-sr     Apache-2.0
#   esp-dl v3.3.18        neural network inference, plus  MIT
#                         dl_fft and the person, face,
#                         cat and dog detection models
#   esp_new_jpeg 1.0.2    JPEG codec used by esp-dl       Espressif licence (ESP chips only)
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
if [ ! -d components/esp-dl ]; then
    # ESP32-S3 parts only: one prebuilt loader, the 224x224 models
    rm -rf .tmp-dl
    git clone --depth 1 --branch v3.3.18 --filter=blob:none --no-checkout https://github.com/espressif/esp-dl.git .tmp-dl
    (cd .tmp-dl &&
        git sparse-checkout set --no-cone '/esp-dl/' '!/esp-dl/fbs_loader/lib/*' '/esp-dl/fbs_loader/lib/esp32s3/' \
            '/tools/dl_fft/' \
            '/models/pedestrian_detect/' '/models/human_face_detect/' '/models/cat_detect/' '/models/dog_detect/' \
            '!/models/*/models/p4/' '!/models/*/models/s3/espdet_pico_416_416_*' '!/models/human_face_detect/models/s3/espdet_*' &&
        git checkout -q)
    mv .tmp-dl/esp-dl components/esp-dl
    mv .tmp-dl/tools/dl_fft components/dl_fft
    for m in pedestrian_detect human_face_detect cat_detect dog_detect; do
        mv .tmp-dl/models/$m components/$m
    done
    rm -rf .tmp-dl
    rm -f components/esp-dl/idf_component.yml components/dl_fft/idf_component.yml components/*_detect/idf_component.yml
    # esp-sr's prebuilt libdl_lib.a defines some of the same assembly kernels
    # (dl_tie728_*). Rename esp-dl's copies so each library keeps its own.
    syms=$(grep -rhoE '^[[:space:]]*\.global[[:space:]]+dl_tie728_[a-z0-9_]+' components/esp-dl | awk '{print $2}' | sort -u)
    {
        echo ''
        echo '# DeckOS: keep these kernels apart from the ones in esp-sr'
        for s in $syms; do
            if nm components/esp-sr/lib/esp32s3/libdl_lib.a 2>/dev/null | grep -q " T $s\$"; then
                echo "target_compile_definitions(\${COMPONENT_LIB} PRIVATE $s=deckdl_$s)"
            fi
        done
    } >> components/esp-dl/CMakeLists.txt
fi
if [ ! -d components/esp_new_jpeg ]; then
    rm -rf .tmp-adf
    # esp-adf-libs has no tags; this is the commit DeckOS was built with
    git init -q .tmp-adf
    (cd .tmp-adf &&
        git remote add origin https://github.com/espressif/esp-adf-libs.git &&
        git sparse-checkout set esp_new_jpeg &&
        git fetch -q --depth 1 --filter=blob:none origin d98cd582f0b7dc2b8fb187f898ad98c8dcb5f958 &&
        git checkout -q FETCH_HEAD)
    mv .tmp-adf/esp_new_jpeg components/esp_new_jpeg
    rm -rf .tmp-adf components/esp_new_jpeg/test_app
    rm -f components/esp_new_jpeg/idf_component.yml
fi
echo "components ready"
