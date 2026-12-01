#!/bin/sh
# Build with CMake and run RTP through lwIP's Unix TAP port in both directions.
set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_dir=${LWIP_RTP_BUILD_DIR:-/tmp/lwip-rtp-linux-build}
tap_if=
uv_bin=${UV_BIN:-uv}
cache_dir=${UV_CACHE_DIR:-/tmp/lwip-rtp-uv-cache}
export UV_CACHE_DIR="$cache_dir"
bridge_if=
tap_created=0
bridge_created=0
receiver_pid=

cleanup() {
  if [ -n "$receiver_pid" ]; then
    kill "$receiver_pid" 2>/dev/null || true
    wait "$receiver_pid" 2>/dev/null || true
  fi
  if [ "$bridge_created" -eq 1 ]; then
    sudo ip link delete "$bridge_if" 2>/dev/null || true
  fi
  if [ "$tap_created" -eq 1 ]; then
    sudo ip link delete "$tap_if" 2>/dev/null || true
  fi
}
trap cleanup EXIT HUP INT TERM

cmake -S "$script_dir" -B "$build_dir"
cmake --build "$build_dir" --parallel
"$uv_bin" run "$script_dir/python_peer.py" --help >/dev/null

tap_if="rtptap$$"
bridge_if="rtpbr$$"
export PRECONFIGURED_TAPIF="$tap_if"
sudo modprobe tun
sudo ip tuntap add dev "$tap_if" mode tap user "$(id -un)"
tap_created=1
sudo ip link set dev "$tap_if" up
sudo ip link add name "$bridge_if" type bridge
bridge_created=1
sudo ip link set dev "$bridge_if" address 02:77:00:00:00:01
sudo ip link set dev "$tap_if" master "$bridge_if"
sudo ip addr add 10.77.0.1/24 dev "$bridge_if"
sudo ip link set dev "$bridge_if" up

run_direction() {
  receiver=$1
  sender=$2
  port=$3

  if [ "$receiver" = lwip ]; then
    "$build_dir/rtp_lwip_linux" rx "$port" 10 &
  else
    PYTHONUNBUFFERED=1 "$uv_bin" run "$script_dir/python_peer.py" rx "$port" --count 10 --timeout 15 &
  fi
  receiver_pid=$!
  sleep 0.5

  if [ "$sender" = lwip ]; then
    if ! "$build_dir/rtp_lwip_linux" tx 10.77.0.1 55105 "$port" 10; then
      echo "lwIP sender failed; stopping receiver." >&2
      kill "$receiver_pid" 2>/dev/null || true
      wait "$receiver_pid" 2>/dev/null || true
      receiver_pid=
      return 1
    fi
  elif ! "$uv_bin" run "$script_dir/python_peer.py" tx 10.77.0.200 "$port" --count 10; then
    echo "Python sender failed; stopping receiver." >&2
    kill "$receiver_pid" 2>/dev/null || true
    wait "$receiver_pid" 2>/dev/null || true
    receiver_pid=
    return 1
  fi
  receiver_status=0
  if wait "$receiver_pid"; then
    receiver_status=0
  else
    receiver_status=$?
  fi
  receiver_pid=
  if [ "$receiver_status" -ne 0 ]; then
    echo "$receiver receiver exited with status $receiver_status" >&2
    return "$receiver_status"
  fi
}

run_direction python lwip 55106
run_direction lwip python 55104
printf '%s\n' "RTP interoperability through lwIP's Unix TAP port passed both directions."
