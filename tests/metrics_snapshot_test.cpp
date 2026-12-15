// The /metrics text for known inputs (a golden file), label escaping,
// omit_metadata, the /info body, counters that must keep going up when their
// source restarts (a reconnection, a new SRT connection), and the collector
// against the mock publisher.
//
// MOQ2TS_UPDATE_GOLDEN=1 rewrites the golden file; review the diff.

#include <QCoreApplication>
#include <QFile>
#include <QStringList>

#include <atomic>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "app/MetricsSnapshot.h"
#include "app/PrometheusWriter.h"
#include "app/PublisherMetrics.h"
#include "media/SourceGapLog.h"
#include "media/SrtSource.h"
#include "publish/MoqxrPublisher.h"

#ifndef MOQ2TS_METRICS_GOLDEN
#error "MOQ2TS_METRICS_GOLDEN must name the golden file"
#endif

namespace {

int g_failures = 0;

void expect(bool condition, const std::string& what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

// Two relays, SRT ingest, and the SDK figures of Step 2, with fixed values.
moq2ts::MetricsInputs sampleInputs() {
    moq2ts::MetricsInputs in;
    in.version = "1.4.0";
    in.sdkVersion = "0.4.26";
    in.draft = "22";
    in.trackNamespace = "live/ch1";
    in.transport = "raw_quic";
    in.mode = "transparent";
    in.startTimeUnixSeconds = 1765104000;
    in.uptimeSeconds = 123;
    for (int index = 0; index < 2; ++index) {
        moq2ts::PathMetrics path;
        path.index = index;
        path.endpoint = index == 0 ? "relay-a:4443" : "relay-b:4443";
        path.namespaceAccepted = index == 0;
        path.sentObjects = 182344 - index;
        path.sentBytes = 1734410752 - index;
        path.pulledObjects = 182350;
        path.pulledBytes = 1734411000;
        path.reconnects = static_cast<std::uint64_t>(2 * index);
        path.failures = {static_cast<std::uint64_t>(index), 0, 0, 0, 1};
        path.hasQueue = true;
        path.queueBytes = 4096;
        path.droppedObjects = 3;
        path.droppedBytes = 30000;
        path.hasTrackStats = true;
        moq2ts::TrackSentMetrics mux;
        mux.track = "mux-1";
        mux.objects = 182000;
        mux.bytes = 1734000000;
        mux.groups = 900;
        mux.lastSentUnixSeconds = 1765104123.412;
        mux.skipped = {5, 0, 1, 0, 0, 0};
        path.tracks.push_back(mux);
        moq2ts::TrackSentMetrics catalog;
        catalog.track = "catalog";
        catalog.objects = 3;
        catalog.bytes = 2100;
        catalog.groups = 3;
        path.tracks.push_back(catalog);
        if (index == 0) {
            path.quic = moq2ts::QuicPathMetrics{.rttSeconds = 0.025,
                                                .rttMinSeconds = 0.0185,
                                                .cwndBytes = 64000,
                                                .bytesInFlight = 12000,
                                                .pacingRateBytesPerSecond = 2500000,
                                                .packetsSentTotal = 150000,
                                                .packetsLostTotal = 42};
            path.subscriptionsActive = 1;
            path.state = "publishing";
        } else {
            // Between connections: the QUIC totals stay, the gauges go.
            path.quic = moq2ts::QuicPathMetrics{.connected = false, .packetsSentTotal = 900, .packetsLostTotal = 3};
            path.state = "reconnecting";
        }
        path.hasRelayAnswers = true;
        if (index == 1) {
            path.rejections.push_back({"publish_namespace", "unauthorized", 2});
            path.goawayReceived = 1;
        }
        in.paths.push_back(path);
    }
    in.mediaObjects = 182000;
    in.mediaBytes = 1734000000;
    in.mediaGroups = {{"mux-1", 900}};
    in.lastPulledUnixSeconds = {{"mux-1", 1765104123.5}};
    in.srt = moq2ts::SrtMetrics{.connected = true,
                                .rttSeconds = 0.0123,
                                .bufferSeconds = 0.12,
                                .packetsReceived = 1000000,
                                .packetsLost = 12,
                                .packetsRetransmitted = 10,
                                .packetsDropped = 0,
                                .ringDroppedBytes = 0};
    in.sourceGaps = 1;
    return in;
}

void testGolden() {
    const std::string text = moq2ts::renderPrometheusMetrics(sampleInputs(), false);
    QFile golden(QStringLiteral(MOQ2TS_METRICS_GOLDEN));
    if (std::getenv("MOQ2TS_UPDATE_GOLDEN") != nullptr) {
        expect(golden.open(QIODevice::WriteOnly | QIODevice::Truncate), "cannot write the golden file");
        golden.write(text.data(), static_cast<qint64>(text.size()));
        std::printf("golden file rewritten\n");
        return;
    }
    expect(golden.open(QIODevice::ReadOnly), "cannot read the golden file");
    const QByteArray expected = golden.readAll();
    if (expected.toStdString() != text) {
        std::fprintf(stderr, "---- got:\n%s---- expected (%s):\n%s", text.c_str(), MOQ2TS_METRICS_GOLDEN,
                     expected.constData());
        expect(false, "the /metrics text differs from the golden file");
    }
}

void testFormatRules() {
    const std::string text = moq2ts::renderPrometheusMetrics(sampleInputs(), false);
    // Every sample line: a name, optional labels, one value; every family once.
    QStringList seenFamilies;
    for (const QString& line : QString::fromStdString(text).split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
        if (line.startsWith(QStringLiteral("# TYPE "))) {
            const QString family = line.section(QLatin1Char(' '), 2, 2);
            expect(!seenFamilies.contains(family), "family declared twice: " + family.toStdString());
            seenFamilies << family;
            const QString type = line.section(QLatin1Char(' '), 3, 3);
            expect(!family.endsWith(QStringLiteral("_total")) || type == QStringLiteral("counter"),
                   "a _total family must be a counter: " + family.toStdString());
            continue;
        }
        if (line.startsWith(QLatin1Char('#'))) {
            continue;
        }
        expect(line.startsWith(QStringLiteral("moq_publisher_")), "unprefixed sample: " + line.toStdString());
        expect(line.contains(QStringLiteral("namespace=\"live-ch1\"")),
               "every sample carries the namespace label: " + line.toStdString());
    }
    expect(seenFamilies.size() > 30, "expected the Step 1 and Step 2 families");
    expect(contains(text, "track=\"mux.2d1\""), "track labels in the moqx form");
    expect(contains(text, "moq_publisher_quic_packets_sent_total{path=\"1\",namespace=\"live-ch1\"} 900"),
           "QUIC packet totals stay between connections");
    expect(!contains(text, "moq_publisher_quic_rtt_seconds{path=\"1\""), "no QUIC gauges between connections");

    const std::string bare = moq2ts::renderPrometheusMetrics(sampleInputs(), true);
    expect(!contains(bare, "# HELP") && !contains(bare, "# TYPE"), "omit_metadata drops HELP and TYPE");
    expect(contains(bare, "moq_publisher_objects_sent_total{path=\"0\",namespace=\"live-ch1\"} 182344"),
           "omit_metadata keeps the samples");
}

void testEscaping() {
    moq2ts::MetricsInputs in = sampleInputs();
    in.paths.resize(1);
    in.paths[0].endpoint = "a\"b\\c\nd";
    const std::string text = moq2ts::renderPrometheusMetrics(in, true);
    expect(contains(text, "endpoint=\"a\\\"b\\\\c\\nd\""), "label values escape \\, \" and newline");
    expect(moq2ts::escapePrometheusLabelValue("plain") == "plain", "plain values unchanged");
    expect(moq2ts::PrometheusWriter::formatDouble(1765104123.412) == "1765104123.412", "timestamps keep ms");
    expect(moq2ts::PrometheusWriter::formatDouble(0.025) == "0.025", "short decimals");
    expect(moq2ts::PrometheusWriter::formatDouble(3) == "3", "integers have no fraction");
}

// QCoreApplication sets the system locale on Unix, and a de_DE one writes
// printf("%g", 0.5) as "0,5", which Prometheus refuses. The text must not
// change with it. Skipped when no such locale is installed (on glibc, one built
// with localedef can be named through LOCPATH).
void testLocaleIndependence() {
    const std::string before = std::setlocale(LC_ALL, nullptr);
    const std::string inC = moq2ts::renderPrometheusMetrics(sampleInputs(), false);
    const char* commaLocale = nullptr;
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "fr_FR.UTF-8", "fr_FR.utf8", "de_DE", "fr_FR"}) {
        if (std::setlocale(LC_ALL, name) != nullptr && std::localeconv()->decimal_point[0] == ',') {
            commaLocale = name;
            break;
        }
    }
    if (commaLocale == nullptr) {
        std::setlocale(LC_ALL, before.c_str());
        std::printf("SKIP: no locale with a decimal comma installed; locale independence not checked\n");
        return;
    }
    expect(moq2ts::renderPrometheusMetrics(sampleInputs(), false) == inC,
           std::string("the /metrics text changes under ") + commaLocale);
    expect(moq2ts::PrometheusWriter::formatDouble(0.5) == "0.5", std::string("0.5 under ") + commaLocale);
    expect(moq2ts::PrometheusWriter::formatDouble(1796994725.4569666) == "1796994725.4569666",
           std::string("a timestamp under ") + commaLocale);
    expect(moq2ts::PrometheusWriter::formatDouble(1.5e-7) == "1.5e-07", std::string("an exponent under ") + commaLocale);
    std::setlocale(LC_ALL, before.c_str());
}

