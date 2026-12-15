#pragma once

#include <QObject>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "MetricsSnapshot.h"
#include "PublishConfig.h"

namespace moq2ts {

class MoqxrPublisher;
class RedundantPublisher;

// Gathers what /metrics reports for one publisher process. The publish
// threads feed it through the publishers' signals; the thread that answers a
// scrape calls collect(), which reads the publishers at that moment. Its
// recorders are thread-safe.
class PublisherMetrics {
public:
    // mode: "transparent", "per_program" or "mpts".
    PublisherMetrics(const PublishConfig& cfg, std::string version, std::string mode);
    PublisherMetrics(const PublisherMetrics&) = delete;
    PublisherMetrics& operator=(const PublisherMetrics&) = delete;

    // Follows the output: publisher alone for one relay, or the paths of
    // redundant (after its connect()) for several. Both must outlive this
    // object's use.
    void watch(MoqxrPublisher& publisher, RedundantPublisher* redundant);

    // What the TS pipeline produced (LivePipeline::stats).
    void setMediaTotals(std::int64_t objects, std::int64_t bytes);
    // The SRT link and the gap log, read at each scrape. Unset: no SRT
    // ingest, and no gap count.
    void setSrtSource(std::function<SrtMetrics()> source) { m_srt = std::move(source); }
    void setGapSource(std::function<std::uint64_t()> source) { m_gaps = std::move(source); }

    MetricsInputs collect() const;
    // Reads each relay connection for what is gone once it ends (see
    // MoqxrPublisher::sample()). The CLI calls it every 200 ms.
    void sample() const;

    // Thread-safe recorders, public for tests.
    void recordPulled(const QString& track, std::int64_t totalBytes, std::int64_t totalObjects);
    void recordGroupOpened(const QString& track);
    // A publish started with these tracks: the pulled time of any other track
    // is dropped, so that a track a PAT change retired does not look stalled.
    void retainTracks(const QStringList& tracks);

    // Raises the counters of paths to the highest value returned before
    // (exported, per path index, which it then updates), so that a reading
    // taken while a connection's counts move to the totals, as during
    // stop(), never goes down. A track or a refusal missing from the reading
    // keeps its series. collect() calls it; public for tests.
    static void keepCountersRising(std::vector<PathMetrics>& paths, std::map<int, PathMetrics>& exported);

    // "mock", "webtransport" or "raw_quic", from the endpoint's scheme.
    static std::string transportName(const QString& endpoint);

private:
    std::string m_version;
    std::string m_sdkVersion;
    std::string m_draft;
    std::string m_namespace;
    std::string m_transport;
    std::string m_mode;
    double m_startUnixSeconds = 0;
    std::chrono::steady_clock::time_point m_startSteady;

    MoqxrPublisher* m_publisher = nullptr;
    RedundantPublisher* m_redundant = nullptr;

    mutable std::mutex m_mutex;
    std::map<std::string, std::uint64_t> m_groups;
    std::map<std::string, double> m_lastPulled;
    // The counters collect() returned, per path index. Guarded by m_mutex.
    mutable std::map<int, PathMetrics> m_exported;
    std::atomic<std::int64_t> m_pulledObjects{0};
    std::atomic<std::int64_t> m_pulledBytes{0};
    std::atomic<bool> m_hasMedia{false};
    std::atomic<std::int64_t> m_mediaObjects{0};
    std::atomic<std::int64_t> m_mediaBytes{0};
    std::function<SrtMetrics()> m_srt;
    std::function<std::uint64_t()> m_gaps;
};

} // namespace moq2ts
