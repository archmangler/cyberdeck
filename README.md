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
core/include/deck_link.h  deck link: board-to-board protocol (events, remote commands, telemetry)
core/include/deck_crypto.h SHA-256, HMAC and ChaCha20-Poly1305 for the link
core/include/deck_panel.h  status page text: the linked board's sensors and link health
core/src/                 the portable core (no hardware code)
apps/                     launcher, sysinfo, ledlab, and the app table (apps.c)
ports/host/               runs DeckOS in a macOS or Linux terminal (link over TCP or serial)
ports/h573i_dk/           STM32H573I-DK firmware (clock, BSP, UART console, LCD, link)
ports/k10/                UNIHIKER K10 firmware (ESP-IDF; USB + telnet console, LCD, camera, mic, voice, Wi-Fi, link)
tests/test_core.c         host unit tests for the core
listen/                   microphone detectors: sound tripwire, ultrasonic beacons
net/                      outside network on lwIP: DHCP, DNS, internet time, ping
tools/fetch_vendor.sh     fetches lwIP and the parts of ST's STM32CubeH5 the firmware needs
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
  `led`, `btn [long]`, `stats`, `version`, `reboot`, `log`.
- **Operations log** (`deck_log()`): short, timestamped entries for boots,
  app switches, buttons, LED changes, commands, intents and link events, kept
  in a RAM ring (256 entries; 32 on the K10) and lost on reset. `log [<n>|all|clear]`
  prints it; `!` marks a warning, `*` an error. Commands added by boards and
  apps are logged by name only, because their arguments can hold passwords.
- **Telemetry** counts loop rate, events, drops, app switches and the slowest
  app tick, so any app can show what is happening under the hood.

The main loop is a cooperative super-loop for now. ThreadX comes in with
the display (LVGL) and Ethernet services.

## Build and try it on the Mac (no board needed)

