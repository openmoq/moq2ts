# Metrics endpoint (`--metrics-port`)

`moq2ts-cli` can serve its counters over HTTP so that Prometheus (or any
scraper) can read them while it publishes. The endpoint uses the same paths
and label encoding as the moqx relay, so publisher series can be joined with
relay series on `namespace` and `track`.

```sh
moq2ts-cli --srt-config srt.json --endpoint moqt://relay.example:4433 \
  --namespace live/ch1 --metrics-port 9464
curl -s http://127.0.0.1:9464/metrics
curl -s http://127.0.0.1:9464/info
```

With `--config`, put the endpoint in the file instead:

```json
"metrics": { "address": "127.0.0.1", "port": 9464 }
```

## Options

| Option | Default | Meaning |
| --- | --- | --- |
| `--metrics-port <port>` | off | Serve `/metrics` and `/info` on this TCP port (1 to 65535). If the port cannot be opened (another process holds it), moq2ts logs an error and publishes without the endpoint, so the channel stays on air and the scrape target shows as down. It tries the port again every 5 s, and the endpoint comes up, with every count since the start, once the port is free: no restart needed. moq2ts exits with status 1 if the build has no metrics endpoint |
| `--metrics-address <ip>` | `127.0.0.1` | The address the endpoint binds. Needs `--metrics-port`. moq2ts exits with status 1 if it is not an IP address |

The endpoint has no authentication and no TLS. Keep it on the loopback address
unless a firewall or a private network limits who can reach it: the series
name the relay endpoint (without its query, fragment or `user:password@`, which
may carry a token), the namespace and the track names. On a loopback address
the endpoint answers only requests whose `Host` is a loopback address or
`localhost` (421 Misdirected Request otherwise), so that a web page cannot
reach it through a host name pointed at 127.0.0.1 (DNS rebinding). Each publisher
process needs its own port, so a remote Prometheus server scraping several
publishers on one host needs a port per publisher opened to it, or a local
proxy in front of them.

## Paths

| Path | Content |
| --- | --- |
| `GET /metrics` | Prometheus text format 0.0.4 (`text/plain; version=0.0.4; charset=utf-8`) |
| `GET /metrics?omit_metadata=1` | The same samples without `# HELP` and `# TYPE` lines (`true` is also accepted) |
| `GET /info` | JSON: `service`, `version`, `sdk_version`, `start_time` (Unix seconds), `uptime_seconds` |

Other paths answer 404, other methods 405, a malformed request 400, and a
request head over 8 KiB 431 (Request Header Fields Too Large). The server reads one request per connection and
closes it after 5 s without a complete request. It keeps at most 32
connections open and closes any above that at once, so that idle clients
cannot use up the file descriptors the relay connections need.

## Labels

Every series carries `namespace`, the MoQT namespace encoded as moqx encodes
it in its own metrics:

- the namespace is split into fields on `/` (empty fields are dropped), and
  the fields are joined with `-`;
- inside a field, `[A-Za-z0-9_]` stays as is and every other byte becomes
  `.` followed by two lowercase hex digits.

So `live/ch1` becomes `live-ch1`, and the track `mux-1` becomes `mux.2d1`.
Track names use the same byte encoding.

`path` is the relay path: `0` for a single `--endpoint`, `0`, `1`, ... for
several (redundant publishing). Each path is its own relay session with its
own counters.

## Series

Counters (`_total`) only go up for the life of the process. moq2ts adds up the
counts across reconnections, SRT reconnections, QUIC connections and the new
session that a change of the source's PAT starts, so none of them resets them.

### Process and session

