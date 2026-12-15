#pragma once

// What the publisher's /metrics and /info endpoints report, as plain data,
// and the text they answer with. No Qt: the CLI fills a MetricsInputs on each
// scrape (see PublisherMetrics.h), and tests build one by hand.
//
// Names use the moq_publisher_ prefix; docs/METRICS.md lists them.

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace moq2ts {

// A name in the form moq-transport RECOMMENDS for showing namespaces and
// track names ("Representing Namespace and Track Names"), as the moqx relay
// labels its per-track metrics: a-z, A-Z, 0-9 and _ pass through, any other
// byte becomes '.' and two lower-case hex digits.
std::string safeName(std::string_view bytes);

// The namespace as moqx labels it: split into tuple fields exactly as moqxr
// splits the configured string on the wire (on '/', empty fields dropped, the
// whole string as one field when none is left), each field in safeName form,
// joined with '-'. "live/ch1" -> "live-ch1".
std::string safeNamespace(std::string_view trackNamespace);

// The relay endpoint as /metrics shows it: without the query, the fragment
// and any user:password@, which may carry a token or a password.
// "moqt://user:pw@relay:4443/moq?token=x" -> "moqt://relay:4443/moq".
std::string endpointLabel(std::string_view endpoint);

// A counter whose source starts again at 0 (a new SRT connection, a new QUIC
// connection): the totals of the readings before each restart plus the
// current one, so that the exported counter only goes up.
class ResettableCounter {
public:
    // A reading lower than the last one means the source restarted.
    void observe(std::uint64_t reading) {
        if (reading < m_last) {
            m_base += m_last;
        }
        m_last = reading;
    }
    // The source ended: its last reading joins the base.
    void endSource() {
        m_base += m_last;
        m_last = 0;
    }
    std::uint64_t total() const { return m_base + m_last; }

private:
    std::uint64_t m_base = 0;
    std::uint64_t m_last = 0;
};

// The bounded label values of moq_publisher_session_failures_total.
inline constexpr std::array<std::string_view, 5> kSessionFailureKinds = {
    "retryable", "endpoint_permanent", "fatal", "cancelled", "closed_by_relay"};

// The values of moq_publisher_session_state.
inline constexpr std::array<std::string_view, 4> kSessionStates = {
    "connecting", "waiting_for_subscriber", "publishing", "reconnecting"};

// The values of the reason label of moq_publisher_objects_skipped_total, in
// the order of moqxr's SkipReason.
inline constexpr std::array<std::string_view, 6> kSkipReasons = {
    "no_subscription", "filtered", "delivery_timeout", "subgroup_closed", "peer_stop_sending", "other"};

// What the SDK (moqxr) sent of one track, over every connection of the run.
struct TrackSentMetrics {
    std::string track;  // raw name
    std::uint64_t objects = 0;
    std::uint64_t bytes = 0;
    std::uint64_t groups = 0;
    std::optional<double> lastSentUnixSeconds;
    std::array<std::uint64_t, kSkipReasons.size()> skipped{};
};

struct QuicPathMetrics {
    // False between connections: the gauges are left out, the totals stay.
    bool connected = true;
    double rttSeconds = 0;
    double rttMinSeconds = 0;
    std::uint64_t cwndBytes = 0;
    std::uint64_t bytesInFlight = 0;
    std::uint64_t pacingRateBytesPerSecond = 0;
    std::uint64_t packetsSentTotal = 0;  // folded across connections
    std::uint64_t packetsLostTotal = 0;  // folded across connections
};

struct RelayRejection {
    std::string request;
    std::string code;
    std::uint64_t count = 0;
};

// One relay path: path 0 alone with one relay.
struct PathMetrics {
    int index = 0;
    std::string endpoint;
    bool namespaceAccepted = false;
    // Unknown in a build without moqxr.
    std::optional<std::int64_t> sentObjects;
    std::optional<std::int64_t> sentBytes;
    std::int64_t pulledObjects = 0;
    std::int64_t pulledBytes = 0;
    std::uint64_t reconnects = 0;
    // Indexed as kSessionFailureKinds.
    std::array<std::uint64_t, kSessionFailureKinds.size()> failures{};

    // Several relays only: the path's queue.
    bool hasQueue = false;
    std::int64_t queueBytes = 0;
    std::int64_t droppedObjects = 0;
    std::int64_t droppedBytes = 0;

    // From a moqxr that reports them (Step 2); absent otherwise.
    bool hasTrackStats = false;
    std::vector<TrackSentMetrics> tracks;
    std::optional<QuicPathMetrics> quic;
    std::optional<std::uint64_t> subscriptionsActive;
    // The tracks the session sends Objects of, from a moqxr that reports it:
    // a relay may ask for a track in its PUBLISH_OK with no SUBSCRIBE, so
    // this, not subscriptionsActive, tells publishing from waiting. Not
    // exported; it chooses the state.
    std::optional<std::uint64_t> tracksForwarding;
    bool hasRelayAnswers = false;
    std::vector<RelayRejection> rejections;
    std::uint64_t goawayReceived = 0;
    // One of kSessionStates, empty when unknown (the publish is not running).
    std::string state;
};

struct SrtMetrics {
    bool connected = false;
    double rttSeconds = 0;
    double bufferSeconds = 0;
    std::uint64_t packetsReceived = 0;  // all folded across connections
    std::uint64_t packetsLost = 0;
    std::uint64_t packetsRetransmitted = 0;
    std::uint64_t packetsDropped = 0;
    std::uint64_t ringDroppedBytes = 0;
};

struct MetricsInputs {
    std::string version;
    std::string sdkVersion;
    std::string draft;
    std::string trackNamespace;  // raw, as configured
    std::string transport;       // raw_quic, webtransport, mock
    std::string mode;            // transparent, per_program, mpts
    double startTimeUnixSeconds = 0;
    std::uint64_t uptimeSeconds = 0;
    std::vector<PathMetrics> paths;
    // What the TS pipeline produced; absent where the pipeline does not count.
    std::optional<std::int64_t> mediaObjects;
    std::optional<std::int64_t> mediaBytes;
    std::map<std::string, std::uint64_t> mediaGroups;     // raw track -> Groups opened
    std::map<std::string, double> lastPulledUnixSeconds;  // raw media track -> time
    std::optional<SrtMetrics> srt;                         // SRT ingest only
    std::optional<std::uint64_t> sourceGaps;
};

// What moq_publisher_session_state reports for a path.
struct SessionStateInputs {
    bool mockPublishing = false;  // the mock endpoint is publishing
    bool running = false;         // the publish is running (connected)
    bool reconnecting = false;    // waiting to connect again
    bool active = false;          // a moqxr Publisher holds a session
    bool namespaceAccepted = false;
    std::optional<std::uint64_t> subscriptionsActive;
    std::optional<std::uint64_t> tracksForwarding;
};

// One of kSessionStates, or empty while the publish is not running. Without
// tracksForwarding (an older moqxr), a session with no subscription counts as
// waiting; with neither count, an accepted namespace counts as publishing.
std::string_view sessionState(const SessionStateInputs& inputs);

// The /metrics body. omitMetadata drops the # HELP / # TYPE lines.
std::string renderPrometheusMetrics(const MetricsInputs& inputs, bool omitMetadata);

// The /info body, as moqx's: service, version, start_time, uptime_seconds,
// plus sdk_version.
std::string renderMetricsInfo(const MetricsInputs& inputs);

// The Content-Type of the /metrics answer.
inline constexpr char kPrometheusContentType[] = "text/plain; version=0.0.4; charset=utf-8";

} // namespace moq2ts