```
make test      # unit tests
make test-listen  # microphone detectors with made-up sounds
make test-net  # network code against a fake network (run tools/fetch_vendor.sh first)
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

If CubeProgrammer stops with `Fail to read NVM Size`, connect with `mode=UR`
(as `make flash-h573` does) instead of `mode=HOTPLUG`. If the board starts in
ST's bootloader (silent console), slide the BOOT0 switch away from the RESET
button and press RESET.

### The H573I-DK screen

The 240x240 LCD shows the operations log, green for normal, amber for warnings
and red for errors. Once a board has linked, the deck status page sits above
it: the peer's name and how long it has been linked, its temperature, humidity,
light and pose, the link's round-trip time and damaged frames, and the age of
the readings. Lines turn amber when the link is lost, the readings are over
15 s old (they are then hidden), or a frame was damaged in the last minute.
The `screen` command controls it:

| Command | Does |
| --- | --- |
| `screen auto` | status page once a board has linked, else the log (default) |
| `screen status` | status page above the log |
| `screen log` | the log alone |
| `screen console` | mirror of the serial console, including anything typed |
| `screen rotate` | turn the picture by a quarter turn, until the next reset |
| `screen dump` | print the screen's text on the console |
| `screen check` | redraw, read pixels back from the panel and compare them |

To change the default orientation, edit `orientation` in
`ports/h573i_dk/Src/h573_screen.c`.

### The H573I-DK's Ethernet port

The H573I-DK is meant to be the deck's only door to outside networks. Plug a
cable into CN8 and it gets an address by DHCP, then the internet time.

```
net                  state, address, router, blocked packets
net off | on         ignore the cable, or use it (on after every reset)
net lookup <name>    the address of a name
net sync             ask for the internet time now
ping <host> [count]
```

Nothing listens on the network. Only answers to the board's own requests get
in; everything else sent to it, pings included, is dropped without a reply,
counted by `net` and logged as `NET blocked ...` (one line a minute at most).
There is no IPv6, TCP or forwarding in the build. Internet time (SNTP) is not
authenticated: an answer must match our request, and a jump of more than 10 s
is logged as a warning. The time zone comes from the linked K10.

### The H573I-DK's microphone

Two detectors, each switched on by itself and off after every reset:

```
listen                       what is on, levels, counts
listen tripwire on | off     a sudden loud sound
listen beacon on | off       near-ultrasonic tracking beacons, no time limit
listen sens <1-9>            tripwire sensitivity (5 after a reset)
listen meter [seconds]       strongest tone from 17.5 to 21 kHz, once a second
```

While the microphone runs, the blue LED (LD4) stays lit whatever else drives
the LEDs, and the screen's top line reads `MIC LIVE` in amber. Otherwise the
microphone has no clock and is asleep. Sound is reduced to levels and a tone
frequency as it arrives; it is never stored, printed or sent. This is enforced
by the firmware, not by hardware.

- **Tripwire:** logs a jump well above the usual loud moments in the room. The linked K10
  says "Warning." and takes a photo. The K10 announces its own beeps and speech
  over the link so they do not count, for two minutes at most.
- **Beacon detector:** logs a clear tone from 17.5 to 21 kHz that jumps between
  pitches or switches on and off. Steady or drifting whines and jingling keys
  do not count; after five seconds of one it looks past it for beacons beneath.
  Heard on the board from 17.5 to 20.5 kHz. It cannot see beacons hidden in wideband noise or made of very
  short pulses, and hearing nothing does not prove there is none.

Over an open link (no key) the peer can turn detectors off but not on.

### Power down

| Say, after "Computer" | Type on the K10 | What sleeps |
|---|---|---|
| "power down" | `power down` | the K10; the H573I-DK stays on guard |
| "power down everything" | `power down all` | both, the H573I-DK first |

By voice, "confirm" must follow. For both boards the link must be secured, and
the H573I-DK must agree, or nothing sleeps. `power down` on the H573I-DK's own
console works too.

This is sleep, not a power cut: LEDs wired to the supply stay on. Hold A or B
for a second to wake the K10, press the blue button to wake the H573I-DK, or
reset either. Waking is a restart: settings and the link key stay, photos and
logs in memory are lost, detectors are off. The K10's USB port does not answer
while it sleeps, though a computer may still list it: wake it before flashing. With the K10 asleep, the H573I-DK's detectors still log, but nobody
says "Warning." or takes a photo.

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

This image also blanks the K10's saved settings (Wi-Fi, passwords, link key).
To update a K10 and keep them, build from source and write only the program:
`esptool ... write-flash 0x10000 ports/k10/build/deckos_k10.bin`.

If it won't connect, hold BOOT while plugging in the USB cable to enter
download mode, flash, then press RST.

Build from source with ESP-IDF 5.5. The camera driver is fetched once
into `ports/k10/components/` (not committed):

```
. ~/.espressif/<your idf>/esp-idf/export.sh    # or wherever your ESP-IDF lives
cd ports/k10
./fetch_components.sh        # camera driver, ESP-SR and ESP-DL (about 170 MB)
idf.py set-target esp32s3
idf.py build flash monitor
```

### K10 apps

The launcher lists them; press A to move, hold A to open, hold A again to come home.

| App | What it does | Keys | Shell |
| --- | --- | --- | --- |
| camera | live view from the GC2145, 240x240 crop, FPS shown | A freeze, B flip | `cam`, `cam flip`, `cam mirror`, `cam swap` (if colours look wrong), `cam exposure <0-255>` |
| listen | mic level meter; loud sounds (a clap) become keyword events and flash the LEDs | A reset counts, B trigger level (-10 to -50 dB) | `mic`, `mic threshold <dB>` |
| voice | offline voice control: say "Computer", then a command (list below) | A listen now (skip the wake word), B voice on/off | `voice`, `voice commands`, `voice on\|off`, `voice listen` |
| wifi | network status and scan | A scan, B status | `wifi scan`, `wifi join <name> [password]`, `wifi off`, `telnet on\|off` |
| env | temperature, humidity, light, pose and motion, large on screen; readings every 2 s | A log to console on/off, B °C/°F | `env`, `env f`, `env c` |
| vision | live camera with on-device detection boxes (person, face, cat or dog), time per frame and fps | A next model, B take a photo | `vision`, `vision person`, `vision once` |
| sentry | security / wildlife camera: photos on motion, light change, shake, sound or a timer; motion meter; screen sleeps after 30 s when armed | A arm/disarm, B take a photo (first press wakes the screen) | `sentry ...` (see below) |
| sysinfo | diagnostics: board, clock, loop health | press to refresh | `stats` |
| ledlab | diagnostics: LED and button check | press: next pattern | `led` |

Voice control runs in the background in every app, entirely on the K10
(Espressif's ESP-SR: WakeNet9 "Computer" wake word, MultiNet7 English
commands; no network). Say "Computer", wait for the magenta LED, then say
one of: "go home", "open camera", "open sound meter", "open network",
"system info", "open light lab", "lights on", "lights off", "connect" (turns on the deck link over Wi-Fi
and shows the address to connect to), "disconnect", "reboot" (then "confirm" within 8 s, no need to say
"Computer" again), "remote control", "local control", "temperature", "humidity", "light
level", "sensors", "show commands". The speaker answers: a short beep when it hears
"Computer", a rising pair when a command worked, a falling pair when it
failed or wasn't understood. `voice commands`
lists every accepted phrase. Results also reach the app in front as `DECK_EV_KEYWORD`
events (source 1; arg 0 = wake word, otherwise the command number), so an
app can add its own reactions. The command list is in
`ports/k10/main/k10_voice.c`: add a line, rebuild, and MultiNet7 learns
the new phrase from its spelling.

Network checks, from the USB console, telnet or `link run`: `net` (IP,
gateway, DNS server, signal), `ping <host> [count]`, `traceroute <host>`,
`nslookup <host>`. A quick fault-finding order: `ping` the gateway that `net`
shows (Wi-Fi and router), then `ping 1.1.1.1` (internet), then `nslookup
example.com` (DNS). The deck pauses while they wait for replies.

The Wi-Fi commands work from any app. `wifi join "My Network" password`
saves the network in the K10's flash and rejoins it at every boot.
`telnet on` (also saved) opens the same shell on TCP port 23:
`nc <k10-ip> 23` or `telnet <k10-ip>`. Telnet asks for the deck password,
which you set once on the K10's own console with `passwd <password>` (6+
characters; stored only as a salted hash). Three wrong tries disconnect.
Telnet is still not encrypted, so someone watching your network could read
the password: use it on a network you trust.

### The K10 as the deck's network gateway

- **Internet time.** Once on Wi-Fi the K10 sets its clock from
  pool.ntp.org. `date` shows it (on every board), `timezone +7` or
  `timezone -5:30` sets the offset (saved; UTC+7 by default). The K10 shares
  the time with linked boards every minute, so boards without a network know
  the time too. The host simulator uses the Mac's clock.
- **Status page.** `web on` (saved) serves a read-only page at
  `http://<k10-ip>/`: time, uptime, front app, loop rate, memory, Wi-Fi,
  link and the linked board's telemetry. It refreshes every 5 s.
  `/status.json` has the same data for scripts. It has no controls, so it
  needs no password, but anyone on your network can read it.
