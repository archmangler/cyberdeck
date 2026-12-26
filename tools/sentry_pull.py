#!/usr/bin/env python3
"""Download the K10 sentry's photos to this computer as they are taken.

    python3 tools/sentry_pull.py 192.168.1.42
    python3 tools/sentry_pull.py 192.168.1.42 --out ~/Pictures/sentry --every 10
    python3 tools/sentry_pull.py 192.168.1.42 --once

Needs "web on" and a deck password ("passwd ...") on the K10. The password
is asked for once, or read from the DECK_PASSWORD environment variable.
Photos are saved as <date>_<time>_<number>_<trigger>.jpg and never
downloaded twice. Standard library only.
"""
import argparse
import base64
import getpass
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request


def fetch(url, auth, timeout=15):
    req = urllib.request.Request(url, headers={"Authorization": auth})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return r.read()


def file_name(shot):
    when = re.sub(r"[^0-9A-Za-z+-]+", "_", shot["when"]).strip("_")
    return f"{when}_{shot['id']:05d}_{shot['why']}.jpg"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host", help="the K10's address, e.g. 192.168.1.42")
    ap.add_argument("--out", default="sentry-photos", help="folder for the photos (default: ./sentry-photos)")
    ap.add_argument("--every", type=float, default=10, help="seconds between checks (default 10)")
    ap.add_argument("--once", action="store_true", help="download what is there and stop")
    a = ap.parse_args()

    pw = os.environ.get("DECK_PASSWORD") or getpass.getpass("deck password: ")
    auth = "Basic " + base64.b64encode(f"deck:{pw}".encode()).decode()
    out = os.path.expanduser(a.out)
    os.makedirs(out, exist_ok=True)
    base = f"http://{a.host}"
    have = {int(m.group(1)) for f in os.listdir(out) if (m := re.search(r"_(\d{5})_[a-z]+\.jpg$", f))}
    print(f"saving to {out}, {len(have)} photos already there. Ctrl-C to stop.")

    while True:
        try:
            info = json.loads(fetch(base + "/sentry.json", auth))
            for shot in sorted(info["shots"], key=lambda s: s["id"]):
                if shot["id"] in have:
                    continue
                data = fetch(f"{base}/sentry/shot.jpg?id={shot['id']}", auth)
                path = os.path.join(out, file_name(shot))
                with open(path, "wb") as f:
                    f.write(data)
                have.add(shot["id"])
                print(f"photo {shot['id']}: {shot['why']}, {shot['when']} -> {path}")
        except urllib.error.HTTPError as e:
            if e.code in (401, 403):
                sys.exit("the K10 refused the password (or none is set: run passwd on the K10)")
            print(f"K10 answered {e.code}, retrying")
        except (urllib.error.URLError, OSError, ValueError) as e:
            print(f"cannot reach {a.host} ({e}), retrying")
        if a.once:
            break
        time.sleep(a.every)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
