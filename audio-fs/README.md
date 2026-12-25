# Network audio IO module

## Audio IN available sinks

- `.wav` file (8kHz, mono, 16bit)
- `.opus` file (8kHz, mono, 16bit)
- RTP over UDP (8kHz, mono, 16bit, OPUS encoded)

## Audio OUT available sources

- `.wav` file (8/44.1/48kHz, mono/stereo, 16bit)
- `.mp3` file (8/44.1/48kHz, mono/stereo/joint)
- `.opus` file (8/48kHz, mono/stereo, 16bit)
- RTP over UDP (port 5004, 8kHz, mono, 16bit, OPUS encoded, 512B max packet size)

## Interface

- HTTP server (port 80)
- FTP server (ports 20 and 21)
