#!/usr/bin/env python3
"""Build the K10's speech clips: words and short phrases the K10 strings
together to speak ("Computer, report").

    python3 tools/make_voice.py            # needs espeak-ng and ffmpeg

Each entry below is synthesised with eSpeak NG, resampled to 16 kHz,
trimmed, normalised and stored as 8-bit mu-law in
ports/k10/main/voice/clips.bin, with an index in clips.h. The output is
committed, so building the firmware does not need eSpeak. To use another
voice, change VOICE (any eSpeak NG voice) or replace synth() with another
engine; the K10 side only sees the clips.
"""
import os
import struct
import subprocess
import sys
import tempfile
import wave

VOICE = ["-v", "en-us+f3", "-s", "150", "-p", "45"]
RATE = 16000
PEAK = 22000  # the K10 scales this down by its volume setting

# (C name, text to say). Order is free; names become K10_SAY_<NAME>.
VOCAB = [
    # numbers: composed at run time
    *[(f"N{i}", w) for i, w in enumerate(
        "zero one two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen "
        "sixteen seventeen eighteen nineteen".split())],
    *[(f"N{t}0", w) for t, w in zip(range(2, 10), "twenty thirty forty fifty sixty seventy eighty ninety".split())],
    ("HUNDRED", "hundred"), ("THOUSAND", "thousand"), ("POINT", "point"), ("MINUS", "minus"), ("OF", "of"),
    # units
    ("DEGREES", "degrees"), ("PERCENT", "percent"), ("LUX", "lux"), ("KILOBYTES", "kilobytes"),
    ("MEGABYTES", "megabytes"), ("MILLISECONDS", "milliseconds"), ("HOURS", "hours"), ("HOUR", "hour"),
    ("MINUTES", "minutes"), ("MINUTE", "minute"), ("SECONDS", "seconds"), ("DAYS", "days"), ("DAY", "day"),
    ("PHOTOS", "photos"), ("PHOTO", "photo"),
    # report sections
    ("STATUS_REPORT", "Status report."), ("END_OF_REPORT", "End of report."),
    ("ALL_NOMINAL", "All systems nominal."), ("WARNINGS", "Warnings."), ("WARNING", "Warning."),
    ("K10", "K ten."), ("UPTIME", "Uptime"), ("CHIP_TEMPERATURE", "Chip temperature"),
    ("NETWORK", "Network."), ("WIFI_CONNECTED", "Wi-Fi connected,"), ("WIFI_DOWN", "Wi-Fi not connected."),
    ("SIGNAL_STRONG", "signal strong."), ("SIGNAL_FAIR", "signal fair."), ("SIGNAL_WEAK", "signal weak."),
    ("TIME_SYNCED", "Internet time synchronised."), ("TIME_NOT_SYNCED", "Internet time not synchronised."),
    ("STATUS_PAGE_ON", "Status page on."),
    ("LINK_UP", "Deck link up."), ("LINK_DOWN", "Deck link down."), ("LINK_OFF", "Deck link off."),
    ("PEER", "Peer:"), ("ROUND_TRIP", "Round trip"),
    ("BOARD_SIMULATOR", "the simulator."), ("BOARD_H573", "the H five seven three."), ("BOARD_N6", "the N six."),
    ("BOARD_OTHER", "an unknown board."),
    ("CAMERA_ONLINE", "Camera online."), ("CAMERA_OFFLINE", "Camera offline."),
    ("SENTRY_ARMED", "Sentry armed."), ("SENTRY_OFF", "Sentry off."), ("TAKEN", "taken."),
    ("VISION", "Vision:"), ("PERSON", "person"), ("FACE", "face"), ("CAT", "cat"), ("DOG", "dog"),
    ("DETECTED", "detected."), ("NOTHING_DETECTED", "nothing detected."), ("VISION_OFF", "Vision off."),
    ("ENVIRONMENT", "Environment."), ("TEMPERATURE", "Temperature"), ("HUMIDITY", "Humidity"),
    ("LIGHT", "Light"), ("BOARD_MOVING", "The board is moving."), ("SENSORS_OFFLINE", "Sensors offline."),
    ("MEMORY", "Memory."), ("INTERNAL", "Internal"), ("EXTERNAL", "External"), ("FREE", "free."),
    ("STORAGE", "Storage."), ("SETTINGS", "Settings"), ("USED", "used."), ("PHOTO_SLOTS", "photo slots used."),
    ("NO_CARD", "No memory card."),
    ("BATTERY_NONE", "Battery monitor not fitted. Running on external power."),
    ("MEMORY_LOW", "internal memory low."), ("CHIP_HOT", "chip temperature high."),
    ("NO_WIFI_WARN", "no Wi-Fi."), ("CAMERA_WARN", "camera offline."), ("SENSOR_WARN", "sensors offline."),
    ("LINK_WARN", "deck link down."),
    ("READY", "Ready."),
]


