# Network audio IO module

## Microphone sinks

- `.wav` file (8kHz, mono, 16bit)
- `.opus` file (8kHz, mono, 16bit)
- RTP stream (8kHz, mono, 16bit, OPUS encoded, UDP)

## Speaker sources

- `.wav` file (8/44.1/48kHz, mono/stereo, 16bit)
- `.mp3` file (8/44.1/48kHz, mono/stereo/joint)
- `.opus` file (8/48kHz, mono/stereo, 16bit)
- RTP stream (8kHz, mono, 16bit, OPUS encoded, UDP, port 5004, 512B max packet size)

## FTP server

## HTTP server

### API

- `/api/file-upload?path=<PATH>`
- `/api/file-rename?from=<FROM>&to=<TO>`
- `/api/file-delete?path=<PATH>`
- `/api/speaker-file?path=<PATH>`
- `/api/speaker-stream`
- `/api/speaker-stop`
- `/api/microphone-file?type=<TYPE>&path=<PATH>`
- `/api/microphone-stream?ip=<IP>&port=<PORT>`
- `/api/microphone-stop`
- `/api/ok`

### Files

- `/index.html` (or just `/`)
- `/api/state.json`
- `/api/files.json`
- `/fs/<PATH>`
