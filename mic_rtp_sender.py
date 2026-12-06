#!/usr/bin/env -S uv run --script
# /// script
# dependencies = ["av", "numpy", "sounddevice"]
# ///
"""Capture microphone audio, encode it as Opus, and send RTP over UDP.

Run with:
    uv run mic_rtp_sender.py <destination-ip> <destination-port>

For example, to send to the embedded receiver listening on UDP port 5004:
    uv run mic_rtp_sender.py 192.0.2.10 5004

The receiver must interpret the selected RTP payload type (default 96) as
Opus, stereo. The microphone's mono samples are duplicated into left and right
channels. Configure its Opus decoder for 24,000 Hz PCM output, or another
supported Opus output rate; the RTP timestamp clock remains 48,000 Hz.

Capture is 22,000 Hz. It is resampled to 24,000 Hz for Opus encoding. Opus RTP
timestamps always use a 48,000 Hz clock, so a 20 ms packet advances timestamp
by 960 regardless of the Opus encoder's 24,000 Hz PCM rate.
"""

from __future__ import annotations

import argparse
import secrets
import socket
import struct
import sys
from fractions import Fraction

import av
import numpy as np
import sounddevice as sd


CAPTURE_RATE = 22_000
OPUS_RATE = 24_000
RTP_CLOCK_RATE = 48_000
FRAME_MS = 20
SAMPLES_PER_FRAME = OPUS_RATE * FRAME_MS // 1000
RTP_TIMESTAMP_STEP = RTP_CLOCK_RATE * FRAME_MS // 1000
RTP_VERSION_BYTE = 0x80


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination_ip", help="RTP receiver IPv4/IPv6 address")
    parser.add_argument("destination_port", type=int, help="RTP UDP port")
    def device_value(value: str) -> str | int:
        return int(value) if value.isdecimal() else value

    parser.add_argument("--device", type=device_value,
                        help="sounddevice input device name or index")
    parser.add_argument("--bitrate", type=int, default=32_000,
                        help="Opus bitrate in bits/s (default: 32000)")
    parser.add_argument("--payload-type", type=int, default=96,
                        help="RTP payload type; configure the receiver to match (default: 96)")
    parser.add_argument("--ssrc", type=lambda value: int(value, 0),
                        help="RTP SSRC integer (default: random)")
    args = parser.parse_args()
    if not 1 <= args.destination_port <= 65535:
        parser.error("destination_port must be between 1 and 65535")
    if not 0 <= args.payload_type <= 127:
        parser.error("payload type must be between 0 and 127")
    if args.bitrate <= 0:
        parser.error("bitrate must be positive")
    if args.ssrc is not None and not 0 <= args.ssrc <= 0xFFFFFFFF:
        parser.error("SSRC must fit in 32 bits")
    return args


def make_encoder(bitrate: int) -> av.AudioCodecContext:
    try:
        encoder = av.CodecContext.create("libopus", "w")
    except (av.error.FFmpegError, ValueError) as exc:
        raise RuntimeError(
            "PyAV cannot find the libopus encoder. Install a PyAV build with libopus support."
        ) from exc
    encoder.sample_rate = OPUS_RATE
    encoder.layout = "stereo"
    encoder.format = "s16"
    encoder.bit_rate = bitrate
    encoder.time_base = Fraction(1, OPUS_RATE)
    encoder.options = {"application": "audio", "frame_duration": str(FRAME_MS)}
    encoder.open()
    return encoder


def rtp_datagram(payload: bytes, seq: int, timestamp: int, ssrc: int,
                 payload_type: int, marker: bool) -> bytes:
    second_byte = (0x80 if marker else 0) | payload_type
    return struct.pack("!BBHII", RTP_VERSION_BYTE, second_byte, seq,
                       timestamp, ssrc) + payload


def main() -> int:
    args = parse_args()
    destination = (args.destination_ip, args.destination_port)
    ssrc = args.ssrc if args.ssrc is not None else secrets.randbits(32)
    sequence = secrets.randbits(16)
    timestamp = secrets.randbits(32)
    resampler = av.AudioResampler(format="s16", layout="stereo", rate=OPUS_RATE)
    encoder = make_encoder(args.bitrate)
    pending = np.empty(0, dtype=np.int16)
    capture_pts = 0
    sent_packets = 0

    try:
        with socket.socket(socket.AF_INET6 if ":" in args.destination_ip else socket.AF_INET,
                           socket.SOCK_DGRAM) as udp:
            with sd.InputStream(samplerate=CAPTURE_RATE, channels=1, dtype="int16",
                                device=args.device, blocksize=440) as microphone:
                print(f"Capturing mono audio at {CAPTURE_RATE} Hz, duplicating to stereo; "
                      f"sending Opus RTP to "
                      f"{args.destination_ip}:{args.destination_port} (PT={args.payload_type}, "
                      f"SSRC=0x{ssrc:08x}). Press Ctrl-C to stop.", flush=True)
                while True:
                    samples, overflowed = microphone.read(440)
                    if overflowed:
                        print("Warning: microphone input overflow; audio samples were lost.",
                              file=sys.stderr)
                    # Packed s16 stereo is interleaved: L0,R0,L1,R1,...
                    duplicated = np.repeat(samples[:, 0], 2).reshape(1, -1)
                    frame = av.AudioFrame.from_ndarray(
                        np.ascontiguousarray(duplicated), format="s16", layout="stereo")
                    frame.sample_rate = CAPTURE_RATE
                    frame.pts = capture_pts
                    frame.time_base = Fraction(1, CAPTURE_RATE)
                    capture_pts += len(samples)

                    converted = resampler.resample(frame)
                    for converted_frame in converted:
                        pcm = converted_frame.to_ndarray().reshape(-1).astype(np.int16, copy=False)
                        pending = np.concatenate((pending, pcm))

                    interleaved_frame_size = SAMPLES_PER_FRAME * 2
                    while pending.size >= interleaved_frame_size:
                        opus_frame = av.AudioFrame.from_ndarray(
                            np.ascontiguousarray(pending[:interleaved_frame_size][None, :]),
                            format="s16", layout="stereo")
                        opus_frame.sample_rate = OPUS_RATE
                        opus_frame.pts = sent_packets * SAMPLES_PER_FRAME
                        opus_frame.time_base = Fraction(1, OPUS_RATE)
                        for packet in encoder.encode(opus_frame):
                            payload = bytes(packet)
                            if not payload:
                                continue
                            datagram = rtp_datagram(payload, sequence, timestamp, ssrc,
                                                    args.payload_type, sent_packets == 0)
                            written = udp.sendto(datagram, destination)
                            if written != len(datagram):
                                raise OSError(f"short UDP send: {written}/{len(datagram)} bytes")
                            sequence = (sequence + 1) & 0xFFFF
                            timestamp = (timestamp + RTP_TIMESTAMP_STEP) & 0xFFFFFFFF
                            sent_packets += 1
                        pending = pending[interleaved_frame_size:]
    except KeyboardInterrupt:
        print(f"\nStopped after sending {sent_packets} RTP packets.")
        return 0
    except (OSError, RuntimeError, sd.PortAudioError, av.error.FFmpegError) as exc:
        print(f"RTP microphone sender failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
