#!/usr/bin/env python3
"""Update the clock's firmware over Wi-Fi.

    python3 update.py              build, sign, upload, and check the new version took
    python3 update.py --rollback   put the previous version back

The clock only accepts firmware signed with ota_private.pem, and it keeps the previous
version: a new one that crashes, hangs, or can't be reached is replaced by the old one
within about three minutes. See "Firmware updates over Wi-Fi" in src/main.cpp.
"""
import argparse
import configparser
import hashlib
import http.client
import json
import subprocess
import sys
import time
import urllib.parse
import urllib.request

import desk

HERE = desk.HERE
FIRMWARE = HERE / ".pio/build/tc001/firmware.bin"
KEY = HERE / "ota_private.pem"
ROLLBACK_SECONDS = 240  # the clock gives up on a new version after 180


def state(host):
    try:
        with urllib.request.urlopen("http://%s/state" % host, timeout=3) as res:
            return json.load(res)
    except (OSError, ValueError):
        return None


def post(host, path, token):
    data = urllib.parse.urlencode({"token": token}).encode()
    with urllib.request.urlopen("http://%s%s" % (host, path), data=data, timeout=5) as res:
        return res.read()


def upload(host, token, image, signature):
    boundary = "tc001firmwareboundary"
    body = (("--%s\r\nContent-Disposition: form-data; name=\"firmware\"; filename=\"firmware.bin\"\r\n"
             "Content-Type: application/octet-stream\r\n\r\n" % boundary).encode()
            + image + ("\r\n--%s--\r\n" % boundary).encode())
    query = urllib.parse.urlencode({"token": token, "sig": signature, "size": len(image)})
    connection = http.client.HTTPConnection(host, timeout=180)
    connection.request("POST", "/update?" + query, body,
                       {"Content-Type": "multipart/form-data; boundary=" + boundary})
    response = connection.getresponse()
    return response.status, response.read().decode(errors="replace").strip()


def wait_for(host, seconds, done):
    """Poll /state until `done(state)` is true; the last state seen, or None on timeout."""
    deadline = time.time() + seconds
    while time.time() < deadline:
        now = state(host)
        if now and done(now):
            return now
        time.sleep(2)
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--host", help="clock IP or hostname; found automatically when left out")
    parser.add_argument("--rollback", action="store_true", help="switch back to the previous version")
    parser.add_argument("--no-build", action="store_true", help="upload the firmware as it was last built")
    args = parser.parse_args()

    config = configparser.ConfigParser()
    config.read(HERE / "secrets.ini")
    token = config["secrets"]["token"]

    host = args.host or desk.find_clock()
    before = host and state(host)
    if not before:
        sys.exit("clock not found; it has to be on the same network as this Mac")
    if "md5" not in before:
        sys.exit("the firmware on the clock is too old for Wi-Fi updates; flash once with ./flash.sh")

    if args.rollback:
        try:
            post(host, "/rollback", token)
        except urllib.error.HTTPError as error:
            sys.exit("clock refused: %s" % error.read().decode(errors="replace").strip())
        time.sleep(5)
        now = wait_for(host, 60, lambda now: now.get("md5") != before["md5"])
        if not now:
            sys.exit("the clock did not come back on another version")
        post(host, "/ping", token)
        print("back on the previous version (%s)" % now["md5"][:8])
        return

    if not args.no_build:
        build = subprocess.run([str(HERE / ".venv/bin/pio"), "run"], cwd=HERE, capture_output=True, text=True)
        if build.returncode:
            sys.exit(build.stdout[-3000:] + build.stderr[-3000:] + "\nbuild failed")
    image = FIRMWARE.read_bytes()
    md5 = hashlib.md5(image).hexdigest()
    if md5 == before["md5"]:
        print("the clock already runs this version (%s)" % md5[:8])
        return
    signature = subprocess.run(["openssl", "dgst", "-sha256", "-sign", str(KEY), str(FIRMWARE)],
                               capture_output=True, check=True).stdout.hex()

    print("uploading %d kB to %s ..." % (len(image) // 1024, host))
    status, answer = upload(host, token, image, signature)
    if status != 200:
        sys.exit("clock refused the update: %s. It keeps running the old version." % answer)

    # The new version is on probation until the Mac reaches it with the token.
    time.sleep(5)
    now = wait_for(host, ROLLBACK_SECONDS, lambda now: now.get("md5") in (md5, before["md5"]))
    if not now:
        sys.exit("the clock did not come back. Left alone it returns to the old version; "
                 "otherwise hold left+right for 8 seconds, or use ./flash.sh over USB.")
    if now["md5"] != md5:
        sys.exit("the new version did not start properly; the clock went back to the old one (%s)"
                 % before["md5"][:8])
    post(host, "/ping", token)
    now = wait_for(host, 20, lambda now: not now.get("pending"))
    if not now:
        sys.exit("the new version runs but was not confirmed; check the clock")
    print("updated: the clock runs %s and has confirmed it" % md5[:8])


if __name__ == "__main__":
    main()