- **Sensors as deck telemetry.** The K10's AHT20 (temperature, humidity),
  LTR-303 (light) and SC7A20H (accelerometer) are read every 2 s. They show
  in the env app, `env`, the status page and `/status.json`, and ride along
  in the link telemetry (`temp= rh= lux= pose= moving=`), so the linked
  board sees them in its `link` status. Moving the K10 posts a
  `DECK_EV_USER` event with source `DECK_SRC_MOTION`.
- **Sentry / wildlife camera.** `sentry on` (or "Computer, start sentry")
  arms it; the setting is saved, so it re-arms after a power cut. Twice a
  second it compares the picture with a slowly updated background and takes
  a JPEG photo (320x240) when something moves. Other triggers: the lights
  change, the K10 is moved (tamper), a loud sound, or a time-lapse timer.
  The last 40 photos stay in memory (lost on reboot). Each photo is printed
  on the console and sent over the link as a `DECK_SRC_SENTRY` event.
  - `sentry` status, `sentry on|off`, `sentry snap` (photo now),
    `sentry list`, `sentry clear`
  - `sentry sens 1-9` motion sensitivity (default 5; higher catches smaller
    movement), `sentry cooldown 5` seconds between photos,
    `sentry every 10` a photo every 10 minutes (0 = off)
  - `sentry motion|light|shake|sound on|off` choose triggers (sound is off by
    default)
  - `sentry ai on` (or `sentry ai cat`) adds the AI filter: movement only
    makes a photo if the vision model finds a person, face, cat or dog in
    it, and the photo shows its boxes. Wind in the leaves is ignored.
  - With `web on`, `http://<k10-ip>/sentry` shows the photos and
    `/sentry/live.jpg` takes one now. These need the deck password (any user
    name), and are refused until one is set with `passwd`. Plain HTTP: use a
    network you trust.
  - On the Mac, `python3 tools/sentry_pull.py <k10-ip>` downloads new photos
    into `./sentry-photos` as they are taken.
  - The camera starts at boot and stays on: its DMA buffers need internal
    RAM, which the speech models and Wi-Fi also take, so starting it later
    can fail. If it still fails, `cam` prints the error and the largest free
    DMA block.
