#!/usr/bin/env -S uv run --script
# /// script
# dependencies = ["av", "numpy", "sounddevice"]
# ///
"""Send microphone, audio-file, or Radio Kaszëbë audio as Opus RTP.

Run with:
    uv run rtp_sender.py <destination-ip> <destination-port>
    uv run rtp_sender.py <destination-ip> <destination-port> --file song.mp3
    uv run rtp_sender.py <destination-ip> <destination-port> --radio

With no source option, audio is captured from the default microphone.
"""

from __future__ import annotations

import argparse
import secrets
import socket
import struct
import sys
import time
from fractions import Fraction

import av
import numpy as np
import sounddevice as sd


RADIO_URL = "http://x.radiokaszebe.pl:9000/"
CAPTURE_RATE = 22_000
MIC_OPUS_RATE = 24_000
FILE_OPUS_RATE = 8_000
RADIO_OPUS_RATE = 8_000
RTP_CLOCK_RATE = 48_000
FRAME_MS = 20
RTP_PAYLOAD_TYPE = 96
BITRATE = 32_000


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination_ip", help="RTP receiver IPv4/IPv6 address")
    parser.add_argument("destination_port", type=int, help="RTP UDP port")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--file", "--mp3", dest="audio_file", metavar="PATH",
                        help="play an MP3 or WAV file instead of the microphone")
    source.add_argument("--radio", action="store_true",
                        help="stream Radio Kaszëbë instead of the microphone")
    args = parser.parse_args()
    if not 1 <= args.destination_port <= 65535:
        parser.error("destination_port must be between 1 and 65535")
    return args


