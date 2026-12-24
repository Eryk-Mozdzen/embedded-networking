# lwIP RTP packet module

This add-on provides RTP version 2 packet serialization, parsing, sequence
validation, interval loss fraction calculations, and an RTP-over-UDP session
wrapper using lwIP's raw UDP API. It uses lwIP's `u8_t`/`u16_t`/`u32_t`,
`err_t`, pbuf, and UDP conventions. Add `rtp.c` and `rtp_udp.c` to your
application build and include `third-party/lwip-rtp` and use `<lwip/rtp_udp.h>`; no lwIP source changes are needed.

Each `struct rtp_pcb` owns one UDP PCB, so create one session per RTP flow.
The wrapper receives UDP datagrams, validates RTP packets, frees the incoming
pbuf after the application callback, and invokes the callback with
parsed fields and a payload view valid for that callback. Chained incoming
pbufs are coalesced using lwIP allocation only when needed. Sending allocates a
`PBUF_RAM` pbuf, builds the RTP header and payload in it, passes it to lwIP's
UDP send routine, then releases the pbuf. This keeps packet storage in lwIP's
allocator and removes application-owned scratch buffers. `rtp_send()` uses a
connected peer; `rtp_sendto()` addresses a peer for each packet. Synchronous
errors, including pbuf allocation failure, are returned as `err_t`.

Example setup (call from lwIP's required core context):

```c
static struct rtp_pcb sensor_stream;
static struct rtp_pcb sensor_sender;

static void
sensor_rtp_recv(void *arg, struct rtp_pcb *pcb,
                const struct rtp_packet *packet,
                const ip_addr_t *addr, u16_t port)
{
  /* Consume packet->payload before returning; it points into an lwIP pbuf. */
}

/* Receive-capable session; packet storage comes from lwIP. */
rtp_init(&sensor_stream, sensor_rtp_recv, NULL);

/* Send-only session: pass NULL when no receive callback is needed. */
rtp_init(&sensor_sender, NULL, NULL);

/* Bind/connect and send with rtp_bind(), rtp_connect(),
 * rtp_send(), or rtp_sendto(). */
```

RTP and UDP are connectionless. lwIP's raw UDP API in this tree has no peer
hangup callback; detect inactivity with an application timeout. RTCP, payload
codecs, negotiation (SDP), security (SRTP), and jitter buffering are not part
of this add-on.

The packet parser checks version, CSRC and extension bounds, and padding length.
It supports the generic RFC 3550 extension block (profile identifier and
32-bit-word data); interpretation of profile-specific extension contents is
left to the caller. Payload type interpretation is profile-defined.

## Linux interoperability example

The single Linux example builds with CMake against lwIP's Unix port and TAP
netif. It sends and receives through lwIP's real IP, ARP, UDP, and RTP code;
Python's `rtp` package supplies the peer. `uv` installs the dependency declared
in a comment in `python_peer.py`.

Build it with:

```sh
cmake -S example/linux -B /tmp/lwip-rtp-linux-build
cmake --build /tmp/lwip-rtp-linux-build
```

The TAP setup needs `sudo`, `iproute2`, and the TUN/TAP kernel module. The
script creates a temporary TAP interface and bridge, runs both directions,
then removes those interfaces:

```sh
./example/linux/run_interop.sh
```

The lwIP endpoint uses `10.77.0.200`; the TAP host bridge uses `10.77.0.1`.
The check verifies ten packets in each direction and checks sequence numbers,
timestamps, marker, payload type, and payload bytes.

## References

* [RFC 3550: RTP: A Transport Protocol for Real-Time Applications](https://datatracker.ietf.org/doc/html/rfc3550)
* [RFC 3551: RTP Profile for Audio and Video Conferences with Minimal Control](https://datatracker.ietf.org/doc/html/rfc3551)
