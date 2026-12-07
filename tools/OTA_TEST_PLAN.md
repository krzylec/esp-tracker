# Test plan: online firmware update (v0.55.0)

Two boards on the network: **A** (the developer's, first to be updated) and **B** (handed to a tester).
Helper: `py tools/ota_test_panel.py` (finds the boards by scanning the local network; or `--board A=<ip> --board B=<ip>`) then open http://127.0.0.1:8099 (status, diag, update state,
progress, `int_free` minimum, event log, buttons Check / Install / manual Upload). Only one person drives a given board at a time.

Notation: **Pass** = expected result. Read failures from `/api/diag` -> `update` and `ota` (the panel shows both) and the serial log.

## 0. Preconditions
| # | Check | Pass |
|---|---|---|
| 0.1 | Repo `krzylec/esp-tracker` is public, signing key exists outside the repo, `ota_pubkey.h` holds the real public key | key file not in `git status`; header is not all zeros |
| 0.2 | `py tools/leak_scan.py --git` (unpushed commits incl. deleted lines, working tree, untracked) | `leak scan: clean` |
| 0.2b | `py tools/leak_scan.py build_release/esp-tracker.bin build_release/esp-tracker.bin.sig` on the RELEASE build (built with `ESP_TRACKER_RELEASE=1`, so no `secrets.local`) | clean; a local `build/` binary is NOT publishable (it holds the Wi-Fi seed) |
| 0.2c | Scanner self-test: `cd tools; py -I -B -m unittest test_leak_scan` (16 tests: patterns, secrets.local values, signing/TLS key bodies, deleted-then-committed secrets, report never shows a value) | OK |
| 0.2d | Pre-push hook enabled: `git config core.hooksPath tools/githooks`; a push with a planted fake token is blocked | push refused |
| 0.2e | The panel's TLS private key (`certs/server_key.pem`) is embedded in the firmware; a published binary would make it public. Needs per-device keys before the first public release | scan finds no `panel TLS private key` |
| 0.3 | Board clock is synced (panel `/api/status` time is correct) | time is current |
| 0.4 | Boards have good Wi-Fi (RSSI better than -75 dBm); board A showed -83 and dropped a manual upload once | otherwise move the board or expect timeouts |

## 1. First flash (bootstrap, manual)
Old firmware cannot update itself. Flash 0.55.0 on A and B with the manual upload (panel or `curl -H "X-Tracker: 1" -X POST --data-binary @build/esp-tracker.bin http://<ip>/api/ota`).
| # | Step | Pass |
|---|---|---|
| 1.1 | Upload fails midway (pull Wi-Fi) | old firmware keeps running, `ota.last_result` != OK, radar resumes |
| 1.2 | Upload completes | board restarts, `fw` = 0.55.0, slot switched, settings kept |
| 1.3 | Manual upload of a wrong file (not an ESP Tracker image) and of a tiny file | 400, nothing written |
| 1.4 | Two uploads at once | second gets 409 |

## 2. Release pipeline (PC)
| # | Step | Pass |
|---|---|---|
| 2.1 | `sign_firmware.py` sign + verify on the real bin | `verify: OK` |
| 2.2 | Verify on a bin with one flipped byte | `verify: FAILED` |
| 2.3 | Verify with a signature from a different key | `verify: FAILED` |
| 2.4 | `release.ps1` with a version that does not match the bin, with missing key, with `gh` not logged in | clear error, nothing published |
| 2.5 | Test release **0.55.1** (bin + sig) published | visible at `.../releases/latest`, assets named `esp-tracker.bin` and `esp-tracker.bin.sig` |

## 3. Check
| # | Step | Pass |
|---|---|---|
| 3.1 | Check on A and B at 0.55.0 while latest is 0.55.0 | "up to date", `available:false` |
| 3.2 | After publishing 0.55.1: Check | `latest` = 0.55.1, notes shown, `available:true` |
| 3.3 | Second Check within 30 s | 429 and a clear message |
| 3.4 | Check with Wi-Fi internet blocked (router rule or hotspot without internet) | state `error` with a reason, `diag.update.last_error_reason` filled, board stays responsive |
| 3.5 | Check with an unsynced clock (fresh boot without NTP) | refuses with a clock message, no TLS attempt |
| 3.6 | Pre-release and draft releases | ignored as `latest` |
| 3.7 | Release without the `.sig` asset | shown as error / not installable |

## 4. Install (the main path)
| # | Step | Pass |
|---|---|---|
| 4.1 | Install without a prior Check | 400 |
| 4.2 | Install 0.55.1 on **A** | progress 0 to 100, reboot, `fw` = 0.55.1, other slot, settings and Wi-Fi kept |
| 4.3 | Same on **B** (the tester, using the real web panel, not this helper) | same result; the button, confirm dialog and messages are understandable |
| 4.4 | Install on A and B at the same time | both succeed, no cross effects |
| 4.5 | Press Install twice quickly | second gets 409, one install runs |
| 4.6 | Install when already on the latest | blocked (not newer) |
| 4.7 | Radar keeps working after the update and between attempts (flights resume) | flights load, no stuck pause |

## 5. Security (all must be rejected and leave the old firmware running)
| # | Step | Pass |
|---|---|---|
| 5.1 | Release bin modified after signing | signature failure, slot aborted, reason in `diag.update` |
| 5.2 | Release signed with a different key | same |
| 5.3 | Signature file of another version | same |
| 5.4 | Valid signed **older** release (downgrade, e.g. republish 0.54.7 as the latest) | refused (not newer) |
| 5.5 | Bin whose internal version differs from the tag | refused |
| 5.6 | Oversized or truncated asset | refused, no overrun |
| 5.7 | Redirect to a host outside github.com / githubusercontent.com (test with a local mock server if possible) | refused |
| 5.8 | Panel password set: install without credentials | 401, with credentials works |
| 5.9 | Request without the `X-Tracker` header | rejected like other POSTs |
| 5.10 | Search the serial log, `/api/diag`, panel and the release for the private key, Wi-Fi or tokens | nothing found |

## 6. Failure and recovery
| # | Step | Pass |
|---|---|---|
| 6.1 | Cut Wi-Fi at about 50% of the download | error shown, old firmware runs, can retry successfully |
| 6.2 | Power cycle during the download | boots the old firmware |
| 6.3 | Firmware that starts but never marks itself valid (test build that hangs after boot) | bootloader rolls back to the previous version |
| 6.4 | Low memory: install while `int_largest` is small | refuses with a message instead of crashing |

## 7. Stability (release check from CLAUDE.md)
| # | Step | Pass |
|---|---|---|
| 7.1 | After an update and after a failed attempt: `int_free` at idle | stays above about 25 KB (panel marks it red) |
| 7.2 | Serial log during check and install | no `wdt`, no `NO_MEM`, no reboot loops |
| 7.3 | 15 minute memory sample on A and B after update | no drift |
| 7.4 | 10 checks in a row (with 30 s gaps) | no memory growth |

## 8. Tester feedback (board B)
The tester only uses the normal panel (`http://tracker.local/`, System -> Firmware update). Ask: was it clear that a new version is available, what the button does, how long it took, what happened on failure; note the time of any problem so it can be matched with the serial log.

## Exit criteria
All of sections 1 to 5 pass on both boards, sections 6 and 7 pass on at least board A, and no secret was found (0.2, 5.10). Then publish 0.55.0 as the first public release.
