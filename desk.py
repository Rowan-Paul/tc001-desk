#!/usr/bin/env python3
"""Mac side of the TC001 desk display.

Feeds the clock the time, the Mac's CPU load (cat speed) and a set of pages: PRs to review
and how much of the current 5-hour session each AI subscription has used. PRs that request your review can be answered on the clock; the button
decision becomes a GitHub review through the `gh` CLI.

    python3 desk.py

The clock is found by itself: first at the addresses it had before, then by asking
every address on the Mac's network. `--host` skips the search.
"""
import argparse
import concurrent.futures
import configparser
import datetime
import ipaddress
import json
import os
import pathlib
import re
import subprocess
import time
import urllib.error
import urllib.parse
import urllib.request
import zoneinfo

HERE = pathlib.Path(__file__).resolve().parent
HOME = pathlib.Path.home()
FAST_SECONDS = 2    # CPU and button polling
SLOW_SECONDS = 60   # GitHub and usage figures
LOST_AFTER = 5       # failed calls in a row before looking for the clock again
SEARCH_SECONDS = 30  # pause after a search that found nothing; doubles up to SEARCH_MAX
SEARCH_MAX = 600
SCAN_LIMIT = 1024    # never ask more addresses than this
ADDRESSES = HERE / ".clock-addresses"  # where the clock was found before, newest first
# Battery pin voltage (after the board's divider) for 0% and 100%. The clock dies well
# before the cell is flat (likely its regulator, around 3.7 V). Set from battery.csv.
BATTERY_EMPTY_MV = 2030
BATTERY_FULL_MV = 2270  # on USB the pin reads about 2300
BATTERY_LOG = HERE / "battery.csv"  # one reading a minute, to calibrate the two above
CALENDAR_SECONDS = 300  # Morgen allows 300 points per 15 minutes; a list costs 10

AMBER, WHITE = "FF8C00", "C8C8C8"
MINUTE_GREY = "787878"  # as in the firmware
CLAUDE, CHATGPT = "D97757", "10A37F"
NS_YELLOW = "FFC917"
MEETING_BLUE = "4DA3FF"
TRAIN_RED = "E8342A"
TRAIN_BLUE = "4DA3FF"  # cab window
TRAIN_GREY = "C8C8C8"  # wheels
MEETING_AMBER = "FF8C00"
TRAIN_FROM_HOUR = 16  # the clock page counts down to a meeting before, to the train after

STATION = "nmd"  # Nijmegen Dukenburg
TRAIN_DESTINATIONS = ("Zutphen", "Arnhem")  # only trains that end here count

MODE_SENT = 3  # matches enum Mode in src/main.cpp
SPRITE_NONE, SPRITE_CAT, SPRITE_CLOCK = range(3)  # enum Sprite


def gh(*args):
    return subprocess.run(["gh", *args], capture_output=True, text=True)


def cpu_percent():
    out = subprocess.run(["ps", "-A", "-o", "%cpu="], capture_output=True, text=True).stdout
    total = sum(float(value) for value in out.split())
    return max(0, min(100, round(total / os.cpu_count())))


def search_prs(*filters):
    out = gh("search", "prs", "--state=open", "--json", "number,title,url,author",
             "--limit", "100", *filters)
    if out.returncode != 0:
        print("gh search failed:", out.stderr.strip())
        return None
    return json.loads(out.stdout)


def log_tail(path, size):
    with open(path, "rb") as handle:
        handle.seek(max(0, path.stat().st_size - size))
        return handle.read().decode("utf-8", "replace")


def newest(paths, count):
    return sorted(paths, key=lambda path: path.stat().st_mtime, reverse=True)[:count]


def claude_session():
    """Used percent of Claude's 5-hour session, from T3 Code's provider logs.

    Only as fresh as the last Claude turn that ran through T3 Code.
    """
    logs = (HOME / ".t3" / "userdata" / "logs" / "provider").glob("events.*.log")
    for path in newest(logs, 10):
        found = re.findall(r'"five_hour":\{"utilization":([\d.]+),"resetsAt":(\d+)',
                           log_tail(path, 300_000))
        if found:
            used, resets_at = found[-1]
            return 0 if int(resets_at) < time.time() else round(float(used) * 100)
    return None


