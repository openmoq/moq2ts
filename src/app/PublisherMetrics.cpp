#include "PublisherMetrics.h"

#include "../publish/MoqxrPublisher.h"
#include "../publish/RedundantPublisher.h"

#include <algorithm>

namespace moq2ts {

namespace {

double nowUnixSeconds() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}

bool isMediaTrack(const QString& track) {
    return track != QLatin1String(kCatalogTrackName) && !track.endsWith(QLatin1String(".timeline"));
}

} // namespace

PublisherMetrics::PublisherMetrics(const PublishConfig& cfg, std::string version, std::string mode)
    : m_version(std::move(version)),
      m_sdkVersion(MoqxrPublisher::sdkVersion()),
      m_draft(std::to_string(cfg.draftVersion)),
      m_namespace(cfg.namespaceName.toStdString()),
      m_transport(transportName(cfg.moqEndpoints.isEmpty() ? cfg.moqEndpoint : cfg.moqEndpoints.value(0))),
      m_mode(std::move(mode)),
      m_startUnixSeconds(nowUnixSeconds()),
      m_startSteady(std::chrono::steady_clock::now()) {}

std::string PublisherMetrics::transportName(const QString& endpoint) {
    const QString trimmed = endpoint.trimmed();
    if (trimmed.startsWith(QStringLiteral("mock://"), Qt::CaseInsensitive)) {
        return "mock";
    }
    if (trimmed.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive) ||
        trimmed.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)) {
        return "webtransport";
    }
    return "raw_quic";
}

void PublisherMetrics::watch(MoqxrPublisher& publisher, RedundantPublisher* redundant) {
    m_publisher = &publisher;
    m_redundant = redundant;
    // All emitted from publish threads, hence direct.
    const auto followPulls = [this](MoqxrPublisher& path, bool countTotals) {
        QObject::connect(&path, &MoqxrPublisher::framePublished, &path,
                         [this, countTotals](const QString& track, int64_t bytes, int64_t objects) {
                             if (countTotals) {
                                 m_pulledObjects.store(objects, std::memory_order_relaxed);
                                 m_pulledBytes.store(bytes, std::memory_order_relaxed);
                             }
                             recordPulled(track, bytes, objects);
                         },
                         Qt::DirectConnection);
    };
    const auto followTracks = [this](MoqxrPublisher& path) {
        QObject::connect(&path, &MoqxrPublisher::tracksStarted, &path,
                         [this](const QStringList& tracks) { retainTracks(tracks); }, Qt::DirectConnection);
    };
    if (redundant == nullptr) {
        followPulls(publisher, true);
        followTracks(publisher);
        QObject::connect(&publisher, &MoqxrPublisher::groupOpened, &publisher,
                         [this](const QString& track, qulonglong) { recordGroupOpened(track); }, Qt::DirectConnection);
        return;
    }
    // Each path counts its own pulls (RedundantPublisher's totals); the
    // newest pull of any path dates the track. A path added later is followed
    // as it is added.
    for (const int path : redundant->pathIds()) {
        if (MoqxrPublisher* pathPublisher = redundant->pathPublisher(path)) {
            followPulls(*pathPublisher, false);
            followTracks(*pathPublisher);
        }
    }
    QObject::connect(redundant, &RedundantPublisher::pathAdded, redundant,
                     [followPulls, followTracks](int, MoqxrPublisher* pathPublisher) {
                         if (pathPublisher != nullptr) {
                             followPulls(*pathPublisher, false);
                             followTracks(*pathPublisher);
                         }
                     },
                     Qt::DirectConnection);
    QObject::connect(redundant, &RedundantPublisher::groupOpened, redundant,
                     [this](const QString& track, qulonglong) { recordGroupOpened(track); }, Qt::DirectConnection);
}

void PublisherMetrics::recordPulled(const QString& track, std::int64_t, std::int64_t) {
    if (!isMediaTrack(track)) {
        return;
    }
    const double now = nowUnixSeconds();
    std::lock_guard lock(m_mutex);
    double& last = m_lastPulled[track.toStdString()];
    last = std::max(last, now);
}

void PublisherMetrics::retainTracks(const QStringList& tracks) {
    std::lock_guard lock(m_mutex);
    for (auto it = m_lastPulled.begin(); it != m_lastPulled.end();) {
        if (tracks.contains(QString::fromStdString(it->first))) {
            ++it;
        } else {
            it = m_lastPulled.erase(it);
        }
    }
}

void PublisherMetrics::recordGroupOpened(const QString& track) {
    std::lock_guard lock(m_mutex);
    ++m_groups[track.toStdString()];
}

