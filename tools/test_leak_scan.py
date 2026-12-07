"""Tests for tools/leak_scan.py. Run: py tools/test_leak_scan.py
All secrets here are made-up strings built at run time; the tests also prove that a report never contains a secret value."""
import io
import os
import subprocess
import tempfile
import unittest
from contextlib import redirect_stdout

import leak_scan as ls

FAKE_WIFI = "Zx9-fake-wifi-pass-7731"
FAKE_HA = "eyJ" + "a" * 20 + "." + "b" * 20 + "." + "c" * 20
FAKE_PEM_BODY = "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQg" + "Q" * 40
# built from pieces so that this file itself never matches the scanner
_DASHES = "-" * 5
_WRAPPED = "\n".join(FAKE_PEM_BODY[i:i + 64] for i in range(0, len(FAKE_PEM_BODY), 64))  # real PEM files wrap at 64 characters
FAKE_PEM = "%sBEGIN PRIVATE %s\n%s\n%sEND PRIVATE %s\n" % (_DASHES, "KEY" + _DASHES, _WRAPPED, _DASHES, "KEY" + _DASHES)
FAKE_FIRST_LINE = FAKE_PEM_BODY[:64]
FAKE_WIFI_ASSIGN = b"wifi" + b"_password" + b' = "hunter2hunter2"'


def write(path, data, mode="w"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, mode) as f:
        f.write(data)


class ScanTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = self.tmp.name
        write(os.path.join(self.root, "secrets.local"), '# seed\nWIFI_SSID="HomeNet12"\nWIFI_PASS=%s\n' % FAKE_WIFI)
        self.key = os.path.join(self.root, "keys", "ota_private.pem")
        write(self.key, FAKE_PEM)
        self.secrets = ls.collect_secret_values(self.root, signing_key=self.key)

    def tearDown(self):
        self.tmp.cleanup()

    def rules(self, data, name="blob"):
        return [f.rule for f in ls.scan_blob(name, data, self.secrets)]

    def test_clean_data_passes(self):
        self.assertEqual(self.rules(b"\x00\x01 harmless firmware bytes v0.55.0 " * 100), [])

    def test_secrets_local_values_are_found_by_key_name(self):
        r = self.rules(b"xx" + FAKE_WIFI.encode() + b"yy")
        self.assertIn("value of secrets.local WIFI_PASS", r)

    def test_signing_key_body_found_in_binary(self):
        self.assertIn("value of OTA signing key", self.rules(b"\x00" * 50 + FAKE_PEM_BODY.encode() + b"\x00"))

    def test_key_embedded_with_line_breaks_is_found(self):
        self.assertIn("value of OTA signing key", self.rules(b"\x00" + _WRAPPED.encode() + b"\x00"))

    def test_private_key_with_body(self):
        self.assertIn("private key", self.rules(FAKE_PEM.encode()))

    def test_bare_private_key_header_in_a_binary_is_not_a_finding(self):
        # mbedTLS ships this string for its PEM parser; only header plus key body is a leak
        self.assertEqual(self.rules(b"\x00" + FAKE_PEM.split("\n")[0].encode() + b"\x00other text\x00"), [])

    def test_tokens(self):
        self.assertIn("GitHub token", self.rules(b"token=ghp_" + b"A" * 36))
        self.assertIn("GitHub fine-grained token", self.rules(b"github_pat_" + b"B" * 40))
        self.assertIn("JWT-like token (Home Assistant)", self.rules(FAKE_HA.encode()))
        self.assertIn("bearer token", self.rules(b"Authorization: Bearer " + b"d" * 30))
        self.assertIn("private calendar link", self.rules(b"https://outlook.example.com/owa/" + b"e" * 30 + b"/calendar.ics"))
        self.assertIn("Wi-Fi password assignment", self.rules(FAKE_WIFI_ASSIGN))

    def test_short_secret_values_are_ignored(self):
        write(os.path.join(self.root, "secrets.local"), "A=1\nB=on\n")
        self.assertEqual(ls.collect_secret_values(self.root, signing_key=os.path.join(self.root, "nope")), [])

    def test_report_never_contains_a_secret(self):
        data = FAKE_WIFI.encode() + b" " + FAKE_PEM_BODY.encode() + b" " + FAKE_HA.encode()
        buf = io.StringIO()
        with redirect_stdout(buf):
            code = ls.report(ls.scan_blob("fw.bin", data, self.secrets))
        out = buf.getvalue()
        self.assertEqual(code, 1)
        for secret in (FAKE_WIFI, FAKE_FIRST_LINE, FAKE_HA):
            self.assertNotIn(secret, out)

    def test_clean_report_exit_code(self):
        with redirect_stdout(io.StringIO()):
            self.assertEqual(ls.report([]), 0)

    def test_unreadable_file_is_a_finding(self):
        self.assertTrue(ls.scan_files([os.path.join(self.root, "missing.bin")], self.secrets))


