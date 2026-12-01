#!/usr/bin/env python3
"""Interoperate with rtp_udp_demo.py using the PyPI `rtp` packet library."""
# /// script
# dependencies = ["rtp"]
# ///
# Run with: uv run python_peer.py --help
import argparse
import socket
import time

from rtp import RTP, PayloadType


def make_packet(sequence):
    packet = RTP(
        marker=(sequence == 0),
        payloadType=PayloadType.DYNAMIC_96,
        sequenceNumber=sequence,
        timestamp=sequence * 160,
        ssrc=0x50595254,
    )
    packet.payload = bytearray((sequence + i) & 0xFF for i in range(16))
    return bytes(packet.toBytearray())


def receive(port, count, timeout):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(timeout)
    try:
        sock.bind(("0.0.0.0", port))
        print(f"Listening on UDP {port}; timeout={timeout:g}s")
        received = 0
        while received < count:
            try:
                data, peer = sock.recvfrom(65535)
            except socket.timeout:
                print(f"Timed out after {received}/{count} RTP datagrams")
                return 1
            try:
                packet = RTP().fromBytearray(bytearray(data))
            except Exception as exc:
                print(f"Discarded malformed datagram from {peer}: {exc}")
                continue
            print(f"RTP from {peer[0]}:{peer[1]} seq={packet.sequenceNumber} "
                  f"ts={packet.timestamp} pt={packet.payloadType.value} "
                  f"marker={packet.marker} payload={len(packet.payload)} bytes")
            received += 1
        return 0
    finally:
        sock.close()


def send(host, port, count):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        for sequence in range(count):
            data = make_packet(sequence)
            sent = sock.sendto(data, (host, port))
            if sent != len(data):
                raise OSError(f"short UDP send: {sent}/{len(data)}")
            print(f"sent RTP seq={sequence} ts={sequence * 160} ({sent} bytes)")
            time.sleep(0.02)
        return 0
    except OSError as exc:
        print(f"UDP send failed: {exc}")
        return 1
    finally:
        sock.close()


def main():
    parser = argparse.ArgumentParser()
    subparsers = parser.add_subparsers(dest="mode", required=True)
    rx = subparsers.add_parser("rx", help="receive RTP datagrams")
    rx.add_argument("port", type=int)
    rx.add_argument("--count", type=int, default=10)
    rx.add_argument("--timeout", type=float, default=5.0)
    tx = subparsers.add_parser("tx", help="send RTP datagrams")
    tx.add_argument("host")
    tx.add_argument("port", type=int)
    tx.add_argument("--count", type=int, default=10)
    args = parser.parse_args()
    if not (1 <= args.port <= 65535) or args.count < 1:
        parser.error("port must be 1..65535 and count must be positive")
    if args.mode == "rx":
        if args.timeout <= 0:
            parser.error("timeout must be positive")
        return receive(args.port, args.count, args.timeout)
    return send(args.host, args.port, args.count)


if __name__ == "__main__":
    raise SystemExit(main())
