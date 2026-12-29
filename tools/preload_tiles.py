#!/usr/bin/env python3
"""Download the c3nav map tiles into a directory to copy onto the badge's SD card.

    tools/preload_tiles.py [OUT]       # default OUT: sdcard/
    # then copy the contents of OUT to the root of the SD card (it makes c3nav/tiles/)

The layout is the app's cache (MAP_SD_TILES in main/map.h): c3nav/tiles/<level>/<z>/<x>/<y>.png
(or .webp), as the tile server sends them, and an empty file for a tile the server does not have (404).
The tiles are those the app asks for: every level it lists, zooms MAP_TILE_ZMIN..MAP_TILE_ZMAX,
inside the map bounds. Files already there are kept, unless --refresh. Only the standard library.
"""

import argparse
import concurrent.futures
import json
import math
import os
import sys
import threading
import urllib.error
import urllib.request

# As in main/map.h.
API = "https://40c3.c3nav.de/api/v2/"
THEME = 0
TILE_SIZE = 256
TILE_ZMIN, TILE_ZMAX = 1, 5
USER_AGENT = "badge-c3nav-preload"


def get(url, api_key=None):
    """(status, body) of a GET; status 404 and the like are returned, not raised."""
    headers = {"User-Agent": USER_AGENT, "Accept": "application/json"}
    if api_key:
        headers["X-API-Key"] = api_key
    try:
        with urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=30) as r:
            return r.status, r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.read()


def api(path, api_key=None):
    status, body = get(API + path, api_key)
    if status != 200:
        sys.exit(f"GET {API}{path}: HTTP {status}")
    return json.loads(body)


def load_map():
    """The tile server, the bounds and the level ids, as api.c reads them."""
    key = api("auth/session/").get("key") or "anonymous"
    settings = api("map/settings/", key)
    tile_server = settings["tile_server"]
    if not tile_server.endswith("/"):
        tile_server += "/"
    (x0, y0), (x1, y1) = api("map/bounds/", key)["bounds"]
    # The levels the app lists: those not on top of another one.
    levels = [l["id"] for l in api("mapdata/levels/", key) if l.get("on_top_of") is None and l.get("short_label")]
    return tile_server, (x0, y0, x1, y1), levels


def tiles_in_bounds(z, bounds):
    """in_bounds() in map.c: the tiles of zoom z that touch the bounds (y points down in tile coordinates)."""
    x0, y0, x1, y1 = bounds
    k = 2.0**z / TILE_SIZE
    for x in range(math.floor(x0 * k), math.ceil(x1 * k)):
        for y in range(math.floor(-y1 * k), math.ceil(-y0 * k)):
            yield x, y


def write(path, data):
    """Through a temporary file, so that an interrupted run leaves no half tile."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", nargs="?", default="sdcard", help="directory to fill (default: sdcard)")
    p.add_argument("--webp", action="store_true", help="WebP tiles, for a build with CONFIG_C3NAV_TILES_WEBP (default: PNG)")
    p.add_argument("--zmin", type=int, default=TILE_ZMIN, help=f"lowest tile zoom (default {TILE_ZMIN})")
    p.add_argument("--zmax", type=int, default=TILE_ZMAX, help=f"highest tile zoom (default {TILE_ZMAX})")
    p.add_argument("--level", type=int, action="append", help="only this level id (repeatable; default: all)")
    p.add_argument("--refresh", action="store_true", help="download again the tiles already in OUT")
    p.add_argument("--jobs", type=int, default=8, help="downloads at once (default 8)")
    args = p.parse_args()

    ext = "webp" if args.webp else "png"
    tile_server, bounds, levels = load_map()
    if args.level:
        unknown = set(args.level) - set(levels)
        if unknown:
            sys.exit(f"unknown level ids {sorted(unknown)}; the map has {levels}")
        levels = args.level
    root = os.path.join(args.out, "c3nav", "tiles")
    todo = [(level, z, x, y) for level in levels for z in range(args.zmin, args.zmax + 1) for x, y in tiles_in_bounds(z, bounds)]
    print(f"{tile_server}: levels {levels}, zoom {args.zmin}..{args.zmax}: {len(todo)} tiles -> {root}")

    done = 0
    counts = {"new": 0, "empty": 0, "kept": 0, "failed": 0}
    lock = threading.Lock()

    def fetch(tile):
        level, z, x, y = tile
        path = os.path.join(root, str(level), str(z), str(x), f"{y}.{ext}")
        if not args.refresh and os.path.exists(path):
            return "kept"
        status, body = get(f"{tile_server}{level}/{z}/{x}/{y}/{THEME}.{ext}")
        if status == 200:
            write(path, body)
            return "new"
        if status == 404:  # outside the map: the app reads an empty file as that
            write(path, b"")
            return "empty"
        print(f"\n{level}/{z}/{x}/{y}: HTTP {status}", file=sys.stderr)
        return "failed"

    def report(result):
        nonlocal done
        with lock:
            done += 1
            counts[result] += 1
            if done % 50 == 0 or done == len(todo):
                print(f"\r{done}/{len(todo)}  " + "  ".join(f"{k} {v}" for k, v in counts.items()), end="", flush=True)

    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for future in concurrent.futures.as_completed(pool.submit(fetch, t) for t in todo):
            try:
                report(future.result())
            except OSError as e:  # network errors; the next run fetches what is missing
                print(f"\n{e}", file=sys.stderr)
                report("failed")
    print()
    if counts["failed"]:
        sys.exit(f"{counts['failed']} tiles failed: run it again to fetch them")
    print(f"done: copy the contents of {args.out}/ to the root of the SD card")


if __name__ == "__main__":
    main()
