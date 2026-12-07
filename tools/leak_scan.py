#!/usr/bin/env python3
"""Leak scan: run before anything leaves this PC (git push, GitHub release, PR).

  py tools/leak_scan.py --git                 unpushed commits (every line they ever added), working tree diff, untracked files
  py tools/leak_scan.py --release build/esp-tracker.bin build/esp-tracker.bin.sig   files that will be published

It looks for (1) the literal secret values kept on this PC: the values in secrets.local (Wi-Fi seed), the OTA signing key,
the panel's TLS private key, and (2) secret-looking patterns: private key headers, GitHub tokens, JWT-like tokens (Home Assistant),
bearer tokens, private calendar links, Wi-Fi password assignments.

The report names only the rule and the place. A matched value is NEVER printed. Exit code: 0 clean, 1 findings, 2 usage error.
"""
import os
import re
import subprocess
import sys
from collections import namedtuple

Finding = namedtuple("Finding", "target rule where")

MIN_SECRET_LEN = 5  # shorter values ("1", "on") would match everything
SIGNING_KEY_DEFAULT = os.path.join(os.path.expanduser("~"), ".esp-tracker-keys", "ota_private.pem")
TLS_KEY_REL = os.path.join("components", "webui", "certs", "server_key.pem")

PATTERNS = [
    # header followed by a base64 body; the bare header string also sits in mbedTLS's PEM parser, so a binary would always match it
    ("private key", re.compile(rb"-----BEGIN (?:[A-Z0-9]+ )*PRIVATE KEY-----\s*[A-Za-z0-9+/=\r\n]{40,}")),
    ("GitHub token", re.compile(rb"\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{30,}")),
    ("GitHub fine-grained token", re.compile(rb"github_pat_[A-Za-z0-9_]{30,}")),
    ("JWT-like token (Home Assistant)", re.compile(rb"\beyJ[A-Za-z0-9_-]{15,}\.[A-Za-z0-9_-]{15,}\.[A-Za-z0-9_-]{10,}")),
    ("bearer token", re.compile(rb"Bearer [A-Za-z0-9._~+/-]{24,}")),
    ("private calendar link", re.compile(rb"https?://[^\s\"'<>]{0,200}/[A-Za-z0-9_-]{24,}/[^\s\"'<>]*\.ics\b")),
    ("Wi-Fi password assignment", re.compile(rb"(?i)wi-?fi[_ ]?(?:pass(?:word)?|psk)\s*[=:]\s*[\"'][^\"']{4,}[\"']")),
]


def _pem_body(path):
    """Base64 body of a PEM file as bytes (the part that is secret), or None."""
    try:
        with open(path, "rb") as f:
            lines = [l.strip() for l in f.read().splitlines()]
    except OSError:
        return None
    # first base64 line only: embedded in a binary the key keeps its line breaks, so the joined body would not match
    body = next((l for l in lines if l and not l.startswith(b"-----")), b"")
    return body if len(body) >= 40 else None


def _secrets_local_values(path):
    """(label, value) pairs from secrets.local without assuming its format: KEY=VALUE lines and any quoted strings."""
    out = []
    try:
        with open(path, "rb") as f:
            text = f.read().decode("utf-8", "replace")
    except OSError:
        return out
    for n, line in enumerate(text.splitlines(), 1):
        line = line.strip()
        if not line or line.startswith(("#", "//", ";")):
            continue
        key, sep, val = line.partition("=")
        cands = []
        if sep:
            cands.append((key.strip() or "line %d" % n, val.strip().strip("\"'")))
        cands += [("line %d" % n, m) for m in re.findall(r"[\"']([^\"']+)[\"']", line)]
        for label, v in cands:
            if len(v) >= MIN_SECRET_LEN:
                out.append(("secrets.local " + label, v.encode()))
    return out


def collect_secret_values(root, signing_key=None):
    vals = _secrets_local_values(os.path.join(root, "secrets.local"))
    for label, path in (("OTA signing key", signing_key or os.environ.get("ESP_TRACKER_SIGNING_KEY") or SIGNING_KEY_DEFAULT),
                        ("panel TLS private key", os.path.join(root, TLS_KEY_REL))):
        body = _pem_body(path)
        if body:
            vals.append((label, body))
    return vals


def _context(data, pos):
    """Where a match is: for git text the commit and file, otherwise the byte offset. Never the matched text."""
    if data[:5] == b"commit" or b"\ndiff --git " in data[:200000]:
        commit = data.rfind(b"\ncommit ", 0, pos)
        diff = data.rfind(b"\ndiff --git ", 0, pos)  # also present for deleted files, unlike the +++ line
        parts = []
        if commit >= 0:
            parts.append("commit " + data[commit + 8:commit + 20].decode("ascii", "replace"))
        if diff >= 0:
            line = data[diff + 12:data.find(b"\n", diff + 1)].decode("utf-8", "replace")
            parts.append(line.rpartition(" b/")[2])
        if parts:
            return ", ".join(parts)
    return "offset %d" % pos


def scan_blob(target, data, secrets):
    found = []
    for label, val in secrets:
        pos = data.find(val)
        if pos >= 0:
            found.append(Finding(target, "value of " + label, _context(data, pos)))
    for rule, rx in PATTERNS:
        m = rx.search(data)
        if m:
            found.append(Finding(target, rule, _context(data, m.start())))
    return found


def scan_files(paths, secrets):
    found = []
    for p in paths:
        try:
            with open(p, "rb") as f:
                found += scan_blob(p, f.read(), secrets)
        except OSError as e:
            found.append(Finding(p, "cannot read file (%s)" % type(e).__name__, "-"))
    return found


def _git(root, *args):
    r = subprocess.run(["git", "-C", root] + list(args), capture_output=True)
    if r.returncode != 0:
        raise RuntimeError("git %s failed" % " ".join(args[:2]))
    return r.stdout


def default_base(root):
    try:
        _git(root, "rev-parse", "--verify", "-q", "origin/main")
        return "origin/main"
    except RuntimeError:
        return None  # nothing pushed yet: scan the whole history


def scan_git(root, base, secrets):
    found = []
    rng = [base + "..HEAD"] if base else ["HEAD"]
    # every line the unpushed commits ever added, so a secret added and deleted again is still caught
    found += scan_blob("unpushed commits", _git(root, "log", "-p", "--no-color", "--format=commit %H", *rng), secrets)
    found += scan_blob("uncommitted changes", _git(root, "diff", "HEAD", "--no-color"), secrets)
    for name in _git(root, "ls-files", "--others", "--exclude-standard", "-z").split(b"\0"):
        if name:
            path = os.path.join(root, name.decode("utf-8", "replace"))
            found += scan_files([path], secrets)
    return found


def report(found):
    if not found:
        print("leak scan: clean")
        return 0
    print("leak scan: %d finding(s), nothing is published until they are fixed (values are not shown):" % len(found))
    for f in found:
        print("  - %s: %s (%s)" % (f.target, f.rule, f.where))
    return 1


def main(argv):
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    args = list(argv)
    do_git = "--git" in args
    base = None
    if "--base" in args:
        i = args.index("--base")
        base = args[i + 1] if i + 1 < len(args) else None
        del args[i:i + 2]
    files = [a for a in args if not a.startswith("--")]  # --release only marks intent; the listed files are what gets scanned
    if not do_git and not files:
        print(__doc__)
        return 2
    secrets = collect_secret_values(root)
    found = scan_files(files, secrets)
    if do_git:
        found += scan_git(root, base or default_base(root), secrets)
    return report(found)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