void testOptionalFamilies() {
    // What an SDK without the Step 2 figures, one relay and no SRT give.
    moq2ts::MetricsInputs in;
    in.version = "1.4.0";
    in.trackNamespace = "live";
    moq2ts::PathMetrics path;
    path.endpoint = "relay:4443";
    in.paths.push_back(path);
    const std::string text = moq2ts::renderPrometheusMetrics(in, false);
    expect(!contains(text, "moq_publisher_quic_"), "no QUIC series without path quality (not reported as 0)");
    expect(!contains(text, "moq_publisher_srt_"), "no SRT series without SRT ingest");
    expect(!contains(text, "moq_publisher_path_queue_bytes"), "no queue series with one relay");
    expect(!contains(text, "moq_publisher_objects_sent_total"), "no sent series without a sent count");
    expect(!contains(text, "moq_publisher_track_objects_sent_total"), "no per-track series without the SDK figures");
    expect(contains(text, "moq_publisher_session_failures_total{path=\"0\",kind=\"closed_by_relay\",namespace=\"live\"} 0"),
           "every failure kind is exported, 0 included");
}

void testInfo() {
    const std::string info = moq2ts::renderMetricsInfo(sampleInputs());
    expect(info == "{\"service\":\"moq2ts\",\"version\":\"1.4.0\",\"sdk_version\":\"0.4.26\","
                   "\"start_time\":1765104000,\"uptime_seconds\":123}\n",
           "the /info body: " + info);
}

