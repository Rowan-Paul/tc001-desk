# TC001 desk display

Read `README.md` first: it covers the parts, setup, updating and the pages.

- Show a preview image (`.venv/bin/python preview.py out.png "<page spec>" ...`) before
  changing what the display shows, and offer options when the design is a matter of
  taste. Labels on the display must be readable words, not abbreviations.
- Change the firmware with `python3 update.py` (over Wi-Fi, with rollback). Use
  `./flash.sh` only when the clock can't be reached; never `pio run -t upload`.
- After editing `desk.py`, restart it: `launchctl kickstart -k gui/$(id -u)/local.tc001-desk`.
- Only talk to the clock that `desk.py` finds. Other pixel clocks on the same network
  belong to other people.
- The clock speaks plain HTTP. Don't send it meeting titles, and keep PR text to what
  the review page needs. `desk.log` holds PR titles and stays out of git.
- Never print `secrets.ini` or `ota_private.pem`.
