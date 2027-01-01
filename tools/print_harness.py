#!/usr/bin/env python3
"""Send the printing test to a Wii and follow its log over TCP.

    tools/print_harness.py <wii-ip> [--printer IP] [--mode query|mono|color|both]

The Wii must be in the Homebrew Channel.  The test returns there by itself, so
it can be run again and again.  Exit status is the test's own.

It needs only Python, so it can also run on a small computer on the Wii's own
network: copy it there with boot.dol and pass --dol boot.dol.
"""

import argparse
import pathlib
import socket
import struct
import subprocess
import sys
import time
import zlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
DOL = ROOT / "example" / "printtest" / "boot.dol"


def wiiload(wii, data, argv):
    """The Homebrew Channel's upload protocol, version 0.5."""
    args = b"".join(a.encode() + b"\0" for a in argv)
    packed = zlib.compress(data, 9)
    with socket.create_connection((wii, 4299), timeout=10) as s:
        s.settimeout(60)
        s.sendall(b"HAXX" + struct.pack(">BBHII", 0, 5, len(args), len(packed), len(data)))
        s.sendall(packed)
        s.sendall(args)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("wii")
    ap.add_argument("--printer", default="find", help="printer IP (default: mDNS discovery)")
    ap.add_argument("--mode", default="query", choices=["query", "mono", "color", "both"])
    ap.add_argument("--format", default="auto", choices=["auto", "pwg", "urf", "pcl"])
    ap.add_argument("--port", type=int, default=4405, help="TCP port for the log")
    ap.add_argument("--wait", type=int, default=300, help="seconds to wait for the Wii")
    ap.add_argument("--dol", help="send this file instead of building the test")
    args = ap.parse_args()

    dol = pathlib.Path(args.dol) if args.dol else DOL
    if not args.dol:
        subprocess.run(["make", "-C", str(DOL.parent)], check=True, stdout=subprocess.DEVNULL)

    # the address the Wii can reach us at; listen only there
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    probe.connect((args.wii, 4299))
    here = probe.getsockname()[0]
    probe.close()
    server = socket.socket()
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind((here, args.port))
    server.listen(1)

    argv = [dol.name, here, str(args.port), args.printer, args.mode, args.format]
    end = time.time() + args.wait
    while True:
        try:
            wiiload(args.wii, dol.read_bytes(), argv)
            break
        except OSError as e:
            if time.time() > end:
                sys.exit("the Wii never took the file: %s" % e)
            time.sleep(5)
    print("sent; waiting for the Wii to call back on %s:%d" % (here, args.port))

    server.settimeout(60)
    try:
        while True:
            conn, peer = server.accept()
            if peer[0] == args.wii:
                break
            conn.close()
        conn.settimeout(300)
        buf = b""
        while True:
            data = conn.recv(4096)
            if not data:
                sys.exit("log closed before DONE")
            buf += data
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                text = line.decode("utf-8", "replace")
                print("wii| " + text, flush=True)
                if text.startswith("DONE "):
                    sys.exit(int(text.split()[1]))
    except socket.timeout:
        sys.exit("timed out waiting for the Wii")


if __name__ == "__main__":
    main()
