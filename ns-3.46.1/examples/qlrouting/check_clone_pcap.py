#!/usr/bin/env python3
"""
Check the traces produced by test-clone.sh (p4src/clone_test.p4).

Every packet that a switch receives from another switch must come back on the
same link as a clone: Ethernet + IPv4 only (22 bytes on a PPP link), protocol
253, total length 20, identification 0x00AB (the tag preserved across the
clone).

The IPv4 checksum is not checked: ns-3 writes headers with the checksum
disabled, so it is 0 on every packet of the simulation.
"""

import glob
import os
import struct
import sys

CLONE_PROTO = 253
CLONE_TAG = 0x00AB
PPP_HDR_LEN = 2
IPV4_HDR_LEN = 20


def read_pcap(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 24:
        return []
    magic = struct.unpack("<I", data[:4])[0]
    endian = "<" if magic in (0xA1B2C3D4, 0xA1B23C4D) else ">"
    frames = []
    offset = 24
    while offset + 16 <= len(data):
        _, _, incl_len, orig_len = struct.unpack(endian + "IIII", data[offset:offset + 16])
        offset += 16
        frames.append((data[offset:offset + incl_len], orig_len))
        offset += incl_len
    return frames


def check_file(path):
    """Returns (originals, clones, errors) for one pcap file."""
    originals = 0
    clones = 0
    errors = []
    for frame, orig_len in read_pcap(path):
        if len(frame) < PPP_HDR_LEN + IPV4_HDR_LEN or frame[:2] != b"\x00\x21":
            continue
        ip = frame[PPP_HDR_LEN:PPP_HDR_LEN + IPV4_HDR_LEN]
        total_len, ident = struct.unpack("!HH", ip[2:6])
        proto = ip[9]
        if proto != CLONE_PROTO:
            originals += 1
            continue

        clones += 1
        if orig_len != PPP_HDR_LEN + IPV4_HDR_LEN:
            errors.append(f"clone of {orig_len} bytes on the wire, expected {PPP_HDR_LEN + IPV4_HDR_LEN}")
        if total_len != IPV4_HDR_LEN:
            errors.append(f"clone with ipv4.total_len={total_len}, expected {IPV4_HDR_LEN}")
        if ident != CLONE_TAG:
            errors.append(f"clone with ipv4.identification={ident:#06x}, expected {CLONE_TAG:#06x}")
    return originals, clones, errors


def main():
    if len(sys.argv) != 2:
        print("Usage: check_clone_pcap.py <traces dir>")
        return 2

    files = sorted(glob.glob(os.path.join(sys.argv[1], "*.pcap")))
    if not files:
        print(f"FAIL: no pcap files in {sys.argv[1]}")
        return 1

    failed = False
    total_clones = 0
    for path in files:
        originals, clones, errors = check_file(path)
        total_clones += clones
        line = f"{os.path.basename(path)}: packets={originals} clones={clones}"
        # On a switch-to-switch link each packet is cloned once by the receiving switch.
        # Allow for the few packets still in flight when the simulation stops.
        if clones > 0 and abs(originals - clones) > 2:
            errors.append(f"{originals} packets but {clones} clones")
        if errors:
            failed = True
            line += "  FAIL: " + "; ".join(sorted(set(errors)))
        print(line)

    if total_clones == 0:
        print("FAIL: no clone found in the traces")
        failed = True

    print("FAIL" if failed else "PASS")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