- **On-device vision (ESP-DL).** Four small int8 detection models from
  Espressif's ESP-DL are built in: person (pedestrian_detect), face
  (human_face_detect, the fastest), cat and dog (ESPDet Pico 224). One is
  loaded at a time and shared by the vision app, `vision once`, "Computer,
  what do you see" and the sentry's AI filter; `vision <model>` picks it
  (saved). When something appears the K10 prints it, sends a
  `DECK_SRC_VISION` link event (arg = how many) and adds `seen=person:1`
  to its telemetry. That is the hand-off point for the vision split: the K10
  does the always-on detection, and a bigger board (the N6) can fetch the
  photo and run heavier recognition.
- **Spoken status report.** "Computer, report" (or `report`) makes the K10
  speak a summary: uptime and chip temperature, Wi-Fi and internet time,
  the deck link and which board is on the other end, camera, sentry and
  vision, temperature, humidity and light, free memory, storage, power,
  then "all systems nominal" or a list of warnings. The text is printed
  too, and `link run report` from another board works. The K10 strings
  together about 110 recorded words and phrases (eSpeak NG voice, made by
  `tools/make_voice.py`, 1.4 MB in the app); numbers are composed from
  words. While it speaks, the voice recogniser ignores the microphone.
  `say volume 0-10` (saved), `say stop`, and `say status report 42` speaks
  any words from the vocabulary.
- **Network checks for the deck.** A linked board without Wi-Fi can use the
  K10's: `link run ping 1.1.1.1`, `link run nslookup example.com`.

Notes: the screen uses ESP-IDF's built-in ST7789 driver, whose basic
command set matches the K10's ILI9341. If colours look wrong, switch to the
`espressif/esp_lcd_ili9341` component. Pin map and sources are in
`ports/k10/main/k10_board.h`.

## Talk to it

```
ls /dev/tty.usbmodem*
screen /dev/tty.usbmodemXXXX 115200    # quit: Ctrl-A then K
```

Quit the simulator with `reboot`.

Press the black reset button to see the boot banner. Try `apps`,
`run ledlab`, press the blue USER button to change patterns, hold it to go
home, then `stats`.

## Deck link: boards talking to each other

The deck link joins two DeckOS boards over any byte stream: a UART, TCP or
a USB-serial adapter. The protocol lives in the portable core
(`core/include/deck_link.h`), so every port gets it. It carries:

- **hello**: who is on the other end (board and DeckOS version)
- **intents**: portable actions such as `open sysinfo`, with an OK/failed answer
- **events**: by default the K10's voice and clap events (`DECK_EV_KEYWORD`),
  so the K10 can be the deck's voice front end. Events from the peer arrive
  with `DECK_SRC_REMOTE` set in their source.
