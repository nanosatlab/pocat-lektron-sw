#!/usr/bin/env python3
"""Captures the output of the on-target test campaign from a serial port (or replays a saved log) and reports PASS or FAIL.

The Linux counterpart of tt_capture.ps1, with the same rules, CSV columns and exit codes.
It needs only the Python standard library.

    tools/tt_capture.py --port /dev/ttyACM0 --csv run.csv
    tools/tt_capture.py --replay old.log

Rules:
  * Lines before the first TT:BEGIN are ignored. A TT:CASE or TT:END seen before it (the board's
    repeated TT:SUMMARY of an old run, for example) gives a warning and is never evaluated.
  * The first TT:BEGIN after a TT:REBOOT is a planned reboot (the board prints a TT:INFO line
    between them). A TT:BEGIN without it, with the same run id, is an unplanned reset: it is counted
    and the capture goes on. A TT:BEGIN with a new run id starts a new run (the board was reset by
    hand or powered again): results are cleared.
  * TT:FATAL stack_overflow is recorded and the capture goes on (the watchdog resets the board and
    the next boot reports the case as FAIL). Any other TT:FATAL ends the capture with code 2.
  * TT:END decides the result. TT:SUMMARY lines are ignored.
  * The campaign can take several minutes: the idle timeout counts from the last line received.

Exit codes:
  0  TT:END result=PASS after a TT:BEGIN, with no unplanned resets
  1  TT:END result=FAIL, or PASS with unplanned resets (the failing TT:CASE lines are printed again)
  2  incomplete: idle or total timeout, a non-recoverable TT:FATAL, or the replay file ended without TT:END
  3  the serial port could not be opened (or the replay file does not exist)

The CSV has one row per TT:CASE: run, boot, suite, case, result, ms, req, twin, inj, kb, details.
"""
import argparse
import fcntl
import os
import re
import select
import sys
import termios
import time

CASE = re.compile(r"^TT:CASE (\S+?)\.(\S+) (PASS|FAIL|BLOCKED) ms=(\d+) req=(\S+) twin=(\S+) inj=(\S+)( kb=\S+)?(.*)$")
CSV_HEADER = "run,boot,suite,case,result,ms,req,twin,inj,kb,details"


def say(text):
    print(text, flush=True)