| Series | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `moq_publisher_info` | gauge | `version`, `sdk_version`, `draft`, `transport`, `mode` | Build and settings; always 1. `mode` is `per_program`, `transparent` or `mpts` |
| `moq_publisher_relay_info` | gauge | `path`, `endpoint` | The relay endpoint of each path, without its query, fragment or `user:password@`; always 1 |
| `moq_publisher_start_time_seconds` | gauge | | Unix time the process started |
| `moq_publisher_namespace_accepted` | gauge | `path` | 1 while the relay has accepted the namespace in the current session |
| `moq_publisher_session_state` | gauge | `path`, `state` | 1 for the current state, 0 for the others: `connecting`, `waiting_for_subscriber`, `publishing`, `reconnecting`. `publishing` means the session is sending at least one track, whether a subscriber asked for it with SUBSCRIBE or the relay asked for it in its PUBLISH_OK (then `moq_publisher_subscriptions_active` stays 0). With a moqxr that does not report the forwarded tracks, it falls back to the subscription count |
| `moq_publisher_reconnects_total` | counter | `path` | Sessions the relay accepted after a session it had accepted was lost: a 1-minute outage with several failed attempts counts 1. The attempts are in `moq_publisher_session_failures_total`. A new session after a change of the source's PAT is not a reconnection. Read every 200 ms, so a session shorter than that may go uncounted. The `reconnects=` of the `[stats] path=N` lines is the same count |
| `moq_publisher_session_failures_total` | counter | `path`, `kind` | Sessions that ended before the source: `retryable`, `endpoint_permanent`, `fatal`, `cancelled`, `closed_by_relay` |

### Objects

| Series | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `moq_publisher_media_objects_total` | counter | | Media Objects the TS pipeline produced, of every program in `mpts` mode (not the catalog or timeline Objects) |
| `moq_publisher_media_bytes_total` | counter | | Their payload bytes |
| `moq_publisher_media_groups_total` | counter | `track` | Media Groups started (the random access cadence) |
| `moq_publisher_objects_pulled_total` | counter | `path` | Objects handed to moqxr, catalog and timeline included |
| `moq_publisher_bytes_pulled_total` | counter | `path` | Their payload bytes |
| `moq_publisher_objects_sent_total` | counter | `path` | Objects moqxr accepted into the QUIC send queue (not acknowledged), all tracks |
| `moq_publisher_bytes_sent_total` | counter | `path` | Their payload bytes |
| `moq_publisher_last_object_pulled_timestamp_seconds` | gauge | `track` | Unix time the last media Object of the track left the pipeline. A track that a change of the source's PAT replaced is dropped, so that it does not look stalled |

Pulled minus sent is what moqxr did not send, mostly because nobody
subscribed. `moq_publisher_objects_skipped_total` says why.

### Per track (needs a moqxr with per-track counters)

