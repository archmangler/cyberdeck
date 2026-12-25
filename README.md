# cyberdeck / DeckOS

DeckOS is the launcher-and-services layer of an AI cyberdeck built on ST
discovery kits. This repository holds a portable C core, a few starter apps,
a host simulator, unit tests, and two board ports: the
**STM32H573I-DK** and the **DFRobot UNIHIKER K10** (ESP32-S3). The STM32N6570-DK (NPU and camera) port comes next and
reuses everything outside `ports/`.

Plan and background: see the project doc "AI cyberdeck on the STM32N6570-DK: plan".

## Layout

```
core/include/deck.h       DeckOS API: events, apps, shell, telemetry, main loop
core/include/deck_port.h  what a board must provide (console, LEDs, button, time)
core/src/                 the portable core (no hardware code)
apps/                     launcher, sysinfo, ledlab, and the app table (apps.c)
ports/host/               runs DeckOS in a macOS or Linux terminal
ports/h573i_dk/           STM32H573I-DK firmware (clock, BSP, UART console)
ports/k10/                UNIHIKER K10 firmware (ESP-IDF; USB console, LCD terminal, keys, RGB LEDs)
tests/test_core.c         host unit tests for the core
tools/fetch_vendor.sh     fetches the parts of ST's STM32CubeH5 the firmware needs
```

## How it works

- **Apps** fill in a `deck_app_t` (`init`, `enter`, `tick`, `event`, `exit`)
  and are listed in `apps/apps.c`. The first entry is the launcher.
- **Events** (button, key, and reserved touch, gesture and keyword types) go
  through a lock-free queue to whichever app is in front.
- **One-button control** works on every board: a short press goes to the app;
  a long press means "home". In the launcher, short press moves the cursor
  and long press opens the app.
- **Shell** on the serial console: `help`, `apps`, `run <app>`, `home`,
  `led`, `btn [long]`, `stats`, `version`, `reboot`.
- **Telemetry** counts loop rate, events, drops, app switches and the slowest
  app tick, so any app can show what is happening under the hood.

The main loop is a cooperative super-loop for now. ThreadX comes in with
the display (LVGL) and Ethernet services.

## Build and try it on the Mac (no board needed)

```
make test      # unit tests
make run       # DeckOS in your terminal; type 'help', 'btn', 'btn long', 'run ledlab'
```

## Build the H573I-DK firmware

One-time setup:

```
brew install --cask gcc-arm-embedded   # arm-none-eabi-gcc
./tools/fetch_vendor.sh                # about 50 MB of ST drivers into third_party/
```

Then:

```
make h573      # -> ports/h573i_dk/build/deckos.{elf,hex,bin}
```

A prebuilt image is in `ports/h573i_dk/prebuilt/` if you want to skip the build.

## Flash it

Option 1, drag and drop (no CubeProgrammer): plug the board's ST-LINK USB-C
port into the Mac. A drive called something like `DIS_H573I` appears. Copy
`deckos.bin` onto it; the board reprograms and restarts by itself.

Option 2, CubeProgrammer (uses the copy bundled in STM32CubeIDE):

```
make flash-h573
```

Mac caveat: some Apple Silicon USB-C ports cannot talk to STLINK-V3 probes
reliably (ST FAQ: "Possible communication failure between STLINK-V3 and some
recent computers"). If flashing fails with `DEV_USB_COMM_ERR`, connect
through a USB 3.0 hub or dock. See the bring-up log in the plan doc.

## UNIHIKER K10

The K10 flashes over its own USB-C port (the ESP32-S3's native USB), so no
ST-LINK is involved. DeckOS output is mirrored on the screen as a green
terminal.

| DeckOS | K10 |
| --- | --- |
| button 0 (short: act, long: home) | A |
| button 1 | B |
| led0, led1, led2 | the three RGB LEDs (cyan, amber, magenta) |
| led3 | user LED |
| console | USB-C, 115200 (any baud works on native USB) |

Flash the prebuilt image (needs `esptool`: `pip3 install esptool`, or use your ESP-IDF environment):

```
python3 -m esptool --chip esp32s3 -p /dev/cu.usbmodem* write-flash 0x0 ports/k10/prebuilt/deckos_k10_merged.bin
```

If it won't connect, hold BOOT while plugging in the USB cable to enter
download mode, flash, then press RST.

Build from source with ESP-IDF 5.5:

```
. ~/.espressif/<your idf>/esp-idf/export.sh    # or wherever your ESP-IDF lives
cd ports/k10
idf.py set-target esp32s3
idf.py build flash monitor
```

Notes: the screen uses ESP-IDF's built-in ST7789 driver, whose basic
command set matches the K10's ILI9341. If colours look wrong, switch to the
`espressif/esp_lcd_ili9341` component. Pin map and sources are in
`ports/k10/main/k10_board.h`.

## Talk to it

```
ls /dev/tty.usbmodem*
screen /dev/tty.usbmodemXXXX 115200    # quit: Ctrl-A then K
```

Press the black reset button to see the boot banner. Try `apps`,
`run ledlab`, press the blue USER button to change patterns, hold it to go
home, then `stats`.

## Next steps

1. ThreadX plus the 240x240 LCD and touch through LVGL: a real launcher screen.
2. Ethernet (NetX Duo): the shell over TCP.
3. microSD (FileX): settings and logs.
4. K10: Wi-Fi shell, offline voice commands as keyword events, camera preview.
5. Port to the STM32N6570-DK: add `ports/n6570_dk/` and the camera and NPU services.
6. Security co-processor role on the H573: key storage and signed updates.

## Licences

DeckOS code in `core/`, `apps/`, `ports/host/`, `ports/k10/` (except the
font), `tests/` and `tools/` is the project's own. `ports/k10/main/font8x8_basic.h`
is Daniel Hepper's public-domain 8x8 font. Files copied from ST's STM32CubeH5 example
(`ports/h573i_dk/Inc/stm32h5xx_hal_conf.h`, `stm32h573i_discovery_conf.h`,
`Src/system_stm32h5xx.c`, `Startup/`, the linker script) keep ST's licence
headers. `third_party/` is fetched, not committed.