def open_port(name, baud):
    """Opens a serial port as raw 8N1, for this program only."""
    fd = os.open(name, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    fcntl.ioctl(fd, termios.TIOCEXCL)
    speed = getattr(termios, "B%d" % baud)
    attr = termios.tcgetattr(fd)
    attr[0] = attr[1] = attr[3] = 0                                # no input, output or line processing
    attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL         # 8N1, modem lines ignored
    attr[4] = attr[5] = speed
    termios.tcsetattr(fd, termios.TCSANOW, attr)
    termios.tcflush(fd, termios.TCIFLUSH)
    return fd


def port_lines(fd):
    """Yields every line received, and None for each second without a whole line."""
    pending = b""
    while True:
        ready, _, _ = select.select([fd], [], [], 1.0)
        data = os.read(fd, 4096) if ready else b""
        if ready and not data:
            raise OSError("the serial port was disconnected")
        *lines, pending = (pending + data).split(b"\n")
        for line in lines:
            yield line.decode("ascii", "replace").rstrip("\r")
        if not lines:
            yield None


class Campaign:
    """Follows the TT: protocol of include/target_test/target_test.h (TS-11 of docs/testing/on-target.md)."""

    def __init__(self, csv):
        self.csv = csv
        self.seen_begin = self.after_reboot = False
        self.run = self.boot = ""
        self.unplanned = 0
        self.failing = []

    def begin(self, line):
        run, boot = re.search(r"run=(\d+)", line), re.search(r"boot=(\d+)", line)
        run, boot = run.group(1) if run else "", boot.group(1) if boot else ""
        if self.seen_begin and run != self.run:
            say("WARNING: new run id (%s -> %s): the board was reset by hand or powered again; results cleared." % (self.run, run))
            self.failing, self.unplanned = [], 0
        elif self.seen_begin and not self.after_reboot:
            self.unplanned += 1
            say("WARNING: unplanned reset (TT:BEGIN without TT:REBOOT), count %d." % self.unplanned)
        self.seen_begin, self.after_reboot, self.run, self.boot = True, False, run, boot

    def case(self, line):
        m = CASE.match(line)
        if m and m.group(3) != "PASS":
            self.failing.append(line)
        if m and self.csv:
            suite, case, result, ms, req, twin, inj, kb, details = m.groups()
            row = [self.run, self.boot, suite, case, result, ms, req, twin, inj, (kb or "").strip()[3:]]
            self.csv.write(",".join(row) + ',"%s"\n' % details.strip().replace('"', "'"))
            self.csv.flush()

    def feed(self, line):
        """Takes one line. Returns the exit code when the campaign is over, else None."""
        if line.startswith("TT:BEGIN"):
            self.begin(line)
            return None
        if not self.seen_begin:
            if line.startswith(("TT:CASE", "TT:END", "TT:SUMMARY")):
                say("WARNING: '%s' before any TT:BEGIN ignored (old output)." % line.split(" ")[0])
            return None
        if line.startswith("TT:REBOOT"):
            self.after_reboot = True                               # used up by the next TT:BEGIN
        elif line.startswith("TT:CASE"):
            self.case(line)
        elif line.startswith("TT:FATAL"):
            if "stack_overflow" not in line:
                say("FATAL reported by the board.")
                return 2
            say("WARNING: stack overflow reported; waiting for the watchdog reset and the next boot.")
        elif line.startswith("TT:END"):
            if self.failing:
                say("---- failing or blocked cases ----\n" + "\n".join(self.failing))
            if self.unplanned:
                say("NOTE: %d unplanned reset(s) seen by this capture." % self.unplanned)
            return 0 if "result=PASS" in line and not self.unplanned else 1
        return None


def new_file(path):
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    return open(path, "w", encoding="utf-8")


def main():
    ap = argparse.ArgumentParser(description="Captures the on-target test campaign and reports PASS or FAIL (exit codes: 0 PASS, 1 FAIL, 2 incomplete, 3 port error).")
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--port", help="serial port of the ST-LINK, for example /dev/ttyACM0")
    src.add_argument("--replay", metavar="LOG", help="reads a saved log instead of a serial port, with the same rules")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--log", help="log file (default: build_target_test/<date>_<time>_tt.log; rename it <date>_<tag>_<suites>.log, TS-12)")
    ap.add_argument("--csv", help="CSV file with one row per case (default: none)")
    ap.add_argument("--idle", type=float, default=240, metavar="S",
                    help="seconds without any line before giving up (default 240: a case prints nothing until it ends, and the longest limit is 180 s)")
    ap.add_argument("--total", type=float, default=0, metavar="S", help="seconds in total before giving up (default 0: no limit)")
    a = ap.parse_args()

    log = None
    try:
        if a.replay:
            with open(a.replay, encoding="utf-8", errors="replace") as f:
                source = iter(f.read().splitlines())
        else:
            source = port_lines(open_port(a.port, a.baud))
    except (OSError, AttributeError, termios.error) as e:
        say("ERROR: cannot open %s: %s" % (a.replay or a.port, e))
        return 3
    if a.port:
        name = a.log or "build_target_test/%s_tt.log" % time.strftime("%Y%m%d_%H%M%S")
        log = new_file(name)
        say("Capturing %s at %d baud, log: %s. Press RESET on the board." % (a.port, a.baud, name))
    csv = new_file(a.csv) if a.csv else None
    if csv:
        csv.write(CSV_HEADER + "\n")

    campaign = Campaign(csv)
    start = last = time.monotonic()
    try:
        for line in source:
            now = time.monotonic()
            if a.total and now - start > a.total:
                say("TIMEOUT: total time of %g s exceeded before TT:END." % a.total)
                return 2
            if line:
                last = now
                say(line)
                if log:
                    log.write(line + "\n")
                    log.flush()
                code = campaign.feed(line)
                if code is not None:
                    return code
            elif a.port and now - last > a.idle:
                say("TIMEOUT: no line for %g s before TT:END." % a.idle)
                return 2
    except OSError as e:
        say("ERROR: %s" % e)
        return 2
    say("INCOMPLETE: the replay file ended without TT:END.")
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(2)
