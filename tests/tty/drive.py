#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
"""drive.py: drive an interactive xnu-um console session (expect-style) and keep a transcript.

usage: drive.py [--pty] [--rows R --cols C] [--log FILE] [--timeout SEC] SCRIPT -- COMMAND...

COMMAND (normally tools/run-macos.sh with SHELL=1) runs with stdin/stdout either on pipes or, with --pty, on a
new pseudo-terminal of the given size, so `[ -t 0 ]` holds and docker gets -t (the real `docker run -it` case).
SCRIPT is a text file, one step per line:
  expect REGEX          wait (up to --step-timeout s) until REGEX matches the output seen since the last expect
  send TEXT             send TEXT; Python escapes are decoded (\\n, \\r, \\x03 = ^C, \\x1a = ^Z, \\x1b[A = up)
  sendline TEXT         send TEXT + "\\r"
  sleep SEC
  winsize ROWS COLS     resize the pty (--pty only; the kernel sees SIGWINCH on the host side)
  # comment
Exit status: 0 when every expect matched, 1 otherwise (the first unmatched REGEX is printed).
"""
import argparse, codecs, fcntl, os, pty, re, select, signal, struct, subprocess, sys, termios, time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--pty", action="store_true")
    ap.add_argument("--rows", type=int, default=40)
    ap.add_argument("--cols", type=int, default=120)
    ap.add_argument("--log", default="-")
    ap.add_argument("--timeout", type=float, default=300)
    ap.add_argument("--step-timeout", type=float, default=120)
    ap.add_argument("script")
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    cmd = a.cmd[1:] if a.cmd and a.cmd[0] == "--" else a.cmd
    steps = []
    with open(a.script) as f:
        for ln in f:
            ln = ln.rstrip("\n")
            if not ln.strip() or ln.lstrip().startswith("#"):
                continue
            op, _, arg = ln.partition(" ")
            steps.append((op, arg))
    logf = sys.stdout.buffer if a.log == "-" else open(a.log, "wb")
    if a.pty:
        mfd, sfd = pty.openpty()
        fcntl.ioctl(mfd, termios.TIOCSWINSZ, struct.pack("HHHH", a.rows, a.cols, 0, 0))
        p = subprocess.Popen(cmd, stdin=sfd, stdout=sfd, stderr=sfd, start_new_session=True,
                             preexec_fn=lambda: fcntl.ioctl(0, termios.TIOCSCTTY, 0))
        os.close(sfd)
        rfd = wfd = mfd
    else:
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             start_new_session=True)
        rfd, wfd = p.stdout.fileno(), p.stdin.fileno()
    buf = b""
    t_end = time.time() + a.timeout
    ok = True

    def pump(tmo):
        nonlocal buf
        r, _, _ = select.select([rfd], [], [], max(tmo, 0))
        if not r:
            return True
        try:
            d = os.read(rfd, 65536)
        except OSError:
            d = b""
        if not d:
            return False
        logf.write(d); logf.flush()
        buf += d
        return True

    alive = True
    for op, arg in steps:
        if op == "expect":
            rx = re.compile(arg.encode())
            deadline = min(time.time() + a.step_timeout, t_end)
            while alive and not rx.search(buf) and time.time() < deadline:
                alive = pump(deadline - time.time())
            m = rx.search(buf)
            if not m:
                sys.stderr.write("\ndrive.py: no match for %r\n" % arg)
                ok = False
                break
            buf = buf[m.end():]
        elif op in ("send", "sendline"):
            s = codecs.decode(arg, "unicode_escape").encode("latin-1")
            if op == "sendline":
                s += b"\r" if a.pty else b"\n"
            os.write(wfd, s)
        elif op == "sleep":
            deadline = time.time() + float(arg)
            while alive and time.time() < deadline:
                alive = pump(deadline - time.time())
        elif op == "winsize":
            r, c = map(int, arg.split())
            fcntl.ioctl(wfd, termios.TIOCSWINSZ, struct.pack("HHHH", r, c, 0, 0))
        else:
            sys.exit("drive.py: bad step %r" % op)
    # drain a little, then stop the session
    deadline = time.time() + 2
    while alive and time.time() < deadline:
        alive = pump(deadline - time.time())
    if p.poll() is None:
        os.killpg(p.pid, signal.SIGTERM)
        try:
            p.wait(20)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
    logf.write(b"\ndrive.py: %s, command exit %s\n" % (b"OK" if ok else b"FAIL", str(p.returncode).encode()))
    logf.flush()
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
