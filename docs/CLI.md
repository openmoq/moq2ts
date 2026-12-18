# moq2ts headless CLI (`moq2ts-cli`)

`moq2ts-cli` is a headless MSFTS (MPEG-TS over MOQT) publisher. It reuses the same
streaming core as the GUI but runs under `QCoreApplication`, so it needs **no
display server** and is intended for Linux/server deployment near an encoder.

It reads a **seekable `.ts` file**, a **live stream** (named FIFO or
`/dev/stdin`), or a **live SRT feed**, and publishes `draft-gregoire-moq-msfts`
objects to a MOQT relay.

## Build

Requirements: CMake 3.24+, a C++20 compiler, Qt 6 (or Qt 5) Core/Gui/Widgets, and
pkg-config. `libsrt` is needed for SRT ingest and FFmpeg's libav* for capture and
duration probing; both are found through pkg-config and the build degrades
gracefully if they are absent. The real-relay build additionally needs OpenSSL.

FFmpeg's libavformat loads the GnuTLS build of libsrt (`libsrt-gnutls`), so the
build links that same library when it is installed, and configures moqxr without
its own SRT ingest, which moq2ts does not use. Exactly one libsrt is then loaded:
two copies export the same symbols and crash the process at exit. `ldd
build/moq2ts-cli | grep srt` should list only `libsrt-gnutls`.

On Debian/Ubuntu:

```bash
sudo apt install cmake g++ pkg-config qt6-base-dev libsrt-openssl-dev \
                 libavcodec-dev libavformat-dev libavutil-dev libavdevice-dev \
                 libswresample-dev libswscale-dev libssl-dev
```

The CLI is built alongside the GUI. Two build flavors:

```bash
# Mock build: no relay and no moqxr SDK, accepts only mock:// endpoints.
# Self-contained, so this is the quickest way to check the tree compiles.
cmake -S . -B build-mock -DMOQ2TS_BUILD_WITH_MOCK_MOQXR=ON
cmake --build build-mock -j

# Real relay build: needs the moqxr publisher SDK. Point at either a prebuilt
# SDK directory (containing include/ and lib/*.a) ...
cmake -S . -B build -DMOQXR_SDK_DIR=/path/to/openmoq-publisher-sdk
cmake --build build -j

# ... or a moqxr source checkout, which is built as a subproject.
cmake -S . -B build -DMOQXR_SOURCE_DIR=/path/to/moqxr
cmake --build build -j
```

The real build needs moqxr v0.4.4 or newer and looks for a sibling `../moqxr`
source checkout by default. Set
`MOQXR_SDK_DIR` or `MOQXR_SOURCE_DIR` to use another location. If the selected
moqxr headers are unavailable, configuration fails; a mock build must be
requested explicitly with `MOQ2TS_BUILD_WITH_MOCK_MOQXR=ON`.

Binaries: `build/moq2ts-cli` (real) or `build-mock/moq2ts-cli` (mock).

## Options