- **commands**: `link run <command>` runs a shell command on the peer and
  prints its output here
- **telemetry**: the peer's uptime, loop rate and front app, every 5 s
- **ping**: keepalive (the link drops after 6 s of silence) and round-trip time

Frames are COBS-encoded with a CRC-16 and end in a zero byte, so a receiver
resynchronises by itself after noise. Unknown message types are ignored, so
newer boards can add types without breaking older ones.

| Command | |
| --- | --- |
| `link` | status: transport, peer, round-trip time, peer telemetry, counters |
| `link run <command>` | run a command on the peer, e.g. `link run sysinfo`, `link run led 1 on` |
| `link do <intent>` | ask the peer to run an intent, e.g. `link do open sysinfo` |
| `link key` | is the link secured, and the key's id (never the key) |
| `link key gen` | make a new key here and show it once |
| `link key set <64 hex digits>` | use the other board's key |
| `link key clear` | remove the key: the link is open again |
| `link fwd keyword\|all\|off` | which local events go to the peer |
| `link send <type> <source> <arg>` | inject an event on the peer (testing) |
| `link tcp on\|off` | K10: accept a peer on TCP port 7777 (saved) |
| `link uart on\|off` | K10: UART1 on the edge connector (saved) |
| `link pins <tx> <rx>` | K10: UART GPIOs, default TX = P0 (GPIO1), RX = P1 (GPIO2) |

**Try it from your Mac over Wi-Fi.** Say "Computer, connect" to the K10
(or type `link tcp on` in its USB console); it shows its address on the
screen. "Computer, disconnect" turns it off again. On the Mac:

```
make host
./build/host/deckos_host --link <k10-ip>
```

Within a second both sides print `link: up`. Then try `link run sysinfo`,
or say "Computer, lights on" to the K10 and watch the event arrive on the
Mac. Two simulators can also talk to each other:
`./build/host/deckos_host --link-listen` in one terminal and
`./build/host/deckos_host --link localhost` in another.

**Wired.** For a UART between boards, connect K10 P0 (TX) to the other
board's RX, P1 (RX) to its TX, and the grounds together; use 3.3 V logic
only. Then run `link uart on`. On a Mac with a 3.3 V USB-serial adapter:
`./build/host/deckos_host --link-serial /dev/cu.usbserial-XXXX`. The P0/P1
GPIO numbers come from community references, not DFRobot's schematic, so
if nothing arrives, check them with `link pins`.

### The K10 as the deck's voice front end

Most voice commands are portable **intents** (`home`, `open <app>`,
`lights on`, `lights off`) that any DeckOS board can run. "Computer,
remote control" sends them over the deck link to the board at the other end;
"Computer, local control" brings them back to the K10. The choice is saved. The
other board runs the intent and answers, so the K10 beeps "done" or
"failed" for what happened over there. With no board linked, remote mode
falls back to the K10 itself. "connect", "disconnect", "reboot", "confirm", "remote control", "local
control", the sensor and sentry commands ("start sentry", "stop sentry",
"take a photo"), "report" and "show commands" always act on the K10.

**The security node by voice.** "Computer, security node ..." always goes to
the linked H573I-DK, whichever mode is chosen: "lights on", "lights off",
"go home", "system info", and "report" (or "status"), which the K10 speaks:
the node's uptime, round trip, and a warning if the link has no key or the node
has refused messages (the details are on the console). The K10 is the deck's
only listener for words: the H573I-DK's microphone understands none, so two
boards on one desk never both answer "Computer". `voice try security node report` runs any phrase
without speaking.

Try it with the simulator: "Computer, connect", start
`./build/host/deckos_host --link <k10-ip>` on the Mac, then "Computer,
remote control" and "Computer, system info": the Mac opens sysinfo and the K10
beeps "done". "Computer, open camera" fails (the simulator has no camera)
and the K10 beeps "failed". From any board's shell, `do <intent>` runs an
intent locally and `link do <intent>` asks the peer.