class RtpOpusSender:
    def __init__(self, udp: socket.socket, destination: tuple, sample_rate: int):
        try:
            self.encoder = av.CodecContext.create("libopus", "w")
        except (av.error.FFmpegError, ValueError) as exc:
            raise RuntimeError("PyAV cannot find the libopus encoder") from exc
        self.encoder.sample_rate = sample_rate
        self.encoder.layout = "stereo"
        self.encoder.format = "s16"
        self.encoder.bit_rate = BITRATE
        self.encoder.time_base = Fraction(1, sample_rate)
        self.encoder.options = {"application": "audio", "frame_duration": str(FRAME_MS)}
        self.encoder.open()

        self.udp = udp
        self.destination = destination
        self.sample_rate = sample_rate
        self.samples_per_frame = sample_rate * FRAME_MS // 1000
        self.frame_size = self.samples_per_frame * 2  # interleaved stereo
        self.pending = np.empty(0, dtype=np.int16)
        self.ssrc = secrets.randbits(32)
        self.sequence = secrets.randbits(16)
        self.timestamp = secrets.randbits(32)
        self.sent_packets = 0
        self.first_packet = True
        self.next_send_time = time.monotonic()

    def push(self, frame: av.AudioFrame) -> None:
        pcm = frame.to_ndarray().reshape(-1).astype(np.int16, copy=False)
        self.pending = np.concatenate((self.pending, pcm))
        while self.pending.size >= self.frame_size:
            delay = self.next_send_time - time.monotonic()
            if delay > 0:
                time.sleep(delay)

            opus_frame = av.AudioFrame.from_ndarray(
                np.ascontiguousarray(self.pending[:self.frame_size][None, :]),
                format="s16", layout="stereo")
            opus_frame.sample_rate = self.sample_rate
            opus_frame.pts = self.sent_packets * self.samples_per_frame
            opus_frame.time_base = Fraction(1, self.sample_rate)

            for packet in self.encoder.encode(opus_frame):
                payload = bytes(packet)
                if not payload:
                    continue
                header = struct.pack(
                    "!BBHII", 0x80,
                    (0x80 if self.first_packet else 0) | RTP_PAYLOAD_TYPE,
                    self.sequence, self.timestamp, self.ssrc)
                datagram = header + payload
                written = self.udp.sendto(datagram, self.destination)
                if written != len(datagram):
                    raise OSError(f"short UDP send: {written}/{len(datagram)} bytes")
                self.sequence = (self.sequence + 1) & 0xFFFF
                self.timestamp = (self.timestamp + RTP_CLOCK_RATE * FRAME_MS // 1000) & 0xFFFFFFFF
                self.sent_packets += 1
                self.first_packet = False
                # Maintain the media cadence even when decoding returns a burst.
                self.next_send_time = max(
                    self.next_send_time + FRAME_MS / 1000,
                    time.monotonic() + FRAME_MS / 1000)
            self.pending = self.pending[self.frame_size:]


def send_decoded_source(path: str, sender: RtpOpusSender) -> None:
    resampler = av.AudioResampler(format="s16", layout="stereo", rate=sender.sample_rate)
    with av.open(path) as source:
        audio_streams = [stream for stream in source.streams if stream.type == "audio"]
        if not audio_streams:
            raise RuntimeError(f"No audio stream found in {path!r}")
        for decoded in source.decode(audio_streams[0]):
            for converted in resampler.resample(decoded):
                sender.push(converted)
        for converted in resampler.resample(None):
            sender.push(converted)


def send_radio(sender: RtpOpusSender) -> None:
    while True:
        try:
            with av.open(RADIO_URL, timeout=(10, 10)) as radio:
                audio_streams = [stream for stream in radio.streams if stream.type == "audio"]
                if not audio_streams:
                    raise RuntimeError("Radio stream has no audio track")
                resampler = av.AudioResampler(
                    format="s16", layout="stereo", rate=sender.sample_rate)
                print("Connected to Radio Kaszëbë.", flush=True)
                for decoded in radio.decode(audio_streams[0]):
                    for converted in resampler.resample(decoded):
                        sender.push(converted)
        except KeyboardInterrupt:
            raise
        except (OSError, RuntimeError, av.error.FFmpegError) as exc:
            print(f"Radio stream interrupted ({exc}); reconnecting in 2 seconds.",
                  file=sys.stderr, flush=True)
            sender.pending = np.empty(0, dtype=np.int16)
            time.sleep(2)


def send_microphone(sender: RtpOpusSender) -> None:
    resampler = av.AudioResampler(format="s16", layout="stereo", rate=sender.sample_rate)
    capture_pts = 0
    with sd.InputStream(samplerate=CAPTURE_RATE, channels=1, dtype="int16", blocksize=440) as mic:
        print(f"Capturing microphone at {CAPTURE_RATE} Hz; sending Opus RTP.", flush=True)
        while True:
            samples, overflowed = mic.read(440)
            if overflowed:
                print("Warning: microphone overflow; audio samples were lost.", file=sys.stderr)
            stereo = np.repeat(samples[:, 0], 2).reshape(1, -1)
            frame = av.AudioFrame.from_ndarray(
                np.ascontiguousarray(stereo), format="s16", layout="stereo")
            frame.sample_rate = CAPTURE_RATE
            frame.pts = capture_pts
            frame.time_base = Fraction(1, CAPTURE_RATE)
            capture_pts += len(samples)
            for converted in resampler.resample(frame):
                sender.push(converted)


def main() -> int:
    args = parse_args()
    destination = (args.destination_ip, args.destination_port)
    family = socket.AF_INET6 if ":" in args.destination_ip else socket.AF_INET
    sample_rate = (RADIO_OPUS_RATE if args.radio else
                   FILE_OPUS_RATE if args.audio_file else MIC_OPUS_RATE)
    try:
        with socket.socket(family, socket.SOCK_DGRAM) as udp:
            sender = RtpOpusSender(udp, destination, sample_rate)
            mode = ("Radio Kaszëbë" if args.radio else
                    args.audio_file if args.audio_file else "microphone")
            print(f"Sending {mode} to {args.destination_ip}:{args.destination_port} "
                  f"(Opus {sample_rate} Hz stereo, RTP clock {RTP_CLOCK_RATE} Hz, "
                  f"PT={RTP_PAYLOAD_TYPE}). Press Ctrl-C to stop.", flush=True)
            if args.radio:
                send_radio(sender)
            elif args.audio_file:
                send_decoded_source(args.audio_file, sender)
                print(f"Finished after sending {sender.sent_packets} RTP packets.")
            else:
                send_microphone(sender)
    except KeyboardInterrupt:
        print("\nStopped.")
        return 0
    except (OSError, RuntimeError, sd.PortAudioError, av.error.FFmpegError) as exc:
        print(f"RTP sender failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