| Option | Default | Meaning |
| --- | --- | --- |
| `--endpoint <url>` | `mock://local` | MOQT relay URL (`moqt://` or `https://`); `mock://...` selects local logging and is required in mock builds |
| `--endpoints-file <path>` | none | Relay URLs, one per line (blank lines are skipped; `#` at the start of a line or after a space starts a comment), in place of `--endpoint`. `SIGHUP` rereads the file (see "Relays at run time") |
| `--namespace <ns>` | `live/ch1` | MOQT track namespace |
| `--video <path>` | - | TS/M2TS source: seekable file, FIFO, or `/dev/stdin` |
| `--audio <path>` | - | Alternate single-stream TS source path |
| `--srt-config <path>` | - | SRT ingest: JSON caller config (see below). Takes the place of `--video`, and implies `--unmodified` |
| `--config <file>` | - | Publish several programs of one live source as per-program tracks, as a JSON configuration states (see "Run: several programs from a JSON configuration"). Takes no other option |
| `--camera <id>` / `--mic <id>` | - | Capture device ids (instead of a TS source) |
| `--program <n>` | `0` | Per-program: the MPEG program to carry (0 = first). Unmodified multiplex: the reference program that the catalog names (0 = none) |
| `--unmodified` | off | Unmodified carriage: forward every source packet unchanged (no PID filter or rewrite). The catalog carries the source PAT and PMT as initialization data. The track is `unmodified-program` for a single-program source and `unmodified-multiplex` otherwise; without a PAT the track is refused |
| `--transparent`, `--publish-multiplex` | off | Aliases of `--unmodified`; `--transparent` is kept for existing scripts |
| `--announce-early` | off | With `--unmodified`: publish the catalog as soon as the PAT and PMT arrive, without waiting for media, so that a subscriber can subscribe before it starts. The publisher reads nothing ahead: the catalog does not declare random access, no rate is measured from the PCR (give `--mux-rate` or `--video-bitrate` for the catalog bitrate). Nothing is published before the first random access point, on a multiplex without `--program` that of its first program; after 10 s of PCR time (or 20,000 packets without a PCR) with none, publishing starts with a warning. Not for SRT ingest or `--config` |
| `--retain-si` | off | Per-program mode: also keep DVB SI PIDs (NIT/SDT/EIT/TDT-TOT). The SDT and the EIT keep the carried service only; the NIT, BAT, TDT, and TOT pass unchanged |
| `--si <list>` | none | Per-program mode: keep the listed DVB SI tables, a comma-separated list of `nit`, `sdt`, `bat`, `eit-pf`, `eit-schedule`, `tdt-tot`, or `all`. The PIDs are 0x0010 (NIT), 0x0011 (SDT and BAT), 0x0012 (EIT), and 0x0014 (TDT and TOT); the catalog lists them in `mpeg2tsSiPids`. When only one of SDT and BAT (or of `eit-pf` and `eit-schedule`) is listed, the PID is kept and the sections of the other table are dropped. The SDT and the EIT keep the carried service only. Combining `--si` with `--retain-si` is an error; `--retain-si` is the same as `--si all` |
| `--retain-null` | off | Per-program mode: also keep null (0x1FFF) packets |
| `--mux-rate <bps>` | `0` | Advisory stuffing target for `per-program` carriage and a candidate for the MSF `bitrate` field. With 0, a per-program track of a single-program source without `--retain-null` measures the rate from the PCR when the source carries null packets, and a warning says when no rate is declared. MSFTS-02 forbids `mpeg2tsMuxRate` in both unmodified modes; an explicit value there produces a warning and is omitted from that field |
| `--fragment-ms <ms>` | `250` | Object media-duration hint and local mock pacing; RAPs determine media Group boundaries |
| `--segment-bytes <n>` | `65536` | Target object size |
| `--draft <n>` | `22` | MOQT transport draft version: 14, 16, 17, 18, 21, or 22. The relay must list it in `moqt_versions` |
| `--accessible-window <seconds>` | `300` | Live sources: the window that the media timeline covers. The catalog declares it as `accessibleWindowTime` (editor's copy of MSF) on the media track, and the timeline track keeps the records inside it. Every Group repeats the whole timeline and a record weighs about 36 bytes, so without a window the track would pass 3 MB per Object after 48 hours of 2 s Groups. `0` declares no window and keeps every record |
| `--no-timeline` | off | Publish no media timeline track. MSF 7 makes it optional |
| `--no-reconnect` | off | Exit when the relay connection ends. By default a live publish (SRT, FIFO, pipe or capture source) connects to the relay again after 2 s, then 2 s longer after each failed attempt up to 60 s, sends the latest catalog, and goes on from the next Group of every track; Group IDs keep increasing. Before any connection has worked, it exits with status 1 on an error that a retry cannot fix, or when 10 attempts fail; after that, it retries every error and logs a permanent one as an error |
| `--auth-token-file <path>` | - | A file that holds the authorization token that the session setup carries (MOQT AUTHORIZATION TOKEN, sent by value), as raw bytes or as text that starts with `base64:` or `hex:`, as moqx-issuer writes it. moq2ts reads it at each connection, so replace it atomically (write a new file, then rename it over the old one) to rotate the token. A file that cannot be read or used ends the publish with status 1. Prefer `base64:` or `hex:`: raw bytes keep a trailing newline as part of the token. moq2ts never logs it |
| `--auth-token-type <type>` | `16` | The token type of the authorization token, as the relay expects it (moqx: `auth.token_type`) |
| `--close-delay <ms>` | `2000` | How long the session stays open after the whole source went out, before the publisher closes it, from 0 to 60000. The publisher closes once its data is acknowledged, which does not mean that the relay has read it, and a relay may drop unread data on the close, losing the end of the stream. The wait applies to a file published to its end (also one that stops on a read error) and to a live source that ended its broadcast; a stop, a failed publish, a live source that stops on an error and a live session that ends for a changed PAT close at once. `--config` always uses the default. A longer wait helps a slow or loaded relay; no wait is a guarantee |
| `--quic-idle-timeout <ms>` | `0` | The QUIC idle timeout offered to the relay. A relay that vanished, for example after a restart, is noticed within it, so a live publish reconnects sooner. Below 5000 ms it also shortens each connection attempt, so a relay that does not answer fails sooner; above that, moqxr's own 5 s handshake wait applies. `0` keeps the default, 30 s; otherwise from 1000 to 600000. Needs a moqxr with `EndpointConfig::idle_timeout_ms` |
| `--cc-algo <name>` | `newreno` | The QUIC congestion controller of the relay connection, by its picoquic name: `newreno`, `cubic`, `dcubic`, `fast`, `bbr`, `bbr1`, `prague` or `c4`. Needs a moqxr with `EndpointConfig::congestion_control`; with an older one, giving the option ends the publish with an error |
| `--insecure` | off | Do not verify the relay certificate. By default it is verified against `$SSL_CERT_FILE` or the system CA bundle, so a relay with a self-signed certificate needs this flag; use it for local or test relays only |
| `--initial-group-id <n>` | `0` | The Group ID of the first Group of the media track (0 to 2^62 - 1); the media timeline uses the same IDs. For a publisher that takes over from another and must count on above its Groups. Not with `--config` or capture |
| `--log-groups` | off | Print `[group] track=<name> id=<n>` on stdout when the first Object of each Group of a media track goes to the publisher, with the Group ID on the wire. With several `--endpoint` values, once per Group. Not with `--config` |
| `--metrics-port <port>` | off | Serve Prometheus `/metrics` and JSON `/info` over HTTP on this port (1 to 65535) while publishing; see [METRICS.md](METRICS.md). If the port cannot be opened (another process holds it), moq2ts logs an error, keeps publishing, and tries the port again every 5 s, so the endpoint comes up without a restart once the port is free. Exits with status 1 if the build has no metrics endpoint. With `--config`, use the file's `"metrics"` object instead |
| `--metrics-address <ip>` | `127.0.0.1` | The address `--metrics-port` binds; exits with status 1 if it is not an IP address. The endpoint has no authentication or TLS: bind a public address only behind a firewall |
| `--paced` | off | File sources only: pace publishing at media rate instead of as fast as possible |
| `--width/--height/--fps/--video-bitrate` | 1920/1080/30/2500 | Capture params |
| `--sample-rate/--channels/--audio-bitrate/--audio-codec` | 48000/2/160/aac | Audio params |

`Ctrl-C` (SIGINT) or SIGTERM stops gracefully. Exit code 0 on clean completion, 1
on error, 2 on invalid arguments.

A live source (capture, FIFO, pipe, or SRT) waits for subscribers for as long as
it runs. A file source waits 120 s for its first subscriber. When the session
ends while a live source still runs, without a stop or the end of the source,
moq2ts logs a warning that says so and exits with code 1.

When the relay accepts the namespace, moq2ts prints `[ready] namespace accepted`
once on stdout, so that a supervisor can tell that publishing has started. With
several `--endpoint` values it prints `[ready] path=N namespace accepted` once
per relay. A relay that accepts again after a reconnection is not reported
again. A build without moqxr never prints it.

With several `--endpoint` values, each `[stats] path=N` and `[final] path=N`
line ends with `state=up|down` and `reconnects=<n>`. A path is up while its relay
has accepted the namespace in the current session; `reconnects` counts the
sessions the relay accepted after a session it had accepted was lost, the same
count as `moq_publisher_reconnects_total` in [METRICS.md](METRICS.md). A new
session after a change of the source's PAT is not a reconnection. moq2ts reads
the state every 200 ms and prints `[conn] path=N up` or `[conn] path=N down` on
stdout when it changes, so a session shorter than that may go unseen. The
`[final]` line gives the state last seen before the stop. Warnings about a
path's reconnections start with `path=N:`.

## Relays at run time

With `--endpoints-file`, moq2ts reads the relays from the file at start, and
again on each `SIGHUP`. A reload applies the difference and leaves the other
sessions untouched:

- A relay added gets a new path with a new number (`path=N`, never reused). It
  starts at the next Group of each track, after the latest catalog.
- A relay removed loses its path at once, without finishing its open Group. Its
  `[final]` line still prints at exit.
- A relay listed again while its old session still closes gets its new path
  once the old one has ended.
- A relay still listed whose path has failed gets that path restarted, at the
  next Group. A healthy path is untouched.
- A file that cannot be read, names no relay, names one twice, or has a line
  that is not a usable relay URL (a scheme, then `host:port` with a port from 1
  to 65535) changes nothing. At start, such a file stops moq2ts.
- A relay is matched by its exact URL: a change of case or a trailing slash
  removes the old path and adds a new one.

To change the file, write a new one and rename it over the old one, so that a
reload never reads a file half written.

Each reload logs one `[conn]` line with the relays added, removed, waiting, and
restarted. With the file, moq2ts uses the multi-relay paths even for one relay, so the
`[stats]` and `[final]` lines carry `path=N` lines. While no path is left (every
relay failed), moq2ts keeps reading its source, so that a relay added later
gets Objects. Without the file, `SIGHUP` ends the process as before. On a platform without
`SIGHUP` (Windows), moq2ts refuses `--endpoints-file` at start.

About once per second, a live source prints a `[stats]` line on stdout with the
media totals `objects`, `bytes`, and `groups`, and `sent_objects` and
`sent_bytes`, which count what moqxr has sent so far over all the connections of
the run (`unknown` before the first reading). The `[final]` fields below use the
same counts.

At exit, moq2ts prints a `[final]` line on stdout. `pulled_objects` and
`pulled_bytes` count the Objects handed to moqxr, catalog and timeline Objects
included; `sent_objects` and `sent_bytes` count what moqxr sent, which is less
while nobody subscribes. After a failed publish they are the last reading taken
while it ran, or `unknown` when there was none. The
single-source path also prints the media totals `objects`, `bytes`, and
`groups` first.

With an SRT source, the single-source path prints an `[srt]` line once per
second, also while no media flows, with the health of the SRT link as libsrt
counts it since the connection started: `rtt_ms` (round-trip time), `recv`
(packets received), `lost` (packets found missing), `retrans` (packets received
again), `drop` (packets that came too late to play, a hole in the output), and
`buf_ms` (media held in the receive buffer, to compare with the SRT latency).
A `recv` that stops growing means the source sends nothing. The counters start
again at 0 with each new SRT connection, and the line reads `not connected`
while there is none.

## Run: seekable file

```bash
# Per-program carriage (default behavior) with a mux-rate hint.
./build-mock/moq2ts-cli --endpoint mock://local --namespace live/ch1 \
    --video sample.ts --program 1 --mux-rate 38000000

# Unmodified carriage of every source packet.
./build-mock/moq2ts-cli --endpoint mock://local --namespace live/ch1 \
    --unmodified --video sample.ts
```

## Run: live feed over SRT

By default `moq2ts-cli` connects out as an SRT **caller**, so the encoder side
runs an SRT **listener** (the opposite arrangement is under "Listener mode").
Point `--srt-config` at a JSON file in moqxr's format; the first entry in
`srt_callers` is used. `--video` is not needed, the SRT feed is the source.

```json
{
  "srt_callers": [
    {
      "id": "encoder1",
      "srt": {
        "mode": "caller",
        "host": "127.0.0.1",
        "port": 9000,
        "latency_ms": 200,
        "rcvbuf_bytes": 8388608,
        "udp_rcvbuf_bytes": 8388608
      }
    }
  ]
}
```

```bash
# Encoder side: ffmpeg listens for the caller and emits MPEG-TS.
ffmpeg -re -i input.ts -c copy -f mpegts \
  "srt://0.0.0.0:9000?mode=listener&pkt_size=1316" &

# Publisher side: connect, ingest, publish.
./build/moq2ts-cli --endpoint <relay-url> --namespace live/ch1 \
    --srt-config ./srt_callers.json --unmodified
```

`pkt_size=1316` is worth keeping: 1316 = 7 x 188, so each SRT payload holds a
whole number of TS packets and no packet straddles a datagram boundary. The
publisher reads the SRT payloads as one byte stream and passes on whole packets
only, so a sender whose payloads do not end on a packet boundary still works.
`latency_ms` sets SRT's retransmit buffer, which absorbs network jitter on the
ingest side before the publisher ever sees the bytes.

On Linux the kernel caps `udp_rcvbuf_bytes` at `net.core.rmem_max` (212992 by
default on 64-bit Linux), and the publisher logs a warning when it does. Raise the
limit with `sysctl -w net.core.rmem_max=16777216` and keep it in a file under
`/etc/sysctl.d`.

### Listener mode

To have the encoder push the stream to the publisher, set `"mode": "listener"`.
`moq2ts-cli` then binds `host:port` (`host` defaults to `0.0.0.0`, every
interface) and accepts one caller at a time. When that caller disconnects, the
publisher waits for the next one and keeps publishing. The new caller's data
starts a new Group, because its timestamps and PCR need not continue the
previous caller's. The other keys behave as in caller mode.

```json
{
  "srt_callers": [
    {
      "id": "encoder1",
      "srt": { "mode": "listener", "host": "0.0.0.0", "port": 9000, "latency_ms": 200 }
    }
  ]
}
```

```bash
# Encoder side: ffmpeg calls the publisher.
ffmpeg -re -i input.ts -c copy -f mpegts \
  "srt://<publisher-host>:9000?mode=caller&pkt_size=1316"
```

**SRT ingest always uses unmodified carriage** (`--publish-multiplex` says so
explicitly). A contribution feed is forwarded as received, so the per-program
options (`--retain-si`, `--si`, `--retain-null`) do not apply and are ignored; passing
them prints a warning. The catalog omits `mpeg2tsMuxRate` for either
unmodified mode, but `--mux-rate` remains a candidate for catalog `bitrate`
(see [DEVELOPER.md](DEVELOPER.md)). Use a file or FIFO source if you need
per-program publishing.

A two-program test feed, as used to test this path. ffmpeg encodes both programs
in real time and listens for the publisher on SRT; `-muxrate` pads the multiplex
to a constant rate with null packets, as a contribution encoder does:

```bash
ffmpeg -hide_banner -re \
  -f lavfi -i "testsrc2=s=640x360:r=25" -f lavfi -i "sine=f=440:r=48000" \
  -f lavfi -i "testsrc=s=640x360:r=25"  -f lavfi -i "sine=f=880:r=48000" \
  -map 0:v -map 1:a -map 2:v -map 3:a \
  -c:v libx264 -preset ultrafast -g 50 -keyint_min 50 -sc_threshold 0 \
  -b:v:0 2000k -maxrate:v:0 2000k -bufsize:v:0 2000k \
  -b:v:1 1000k -maxrate:v:1 1000k -bufsize:v:1 1000k \
  -c:a aac -b:a 96k \
  -program program_num=1:title=ProgOne:st=0:st=1 \
  -program program_num=2:title=ProgTwo:st=2:st=3 \
  -muxrate 6000000 -f mpegts "srt://0.0.0.0:9000?mode=listener&pkt_size=1316"
```

`-g 50` at 25 fps gives a random access point every 2 s. MSFTS-02 sets no
maximum Group duration. On a live source (SRT, FIFO, pipe) a Group that starts
at a random access point starts with that packet: the Object before it ends
there, so it can be shorter than `--segment-bytes`. A file source keeps the
point inside the Group's first Object. To check received source packets against the sent feed,
see "End-to-end tests" below.

A multi-program feed is published as one `unmodified-multiplex` track:

| | Without `--program` | With `--program N` |
|---|---|---|
| Track name | `mux-1` | `mux-1-pN` |
| `mpeg2tsProgramNumber`, `mpeg2tsPcrPid` | absent | program N and its PCR PID |
| `mpeg2tsRandomAccess` | absent | absent for SRT, whose recovery fallback can resume without a random access point |
| initialization data | the PAT and the PMT of the first program in the PAT | the PAT and the PMT of N |
| a program leaves the PAT | the track goes on | the track ends when N leaves |
| the PAT lists one program | a new session publishes an `unmodified-program` track (live source) | as without `--program` |

The track cannot go on because the draft forbids `unmodified-multiplex` for a
one-program PAT and requires a new track for a new program number. moqxr cannot
add a track to a running session, so a live source ends the session and starts
the next with a catalog that lists the new track only (`program-N` or `mux-N`,
N counting the sessions); subscribers subscribe again. The same applies to an
`unmodified-program` track whose program changes its number or whose PAT gains a
second program. A file source ends instead. The
initialization data carries the PMT of the reference program (draft "Use of MSF
Initialization Data"). The draft does not say which PMT a multiplex without a
reference program carries. Without `--program`, moq2ts carries the PMT of the
first program in the PAT, as an implementation choice. When that program leaves
the PAT, the next first program takes over and a new catalog carries its PMT.
The initialization data is declared only when that PMT arrived at the start; it
is never added later.

The SRT receive buffer holds about 5 s. While nothing reads it, for example
while the publisher waits for its first subscriber, it keeps the newest media
and drops the oldest. The stream tries to resume at a random access point of the
PID that starts Groups. If none arrives, the safety fallback can resume at a
packet boundary. Either way the gap starts a new Group, never one already in
progress. In the unmodified modes the packets are not modified to mark it: a
discontinuity in the source reaches the subscriber unchanged (draft "PCR and
Timing"). In per-program carriage the Group starts at the next random access
point, the packets before it are dropped, the first packet that carries a PCR
in that Group has its `discontinuity_indicator` set, and the catalog declares
`mpeg2tsRandomAccess`. A gap before the first Object is not published at all:
the track starts at the live edge, and the data read before the gap is dropped
with a warning. That first Group is not marked.

## Run: live feed from ffmpeg (server / near-encoder)

### Via a named FIFO

`-y` is required on every ffmpeg command that writes to the FIFO: `mkfifo` has
already created the path, and without it ffmpeg prompts to overwrite and exits.

```bash
mkfifo /tmp/live.ts

# ffmpeg produces a continuous MPEG-TS into the FIFO (test source shown; swap in
# your real input with -i). Unmodified carriage is the byte-faithful path.
ffmpeg -re -y \
  -f lavfi -i "testsrc2=size=1280x720:rate=30" \
  -f lavfi -i "sine=frequency=1000:sample_rate=48000" \
  -c:v libx264 -b:v 4M -c:a aac -b:a 128k \
  -f mpegts -muxrate 6M -pcr_period 20 /tmp/live.ts &

./build/moq2ts-cli --endpoint <relay-url> --namespace live/ch1 \
    --unmodified --video /tmp/live.ts
```

### Via a stdin pipe

```bash
ffmpeg -re -f lavfi -i "testsrc2=size=1280x720:rate=30" \
  -f lavfi -i "sine=frequency=1000:sample_rate=48000" \
  -c:v libx264 -b:v 4M -c:a aac -f mpegts -muxrate 6M - \
  | ./build/moq2ts-cli --endpoint <relay-url> --namespace live/ch1 \
        --unmodified --video /dev/stdin
```

## Run: several programs from a JSON configuration

`--config <file>` publishes several programs of one live multi-program source in
one MOQT session. Each program becomes the per-program track
`program-<number>` with its timeline track `program-<number>.timeline`, and one
catalog lists every track. The file states the relay, the source, and the
programs, so `--config` takes no other option. `--config` is built on Linux and
macOS only; a Windows build rejects it.

```json
{
  "relay": { "endpoint": "moqt://relay.example:4433", "namespace": "live/mpts", "draft": 22 },
  "ingest": { "srt": { "mode": "listener", "host": "0.0.0.0", "port": 9000, "latency_ms": 200 } },
  "programs": [
    { "number": 101, "mux_rate_bps": 6000000, "si": ["sdt", "eit-pf", "tdt-tot"] },
    { "number": 102 }
  ],
  "segment_bytes": 65536
}
```

| Field | Default | Meaning |
| --- | --- | --- |
| `relay.endpoint`, `relay.namespace` | required | As `--endpoint` and `--namespace` |
| `relay.draft` | `22` | As `--draft` |
| `relay.insecure` | `false` | As `--insecure`: `true` skips verifying the relay certificate |
| `relay.auth_token`, `relay.auth_token_file` | - | The authorization token, as a value or as a file (as `--auth-token-file`); at most one of them |
| `relay.auth_token_type` | `16` | As `--auth-token-type` |
| `relay.quic_idle_timeout_ms` | `0` | As `--quic-idle-timeout`: 0, or from 1000 to 600000 |
| `relay.cc_algo` | `newreno` | As `--cc-algo` |
| `ingest.srt` | - | SRT ingest: `mode` (`listener` or `caller`, default `listener`), `host` (default `0.0.0.0` for a listener, `127.0.0.1` for a caller), `port` (default 9000), `latency_ms` (default 120), as in the `--srt-config` entry |
| `ingest.path` | - | A FIFO or a pipe. A seekable file is refused: the tracks are live |
| `programs[].number` | required | The program number in the PAT, from 1 to 65535, listed once |
| `programs[].mux_rate_bps` | `0` | `mpeg2tsMuxRate` of the track; 0 works it out from the rate measured at start-up. A value below the measured rate gets a warning: a receiver that pads to it overflows |
| `programs[].si` | none | The DVB SI tables the track keeps, by the names of `--si` |
| `segment_bytes` | `65536` | As `--segment-bytes`, from 1 to 1048576 (1 MiB) |
| `timeline` | `true` | `false` publishes no media timeline track, as `--no-timeline` |
| `accessible_window_ms` | `300000` | As `--accessible-window`, in milliseconds, from 0 to 2000000000 |
| `strict_start` | `false` | `true` stops every program when one does not open at start-up |

`ingest` holds exactly one of `srt` or `path`. An unknown key is refused. An
invalid file exits with code 2, and the error names the field and the value. A
program that ends, or whose read fails, ends its own track; the others go on.
A program that does not open at start-up, because the PAT does not list it or
its PMT does not come within 1 s of PCR time, is logged and left out of the
catalog while the others publish. It keeps waiting, and when its PAT and PMT
come, it joins: a new catalog lists it before its first Object. A program that
never opened by the end of the source is logged as an error then, and the exit
code is 1. While it waits, each attempt reads about 1 s of the source's PCR
time. With
`strict_start`, it stops every program instead. Only when no program opens does
the start fail.

The tracks start at the live edge. While the relay has no subscriber, moq2ts
keeps reading the source and drops its oldest packets. When the first
subscriber comes, nothing read before it is published but the catalog: each
program starts at its next random access point.

Where the source skips ahead, each program starts a new Group at its next random
access point and drops the packets before it, so every Group of a per-program
track starts at one and the catalog declares `mpeg2tsRandomAccess`. The first
packet that carries a PCR in that Group has its `discontinuity_indicator` set
(MSFTS "PCR and Timing"). The first Group of a track is not marked: no Group
precedes it.

```bash
./build/moq2ts-cli --config mpts.json
```

A mock build accepts only a `mock://` endpoint, so a configuration for
`./build-mock/moq2ts-cli` sets `"endpoint": "mock://local"`.

## Receive MPEG-TS from a relay

Build the console receiver against an installed moq5 main build with the
`service` and `mpeg2ts` targets enabled. The receiver has a standalone CMake
project and does not need Qt:

```bash
cmake -S src/receive -B build-receiver -DCMAKE_PREFIX_PATH=/path/to/moq5/install
cmake --build build-receiver -j
ctest --test-dir build-receiver --output-on-failure
```

Pass the transport dependency paths used to build moq5 if its exported CMake
package needs them. A moq5 build with picoquic WebTransport enabled may also
need `-DMOQ_BUILD_ADAPTER_PICO_WT=ON`. The root build offers the same receiver
target with `-DMOQ2TS_BUILD_RECEIVER=ON` when the publisher's dependencies are
already available.

```bash
./build-receiver/moq2ts-receiver \
  --url moqt://127.0.0.1:4433 --namespace live/ch1 \
  --out capture.ts --stats-json receive-stats.json --insecure
```

`--insecure` is for local or test relays with an untrusted certificate. The
following is a captured run against a local Red5 relay using a paced TS file:

![Receiver terminal output showing draft 22 track selection, periodic MPEG-TS counters, and MoQT gap reports](receiver-cli.svg)

The stats lines contain cumulative object, Group, byte, and TS packet counts;
`rate` is the received bitrate since the previous line. `sync` counts bad TS
sync bytes, `malformed` counts invalid packet structures, `tei` counts packets
with the transport error indicator set, and `cc` counts per-PID continuity
errors. `moqt_gaps` counts reported delivery gaps; `drops`, `parse_drops`, and
`reorder_refused` are receiver delivery counters. The example received valid
TS packets but reported five MoQT gaps. `--stats-json` writes the final counters
when the receiver exits.

The receiver negotiates one draft exactly, 22 by default or 18 with `--draft 18`
(draft 16 and earlier are not supported). It reads the MSF catalog, and selects
the only compatible MPEG-TS track or the only unmodified multiplex when several
program tracks exist. Use `--track NAME` to select a particular track. It writes
188-byte TS or 192-byte M2TS source packets unchanged; `--out -` writes binary
packets to stdout. `--duration SECONDS` stops a live capture, and `--fail-on-gap`
returns failure when MOQT loss or packet validation errors are reported.
`https://` URLs use WebTransport when the installed moq5 has that backend.

`--object-log FILE` writes one line, `<group> <object> <bytes>`, for each Object
written to `--out`, in write order. `--subscribe-after SECONDS` (0 to 3600,
decimals allowed) holds the track subscription until that long after the process
started; the catalog is read at once. The receiver prints `[rx] subscribe sent`
when it asks for the track and `[rx] subscription active` once the track is
delivering.

When a track ends with a PUBLISH_DONE, for example because the relay dropped a
publisher that died, the receiver waits for the data streams the message counts.
`--done-wait MS` bounds that wait: 2000 ms by default, up to 600000, and `0`
keeps moq5's 30 s. A shorter wait lets a supervisor restart the receiver on a
restarted publisher sooner, but can lose the tail of data still in flight. A
negotiated delivery timeout longer than the wait takes precedence. It applies to
`moqt://` only; passing it with `https://` is a usage error, and WebTransport
keeps moq5's 30 s. It needs a moq5 with `done_wait_timeout_us` in
`moq_endpoint_cfg_t` (openmoq/moq5#74).

The once-per-second readout includes checks corresponding to
[ETSI TR 101 290 section 5.2](https://www.etsi.org/deliver/etsi_tr/101200_101299/101290/01.04.01_60/tr_101290v010401p.pdf);
this is a subset of the standard's full monitoring checks.

### End-to-end tests

Three scripts in `tests/` run the real publisher and receiver through a relay.
They are not part of `ctest` or CI, because they need a real build, an installed
moq5, and a draft-22 relay:

| Script | Checks |
| --- | --- |
| `srt-mpts-e2e.sh` | Two-program SRT feed, published as one multiplex track; the capture is byte-identical to the source |
| `mpts-per-program-e2e.sh` | `--config` with an SRT listener; each program arrives as its own track with only its PIDs and no continuity error |
| `mpts-end-broadcast-e2e.sh` | `--config` with a FIFO source that ends; every receiver sees the broadcast end (the closing catalog of MSF -01 Section 11.3, `[rx] track ended`) long before its own `--duration` |

By default a script starts a local `moq5-relay` (draft 22, loopback, a
throwaway certificate), so a run publishes to no public service. Point
`MOQ5_RELAY` at the binary, built from moq5 main with the MsQuic managed
facade (`MOQ_BUILD_ADAPTER_MSQUIC=ON`, `MOQ_BUILD_MSQUIC_MANAGED=ON`).
`MOQ5_RELAY_LD_LIBRARY_PATH` adds a library path the relay needs, such as the
MsQuic build directory:

```bash
MOQ5_RELAY=/path/to/moq5-relay \
MOQ2TS_CLI=./build/moq2ts-cli \
MOQ2TS_RECEIVER=./build-receiver/moq2ts-receiver \
tests/mpts-end-broadcast-e2e.sh
```

`DRAFT=18` runs a script on draft 18 instead of 22; the local relay offers both.
The publisher verifies the relay certificate, so against the local relay's
throwaway certificate the scripts pass `--insecure`; with `RELAY_URL` they do not.
Set `RELAY_URL` to use an existing relay instead, for example
`RELAY_URL=moqt://127.0.0.1:4433`; the local relay is then not started. The
receiver needs moq5 built with the `service` and `mpeg2ts` targets, and moq5 with
`MOQ_BUILD_PQ_THREADED=ON` for `moqt://` endpoints.

Each script reports any MOQT gaps, requires real media, and leaves its capture
and logs in the printed temporary directory when it fails. `srt-mpts-e2e.sh`
also requires source-identical packets and two decodable program entries.

## Verify byte-faithful passthrough

For a file source with unmodified carriage, the published payload should equal
the input byte-for-byte. The mock publisher logs object metadata and byte counts,
not payload bytes. Use the packetizer fidelity checks in
[`m2ts_packetizer_test.cpp`](../tests/m2ts_packetizer_test.cpp) or the relay and
receiver test in [`srt-mpts-e2e.sh`](../tests/srt-mpts-e2e.sh) to check the actual
bytes. The catalog JSON should contain
`"mpeg2tsMode":"unmodified-program"` when the source PAT lists one program,
and `"mpeg2tsMode":"unmodified-multiplex"` otherwise. Neither contains
`mpeg2tsSiPids`. Both carry the source PAT and PMT in a root `initDataList`:
the one PMT of an `unmodified-program`, and for an `unmodified-multiplex` the
PMT of the program `--program` names or, without it, the PMT of the first
program in the PAT (a moq2ts choice).
An `unmodified-multiplex` catalog names its reference program in
`mpeg2tsProgramNumber` and `mpeg2tsPcrPid` only with `--program`. Neither
unmodified mode contains `mpeg2tsMuxRate`.

In per-program mode the PAT/PMT bootstrap (with the rewritten PAT) is carried the way MSF-01 defines it: the
track gets an `initRef` string, and the bytes live in a root `initDataList` entry
of type `inline`. The older MSF-00 spelling put a base64 `initData` field on the
track itself; catalogs in that shape are still parsed on the receive side, but are
no longer produced.

## Notes

- **Start-up look-ahead.** Before a live track starts, moq2ts may read ahead
  in the source: up to 20,000 packets for the first random access point, and
  up to one second of PCR time to measure the mux rate. On a live source this
  delays the start by up to a few seconds. The packets read are published.
  With `--config`, each program reads the whole multiplex, so its windows are
  PCR time whatever the multiplex rate: 1 s for the PAT and the PMT, 10 s for
  the first random access point, and 1 s for the rate, each within 600,000
  packets. The programs start together. These scans keep no packet: each
  track starts at its next random access point after them. A program whose PCR
  does not advance for about 2 s fails to start, with an error that says so. A
  program whose PMT names no PCR PID times its windows on the PCR of the
  multiplex, and fails only when no PCR of the multiplex advances.

- **Live stream = live catalog.** A non-seekable source (FIFO/stdin) is detected
  automatically and advertised as `isLive: true`; VOD duration probing is skipped
  (it would otherwise open and consume the pipe a second time).
- **Per-program mode over a pipe** works too: the PAT/PMT init scan is buffered and
  replayed so no leading packets are lost. The scan waits for the PAT up to 1 s of
  PCR time, then for its PMT up to 1 s after the PAT. A source without a PCR is
  read up to 106,400 packets, about 20 MB (160 s at 1 Mbit/s). If the tables do not arrive,
  per-program init fails with a clear error - use `--unmodified` for such feeds.