### Securing the link

Without a key the link is open: anyone who can reach the wires, or port 7777
after `link tcp on`, can run shell commands. Give both boards the same key:

1. On the H573I-DK's USB console: `link key gen`. It prints a `link key set ...`
   line, once.
2. Type that line on the K10's USB console.
3. `link` on either board should now say `secured`, with the same key id on
   both. The H573I-DK's status page shows `secured` too.

From then on both boards refuse any peer without the key. Messages are
encrypted and authenticated (ChaCha20-Poly1305); forged, repeated and
unkeyed messages are dropped, counted as "refused" and logged as `SEC`
warnings. Each connection uses fresh random numbers from both sides, so a
recording cannot be played back later, even after a restart. `link key`
changes are accepted only from a board's own USB console: not over the link,
and not while someone is logged in over telnet. The simulator keeps its key in
a file: `--link-key FILE`.

What it does not do: the key is stored unencrypted in each board's flash, so
someone holding a board can extract it; someone who learns the key can also
read recorded traffic; and nothing stops a person at the wires from cutting or
jamming them. The code is our own, checked against the published test vectors
and Apple's CryptoKit, but has had no independent review. The K10 only makes
keys while its Wi-Fi is on (its random generator needs the radio), so the
H573I-DK is the better place for `gen`.

### Wiring the H573I-DK to the K10

![Wiring: GND to GND, D0/RX to P0, D1/TX to P1](docs/link-h573-k10.svg)

| H573I-DK, underside | | K10 |
| --- | --- | --- |
| `GND` (CN13 pin 7) | to | `GND` |
| `D0/RX` (CN15 pin 1, PB11) | from | `P0` (GPIO1, TX) |
| `D1/TX` (CN15 pin 2, PB10) | to | `P1` (GPIO2, RX) |

Signals are 3.3 V. Leave the 3V3 pins unconnected: each board keeps its own
USB power. Then type `link uart on` on the K10 (saved). The H573I-DK's side is
on from boot; `link uart off` turns it off until the next reset, `link` shows
line errors, and `link uart test` links the board to itself with no wires,
which checks everything but the cable (`link uart on` ends it).

Until you set a key, whoever can reach the wire can run commands: see
"Securing the link".

## Next steps

1. ThreadX plus touch and LVGL on the 240x240 LCD (text log done): a real launcher screen.
2. N6 link transport, so it joins the H573 and K10 on the deck link.
3. microSD (FileX): settings and logs.
4. K10 roadmap on top of the link: voice front end for the whole deck, Wi-Fi gateway (time, status page), sensors into telemetry, sentry cam, small on-device vision models (all done), then the N6 side of the vision split, and the physical build.
5. Port to the STM32N6570-DK: add `ports/n6570_dk/` and the camera and NPU services.
6. Security co-processor role on the H573: key storage and signed updates.

## Licences

DeckOS code in `core/`, `apps/`, `ports/host/`, `ports/k10/` (except the
font), `tests/` and `tools/` is the project's own. `ports/k10/main/font8x8_basic.h`
is Daniel Hepper's public-domain 8x8 font. The ES7243E microphone init
sequence, camera tuning and sensor conversions come from the MIT-licensed
k10-lua firmware. ESP-DL and its detection models (MIT) and esp_new_jpeg
(Espressif licence) are fetched by `ports/k10/fetch_components.sh`, not
stored in this repo.
`ports/k10/components/` (Espressif's esp32-camera, esp_jpeg and esp-dsp,
Apache-2.0, and esp-sr, under the Espressif MIT licence, for use on Espressif
chips) is fetched, not committed. The prebuilt K10 image includes the
ESP-SR libraries and models. Files copied from ST's STM32CubeH5 example
(`ports/h573i_dk/Inc/stm32h5xx_hal_conf.h`, `stm32h573i_discovery_conf.h`,
`Src/system_stm32h5xx.c`, `Startup/`, the linker script) keep ST's licence
headers. `third_party/` is fetched, not committed.