void testCountersKeepGoingUp() {
    moq2ts::ResettableCounter counter;
    counter.observe(10);
    counter.observe(20);
    expect(counter.total() == 20, "a counter follows its source");
    counter.observe(5);  // the source restarted (a new QUIC connection)
    expect(counter.total() == 25, "a restart adds the last reading to the base");
    counter.endSource();
    expect(counter.total() == 25, "an ended source keeps its count");
    counter.observe(3);
    expect(counter.total() == 28, "the next source adds to the total");

    // The SRT link: libsrt counts from 0 on each connection, and the
    // receive loop clears the snapshot when a connection ends.
    moq2ts::SrtSource::LinkStatsSnapshot link;
    link.store({.rttMs = 10, .received = 100, .lost = 2, .retransmitted = 1, .dropped = 1, .bufferMs = 120});
    link.store({.rttMs = 10, .received = 150, .lost = 3, .retransmitted = 1, .dropped = 1, .bufferMs = 120});
    link.clear();  // the caller went away
    expect(!link.load().has_value(), "no link figures without a connection");
    moq2ts::SrtSource::LinkTotals totals = link.totals();
    expect(totals.received == 150 && totals.lost == 3 && totals.dropped == 1,
           "an ended SRT connection keeps its counts");
    link.store({.rttMs = 12, .received = 40, .lost = 1, .retransmitted = 0, .dropped = 2, .bufferMs = 120});
    totals = link.totals();
    expect(totals.received == 190 && totals.lost == 4 && totals.dropped == 3,
           "a new SRT connection adds to the totals rather than starting them again");
    link.addRingDropped(1316);
    link.addRingDropped(188);
    expect(link.ringDroppedBytes() == 1504, "ring drops add up");

    moq2ts::SourceGapLog gaps;
    gaps.record(0);  // no gap at the start
    gaps.record(1000);
    gaps.record(1000, moq2ts::SourceGapLog::SrtNewCaller);  // the same gap, another cause
    gaps.record(5000);
    gaps.takeUpTo(6000);
    expect(gaps.recordedCount() == 2, "gaps are counted once each, and the count outlives takeUpTo");
}