| Series | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `moq_publisher_track_objects_sent_total` | counter | `path`, `track` | Objects of a track sent |
| `moq_publisher_track_bytes_sent_total` | counter | `path`, `track` | Their payload bytes |
| `moq_publisher_track_groups_sent_total` | counter | `path`, `track` | Groups of which an Object was sent |
| `moq_publisher_last_object_sent_timestamp_seconds` | gauge | `path`, `track` | Unix time the last Object of the track was sent |
| `moq_publisher_objects_skipped_total` | counter | `path`, `track`, `reason` | Objects not sent: `no_subscription`, `filtered` (outside the subscription's range), `delivery_timeout`, `subgroup_closed`, `peer_stop_sending`, `other` |
| `moq_publisher_subscriptions_active` | gauge | `path` | Subscriptions the current session serves |
| `moq_publisher_requests_rejected_total` | counter | `path`, `request`, `code` | Requests the relay refused. `request` is `publish_namespace`, `publish`, `subscribe`, `subscribe_namespace`, `subscribe_tracks` or `other`; `code` uses the moqx names (`internal_error` 0x0, `unauthorized` 0x1, `timeout` 0x2, `not_supported` 0x3, `going_away` 0x6, `track_not_exist` 0x10 DOES_NOT_EXIST, `invalid_range` 0x11, and `cancelled` for any code moqx does not list, such as the auth token codes 0x4 and 0x5) |
| `moq_publisher_goaway_received_total` | counter | `path` | GOAWAY messages from the relay |

The per-track series have their own names instead of a `track` label on
`moq_publisher_objects_sent_total`, so that `sum()` over a family never counts
an Object twice.

### QUIC (raw QUIC only, needs a moqxr with path quality)

| Series | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `moq_publisher_quic_rtt_seconds` | gauge | `path` | Smoothed round-trip time |
| `moq_publisher_quic_rtt_min_seconds` | gauge | `path` | Smallest round-trip time of the connection |
| `moq_publisher_quic_cwnd_bytes` | gauge | `path` | Congestion window |
| `moq_publisher_quic_bytes_in_flight` | gauge | `path` | Bytes sent and not yet acknowledged |
| `moq_publisher_quic_pacing_rate_bytes_per_second` | gauge | `path` | Pacing rate |
| `moq_publisher_quic_packets_sent_total` | counter | `path` | QUIC packets sent, all connections |
| `moq_publisher_quic_packets_lost_total` | counter | `path` | QUIC packets declared lost, all connections |

The gauges are missing while there is no connection; the packet counters stay,
from the first connection on. moq2ts reads the counters every 200 ms, so at
most the last 200 ms of packets of a connection that ends are not counted.

### Redundant paths (several `--endpoint` values)

| Series | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `moq_publisher_path_queue_bytes` | gauge | `path` | Payload bytes waiting in the path's queue |
| `moq_publisher_path_dropped_objects_total` | counter | `path` | Objects a slow path dropped (whole Groups) |
| `moq_publisher_path_dropped_bytes_total` | counter | `path` | Their payload bytes |

### SRT ingest

| Series | Type | Labels | Meaning |
| --- | --- | --- | --- |
| `moq_publisher_srt_connected` | gauge | | 1 while an encoder is connected |
| `moq_publisher_srt_rtt_seconds` | gauge | | Link round-trip time |
| `moq_publisher_srt_buffer_seconds` | gauge | | Media held in the receive buffer |
| `moq_publisher_srt_packets_received_total` | counter | | Packets received, all connections |
| `moq_publisher_srt_packets_lost_total` | counter | | Packets found missing |
| `moq_publisher_srt_packets_retransmitted_total` | counter | | Packets received again |
| `moq_publisher_srt_packets_dropped_total` | counter | | Packets that came too late to play |
| `moq_publisher_ingest_dropped_bytes_total` | counter | `stage` | TS bytes discarded because the publisher fell behind its input (`stage="srt_ring"`) |
| `moq_publisher_source_gaps_total` | counter | | Gaps in the input stream (SRT reconnect, buffer overflow, new caller) |

A family is left out when its data does not exist: no QUIC series on
WebTransport or before the first connection, no SRT series without
`--srt-config`, no queue series with one endpoint, and no per-track series when
moq2ts is built against a moqxr that does not report them.

## Example alerts

A timestamp gauge is as old as the last scrape, plus any clock offset between
the publisher and Prometheus. Set a stall threshold above two or three scrape
intervals and give the rule a `for:` clause, instead of a threshold of a few
seconds.

```promql
# Nothing reached a relay for 1 min while the source produces media; one alert
# per path. Only the sent count carries path, so the match must ignore it.
rate(moq_publisher_objects_sent_total[1m]) == 0
  and ignoring(path) rate(moq_publisher_media_objects_total[1m]) > 0

# No media Object left the pipeline for 3 scrape intervals (10 s here), for: 1m.
time() - moq_publisher_last_object_pulled_timestamp_seconds > 30

# The encoder is not connected, for: 30s.
moq_publisher_srt_connected == 0

# The endpoint is gone (process down, or its port still held by another process), for: 1m.
up{job="moq-publisher"} == 0

# The relay refuses the namespace. A series first appears at 1, which
# increase() does not see, so the second half catches a series that is new.
increase(moq_publisher_requests_rejected_total{request="publish_namespace"}[5m]) > 0
  or (moq_publisher_requests_rejected_total{request="publish_namespace"}
      unless moq_publisher_requests_rejected_total{request="publish_namespace"} offset 5m)

# The session keeps dropping: accepted again more than 3 times in 10 minutes.
increase(moq_publisher_reconnects_total[10m]) > 3

# The relay cannot be reached: failed attempts, during an outage too.
increase(moq_publisher_session_failures_total[5m]) > 2

# The encoder link loses packets that SRT cannot recover.
rate(moq_publisher_srt_packets_dropped_total[1m]) > 0
```

A query that joins publisher and relay series returns nothing, and so never
fires, when either side is missing. Pair each such alert with an `absent()`
or `up == 0` alert on both jobs.
