#!/usr/bin/env -S uv run --script
# /// script
# dependencies = ["av", "numpy", "sounddevice"]
# ///
"""Receive Opus RTP over UDP and play it as 8 kHz, 16-bit mono audio.

Run with:
    uv run rtp_receiver.py <port>
    uv run rtp_receiver.py <port> --bind 0.0.0.0
"""

from __future__ import annotations

import argparse
from collections import deque
import queue
import socket
import struct
import sys
import threading
import time
import wave

import av
import numpy as np
import sounddevice as sd


SAMPLE_RATE = 8_000
CHANNELS = 1
RTP_PAYLOAD_TYPE = 96
MAX_DATAGRAM = 65_535
PLAYBACK_BUFFER_SECONDS = 0.15
PLAYBACK_START_BUFFER_SECONDS = 0.04
RTP_QUEUE_PACKETS = 3


class PcmBuffer:
    """Thread-safe playback FIFO that discards old audio when it falls behind."""

    def __init__(self) -> None:
        self.capacity = int(SAMPLE_RATE * PLAYBACK_BUFFER_SECONDS)
        self.start_threshold = int(SAMPLE_RATE * PLAYBACK_START_BUFFER_SECONDS)
        self.chunks: deque[np.ndarray] = deque()
        self.samples = 0
        self.started = False
        self.dropped_samples = 0
        self.lock = threading.Lock()

    def put(self, pcm: np.ndarray) -> None:
        # Own the samples: the decoded frame storage may be reused by PyAV.
        chunk = np.asarray(pcm, dtype=np.int16).reshape(-1).copy()
        if chunk.size == 0:
            return
        with self.lock:
            self.chunks.append(chunk)
            self.samples += chunk.size
            excess = self.samples - self.capacity
            self.dropped_samples += max(0, excess)
            while excess > 0 and self.chunks:
                oldest = self.chunks[0]
                if oldest.size <= excess:
                    self.chunks.popleft()
                    self.samples -= oldest.size
                    excess -= oldest.size
                else:
                    self.chunks[0] = oldest[excess:]
                    self.samples -= excess
                    excess = 0

    def read_into(self, output: np.ndarray) -> None:
        output.fill(0)
        needed = output.size
        written = 0
        with self.lock:
            if not self.started:
                if self.samples < self.start_threshold:
                    return
                self.started = True
            while needed and self.chunks:
                chunk = self.chunks[0]
                count = min(needed, chunk.size)
                output[written:written + count] = chunk[:count]
                written += count
                needed -= count
                self.samples -= count
                if count == chunk.size:
                    self.chunks.popleft()
                else:
                    self.chunks[0] = chunk[count:]


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="UDP port to listen on")
    parser.add_argument("--bind", default="0.0.0.0",
                        help="local address to bind (default: all IPv4 interfaces)")
    parser.add_argument("--wav", metavar="PATH",
                        help="also record decoded audio as 8 kHz, 16-bit mono WAV")
    parser.add_argument("--stats", action="store_true",
                        help="report receive and playback queue depth every 5 seconds")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("port must be between 1 and 65535")
    return args


def extract_opus_payload(packet: bytes) -> bytes:
    """Validate the RTP header and return its payload, accounting for extensions/padding."""
    if len(packet) < 12:
        raise ValueError("packet is shorter than the RTP header")
    first, second = packet[0], packet[1]
    if first >> 6 != 2:
        raise ValueError("unsupported RTP version")
    if (second & 0x7F) != RTP_PAYLOAD_TYPE:
        raise ValueError(f"unexpected RTP payload type {second & 0x7F}")

    offset = 12 + 4 * (first & 0x0F)
    if offset > len(packet):
        raise ValueError("truncated RTP CSRC list")
    if first & 0x10:
        if offset + 4 > len(packet):
            raise ValueError("truncated RTP extension header")
        extension_words = struct.unpack_from("!H", packet, offset + 2)[0]
        offset += 4 + extension_words * 4
        if offset > len(packet):
            raise ValueError("truncated RTP extension data")

    end = len(packet)
    if first & 0x20:
        padding = packet[-1]
        if padding == 0 or padding > end - offset:
            raise ValueError("invalid RTP padding")
        end -= padding
    if offset >= end:
        raise ValueError("RTP packet contains no payload")
    return packet[offset:end]


