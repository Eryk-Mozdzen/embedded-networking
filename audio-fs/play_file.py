#!/usr/bin/env -S uv run --script

import json
import pathlib
import urllib.error
import urllib.parse
import urllib.request

DEVICE = "http://192.168.7.2"
FILE = pathlib.Path("/tmp/audio-fs-public-domain-imprint.mp3")
TIMEOUT = 600


def post(url, data=b"", content_type="application/octet-stream"):
    request = urllib.request.Request(
        url, data=data, method="POST", headers={"Content-Type": content_type}
    )
    try:
        with urllib.request.urlopen(request, timeout=TIMEOUT) as response:
            return response.read().decode("utf-8", errors="replace").strip()
    except urllib.error.HTTPError as error:
        details = error.read().decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"HTTP {error.code}: {details or error.reason}") from error
    except urllib.error.URLError as error:
        raise RuntimeError(f"HTTP request failed: {error.reason}") from error


def file_exists(url, name):
    try:
        with urllib.request.urlopen(url, timeout=TIMEOUT) as response:
            files = json.loads(response.read())
    except urllib.error.HTTPError as error:
        details = error.read().decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"HTTP {error.code}: {details or error.reason}") from error
    except urllib.error.URLError as error:
        raise RuntimeError(f"HTTP request failed: {error.reason}") from error
    except json.JSONDecodeError as error:
        raise RuntimeError(
            "device returned invalid JSON for /api/files.json"
        ) from error

    return any(item.get("path") == name and not item.get("directory") for item in files)


def main():
    source = FILE.expanduser()
    if not source.is_file():
        raise SystemExit(f"FILE does not exist: {source}")

    device = DEVICE.rstrip("/") + "/"
    if urllib.parse.urlsplit(device).scheme not in ("http", "https"):
        raise SystemExit("DEVICE must start with http:// or https://")

    remote_name = source.name
    upload_url = urllib.parse.urljoin(
        device, "api/file-upload?" + urllib.parse.urlencode({"path": remote_name})
    )
    files_url = urllib.parse.urljoin(device, "api/files.json")
    play_url = urllib.parse.urljoin(
        device, "api/speaker-file?" + urllib.parse.urlencode({"path": remote_name})
    )

    try:
        if file_exists(files_url, remote_name):
            print(f"{remote_name} already exists on the device; skipping upload.")
        else:
            print(f"Uploading {source} as {remote_name}...")
            post(upload_url, source.read_bytes())
        print("Starting speaker playback...")
        post(play_url)
    except (OSError, RuntimeError) as error:
        raise SystemExit(error)

    print("Playback started.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