def codex_session():
    """Used percent of the 5-hour ChatGPT/Codex limit, from the newest session log."""
    for path in newest((HOME / ".codex" / "sessions").glob("*/*/*/*.jsonl"), 5):
        found = re.findall(r'"primary":\{"used_percent":([\d.]+),"window_minutes":\d+,"resets_at":(\d+)',
                           log_tail(path, 400_000))
        if found:
            used, resets_at = found[-1]
            return 0 if int(resets_at) < time.time() else round(float(used))
    return None


def is_clock(address, timeout):
    """Whether our firmware answers at this address. Sends nothing secret."""
    try:
        with urllib.request.urlopen("http://%s/state" % address, timeout=timeout) as res:
            state = json.load(res)
        return isinstance(state, dict) and "battery_raw" in state and "decision" in state
    except (OSError, ValueError):
        return False


def remembered_addresses():
    try:
        return ADDRESSES.read_text().split()
    except OSError:
        return []


def local_addresses():
    """Every other address on the network the Mac's default route uses."""
    try:
        route = subprocess.run(["route", "-n", "get", "default"], capture_output=True, text=True).stdout
        interface = re.search(r"interface: (\S+)", route).group(1)
        own = subprocess.run(["ipconfig", "getifaddr", interface], capture_output=True, text=True).stdout.strip()
        mask = subprocess.run(["ipconfig", "getoption", interface, "subnet_mask"],
                              capture_output=True, text=True).stdout.strip()
        network = ipaddress.ip_network("%s/%s" % (own, mask), strict=False)
    except (AttributeError, ValueError, OSError):
        return []
    if network.num_addresses > SCAN_LIMIT:  # a huge network: only the part around the Mac
        network = ipaddress.ip_network("%s/22" % own, strict=False)
    return [str(host) for host in network.hosts() if str(host) != own]


def find_clock():
    """The clock's address, or None. Addresses it had before are tried first."""
    for address in remembered_addresses():
        if is_clock(address, 2):
            return address
    addresses = local_addresses()
    with concurrent.futures.ThreadPoolExecutor(max_workers=128) as pool:
        found = [address for address, ok in zip(addresses, pool.map(lambda a: is_clock(a, 2), addresses)) if ok]
    return found[0] if found else None


class Clock:
    def __init__(self, host, token):
        self.fixed = host
        self.host = host
        self.token = token
        self.failures = 0
        self.next_search = 0
        self.pause = SEARCH_SECONDS

    def ready(self):
        """Make sure we have an address, searching for the clock when needed."""
        if self.host and self.failures < LOST_AFTER:
            return True
        if self.fixed or time.time() < self.next_search:
            return bool(self.host)
        found = find_clock()
        self.next_search = time.time() + self.pause
        if not found:
            print(time.strftime("%H:%M:%S"), "clock not found; next search in %d s" % self.pause)
            self.pause = min(self.pause * 2, SEARCH_MAX)
            return False
        self.pause = SEARCH_SECONDS
        if found != self.host:
            print(time.strftime("%H:%M:%S"), "clock found at", found)
        self.host = found
        self.failures = 0
        others = [address for address in remembered_addresses() if address != found]
        ADDRESSES.write_text("\n".join([found] + others[:9]) + "\n")
        return True

    def call(self, path, data=None):
        try:
            with urllib.request.urlopen("http://%s%s" % (self.host, path), data=data, timeout=5) as res:
                body = res.read()
        except OSError:
            self.failures += 1
            raise
        self.failures = 0
        return body

    def state(self):
        return json.loads(self.call("/state"))

    def post(self, path, **fields):
        fields["token"] = self.token
        return self.call(path, urllib.parse.urlencode(fields).encode())


def next_train():
    """Departure time of the next train to one of TRAIN_DESTINATIONS, or None.

    Uses the departure board behind rijdendetreinen.nl, which is not a documented
    API and may change; NS's own API needs a key.
    """
    request = urllib.request.Request(
        "https://www.rijdendetreinen.nl/ajax/departures?station=" + STATION,
        headers={"User-Agent": "Mozilla/5.0"})
    with urllib.request.urlopen(request, timeout=10) as res:
        departures = json.load(res)["departures"]

    now = datetime.datetime.now(datetime.timezone.utc)
    for departure in departures:
        if departure.get("cancelled") or not departure["destination"].startswith(TRAIN_DESTINATIONS):
            continue
        leaves = datetime.datetime.strptime(departure["departureTime"], "%Y-%m-%dT%H:%M:%S%z") \
            + datetime.timedelta(seconds=departure.get("delaySeconds") or 0)
        if leaves >= now:
            return leaves
    return None