def main() -> int:
    args = parse_args()
    family = socket.AF_INET6 if ":" in args.bind else socket.AF_INET
    try:
        decoder = av.CodecContext.create("opus", "r")
        decoder.sample_rate = SAMPLE_RATE
        decoder.layout = "mono"
        decoder.open()
        resampler = av.AudioResampler(format="s16", layout="mono", rate=SAMPLE_RATE)
        with socket.socket(family, socket.SOCK_DGRAM) as udp:
            udp.bind((args.bind, args.port))
            print(f"Listening on {args.bind}:{args.port} for Opus RTP (PT={RTP_PAYLOAD_TYPE}); "
                  "playing 8 kHz, 16-bit mono. Press Ctrl-C to stop.", flush=True)
            packets: queue.Queue[tuple[bytes, tuple, float]] = queue.Queue(
                maxsize=RTP_QUEUE_PACKETS)
            dropped_packets = 0

            def receive_packets() -> None:
                nonlocal dropped_packets
                while True:
                    datagram, peer = udp.recvfrom(MAX_DATAGRAM)
                    packet = (datagram, peer, time.monotonic())
                    try:
                        packets.put_nowait(packet)
                    except queue.Full:
                        # Drop the oldest packet only when the short receive
                        # queue is full, keeping playback close to live audio.
                        try:
                            packets.get_nowait()
                        except queue.Empty:
                            pass
                        else:
                            dropped_packets += 1
                        try:
                            packets.put_nowait(packet)
                        except queue.Full:
                            pass

            threading.Thread(target=receive_packets, daemon=True).start()
            wav_file = wave.open(args.wav, "wb") if args.wav else None
            try:
                if wav_file:
                    wav_file.setnchannels(CHANNELS)
                    wav_file.setsampwidth(2)
                    wav_file.setframerate(SAMPLE_RATE)
                pcm_buffer = PcmBuffer()

                def play_callback(outdata, frames, _time_info, _status):
                    pcm_buffer.read_into(np.frombuffer(outdata, dtype=np.int16, count=frames))

                with sd.RawOutputStream(samplerate=SAMPLE_RATE, channels=CHANNELS,
                                        dtype="int16", blocksize=0,
                                        latency="low",
                                        callback=play_callback) as output:
                    last_stats = time.monotonic()
                    while True:
                        datagram, peer, received_at = packets.get()
                        if args.stats and time.monotonic() - last_stats >= 5:
                            with pcm_buffer.lock:
                                buffered_samples = pcm_buffer.samples
                                dropped_samples = pcm_buffer.dropped_samples
                            print(f"RTP queue: {packets.qsize()}/{RTP_QUEUE_PACKETS}; "
                                  f"packet age: {time.monotonic() - received_at:.3f}s; "
                                  f"playback queue: {buffered_samples / SAMPLE_RATE:.3f}s; "
                                  f"dropped packets: {dropped_packets}; "
                                  f"dropped audio: {dropped_samples / SAMPLE_RATE:.3f}s",
                                  file=sys.stderr, flush=True)
                            last_stats = time.monotonic()
                        try:
                            payload = extract_opus_payload(datagram)
                            for frame in decoder.decode(av.Packet(payload)):
                                for pcm_frame in resampler.resample(frame):
                                    pcm = np.ascontiguousarray(pcm_frame.to_ndarray().T).tobytes()
                                    pcm_buffer.put(np.frombuffer(pcm, dtype=np.int16))
                                    if wav_file:
                                        wav_file.writeframesraw(pcm)
                        except (ValueError, av.error.FFmpegError) as exc:
                            print(f"Ignoring invalid RTP packet from {peer}: {exc}",
                                  file=sys.stderr, flush=True)
            finally:
                if wav_file:
                    wav_file.close()
                    print(f"Saved WAV recording to {args.wav}", flush=True)
    except KeyboardInterrupt:
        print("\nStopped.")
        return 0
    except (OSError, sd.PortAudioError, av.error.FFmpegError) as exc:
        print(f"RTP receiver failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
