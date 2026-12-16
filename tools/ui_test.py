#!/usr/bin/env python3
"""PC-side UI test runner for the ESP Tracker board (stdlib only).

Usage: python tools/ui_test.py --host tracker.local tests/scenarios/smoke.json [--update-golden]
Output is deliberately terse: one line per step, one summary line, exit code 0/1.
"""
import argparse
import json
import os
import struct
import sys
import time
import urllib.error
import urllib.request
import zlib

W = H = 466
HTTP_TIMEOUT = 10
TESTS_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests")
GOLDEN_DIR = os.path.join(TESTS_DIR, "golden")
OUT_DIR = os.path.join(TESTS_DIR, "out")
DEFAULT_TOL = 0.5      # percent of differing pixels
MIN_DRAG_STEPS = 4
DRAG_STEP_MS = 40


class StepError(Exception):
    pass


class Board:
    def __init__(self, host):
        self.base = "http://" + host

    def _req(self, path, post=False):
        req = urllib.request.Request(self.base + path, data=b"" if post else None,
                                     headers={"X-Tracker": "1"} if post else {},
                                     method="POST" if post else "GET")
        try:
            with urllib.request.urlopen(req, timeout=HTTP_TIMEOUT) as r:
                return r.read()
        except urllib.error.HTTPError as e:
            raise StepError("HTTP %d on %s" % (e.code, path.split("?")[0]))
        except (urllib.error.URLError, OSError) as e:
            raise StepError("%s: %s" % (path.split("?")[0], getattr(e, "reason", e)))

    def get(self, path):
        return self._req(path)

    def post(self, path):
        self._req(path, post=True)

    def touch(self, x, y, act):
        self.post("/api/touch?x=%d&y=%d&act=%s" % (x, y, act))


def parse_bmp(data):
    """Returns (w, h, rows) with rows as a list of bytearrays (top-down, BGR, no padding)."""
    if len(data) < 54 or data[:2] != b"BM":
        raise StepError("not a BMP")
    off, = struct.unpack_from("<I", data, 10)
    w, h, _planes, bpp, comp = struct.unpack_from("<iiHHI", data, 18)
    if bpp != 24 or comp != 0 or w <= 0 or h == 0:
        raise StepError("unsupported BMP (bpp=%d comp=%d)" % (bpp, comp))
    top_down = h < 0
    h = abs(h)
    stride = (w * 3 + 3) & ~3
    if off + stride * h > len(data):
        raise StepError("truncated BMP")
    rows = [bytearray(data[off + i * stride: off + i * stride + w * 3]) for i in range(h)]
    if not top_down:
        rows.reverse()
    return w, h, rows


