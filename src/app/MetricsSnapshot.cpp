#include "MetricsSnapshot.h"

#include "PrometheusWriter.h"

#include <algorithm>
#include <cstdio>

namespace moq2ts {

namespace {

bool passesThrough(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

void appendSafe(std::string& out, std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (const char ch : bytes) {
        const auto c = static_cast<unsigned char>(ch);
        if (passesThrough(c)) {
            out += ch;
            continue;
        }
        out += '.';
        out += kHex[c >> 4];
        out += kHex[c & 0x0f];
    }
}

std::string jsonEscape(std::string_view value) {
    std::string out;
    for (const char ch : value) {
        const auto c = static_cast<unsigned char>(ch);
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                out += buffer;
            } else {
                out += ch;
            }
        }
    }
    return out;
}

using L = PrometheusLabels;

std::string pathLabel(const PathMetrics& path) {
    return std::to_string(path.index);
}

} // namespace

std::string safeName(std::string_view bytes) {
    std::string out;
    out.reserve(bytes.size());
    appendSafe(out, bytes);
    return out;
}

std::string endpointLabel(std::string_view endpoint) {
    constexpr std::string_view kSpace = " \t\r\n";
    const std::size_t first = endpoint.find_first_not_of(kSpace);
    if (first == std::string_view::npos) {
        return {};
    }
    endpoint = endpoint.substr(first, endpoint.find_last_not_of(kSpace) - first + 1);
    endpoint = endpoint.substr(0, endpoint.find_first_of("?#"));
    // The authority runs from after "scheme://" (or the start) to the next '/'.
    const std::size_t scheme = endpoint.find("://");
    const std::size_t authorityStart = scheme == std::string_view::npos ? 0 : scheme + 3;
    const std::size_t authorityEnd = std::min(endpoint.find('/', authorityStart), endpoint.size());
    const std::string_view authority = endpoint.substr(authorityStart, authorityEnd - authorityStart);
    const std::size_t at = authority.rfind('@');
    std::string out(endpoint.substr(0, authorityStart));
    out += at == std::string_view::npos ? authority : authority.substr(at + 1);
    out += endpoint.substr(authorityEnd);
    return out;
}

std::string safeNamespace(std::string_view trackNamespace) {
    // As moqxr's split_track_namespace (moqt_control_messages.cpp).
    std::vector<std::string_view> fields;
    std::size_t start = 0;
    while (start <= trackNamespace.size()) {
        const std::size_t slash = trackNamespace.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? trackNamespace.size() : slash;
        if (end > start) {
            fields.push_back(trackNamespace.substr(start, end - start));
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    if (fields.empty()) {
        fields.push_back(trackNamespace);
    }
    std::string out;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i > 0) {
            out += '-';
        }
        appendSafe(out, fields[i]);
    }
    return out;
}

std::string_view sessionState(const SessionStateInputs& in) {
    if (in.mockPublishing) {
        return "publishing";
    }
    if (!in.running) {
        return {};
    }
    if (in.reconnecting) {
        return "reconnecting";
    }
    if (!in.active || !in.namespaceAccepted) {
        return "connecting";
    }
    if (in.tracksForwarding) {
        return *in.tracksForwarding > 0 ? "publishing" : "waiting_for_subscriber";
    }
    if (in.subscriptionsActive && *in.subscriptionsActive == 0) {
        return "waiting_for_subscriber";
    }
    return "publishing";
}

