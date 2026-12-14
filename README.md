# TC001 desk display

Custom firmware for a Ulanzi TC001 pixel clock plus a Mac script that feeds it.
The clock shows the time next to
the Claude and Codex session usage, with further pages for the next train, the clock's battery and PRs waiting
for your review.
PRs that request your review can be approved or rejected with the clock's buttons.

## Parts

- `src/main.cpp`: the firmware. It only serves HTTP (`/state`, `/data`, `/pr`,
  `/result`); it never calls out, so it works from a guest network.
- `desk.py`: runs on the Mac, pushes data every 2 seconds and gets the buttons back in
  the answer.
- `secrets.ini`: shared API token, compiled into the firmware and read by
  `desk.py`. Not in git. Create it with a `[secrets]` section and a `token` key.
  An optional `morgen_key` (from platform.morgen.so, Developers API) enables the
  meeting countdown on the clock page.
- `ota_private.pem`: signs firmware updates. Not in git. On a fresh clone make a new
  pair and flash once over USB:
  `openssl ecparam -name prime256v1 -genkey -noout -out ota_private.pem`, then put
  the output of `openssl ec -in ota_private.pem -pubout` in `src/ota_pubkey.h`.
- `battery.csv`: one battery reading a minute from `desk.py` (time, pin millivolts,
  brightness, display on). The clock reports the battery pin voltage; `desk.py` turns
  it into a percentage between `BATTERY_EMPTY_MV` and `BATTERY_FULL_MV`. To recalibrate,
  let the clock run flat off USB: the last reading before it disappears is empty. Not in git.
- `backup/`: the stock firmware dump, for restoring the clock. Not in git.

## Setup

```
python3 -m venv .venv
.venv/bin/pip install platformio esptool pyserial pillow
./flash.sh
python3 desk.py
```

## Updating the firmware

Over Wi-Fi, no cable needed:

```sh
python3 update.py             # build, sign, upload, check the new version took
python3 update.py --rollback  # put the previous version back
```

What keeps a bad update from leaving the clock dead:

- **Signed**: the clock only accepts firmware signed with `ota_private.pem` (not in
  git; its public half is `src/ota_pubkey.h`). Lose that file and you need one USB
  flash with a new key pair.
- **Two slots**: an update goes into the spare slot; the running version stays.
- **Probation**: a new version is only kept once the Mac has reached it with the
  token. If it crashes, hangs, or isn't reached within 3 minutes, the clock boots
  the previous version again by itself.
- **By hand**: `update.py --rollback`, or hold the left and right button for 8
  seconds (display shows `BACK`).
- **Last resort**: `./flash.sh` over USB, which also works on a clock that no longer
  starts, and the stock firmware backup below.

Not covered: a version that passes probation but has a broken update handler *and*
broken buttons can only be replaced over USB.

`flash.sh` builds and flashes over USB. Use it instead of `pio run -t upload`: it silences
the buzzer during the flash and retries when the chip starts download mode with the
wrong flash voltage, which this board does now and then.

The clock remembers the last five Wi-Fi networks it was set up on and joins the
strongest one in range, at boot and again when the connection drops (display shows
`WIFI`). With none in range it shows `SETUP` and opens a `TC001-Setup` access point:
join it, open `http://192.168.4.1` and enter the new network, which is then
remembered too. The access point closes after 3 minutes to look for known networks
again, then reopens.

`desk.py` finds the clock by itself. It first tries the addresses the clock had
before (kept in `.clock-addresses`), then asks every address on the Mac's own
network for `/state`; the token is only sent once the clock has been recognised.
After five failed calls in a row it searches again, so it follows the clock to
another network. While the clock stays missing it searches less and less often,
down to once every 10 minutes. `--host <address>` skips the search, which you need
when the clock is on a different subnet than the Mac.

`desk.py` starts at login through `~/Library/LaunchAgents/local.tc001-desk.plist`,
which also restarts it if it stops and writes to `desk.log`. The plist holds the
path of this folder: after moving the folder, change the paths in it and reload.

```sh
launchctl kickstart -k gui/$(id -u)/local.tc001-desk   # restart, e.g. after editing desk.py
launchctl bootout gui/$(id -u)/local.tc001-desk        # stop until the next login
```

`desk.py` needs the `gh` CLI, logged in. Add `--dry-run` to never post a review.

## Buttons

- Desk: left/right switch page; pages never change by themselves. A blinking top-right pixel means a PR waits for
  review; middle opens it.
- Brightness: on the battery page, middle opens it; left = dimmer, right = brighter,
  middle = save. It also saves by itself after 8 seconds.
  One step below the dimmest is AUTO, which follows the light sensor (blue sun).
- The display switches off at 18:00 (`OFF_HOUR` in `src/main.cpp`) and the clock goes
  to sleep with Wi-Fi off, to save the battery. Any button wakes it for the rest of
  the day; it needs a few seconds to rejoin Wi-Fi. Otherwise it sleeps until 07:00
  and then looks for `desk.py` for a minute every 10 minutes, so in the morning it
  can take up to 10 minutes to come back (or press a button). While it sleeps it
  can't be reached, also not for a firmware update. The clock gets the time from
  `desk.py`.
- Review: left = thumbs up (approve), right = thumbs down (request changes),
  middle = confirm. Middle without a selection goes back to the desk.

## Pages

Usage numbers are the percent used of the current 5-hour session; they turn red
from 90%.

| Page | Meaning | Source |
|---|---|---|
| clock + two numbers | home page: the time, hours in white and minutes in grey; the orange number is the Claude session, the green one the Codex session | the Mac's clock, T3 Code provider logs in `~/.t3`, `~/.codex/sessions` |
| `REVIEW` | open PRs requesting your review; hidden when there are none | `gh search prs` |
| time + countdown | the current time. Before 16:00: the time until your next meeting from Morgen, behind a calendar icon, in blue (amber in the last 10 minutes; a bare number is minutes, `3h` is hours, from 100 minutes up). From 16:00: behind a red steam locomotive, in yellow, the minutes until the next train from Nijmegen Dukenburg to Zutphen or Arnhem | `rijdendetreinen.nl` departure board (undocumented) |
| battery + sun | the clock's battery level and display brightness, in percent; the middle button opens brightness here | the clock's own `/state` |

`preview.py` renders pages to a PNG, to judge a design before flashing. It needs
`pip install pillow` in the venv.

## Restore the stock firmware

```
.venv/bin/esptool.py --port /dev/cu.usbserial-110 --baud 230400 write_flash 0x0 backup/ulanzi-stock-1.7.6-4M.bin
```

Hardware reference: https://github.com/rroels/ulanzi_tc001_hardware