def clock_page(leaves, meetings):
    """The current time with an icon and a countdown next to it.

    Until TRAIN_FROM_HOUR that is a calendar and the time to the next meeting (blue,
    amber in the last 10 minutes); from then on a locomotive and the minutes until the
    train at `leaves` (yellow). A bare number is minutes: the icon leaves no room
    for an "m".
    """
    now = datetime.datetime.now().astimezone()
    grid = [["."] * 32 for _ in range(8)]
    # The same time as the home page: TomThumb digits, white hours, grey minutes.
    for x, text, color in ((0, time.strftime("%H"), "0"), (8, time.strftime("%M"), "5")):
        for digit in text:
            stamp(grid, x, 1, CLOCK_DIGITS[digit], color)
            x += len(CLOCK_DIGITS[digit][0]) + 1
    palette = [WHITE, WHITE, "FF1E1E", MEETING_BLUE, "000000", MINUTE_GREY]
    if now.hour >= TRAIN_FROM_HOUR:
        minutes = int((leaves - now).total_seconds() // 60) if leaves else -1
        if 0 <= minutes < 100:
            palette[1:5] = [TRAIN_RED, TRAIN_BLUE, NS_YELLOW, TRAIN_GREY]
            stamp(grid, 18, 1, TRAIN, "1")
            stamp(grid, 18, 1, TRAIN_WINDOW, "2")
            stamp(grid, 18, 1, TRAIN_WHEELS, "4")
            stamp_number(grid, 31, minutes, "3")
    else:
        upcoming = [start for start in meetings if start > now]
        if upcoming:
            minutes = int((upcoming[0] - now).total_seconds() // 60)
            if minutes < 10:
                palette[3] = MEETING_AMBER
            stamp(grid, 19, 1, CALENDAR, "1")
            stamp(grid, 19, 1, CALENDAR[:2], "2")  # red header strip
            stamp_number(grid, 31, minutes if minutes < 100 else "%dh" % (minutes // 60), "3")
    return image_page(["".join(row) for row in grid], palette)


def image_page(rows, palette):
    """A full 32x8 picture: each character is a hex index into `palette`, '.' is off."""
    assert len(rows) == 8 and all(len(row) == 32 for row in rows)
    return "@%s|%s" % ("".join(rows), "".join(palette))


DIGITS = {  # 3x5 digits for picture pages
    "0": ("###", "#.#", "#.#", "#.#", "###"), "1": (".#.", "##.", ".#.", ".#.", "###"),
    "2": ("###", "..#", "###", "#..", "###"), "3": ("###", "..#", "###", "..#", "###"),
    "4": ("#.#", "#.#", "###", "..#", "..#"), "5": ("###", "#..", "###", "..#", "###"),
    "6": ("###", "#..", "###", "#.#", "###"), "7": ("###", "..#", ".#.", ".#.", ".#."),
    "8": ("###", "#.#", "###", "#.#", "###"), "9": ("###", "#.#", "###", "..#", "###"),
    ":": (".", "#", ".", "#", "."), "h": ("#..", "#..", "###", "#.#", "#.#"),
}
CLOCK_DIGITS = {  # the firmware's TomThumb digits, so the time matches the home page
    "0": (".##", "#.#", "#.#", "#.#", "##."), "1": (".#", "##", ".#", ".#", ".#"),
    "2": ("##.", "..#", ".#.", "#..", "###"), "3": ("##.", "..#", ".#.", "..#", "##."),
    "4": ("#.#", "#.#", "###", "..#", "..#"), "5": ("###", "#..", "##.", "..#", "##."),
    "6": (".##", "#..", "###", "#.#", "###"), "7": ("###", "..#", ".#.", "#..", "#.."),
    "8": ("###", "#.#", "###", "#.#", "###"), "9": ("###", "#.#", "###", "..#", "##."),
}
CALENDAR = ("#####", "#####", "#...#", "#...#", "#####")
TRAIN = (".#.###", ".#.#.#", "######", "######", "......")  # a steam locomotive, facing left
TRAIN_WINDOW = ("......", "....#.", "......", "......", "......")
TRAIN_WHEELS = ("......", "......", "......", "......", ".#..#.")
SUN = ("#.#.#", ".###.", "#####", ".###.", "#.#.#")


def stamp(grid, x, y, rows, color):
    """Draw '#' cells of `rows` into `grid` (8 lists of 32 characters) as palette index `color`."""
    for dy, row in enumerate(rows):
        for dx, cell in enumerate(row):
            if cell == "#" and 0 <= x + dx < 32:
                grid[y + dy][x + dx] = color


def stamp_number(grid, right, value, color):
    """Draw `value` (digits, ':' and 'h') on rows 1-5, ending at column `right`."""
    glyphs = [DIGITS[char] for char in str(value)]
    x = right + 1 - sum(len(glyph[0]) + 1 for glyph in glyphs) + 1
    for glyph in glyphs:
        stamp(grid, x, 1, glyph, color)
        x += len(glyph[0]) + 1


def morgen(key, path, **query):
    request = urllib.request.Request(
        "https://api.morgen.so/v3/%s?%s" % (path, urllib.parse.urlencode(query)),
        headers={"accept": "application/json", "Authorization": "ApiKey " + key})
    with urllib.request.urlopen(request, timeout=15) as res:
        return json.load(res)["data"]


def todays_meetings(key):
    """Start times of the rest of today's meetings, from Morgen, soonest first.

    Leaves out all-day events and invitations you declined.
    """
    now = datetime.datetime.now().astimezone()
    end = now.replace(hour=23, minute=59, second=59)
    as_utc = lambda moment: moment.astimezone(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    by_account = {}
    for calendar in morgen(key, "calendars/list")["calendars"]:
        by_account.setdefault(calendar["accountId"], []).append(calendar["id"])

    starts = []
    for account, calendars in by_account.items():
        events = morgen(key, "events/list", accountId=account, calendarIds=",".join(calendars),
                        start=as_utc(now), end=as_utc(end))["events"]
        for event in events:
            declined = any(person.get("accountOwner") and person.get("participationStatus") == "declined"
                           for person in event.get("participants", {}).values())
            if event.get("showWithoutTime") or declined:
                continue
            zone = zoneinfo.ZoneInfo(event["timeZone"]) if event.get("timeZone") else now.tzinfo
            start = datetime.datetime.fromisoformat(event["start"]).replace(tzinfo=zone)
            if start > now:
                starts.append(start.astimezone())
    return sorted(set(starts))


def battery_percent(millivolts):
    return max(0, min(100, round((millivolts - BATTERY_EMPTY_MV) * 100 / (BATTERY_FULL_MV - BATTERY_EMPTY_MV))))


def log_battery(state):
    """Appends the battery reading; the last line before the clock vanishes marks empty."""
    with BATTERY_LOG.open("a") as log:
        log.write("%s,%d,%d,%d\n" % (time.strftime("%Y-%m-%d %H:%M:%S"), state["battery_mv"],
                                    state["brightness"], state["display"]))


def device_page(state):
    """Battery level and display brightness of the clock itself, both in percent.

    Sent as the settings page: there the clock's middle button opens brightness.
    """
    battery = battery_percent(state["battery_mv"])
    grid = [["."] * 32 for _ in range(8)]
    # Battery outline with a nub, filled from the left; green, amber or red by level.
    stamp(grid, 0, 1, ("#####.", "#...##", "#...##", "#...##", "#####."), "0")
    level = "1" if battery > 50 else ("2" if battery > 20 else "3")
    for column in range(max(1, round(battery * 3 / 100))):
        stamp(grid, 1 + column, 2, ("#", "#", "#"), level)
    stamp_number(grid, 17, battery, "0")
    stamp(grid, 19, 1, SUN, "5" if state.get("auto") else "4")  # blue sun: automatic
    stamp_number(grid, 31, min(99, state["brightness"]), "0")
    return image_page(["".join(row) for row in grid], ("C8C8C8", "00DC3C", "FF8C00", "FF1E1E", "FFC917", "3CA0FF"))


def page(label, color, value, bar=-1, sprite=SPRITE_NONE):
    """One display page: "label|RRGGBB|value|bar|sprite"."""
    return "%s|%s|%s|%d|%d" % (label, color, value, bar, sprite)


def session(label, collect):
    """Used percent of a 5-hour session, or None when it can't be read."""
    try:
        return collect()
    except Exception as error:  # one broken source must not blank the display
        print("%s usage failed: %s" % (label, error))
        return None


def meter(color, used):
    """The "RRGGBB|value|bar" part of a page for one session figure."""
    return "%s|--|-1" % color if used is None else "%s|%d|%d" % (color, min(used, 99), used)


def build_pages(args, done):
    """Return (pages, review_pr, next_train). The clock page is added per tick."""
    # Home page: the time, Claude's number, Codex's number.
    pages = ["|%s|%d|%s" % (meter(CLAUDE, session("claude", claude_session)), SPRITE_CLOCK,
                            meter(CHATGPT, session("codex", codex_session)))]
    review = None

    filters = ["--review-requested=@me"] + (["--author", args.author] if args.author else [])
    requested = search_prs(*filters)
    if requested is not None:
        waiting = [pr for pr in requested if pr["url"] not in done]
        if waiting:
            pages.append(page("REVIEW", AMBER, len(waiting)))
            pr = waiting[0]
            review = {"id": pr["url"], "url": pr["url"],
                      "text": "%s #%d %s" % (pr["author"]["login"], pr["number"], pr["title"])}

    try:
        train = next_train()
    except Exception as error:
        print("trains failed: %s" % error)
        train = None
    return pages, review, train


def submit(pr, decision, args):
    if args.dry_run:
        print("dry run: would submit", decision, "on", pr["url"])
        return True
    if decision == "up":
        out = gh("pr", "review", pr["url"], "--approve")
    else:
        out = gh("pr", "review", pr["url"], "--request-changes", "--body", args.down_body)
    if out.returncode != 0:
        print("gh pr review failed:", out.stderr.strip())
    return out.returncode == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--host", help="clock IP or hostname; found automatically when left out")
    parser.add_argument("--author", help="only offer PRs by this GitHub login for review")
    parser.add_argument("--down-body", default="Needs changes; details to follow.",
                        help="review text posted with a thumbs down")
    parser.add_argument("--dry-run", action="store_true", help="never post a review")
    args = parser.parse_args()

    config = configparser.ConfigParser()
    config.read(HERE / "secrets.ini")
    clock = Clock(args.host, config["secrets"]["token"])
    morgen_key = config["secrets"].get("morgen_key")  # optional: enables the meeting countdown

    done = set()
    pages, review, train = [], None, None
    state = None  # last /state answer; holds the clock's own readings
    next_slow = 0
    meetings, next_calendar = [], 0
    next_battery_log = 0

    while True:
        if morgen_key and time.time() >= next_calendar:
            next_calendar = time.time() + CALENDAR_SECONDS
            try:
                meetings = todays_meetings(morgen_key)
                print(time.strftime("%H:%M:%S"), "meetings:", [start.strftime("%H:%M") for start in meetings])
            except Exception as error:
                print("calendar failed: %s" % error)
        if time.time() >= next_slow:
            next_slow = time.time() + SLOW_SECONDS
            pages, review, train = build_pages(args, done)
            print(time.strftime("%H:%M:%S"), pages, "train:", train and train.strftime("%H:%M"),
                  "review:", review["text"] if review else None)
        try:
            if not clock.ready():
                time.sleep(FAST_SECONDS)
                continue
            # Fixed pages first, so they keep their place when a review page comes and goes.
            shown = [pages[0], clock_page(train, meetings)] if pages else [clock_page(train, meetings)]
            now = time.localtime()
            fields = {"cpu": cpu_percent(), "day": datetime.date.today().toordinal(),
                      "time": now.tm_hour * 3600 + now.tm_min * 60 + now.tm_sec}
            if state and "battery_mv" in state:
                fields["settings"] = len(shown)
                shown.append(device_page(state))
            shown += pages[1:]
            fields["n"] = len(shown)
            fields.update({"p%d" % index: item for index, item in enumerate(shown)})
            answer = clock.post("/data", **fields)
            # /data answers with the state; firmware from before that only says "ok".
            state = json.loads(answer) if answer.startswith(b"{") else clock.state()
            if "battery_mv" in state and time.time() >= next_battery_log:
                next_battery_log = time.time() + 60
                log_battery(state)
            wanted = review["id"] if review else ""
            if state["mode"] == MODE_SENT and review and state["id"] == review["id"] \
                    and state["decision"] in ("up", "down"):
                print("decision:", state["decision"], "on", review["url"])
                ok = submit(review, state["decision"], args)
                clock.post("/result", ok="1" if ok else "0")
                if ok:
                    done.add(review["url"])
                    review = None
                    next_slow = 0
            elif state["id"] != wanted and state["mode"] != MODE_SENT:
                clock.post("/pr", id=wanted, text=review["text"] if review else "")
        except (urllib.error.URLError, OSError, ValueError) as error:
            if clock.failures <= 1:  # once per outage: the clock sleeps every night
                print(time.strftime("%H:%M:%S"), "clock unreachable:", error)
        time.sleep(FAST_SECONDS)


if __name__ == "__main__":
    main()