class GitTests(unittest.TestCase):
    """A secret that was committed and deleted again is still in the unpushed history and must be caught."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = self.tmp.name
        self.g("init", "-q", "-b", "main")
        write(os.path.join(self.root, "a.txt"), "base\n")
        write(os.path.join(self.root, ".gitignore"), "secrets.local\n")  # as in the real repo
        self.g("add", "."), self.g("commit", "-q", "-m", "base")
        self.g("tag", "pushed")  # stands in for origin/main
        write(os.path.join(self.root, "secrets.local"), "WIFI_PASS=%s\n" % FAKE_WIFI)
        self.secrets = ls.collect_secret_values(self.root, signing_key=os.path.join(self.root, "nokey"))

    def tearDown(self):
        self.tmp.cleanup()

    def g(self, *a):
        subprocess.run(["git", "-C", self.root, "-c", "user.name=t", "-c", "user.email=t@t", "-c", "commit.gpgsign=false"] + list(a),
                       check=True, capture_output=True)

    def test_clean_history(self):
        write(os.path.join(self.root, "b.txt"), "fine\n")
        self.g("add", "b.txt"), self.g("commit", "-q", "-m", "ok")
        self.assertEqual(ls.scan_git(self.root, "pushed", self.secrets), [])

    def test_secret_committed_then_deleted_is_caught(self):
        write(os.path.join(self.root, "conf.h"), '#define PASS "%s"\n' % FAKE_WIFI)
        self.g("add", "conf.h"), self.g("commit", "-q", "-m", "oops")
        self.g("rm", "-q", "conf.h"), self.g("commit", "-q", "-m", "remove")
        found = ls.scan_git(self.root, "pushed", self.secrets)
        self.assertTrue(any(f.target == "unpushed commits" and "WIFI_PASS" in f.rule and "conf.h" in f.where for f in found))
        self.assertTrue(all(FAKE_WIFI not in "%s %s %s" % f for f in found))

    def test_secret_in_already_pushed_history_is_not_reported(self):
        write(os.path.join(self.root, "old.h"), FAKE_WIFI + "\n")
        self.g("add", "old.h"), self.g("commit", "-q", "-m", "old"), self.g("tag", "-f", "pushed")
        self.assertEqual(ls.scan_git(self.root, "pushed", self.secrets), [])

    def test_untracked_file_with_secret(self):
        write(os.path.join(self.root, "note.txt"), "key " + FAKE_HA + "\n")
        found = ls.scan_git(self.root, "pushed", self.secrets)
        self.assertTrue(any("note.txt" in f.target for f in found))

    def test_uncommitted_change(self):
        write(os.path.join(self.root, "a.txt"), "base\n" + FAKE_WIFI + "\n")
        found = ls.scan_git(self.root, "pushed", self.secrets)
        self.assertTrue(any(f.target == "uncommitted changes" for f in found))


if __name__ == "__main__":
    unittest.main()