// The collector against the mock publisher: pulled counts, media Groups, the
// pulled time of media tracks only, and the session state.
void testCollectorWithMockPublisher() {
    moq2ts::PublishConfig cfg;
    cfg.moqEndpoint = QStringLiteral("mock://local");
    cfg.namespaceName = QStringLiteral("live/ch1");
    cfg.draftVersion = 22;
    moq2ts::MoqxrPublisher publisher;
    moq2ts::PublisherMetrics metrics(cfg, "1.4.0", "transparent");
    expect(moq2ts::PublisherMetrics::transportName(QStringLiteral("mock://x")) == "mock", "mock transport");
    expect(moq2ts::PublisherMetrics::transportName(QStringLiteral("https://r:443/moq")) == "webtransport",
           "WebTransport");
    expect(moq2ts::PublisherMetrics::transportName(QStringLiteral("moqt://r:4443")) == "raw_quic", "raw QUIC");
    expect(publisher.connect(cfg), "the mock publisher connects");
    metrics.watch(publisher, nullptr);

    int produced = 0;
    std::atomic<bool> running{true};
    const auto next = [&produced]() -> std::optional<moq2ts::PublishedObject> {
        if (produced == 6) {
            return std::nullopt;
        }
        moq2ts::PublishedObject object;
        const int index = produced++;
        object.trackName = index % 3 == 2 ? QStringLiteral("mux-1.timeline") : QStringLiteral("mux-1");
        object.groupId = static_cast<std::uint64_t>(index / 3);
        object.objectId = static_cast<std::uint64_t>(index % 3);
        object.startsGroup = index % 3 == 0;
        object.payload = QByteArray(100, 'x');
        return object;
    };
    expect(publisher.publishLiveObjects(cfg, QStringLiteral("mux-1"), {QStringLiteral("mux-1.timeline")},
                                        QByteArray(50, 'c'), next, running),
           "the mock publish runs");
    const moq2ts::MetricsInputs in = metrics.collect();
    expect(in.paths.size() == 1, "one path with one relay");
    if (!in.paths.empty()) {
        const moq2ts::PathMetrics& path = in.paths.front();
        expect(path.pulledObjects == 7 && path.pulledBytes == 650,
               "pulled counts: the catalog and six Objects, got " + std::to_string(path.pulledObjects));
        expect(path.endpoint == "mock://local", "the path's endpoint");
        expect(path.reconnects == 0, "no reconnection");
    }
    expect(in.mediaGroups.size() == 1 && in.mediaGroups.count("mux-1") == 1 && in.mediaGroups.at("mux-1") == 2,
           "two media Groups opened");
    expect(in.lastPulledUnixSeconds.size() == 1 && in.lastPulledUnixSeconds.count("mux-1") == 1,
           "the pulled time is kept for media tracks only");
    expect(in.trackNamespace == "live/ch1" && in.draft == "22" && in.transport == "mock", "the info labels");
    const std::string text = moq2ts::renderPrometheusMetrics(in, true);
    expect(contains(text, "moq_publisher_objects_pulled_total{path=\"0\",namespace=\"live-ch1\"} 7"),
           "the pulled counter in the text");

    // A PAT change ends the publish and starts one with a new track: the
    // pulled counts go on from the first publish's, and the retired track's
    // pulled time is dropped, so that it does not look stalled.
    int producedAgain = 0;
    const auto nextAgain = [&producedAgain]() -> std::optional<moq2ts::PublishedObject> {
        if (producedAgain == 3) {
            return std::nullopt;
        }
        moq2ts::PublishedObject object;
        const int index = producedAgain++;
        object.trackName = QStringLiteral("mux-2");
        object.groupId = 0;
        object.objectId = static_cast<std::uint64_t>(index);
        object.startsGroup = index == 0;
        object.payload = QByteArray(100, 'y');
        return object;
    };
    expect(publisher.publishLiveObjects(cfg, QStringLiteral("mux-2"), {QStringLiteral("mux-2.timeline")},
                                        QByteArray(50, 'c'), nextAgain, running),
           "the second mock publish runs");
    const moq2ts::MetricsInputs after = metrics.collect();
    if (!after.paths.empty()) {
        expect(after.paths.front().pulledObjects == 11 && after.paths.front().pulledBytes == 1000,
               "pulled counts go on across publishes: 7 + the catalog and three Objects, got " +
                   std::to_string(after.paths.front().pulledObjects));
    }
    expect(after.lastPulledUnixSeconds.size() == 1 && after.lastPulledUnixSeconds.count("mux-2") == 1,
           "only the current track has a pulled time");
    expect(after.mediaGroups.count("mux-1") == 1 && after.mediaGroups.count("mux-2") == 1,
           "the Group counters of both tracks stay");
}