def apply_mask(rows, masks):
    for x, y, mw, mh in masks:
        x0, x1 = max(0, x), min(len(rows[0]) // 3, x + mw)
        if x1 <= x0:
            continue
        for r in range(max(0, y), min(len(rows), y + mh)):
            rows[r][x0 * 3:x1 * 3] = bytes((x1 - x0) * 3)


def diff_rows(a, b):
    """Returns (differing pixel count, per-row 0/1 bytearrays or None for identical rows)."""
    count = 0
    marks = []
    for ra, rb in zip(a, b):
        if ra == rb:
            marks.append(None)
            continue
        m = bytearray(len(ra) // 3)
        for i in range(0, len(ra), 3):
            if ra[i:i + 3] != rb[i:i + 3]:
                m[i // 3] = 1
                count += 1
        marks.append(m)
    return count, marks


def write_png(path, w, h, raw):
    def chunk(t, c):
        return struct.pack(">I", len(c)) + t + c + struct.pack(">I", zlib.crc32(t + c) & 0xffffffff)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def write_diff_png(path, rows, marks):
    w = len(rows[0]) // 3
    raw = bytearray()
    for row, m in zip(rows, marks):
        raw.append(0)
        for x in range(w):
            if m is not None and m[x]:
                raw += b"\xff\x00\x00"
            else:
                g = (row[x * 3] + row[x * 3 + 1] + row[x * 3 + 2]) // 6   # dimmed gray
                raw += bytes((g, g, g))
    write_png(path, w, len(rows), bytes(raw))


def step_shot(board, step, update):
    name = step.get("name")
    if not name or os.sep in name or "/" in name or ".." in name:
        raise StepError("shot needs a plain 'name'")
    golden = os.path.join(GOLDEN_DIR, name + ".bmp")
    data = board.get("/api/screenshot")
    w, h, rows = parse_bmp(data)
    if (w, h) != (W, H):
        raise StepError("screenshot is %dx%d, expected %dx%d" % (w, h, W, H))
    if update:
        os.makedirs(GOLDEN_DIR, exist_ok=True)
        with open(golden, "wb") as f:
            f.write(data)
        return "golden written %s" % golden
    if not os.path.isfile(golden):
        raise StepError("missing golden %s (run with --update-golden)" % golden)
    with open(golden, "rb") as f:
        gw, gh, grows = parse_bmp(f.read())
    if (gw, gh) != (w, h):
        raise StepError("golden is %dx%d" % (gw, gh))
    masks = step.get("mask", [])
    apply_mask(rows, masks)
    apply_mask(grows, masks)
    count, marks = diff_rows(rows, grows)
    pct = 100.0 * count / (w * h)
    tol = float(step.get("tol", DEFAULT_TOL))
    if pct <= tol:
        return "%s diff %.3f%% <= %.3f%%" % (name, pct, tol)
    os.makedirs(OUT_DIR, exist_ok=True)
    actual = os.path.join(OUT_DIR, name + "_actual.bmp")
    dpng = os.path.join(OUT_DIR, name + "_diff.png")
    with open(actual, "wb") as f:
        f.write(data)
    write_diff_png(dpng, rows, marks)
    raise StepError("%s diff %.3f%% > %.3f%% actual=%s diff=%s" % (name, pct, tol, actual, dpng))


def step_drag(board, step):
    x0, y0 = step["from"]
    x1, y1 = step["to"]
    ms = int(step.get("ms", 300))
    n = max(MIN_DRAG_STEPS, ms // DRAG_STEP_MS)
    delay = ms / 1000.0 / n
    board.touch(x0, y0, "down")
    for i in range(1, n + 1):
        time.sleep(delay)
        board.touch(x0 + (x1 - x0) * i // n, y0 + (y1 - y0) * i // n, "move")
    board.touch(x1, y1, "up")


def step_status(board, step):
    st = json.loads(board.get("/api/status"))
    bad = []
    for key, lim in step.get("min", {}).items():
        v = st.get(key)
        if not isinstance(v, (int, float)) or v < lim:
            bad.append("%s=%s < %s" % (key, v, lim))
    for key, lim in step.get("max", {}).items():
        v = st.get(key)
        if not isinstance(v, (int, float)) or v > lim:
            bad.append("%s=%s > %s" % (key, v, lim))
    if bad:
        raise StepError("; ".join(bad))
    return ", ".join("%s=%s" % (k, st.get(k)) for k in list(step.get("min", {})) + list(step.get("max", {})))


def run_step(board, step, update):
    op = step.get("op")
    if op == "tap":
        board.touch(int(step["x"]), int(step["y"]), "tap")
    elif op == "drag":
        step_drag(board, step)
    elif op == "open":
        board.post("/api/open?i=%d" % int(step["i"]))
    elif op == "wait":
        time.sleep(int(step["ms"]) / 1000.0)
    elif op == "shot":
        return step_shot(board, step, update)
    elif op == "status":
        return step_status(board, step)
    else:
        raise StepError("unknown op %r" % op)
    return ""


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("scenario")
    ap.add_argument("--host", default="tracker.local")
    ap.add_argument("--update-golden", action="store_true")
    args = ap.parse_args()
    try:
        with open(args.scenario, encoding="utf-8") as f:
            steps = json.load(f)
        if not isinstance(steps, list):
            raise ValueError("scenario must be a JSON list")
    except (OSError, ValueError) as e:
        print("FAIL cannot load scenario: %s" % e)
        return 1
    board = Board(args.host)
    failed = 0
    for n, step in enumerate(steps, 1):
        label = "%02d %s" % (n, step.get("op") if isinstance(step, dict) else "?")
        try:
            info = run_step(board, step, args.update_golden)
            print("OK   %s %s" % (label, info) if info else "OK   %s" % label)
        except (StepError, KeyError, ValueError, TypeError) as e:
            failed += 1
            print("FAIL %s %s" % (label, e if isinstance(e, StepError) else "bad step: %r" % e))
    print("%s: %d steps, %d failed" % ("FAIL" if failed else "PASS", len(steps), failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