std::string renderPrometheusMetrics(const MetricsInputs& in, bool omitMetadata) {
    PrometheusWriter w(omitMetadata);
    // One publisher process serves one namespace, so the label costs no
    // series, and it lets a query match the relay's per-track series.
    w.setCommonLabels({{"namespace", safeNamespace(in.trackNamespace)}});

    w.family("moq_publisher_info", "gauge", "Build and settings of the running publisher; always 1.");
    w.sample("moq_publisher_info",
             L{{"version", in.version},
               {"sdk_version", in.sdkVersion},
               {"draft", in.draft},
               {"transport", in.transport},
               {"mode", in.mode}},
             1);

    w.family("moq_publisher_relay_info", "gauge", "The relay endpoint of each path; always 1.");
    for (const PathMetrics& path : in.paths) {
        w.sample("moq_publisher_relay_info", L{{"path", pathLabel(path)}, {"endpoint", endpointLabel(path.endpoint)}}, 1);
    }

    w.family("moq_publisher_start_time_seconds", "gauge", "Unix time the publisher process started.");
    w.sample("moq_publisher_start_time_seconds", L{}, in.startTimeUnixSeconds);

    w.family("moq_publisher_namespace_accepted", "gauge",
             "1 while the relay has accepted the namespace in the current session.");
    for (const PathMetrics& path : in.paths) {
        w.sample("moq_publisher_namespace_accepted", L{{"path", pathLabel(path)}}, path.namespaceAccepted);
    }

    const auto anySent = [&] {
        for (const PathMetrics& path : in.paths) {
            if (path.sentObjects.has_value()) return true;
        }
        return false;
    }();
    if (anySent) {
        w.family("moq_publisher_objects_sent_total", "counter",
                 "Objects accepted by the QUIC send queue, all connections (not acknowledged).");
        for (const PathMetrics& path : in.paths) {
            if (path.sentObjects) {
                w.sample("moq_publisher_objects_sent_total", L{{"path", pathLabel(path)}}, *path.sentObjects);
            }
        }
        w.family("moq_publisher_bytes_sent_total", "counter",
                 "Object payload bytes accepted by the QUIC send queue, all connections.");
        for (const PathMetrics& path : in.paths) {
            if (path.sentBytes) {
                w.sample("moq_publisher_bytes_sent_total", L{{"path", pathLabel(path)}}, *path.sentBytes);
            }
        }
    }

    w.family("moq_publisher_objects_pulled_total", "counter",
             "Objects handed to the MoQ library; pulled minus sent is what it did not send.");
    for (const PathMetrics& path : in.paths) {
        w.sample("moq_publisher_objects_pulled_total", L{{"path", pathLabel(path)}}, path.pulledObjects);
    }
    w.family("moq_publisher_bytes_pulled_total", "counter", "Object payload bytes handed to the MoQ library.");
    for (const PathMetrics& path : in.paths) {
        w.sample("moq_publisher_bytes_pulled_total", L{{"path", pathLabel(path)}}, path.pulledBytes);
    }

    if (in.mediaObjects) {
        w.family("moq_publisher_media_objects_total", "counter", "Media Objects the TS pipeline produced.");
        w.sample("moq_publisher_media_objects_total", L{}, *in.mediaObjects);
    }
    if (in.mediaBytes) {
        w.family("moq_publisher_media_bytes_total", "counter", "Media Object payload bytes the TS pipeline produced.");
        w.sample("moq_publisher_media_bytes_total", L{}, *in.mediaBytes);
    }
    if (!in.mediaGroups.empty()) {
        w.family("moq_publisher_media_groups_total", "counter", "Media Groups started (the random access cadence).");
        for (const auto& [track, groups] : in.mediaGroups) {
            w.sample("moq_publisher_media_groups_total", L{{"track", safeName(track)}}, groups);
        }
    }
    if (!in.lastPulledUnixSeconds.empty()) {
        w.family("moq_publisher_last_object_pulled_timestamp_seconds", "gauge",
                 "Unix time the last Object of a media track left the pipeline.");
        for (const auto& [track, time] : in.lastPulledUnixSeconds) {
            w.sample("moq_publisher_last_object_pulled_timestamp_seconds", L{{"track", safeName(track)}}, time);
        }
    }

    w.family("moq_publisher_reconnects_total", "counter", "Sessions the relay accepted after a lost or failed session (not the attempts in between).");
    for (const PathMetrics& path : in.paths) {
        w.sample("moq_publisher_reconnects_total", L{{"path", pathLabel(path)}}, path.reconnects);
    }
    w.family("moq_publisher_session_failures_total", "counter", "Relay sessions that ended before the source, by kind.");
    for (const PathMetrics& path : in.paths) {
        for (std::size_t kind = 0; kind < kSessionFailureKinds.size(); ++kind) {
            w.sample("moq_publisher_session_failures_total",
                     L{{"path", pathLabel(path)}, {"kind", std::string(kSessionFailureKinds[kind])}},
                     path.failures[kind]);
        }
    }

    bool anyQueue = false;
    for (const PathMetrics& path : in.paths) {
        anyQueue = anyQueue || path.hasQueue;
    }
    if (anyQueue) {
        w.family("moq_publisher_path_queue_bytes", "gauge", "Payload bytes waiting in a relay path's queue.");
        for (const PathMetrics& path : in.paths) {
            if (path.hasQueue) w.sample("moq_publisher_path_queue_bytes", L{{"path", pathLabel(path)}}, path.queueBytes);
        }
        w.family("moq_publisher_path_dropped_objects_total", "counter",
                 "Objects a slow relay path dropped from its queue (whole Groups).");
        for (const PathMetrics& path : in.paths) {
            if (path.hasQueue)
                w.sample("moq_publisher_path_dropped_objects_total", L{{"path", pathLabel(path)}}, path.droppedObjects);
        }
        w.family("moq_publisher_path_dropped_bytes_total", "counter", "Payload bytes a slow relay path dropped.");
        for (const PathMetrics& path : in.paths) {
            if (path.hasQueue)
                w.sample("moq_publisher_path_dropped_bytes_total", L{{"path", pathLabel(path)}}, path.droppedBytes);
        }
    }

    // ---- From the SDK (moqxr Step 2), only where it reports them.
    bool anyTracks = false;
    bool anyQuic = false;
    bool anySubscriptions = false;
    bool anyAnswers = false;
    bool anyState = false;
    for (const PathMetrics& path : in.paths) {
        anyTracks = anyTracks || path.hasTrackStats;
        anyQuic = anyQuic || path.quic.has_value();
        anySubscriptions = anySubscriptions || path.subscriptionsActive.has_value();
        anyAnswers = anyAnswers || path.hasRelayAnswers;
        anyState = anyState || !path.state.empty();
    }
    if (anyTracks) {
        const auto perTrack = [&](std::string_view name, std::string_view type, std::string_view help, auto value,
                                  bool needsTime = false) {
            w.family(name, type, help);
            for (const PathMetrics& path : in.paths) {
                for (const TrackSentMetrics& track : path.tracks) {
                    if (needsTime && !track.lastSentUnixSeconds) continue;
                    w.sample(name, L{{"path", pathLabel(path)}, {"track", safeName(track.track)}}, value(track));
                }
            }
        };
        perTrack("moq_publisher_track_objects_sent_total", "counter", "Objects of a track accepted by the QUIC send queue.",
                 [](const TrackSentMetrics& t) { return t.objects; });
        perTrack("moq_publisher_track_bytes_sent_total", "counter", "Object payload bytes of a track sent.",
                 [](const TrackSentMetrics& t) { return t.bytes; });
        perTrack("moq_publisher_track_groups_sent_total", "counter", "Groups of a track of which an Object was sent.",
                 [](const TrackSentMetrics& t) { return t.groups; });
        perTrack("moq_publisher_last_object_sent_timestamp_seconds", "gauge",
                 "Unix time the last Object of a track was accepted by the QUIC send queue.",
                 [](const TrackSentMetrics& t) { return *t.lastSentUnixSeconds; }, true);
        w.family("moq_publisher_objects_skipped_total", "counter",
                 "Objects handed to the MoQ library and not sent, by reason.");
        for (const PathMetrics& path : in.paths) {
            for (const TrackSentMetrics& track : path.tracks) {
                for (std::size_t reason = 0; reason < kSkipReasons.size(); ++reason) {
                    w.sample("moq_publisher_objects_skipped_total",
                             L{{"path", pathLabel(path)},
                               {"track", safeName(track.track)},
                               {"reason", std::string(kSkipReasons[reason])}},
                             track.skipped[reason]);
                }
            }
        }
    }
    if (anyQuic) {
        // The gauges describe the current connection; the counters stay
        // between connections.
        const auto perPath = [&](std::string_view name, std::string_view type, std::string_view help, auto value) {
            w.family(name, type, help);
            for (const PathMetrics& path : in.paths) {
                if (path.quic && (type == "counter" || path.quic->connected))
                    w.sample(name, L{{"path", pathLabel(path)}}, value(*path.quic));
            }
        };
        perPath("moq_publisher_quic_rtt_seconds", "gauge", "Smoothed QUIC round-trip time to the relay.",
                [](const QuicPathMetrics& q) { return q.rttSeconds; });
        perPath("moq_publisher_quic_rtt_min_seconds", "gauge", "Smallest QUIC round-trip time of the connection.",
                [](const QuicPathMetrics& q) { return q.rttMinSeconds; });
        perPath("moq_publisher_quic_cwnd_bytes", "gauge", "QUIC congestion window.",
                [](const QuicPathMetrics& q) { return q.cwndBytes; });
        perPath("moq_publisher_quic_bytes_in_flight", "gauge", "Bytes sent and not yet acknowledged.",
                [](const QuicPathMetrics& q) { return q.bytesInFlight; });
        perPath("moq_publisher_quic_pacing_rate_bytes_per_second", "gauge", "QUIC pacing rate.",
                [](const QuicPathMetrics& q) { return q.pacingRateBytesPerSecond; });
        perPath("moq_publisher_quic_packets_sent_total", "counter", "QUIC packets sent, all connections.",
                [](const QuicPathMetrics& q) { return q.packetsSentTotal; });
        perPath("moq_publisher_quic_packets_lost_total", "counter", "QUIC packets declared lost, all connections.",
                [](const QuicPathMetrics& q) { return q.packetsLostTotal; });
    }
    if (anySubscriptions) {
        w.family("moq_publisher_subscriptions_active", "gauge", "Subscriptions the current session serves.");
        for (const PathMetrics& path : in.paths) {
            if (path.subscriptionsActive)
                w.sample("moq_publisher_subscriptions_active", L{{"path", pathLabel(path)}}, *path.subscriptionsActive);
        }
    }
    if (anyState) {
        w.family("moq_publisher_session_state", "gauge", "1 for the state the relay session is in, 0 for the others.");
        for (const PathMetrics& path : in.paths) {
            if (path.state.empty()) continue;
            for (const std::string_view state : kSessionStates) {
                w.sample("moq_publisher_session_state", L{{"path", pathLabel(path)}, {"state", std::string(state)}},
                         path.state == state);
            }
        }
    }
    if (anyAnswers) {
        w.family("moq_publisher_requests_rejected_total", "counter",
                 "Requests the relay refused, by request and MoQT error code (moqx code names).");
        for (const PathMetrics& path : in.paths) {
            for (const RelayRejection& rejection : path.rejections) {
                w.sample("moq_publisher_requests_rejected_total",
                         L{{"path", pathLabel(path)}, {"request", rejection.request}, {"code", rejection.code}},
                         rejection.count);
            }
        }
        w.family("moq_publisher_goaway_received_total", "counter", "GOAWAY messages the relay sent.");
        for (const PathMetrics& path : in.paths) {
            if (path.hasRelayAnswers)
                w.sample("moq_publisher_goaway_received_total", L{{"path", pathLabel(path)}}, path.goawayReceived);
        }
    }

    // ---- Ingest.
    if (in.srt) {
        const SrtMetrics& srt = *in.srt;
        w.family("moq_publisher_srt_connected", "gauge", "1 while an encoder is connected over SRT.");
        w.sample("moq_publisher_srt_connected", L{}, srt.connected);
        if (srt.connected) {
            w.family("moq_publisher_srt_rtt_seconds", "gauge", "SRT link round-trip time.");
            w.sample("moq_publisher_srt_rtt_seconds", L{}, srt.rttSeconds);
            w.family("moq_publisher_srt_buffer_seconds", "gauge", "Media held in the SRT receive buffer.");
            w.sample("moq_publisher_srt_buffer_seconds", L{}, srt.bufferSeconds);
        }
        w.family("moq_publisher_srt_packets_received_total", "counter", "SRT packets received, all connections.");
        w.sample("moq_publisher_srt_packets_received_total", L{}, srt.packetsReceived);
        w.family("moq_publisher_srt_packets_lost_total", "counter", "SRT packets found missing, all connections.");
        w.sample("moq_publisher_srt_packets_lost_total", L{}, srt.packetsLost);
        w.family("moq_publisher_srt_packets_retransmitted_total", "counter",
                 "SRT packets received again, all connections.");
        w.sample("moq_publisher_srt_packets_retransmitted_total", L{}, srt.packetsRetransmitted);
        w.family("moq_publisher_srt_packets_dropped_total", "counter",
                 "SRT packets that came too late to play and are lost to the stream.");
        w.sample("moq_publisher_srt_packets_dropped_total", L{}, srt.packetsDropped);
        w.family("moq_publisher_ingest_dropped_bytes_total", "counter",
                 "TS bytes the publisher discarded because it fell behind its input.");
        w.sample("moq_publisher_ingest_dropped_bytes_total", L{{"stage", "srt_ring"}}, srt.ringDroppedBytes);
    }
    if (in.sourceGaps) {
        w.family("moq_publisher_source_gaps_total", "counter",
                 "Gaps in the input stream (SRT reconnect, buffer overflow, new caller).");
        w.sample("moq_publisher_source_gaps_total", L{}, *in.sourceGaps);
    }
    return w.take();
}

std::string renderMetricsInfo(const MetricsInputs& in) {
    std::string out = "{\"service\":\"moq2ts\",\"version\":\"";
    out += jsonEscape(in.version);
    out += "\",\"sdk_version\":\"";
    out += jsonEscape(in.sdkVersion);
    out += "\",\"start_time\":";
    out += std::to_string(static_cast<std::int64_t>(in.startTimeUnixSeconds));
    out += ",\"uptime_seconds\":";
    out += std::to_string(in.uptimeSeconds);
    out += "}\n";
    return out;
}

} // namespace moq2ts
