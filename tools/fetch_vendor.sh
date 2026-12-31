#!/bin/sh
# Fetch only the parts of ST's STM32CubeH5 package that DeckOS needs
# (HAL driver, CMSIS headers, H573I-DK board support) into third_party/, and
# lwIP for the network code.
# About 50 MB instead of the full 800 MB package.
set -eu
cd "$(dirname "$0")/.."
# lwIP, the network stack: a fixed version, so every build uses the tested code.
LWIP=third_party/lwip
LWIP_REV=ebabd6d79c120c5d4415755aab1d908d8b5fa372
if [ "$(cat "$LWIP/REVISION" 2>/dev/null)" != "$LWIP_REV" ]; then
    TMP=third_party/lwip.git
    rm -rf "$TMP" "$LWIP"
    mkdir -p "$LWIP"
    git init -q --bare "$TMP"
    git -C "$TMP" fetch -q --depth 1 https://github.com/espressif/esp-lwip.git "$LWIP_REV"
    git -C "$TMP" archive FETCH_HEAD src COPYING | tar x -C "$LWIP"
    rm -rf "$TMP"
    echo "$LWIP_REV" > "$LWIP/REVISION"
    echo "done: $LWIP"
fi

DEST=third_party/STM32CubeH5
if [ -d "$DEST/Drivers/STM32H5xx_HAL_Driver/Src" ] && [ -f "$DEST/Drivers/BSP/Components/st7789h2/st7789h2.c" ]; then
    echo "already present: $DEST"
    exit 0
fi
mkdir -p third_party
[ -d "$DEST/.git" ] || git clone --depth 1 --filter=blob:none --sparse https://github.com/STMicroelectronics/STM32CubeH5.git "$DEST"
cd "$DEST"
git sparse-checkout set --no-cone \
    /Drivers/CMSIS/Include/ \
    /Drivers/CMSIS/Device/ST/STM32H5xx \
    /Drivers/STM32H5xx_HAL_Driver \
    /Drivers/BSP/STM32H573I-DK \
    /Drivers/BSP/Components/Common \
    /Drivers/BSP/Components/st7789h2 \
    /License.md /LICENSE.md
git submodule update --init --depth 1 \
    Drivers/CMSIS/Device/ST/STM32H5xx \
    Drivers/STM32H5xx_HAL_Driver \
    Drivers/BSP/STM32H573I-DK \
    Drivers/BSP/Components/Common \
    Drivers/BSP/Components/st7789h2
echo "done: $DEST"