// A reading taken while a connection's counts move to the totals (as
// during stop()) is lower than the one before: the exported counters keep
// the higher value, and a track missing from the reading keeps its series.
void testCountersNeverDip() {
    std::map<int, moq2ts::PathMetrics> exported;
    moq2ts::PathMetrics first;
    first.index = 0;
    first.sentObjects = 100;
    first.sentBytes = 10000;
    first.pulledObjects = 120;
    first.hasTrackStats = true;
    moq2ts::TrackSentMetrics track;
    track.track = "mux-1";
    track.objects = 90;
    track.bytes = 9000;
    track.groups = 9;
    first.tracks.push_back(track);
    first.hasRelayAnswers = true;
    first.rejections.push_back({"subscribe", "unauthorized", 2});
    std::vector<moq2ts::PathMetrics> paths{first};
    moq2ts::PublisherMetrics::keepCountersRising(paths, exported);
    expect(paths.front().sentObjects == 100, "the first reading passes unchanged");

    moq2ts::PathMetrics dip;
    dip.index = 0;
    dip.sentObjects = 40;  // the live connection is gone, not yet in the totals
    dip.sentBytes = 4000;
    dip.pulledObjects = 125;
    paths = {dip};
    moq2ts::PublisherMetrics::keepCountersRising(paths, exported);
    const moq2ts::PathMetrics& held = paths.front();
    expect(held.sentObjects == 100 && held.sentBytes == 10000, "the sent counts do not go down");
    expect(held.pulledObjects == 125, "a count that rose is kept");
    expect(held.tracks.size() == 1 && held.tracks.front().objects == 90 && held.hasTrackStats,
           "a track missing from the reading keeps its count");
    expect(held.rejections.size() == 1 && held.rejections.front().count == 2 && held.hasRelayAnswers,
           "a refusal missing from the reading keeps its count");

    moq2ts::PathMetrics later = dip;
    later.sentObjects = 130;
    later.sentBytes = 13000;
    paths = {later};
    moq2ts::PublisherMetrics::keepCountersRising(paths, exported);
    expect(paths.front().sentObjects == 130, "the counts follow again once the totals have them");
}

// The session state: a relay that asks for a track in its PUBLISH_OK sends
// no SUBSCRIBE, so the forwarded tracks, not the subscriptions, tell
// publishing from waiting for a subscriber.
void testSessionState() {
    using moq2ts::SessionStateInputs;
    using moq2ts::sessionState;
    const SessionStateInputs accepted{.running = true, .active = true, .namespaceAccepted = true};
    expect(sessionState({}).empty(), "no state while the publish is not running");
    expect(sessionState({.mockPublishing = true}) == "publishing", "the mock publish");
    expect(sessionState({.running = true, .reconnecting = true}) == "reconnecting", "reconnecting");
    expect(sessionState({.running = true, .active = true}) == "connecting", "connecting until the namespace is accepted");

    SessionStateInputs forwardedWithoutSubscribe = accepted;
    forwardedWithoutSubscribe.subscriptionsActive = 0;
    forwardedWithoutSubscribe.tracksForwarding = 2;
    expect(sessionState(forwardedWithoutSubscribe) == "publishing",
           "tracks forwarded at the relay's PUBLISH_OK, with no subscription, are publishing");

    SessionStateInputs nothingForwarded = accepted;
    nothingForwarded.subscriptionsActive = 0;
    nothingForwarded.tracksForwarding = 0;
    expect(sessionState(nothingForwarded) == "waiting_for_subscriber", "nothing forwarded is waiting");

    SessionStateInputs pausedSubscription = accepted;
    pausedSubscription.subscriptionsActive = 1;
    pausedSubscription.tracksForwarding = 0;
    expect(sessionState(pausedSubscription) == "waiting_for_subscriber",
           "a subscription that forwards nothing (forward=0) is waiting");

    SessionStateInputs olderSdk = accepted;
    olderSdk.subscriptionsActive = 0;
    expect(sessionState(olderSdk) == "waiting_for_subscriber", "an older moqxr: no subscription is waiting");
    olderSdk.subscriptionsActive = 1;
    expect(sessionState(olderSdk) == "publishing", "an older moqxr: a subscription is publishing");
    expect(sessionState(accepted) == "publishing", "no counts at all: an accepted namespace is publishing");
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    testGolden();
    testFormatRules();
    testEscaping();
    testLocaleIndependence();
    testOptionalFamilies();
    testInfo();
    testCountersKeepGoingUp();
    testCollectorWithMockPublisher();
    testCountersNeverDip();
    testSessionState();
    if (g_failures == 0) {
        std::printf("metrics snapshot tests passed\n");
        return 0;
    }
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
}