void PublisherMetrics::setMediaTotals(std::int64_t objects, std::int64_t bytes) {
    m_mediaObjects.store(objects, std::memory_order_relaxed);
    m_mediaBytes.store(bytes, std::memory_order_relaxed);
    m_hasMedia.store(true, std::memory_order_relaxed);
}

void PublisherMetrics::sample() const {
    if (m_redundant != nullptr) {
        m_redundant->samplePaths();
    } else if (m_publisher != nullptr) {
        m_publisher->sample();
    }
}

MetricsInputs PublisherMetrics::collect() const {
    MetricsInputs in;
    in.version = m_version;
    in.sdkVersion = m_sdkVersion;
    in.draft = m_draft;
    in.trackNamespace = m_namespace;
    in.transport = m_transport;
    in.mode = m_mode;
    in.startTimeUnixSeconds = m_startUnixSeconds;
    in.uptimeSeconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_startSteady).count());
    if (m_redundant != nullptr) {
        for (const int path : m_redundant->pathIds()) {
            PathMetrics metrics;
            m_redundant->fillPathMetrics(path, metrics);
            in.paths.push_back(std::move(metrics));
        }
    } else if (m_publisher != nullptr) {
        PathMetrics metrics;
        metrics.index = 0;
        m_publisher->fillPathMetrics(metrics);
        metrics.pulledObjects = m_pulledObjects.load(std::memory_order_relaxed);
        metrics.pulledBytes = m_pulledBytes.load(std::memory_order_relaxed);
        in.paths.push_back(std::move(metrics));
    }
    if (m_hasMedia.load(std::memory_order_relaxed)) {
        in.mediaObjects = m_mediaObjects.load(std::memory_order_relaxed);
        in.mediaBytes = m_mediaBytes.load(std::memory_order_relaxed);
    }
    {
        std::lock_guard lock(m_mutex);
        in.mediaGroups = m_groups;
        in.lastPulledUnixSeconds = m_lastPulled;
        keepCountersRising(in.paths, m_exported);
    }
    if (m_srt) {
        in.srt = m_srt();
    }
    if (m_gaps) {
        in.sourceGaps = m_gaps();
    }
    return in;
}

namespace {

template <typename T>
void atLeast(T& value, T floor) {
    value = std::max(value, floor);
}

void atLeast(std::optional<std::int64_t>& value, const std::optional<std::int64_t>& floor) {
    if (floor && (!value || *value < *floor)) {
        value = floor;
    }
}

} // namespace

void PublisherMetrics::keepCountersRising(std::vector<PathMetrics>& paths, std::map<int, PathMetrics>& exported) {
    for (PathMetrics& path : paths) {
        const auto before = exported.find(path.index);
        if (before != exported.end()) {
            const PathMetrics& floor = before->second;
            atLeast(path.sentObjects, floor.sentObjects);
            atLeast(path.sentBytes, floor.sentBytes);
            atLeast(path.pulledObjects, floor.pulledObjects);
            atLeast(path.pulledBytes, floor.pulledBytes);
            atLeast(path.reconnects, floor.reconnects);
            atLeast(path.goawayReceived, floor.goawayReceived);
            for (std::size_t kind = 0; kind < path.failures.size(); ++kind) {
                atLeast(path.failures[kind], floor.failures[kind]);
            }
            // A track or a rejection missing from this reading keeps its
            // series, at the count it had.
            for (const TrackSentMetrics& old : floor.tracks) {
                auto track = std::find_if(path.tracks.begin(), path.tracks.end(),
                                          [&](const TrackSentMetrics& t) { return t.track == old.track; });
                if (track == path.tracks.end()) {
                    path.tracks.push_back(old);
                    continue;
                }
                atLeast(track->objects, old.objects);
                atLeast(track->bytes, old.bytes);
                atLeast(track->groups, old.groups);
                for (std::size_t reason = 0; reason < track->skipped.size(); ++reason) {
                    atLeast(track->skipped[reason], old.skipped[reason]);
                }
                if (old.lastSentUnixSeconds &&
                    (!track->lastSentUnixSeconds || *track->lastSentUnixSeconds < *old.lastSentUnixSeconds)) {
                    track->lastSentUnixSeconds = old.lastSentUnixSeconds;
                }
            }
            if (!floor.tracks.empty()) {
                path.hasTrackStats = true;
            }
            for (const RelayRejection& old : floor.rejections) {
                auto rejection = std::find_if(path.rejections.begin(), path.rejections.end(),
                                              [&](const RelayRejection& r) {
                                                  return r.request == old.request && r.code == old.code;
                                              });
                if (rejection == path.rejections.end()) {
                    path.rejections.push_back(old);
                } else {
                    atLeast(rejection->count, old.count);
                }
            }
            if (floor.hasRelayAnswers) {
                path.hasRelayAnswers = true;
            }
        }
        exported[path.index] = path;
    }
}

} // namespace moq2ts