def synth(text, path):
    raw = path + ".raw.wav"
    subprocess.run(["espeak-ng", *VOICE, "-w", raw, text], check=True)
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", raw, "-ar", str(RATE), "-ac", "1", "-sample_fmt", "s16", path],
                   check=True)
    os.remove(raw)


def read_samples(path):
    with wave.open(path) as w:
        data = w.readframes(w.getnframes())
    return list(struct.unpack(f"<{len(data) // 2}h", data))


def trim(s, thr=300, pad=int(RATE * 0.02)):
    idx = [i for i, v in enumerate(s) if abs(v) > thr]
    if not idx:
        return s
    return s[max(0, idx[0] - pad): min(len(s), idx[-1] + pad)]


def mulaw(v):
    BIAS, CLIP = 0x84, 32635
    sign = 0x80 if v < 0 else 0
    v = min(abs(v), CLIP) + BIAS
    exp = 7
    while exp > 0 and not (v & (1 << (exp + 7))):
        exp -= 1
    mant = (v >> (exp + 3)) & 0x0F
    return ~(sign | (exp << 4) | mant) & 0xFF


def main():
    out_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "ports", "k10", "main", "voice")
    os.makedirs(out_dir, exist_ok=True)
    names = [n for n, _ in VOCAB]
    if len(set(names)) != len(names):
        sys.exit("duplicate names in VOCAB")
    blob, index = bytearray(), []
    with tempfile.TemporaryDirectory() as tmp:
        for name, text in VOCAB:
            p = os.path.join(tmp, name + ".wav")
            synth(text, p)
            s = trim(read_samples(p))
            peak = max(1, max(abs(v) for v in s))
            s = [int(v * PEAK / peak) for v in s]
            index.append((name, len(blob), len(s), text))
            blob += bytes(mulaw(v) for v in s)
    with open(os.path.join(out_dir, "clips.bin"), "wb") as f:
        f.write(blob)
    with open(os.path.join(out_dir, "clips.h"), "w") as f:
        f.write("/* Generated by tools/make_voice.py: do not edit. eSpeak NG voice "
                f"{' '.join(VOICE)}, {RATE} Hz mu-law. */\n#pragma once\n#include <stdint.h>\n\n")
        f.write("typedef enum {\n")
        for name, *_ in index:
            f.write(f"    K10_SAY_{name},\n")
        f.write("    K10_SAY_COUNT\n} k10_say_t;\n\n")
        f.write("static const struct { uint32_t offset, len; const char *text; } k10_clips[K10_SAY_COUNT] = {\n")
        for name, off, n, text in index:
            f.write(f"    {{{off}, {n}, \"{text}\"}},\n")
        f.write("};\n")
    secs = sum(n for _, _, n, _ in index) / RATE
    print(f"{len(index)} clips, {secs:.1f} s, {len(blob) // 1024} KB")


if __name__ == "__main__":
    main()
