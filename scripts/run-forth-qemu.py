#!/usr/bin/env python3
"""Boot the Forth-REPL ISO in QEMU and exercise the interactive Forth REPL over
a Unix-socket serial link.

Usage: ACCEL=kvm|tcg ISO=build/ISO/os-forth.iso ./scripts/run-forth-qemu.py
"""
import os
import socket
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ISO = os.environ.get("ISO", os.path.join(ROOT, "build/ISO/os-forth.iso"))
ACCEL = os.environ.get("ACCEL", "auto")
TIMEOUT = float(os.environ.get("TIMEOUT", "120"))

accel_args = []
if ACCEL == "kvm" or (ACCEL == "auto" and os.access("/dev/kvm", os.R_OK)):
    accel_args = ["-accel", "kvm", "-cpu", "host"]
else:
    accel_args = ["-accel", "tcg", "-cpu", "qemu64,+sse2"]

if not os.path.exists(ISO):
    print("error: ISO not found:", ISO, file=sys.stderr)
    sys.exit(1)

sock_path = os.path.join(tempfile.gettempdir(), "cardinal-forth-%d.sock" % os.getpid())
try:
    os.unlink(sock_path)
except FileNotFoundError:
    pass

cmd = [
    "qemu-system-x86_64", "-machine", "q35", *accel_args,
    "-m", "512", "-smp", "2", "-cdrom", ISO, "-boot", "d",
    "-display", "none", "-no-reboot",
    "-serial", "unix:%s,server=on,wait=off" % sock_path,
]
proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
try:
    deadline = time.time() + TIMEOUT
    s = None
    while time.time() < deadline:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(sock_path)
            break
        except OSError:
            if s:
                s.close()
            s = None
            time.sleep(0.2)
    if s is None:
        print("[run-forth] FAIL: could not connect to serial socket")
        sys.exit(1)
    s.settimeout(1.0)
    buf = b""
    while time.time() < deadline:
        try:
            d = s.recv(4096)
            if not d:
                break
            buf += d
            if b"forth> " in buf:
                break
        except socket.timeout:
            continue
    if b"forth> " not in buf:
        print("[run-forth] FAIL: no Forth prompt; serial tail:")
        print(buf[-2000:].decode(errors="replace"))
        sys.exit(1)
    print("[run-forth] REPL ready")

    tests = [
        (b"2 3 + 4 * .\n", b"20 "),
        (b": sq dup * ; 7 sq .\n", b"49 "),
        (b": fact dup 1 <= if drop 1 else dup 1- fact * then ; 6 fact .\n", b"720 "),
        (b"variable x 42 x ! x @ .\n", b"42 "),
        (b"65 emit 66 emit cr\n", b"AB"),
        (b": greet .\" hello-forth\" ; greet\n", b"hello-forth"),
        (b"words\n", b"dup"),
        (b"1 0 /\n", b"error"),
    ]
    ok = True
    for cmd_bytes, expect in tests:
        s.sendall(cmd_bytes)
        out = b""
        t_end = time.time() + 5.0
        while time.time() < t_end:
            try:
                d = s.recv(4096)
                if not d:
                    break
                out += d
                if b"forth> " in out:
                    break
            except socket.timeout:
                pass
        if expect not in out:
            print("[run-forth] FAIL: cmd %r expected %r got %r" %
                  (cmd_bytes, expect, out[-300:]))
            ok = False
            break
        print("[run-forth] PASS: %s -> %r" %
              (cmd_bytes.decode().strip(), expect.decode()))
    s.close()
    print("[run-forth] RESULT:", "PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)
finally:
    proc.terminate()
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        proc.kill()
    try:
        os.unlink(sock_path)
    except FileNotFoundError:
        pass
