"""Burn wire sequence in main.c, with the burn pin recorded by the tester.

The current firmware forces burn_record.burned = true and has the BURN pin writes commented out (both marked
BEFORE-FLIGHT), so in an ordinary build the pin must stay low. To test the sequence itself, undo those two, define
BURN_SEQUENCE and BURN_SEQUENCE_FIRE_BURN_WIRE in globals.h, shorten BURN_WAIT_MINUTES (2) and the BURN_ON_SECONDS_*
in main.c, build with `make dev` and flash it with `make flash_to_mram`. The wait is saved to MRAM every 60 s, so a
reset partway resumes it. The wire fires BURN_FIRINGS times, each for a time set by the lowest pack's charge.
"""

import re
import time

import pytest


pytestmark = pytest.mark.slow

BOOT_LINE = r"Boot (\d+); burn wire (burned|not burned) \((\d+) attempts\), (\d+) s of the burn wait done"


def burn_settings(flatsat, since):
    match = flatsat.expect(BOOT_LINE, timeout=30, since=since)
    return match.group(2) == "burned", int(match.group(4))


def test_burn_pin_stays_low_once_burned(nominal, flatsat, logic):
    pending = logic.start(["burn"], seconds=20.0)
    mark = flatsat.reset()
    capture = pending.wait()
    burned, _ = burn_settings(flatsat, mark)
    if not burned:
        pytest.skip("this build hasn't burned yet; see test_burn_fires_each_time")
    assert capture["burn"].high_time() == 0.0, "the burn pin went high on a board whose burn is recorded as done"


FIRING = r"Burn pin \(PB29\) on for (\d+) s \(firing (\d+) of (\d+)\)"
BURN_FIRINGS = 3        # BURN_FIRINGS in main.c
LONGEST_FIRING_S = 30   # The longest of BURN_ON_SECONDS_*
RETRY_PAUSE_S = 60      # BURN_RETRY_PAUSE_S


def test_burn_fires_each_time(nominal, flatsat, logic):
    """One pulse per firing, each as long as its log line says, and the pin low after the last."""
    mark = flatsat.reset()
    burned, _ = burn_settings(flatsat, mark)
    if burned:
        pytest.skip("the burn record says burned (main.c forces it); build as this module's docstring says")
    wait = flatsat.expect(r"Burn wait: (\d+)/(\d+) s", timeout=90, since=mark)
    remaining_s = int(wait.group(2)) - int(wait.group(1))

    # Recording from before the burn, so every pulse is seen whole; stopped once the burn is recorded
    burn_s = BURN_FIRINGS * (LONGEST_FIRING_S + RETRY_PAUSE_S)
    pending = logic.start(["burn"], seconds=remaining_s + 90 + burn_s + 60)
    flatsat.expect(r"Burn recorded in MRAM", timeout=remaining_s + 90 + burn_s, since=mark)
    time.sleep(2.0)  # A pulse right after the last would show here
    capture = pending.finish()

    firings = flatsat.find_all(FIRING, mark)
    assert [int(m.group(2)) for m in firings] == list(range(1, BURN_FIRINGS + 1)), \
        f"firings logged: {[m.group(0) for m in firings]}"
    on_s = [int(m.group(1)) for m in firings]
    pulses = capture["burn"].pulses()
    assert capture["burn"].high_time() > 0, \
        "the log says the burn pin is on, but it never went high (BURN writes commented out in main.c?)"
    assert len(pulses) == BURN_FIRINGS, f"{len(pulses)} burn pulses: {[(round(t, 2), round(w, 2)) for t, w in pulses]}"
    for (_, width), want_s in zip(pulses, on_s):
        assert abs(width - want_s) <= 0.5, f"the burn pin was high for {width:.2f} s, not {want_s} s"
    assert capture["burn"].levels[-1] == 0, "the burn pin was left high"


def test_reset_during_the_wait_resumes_it(nominal, flatsat):
    mark = flatsat.reset()
    burned, done_before = burn_settings(flatsat, mark)
    if burned:
        pytest.skip("the burn record says burned (main.c forces it); build as this module's docstring says")
    progress = flatsat.expect(r"Burn wait: (\d+)/(\d+) s", timeout=90, since=mark)
    saved = int(progress.group(1))
    if saved >= int(progress.group(2)):
        pytest.skip("the wait finished at its first save; build with BURN_WAIT_MINUTES of at least 2")
    mark = flatsat.reset()
    _, done_after = burn_settings(flatsat, mark)
    assert done_after >= saved, f"the wait restarted: {done_after} s done after a reset at {saved} s"


def test_boot_line_format():
    assert re.search(BOOT_LINE, "[+] Boot 3; burn wire not burned (0 attempts), 60 s of the burn wait done")
