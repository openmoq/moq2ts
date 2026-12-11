#include "MoqxrPublisher.h"
#include "CloseDelay.h"
#include "LiveSourceEnd.h"
#include "ObjectLookahead.h"
#include "ReconnectPolicy.h"

#include <QDateTime>
#include <QDebug>
#include <QFile>
#include <QMutexLocker>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef MOQ2TS_HAS_MOQXR
#include "openmoq/publisher/cat4moq.h"
#include "openmoq/publisher/live_object.h"
#include "openmoq/publisher/moq_draft.h"
#include "openmoq/publisher/publisher_api.h"
#endif

namespace {

bool isMediaTrack(const QString& track) {
    return track != QLatin1String(moq2ts::kCatalogTrackName) && !track.endsWith(QLatin1String(".timeline"));
}

bool useMockTransport(const moq2ts::PublishConfig& cfg) {
    return cfg.moqEndpoint.trimmed().startsWith(QStringLiteral("mock://"), Qt::CaseInsensitive);
}

// A relay URL split into what moqxr's EndpointConfig takes. The publish
// (parseEndpoint) and the check of a relay list (moq2ts::endpointError) share
// it, so that a list is refused for exactly the URLs a publish would fail on.
struct EndpointParts {
    bool hadScheme = false;
    bool webTransport = false;
    std::string host;
    std::uint16_t port = 0;
    std::string path;
    bool pathExplicit = false;
};

// Empty when rawEndpoint is host:port, moqt://host:port[/path], or
// http(s)://host:port[/path]; otherwise why it is not.
std::string splitEndpoint(const QString& rawEndpoint, EndpointParts& parts) {
    std::string authority = rawEndpoint.trimmed().toStdString();
    const auto consumeScheme = [&](const char* prefix) {
        const std::string value(prefix);
        if (authority.rfind(value, 0) == 0) {
            authority = authority.substr(value.size());
            return true;
        }
        return false;
    };

    const bool hadMoqt = consumeScheme("moqt://");
    const bool hadHttps = consumeScheme("https://");
    const bool hadHttp = consumeScheme("http://");
    if (hadMoqt || hadHttps || hadHttp) {
        parts.hadScheme = true;
        parts.webTransport = hadHttps || hadHttp;
        const std::size_t slash = authority.find('/');
        if (slash != std::string::npos) {
            parts.path = authority.substr(slash);
            parts.pathExplicit = true;
            authority = authority.substr(0, slash);
        } else if (hadHttps || hadHttp) {
            parts.path = "/";
            parts.pathExplicit = true;
        }
    }

    const std::size_t colon = authority.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= authority.size()) {
        return "endpoint must be host:port, moqt://host:port/path, or https://host:port/path";
    }
    parts.host = authority.substr(0, colon);
    // An IPv6 literal is written [addr]:port; the resolver wants the bare address.
    if (parts.host.size() >= 2 && parts.host.front() == '[' && parts.host.back() == ']') {
        parts.host = parts.host.substr(1, parts.host.size() - 2);
        if (parts.host.empty()) {
            return "endpoint has an empty IPv6 address";
        }
    }
    const std::string digits = authority.substr(colon + 1);
    if (digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) {
        return "endpoint port must be between 1 and 65535";
    }
    const int port = std::stoi(digits);
    if (port <= 0 || port > 65535) {
        return "endpoint port must be between 1 and 65535";
    }
    parts.port = static_cast<std::uint16_t>(port);
    return {};
}

#ifdef MOQ2TS_HAS_MOQXR
openmoq::publisher::transport::EndpointConfig parseEndpoint(const QString& rawEndpoint) {
    using namespace openmoq::publisher::transport;

    EndpointParts parts;
    const std::string error = splitEndpoint(rawEndpoint, parts);
    if (!error.empty()) {
        throw std::runtime_error(error);
    }
    EndpointConfig endpoint;
    if (parts.hadScheme) {
        endpoint.transport = parts.webTransport ? TransportKind::kWebTransport : TransportKind::kRawQuic;
    }
    if (parts.pathExplicit) {
        endpoint.path = parts.path;
        endpoint.path_explicit = true;
    }
    endpoint.host = parts.host;
    endpoint.port = parts.port;
    if (endpoint.transport == TransportKind::kWebTransport && !endpoint.path_explicit) {
        endpoint.path.clear();
        endpoint.path.push_back('/');
        endpoint.path.append("moq");
        endpoint.path_explicit = true;
    }
    return endpoint;
}

std::vector<std::uint8_t> toVector(const QByteArray& bytes) {
    const auto* begin = reinterpret_cast<const std::uint8_t*>(bytes.constData());
    return std::vector<std::uint8_t>(begin, begin + bytes.size());
}

// Map the user-selected transport draft to the moqxr API without silently
// falling back to another version.
std::optional<openmoq::publisher::DraftVersion> toDraftVersion(int draft) {
    switch (draft) {
    case 14: return openmoq::publisher::DraftVersion::kDraft14;
    case 16: return openmoq::publisher::DraftVersion::kDraft16;
    case 17: return openmoq::publisher::DraftVersion::kDraft17;
    case 18: return openmoq::publisher::DraftVersion::kDraft18;
    case 21: return openmoq::publisher::DraftVersion::kDraft21;
    case 22: return openmoq::publisher::DraftVersion::kDraft22;
    default: return std::nullopt;
    }
}

// PublisherConfig::await_subscriber_indefinitely is newer than moqxr v0.4.10:
// set it only when the moqxr built against has it. A template, so that the
// discarded branch is not checked against a Config without the field.
// What a live publish keeps across connections to the relay.
struct LiveResumeState {
    moq2ts::LiveSourceEnd sourceEnd;
    std::atomic<int64_t> objects{0};
    std::atomic<int64_t> bytes{0};
    // The latest catalog, which every connection sends first.
    QByteArray catalog;
    // The highest Group of each track that was handed to moqxr.
    std::map<std::string, std::size_t> highestGroup;
    // The last Group of each media track that groupOpened reported.
    std::map<std::string, std::size_t> openedGroup;
    // After a reconnection: Objects of these Groups and earlier are dropped.
    std::map<std::string, std::size_t> skipUpTo;
};

// After a failed connection of a live publish: keeps the next connection from
// repeating Groups and waits out the delay. False when a stop request ended
// the wait.
template <typename Stopped>
bool prepareReconnect(LiveResumeState& state, const QString& reason, int attempt, std::chrono::seconds delay,
                      std::atomic<bool>& running, Stopped stopped) {
    // The new connection starts every track at the Group after the last one
    // that the lost connection began.
    state.skipUpTo = state.highestGroup;
    qWarning("%s; attempt %d failed, connecting to the relay again in %lld s.", qUtf8Printable(reason), attempt,
             static_cast<long long>(delay.count()));
    const auto deadline = std::chrono::steady_clock::now() + delay;
    while (std::chrono::steady_clock::now() < deadline) {
        if (stopped() || !running.load(std::memory_order_acquire)) {
            return false;
        }
        QThread::msleep(100);
    }
    return true;
}

// A connection that lasted this long was accepted by the relay: a failing
// attempt ends within about 16 s.
constexpr std::chrono::seconds kEstablishedConnection{30};

QString giveUpReason(const QString& reason) {
    return QStringLiteral("%1; giving up after %2 attempts without a working connection to the relay.")
        .arg(reason)
        .arg(moq2ts::ReconnectPolicy::kMaxFailedAttempts);
}

template <typename Config>
constexpr bool kHasAwaitSubscriberIndefinitely = requires(Config config) { config.await_subscriber_indefinitely; };

template <typename Config>
void setAwaitSubscriberIndefinitely(Config& config, bool enabled) {
    if constexpr (kHasAwaitSubscriberIndefinitely<Config>) {
        config.await_subscriber_indefinitely = enabled;
    }
}

#endif

} // namespace

namespace moq2ts {

QString endpointError(const QString& endpoint) {
    if (endpoint.trimmed().startsWith(QStringLiteral("mock://"), Qt::CaseInsensitive)) {
        return {};
    }
    EndpointParts parts;
    return QString::fromStdString(splitEndpoint(endpoint, parts));
}

MoqxrPublisher::MoqxrPublisher(QObject* parent)
    : QObject(parent) {}

MoqxrPublisher::~MoqxrPublisher() {
    stop();
}

bool MoqxrPublisher::connect(const PublishConfig& cfg) {
    QMutexLocker locker(&m_mutex);
    m_endpoint = cfg.moqEndpoint;
    m_namespace = cfg.namespaceName;

#ifdef MOQ2TS_HAS_MOQXR
    if (useMockTransport(cfg)) {
        return connectMock(cfg);
    }

    m_connected = true;
    emit connectionStateChanged(true, QString("moqxr publisher configured for %1; namespace=%2").arg(m_endpoint, m_namespace));
    return true;
#else
    if (!useMockTransport(cfg)) {
        emit publishError("Mock publisher builds only accept mock:// endpoints. Set MOQ2TS_BUILD_WITH_MOCK_MOQXR=OFF and rebuild to publish to a real relay.");
        return false;
    }
    return connectMock(cfg);
#endif
}

bool MoqxrPublisher::connectMock(const PublishConfig& cfg) {
    if (cfg.moqEndpoint.isEmpty() || cfg.namespaceName.isEmpty()) {
        emit publishError("Invalid MOQ endpoint/namespace configuration.");
        return false;
    }

    m_connected = true;
    emit connectionStateChanged(true, QString("Mock publisher connected to %1; namespace=%2").arg(m_endpoint, m_namespace));
    return true;
}

bool MoqxrPublisher::publishLiveObjects(const PublishConfig& cfg,
                                        const QString& mediaTrackName,
                                        const QStringList& sideTrackNames,
                                        const QByteArray& catalog,
                                        std::function<std::optional<PublishedObject>()> nextObject,
                                        std::atomic<bool>& running) {
#ifdef MOQ2TS_HAS_MOQXR
    {
        QMutexLocker locker(&m_mutex);
        if (!m_connected) {
            emit publishError("Cannot publish: no active moqxr session.");
            return false;
        }
    }

    if (useMockTransport(cfg)) {
        return publishLiveObjectsMock(catalog, std::move(nextObject), running, cfg.fragmentDurationMs);
    }

    try {
        openmoq::publisher::PublisherConfig publisherConfig;
        // Never fall back to another draft: the relay would refuse it at the
        // ALPN, with an error that does not name the cause.
        const std::optional<openmoq::publisher::DraftVersion> draft = toDraftVersion(cfg.draftVersion);
        if (!draft.has_value()) {
            emit publishError(QStringLiteral("Unsupported MOQ draft %1; use %2.")
                                  .arg(cfg.draftVersion)
                                  .arg(supportedDrafts()));
            return false;
        }
        publisherConfig.draft_version = *draft;
        publisherConfig.track_namespace = cfg.namespaceName.toStdString();
        // Await-subscribe mode: only send data after the relay forwards a
        // SUBSCRIBE from a downstream subscriber. The moqxr library no longer
        // pre-announces tracks with PUBLISH messages, so the relay must forward
        // actual SUBSCRIBE messages - matching the moqxr SRT ingest flow.
        publisherConfig.forward = false;
        publisherConfig.publish_catalog = false;
        publisherConfig.paced = false;
        publisherConfig.loop = false;
        publisherConfig.subscriber_timeout = subscriberTimeout(cfg.liveSource);
        setAwaitSubscriberIndefinitely(publisherConfig, cfg.liveSource);

        // What outlives one connection: the source of Objects, the totals, and
        // the highest Group each track handed to moqxr. After a failure the
        // publish connects again and goes on from the next Group of every
        // track, so that Group IDs keep increasing (MOQT 2.3.1).
        auto state = std::make_shared<LiveResumeState>();
        state->catalog = catalog;
        auto lookahead = std::make_shared<ObjectLookahead>(std::move(nextObject));
        const bool mayReconnect = cfg.liveSource && cfg.reconnect;
        const auto isStopped = [this] {
            QMutexLocker locker(&m_mutex);
            return !m_connected;
        };

        int connections = 0;
        for (;;) {
            const int connection = connections++;
            openmoq::publisher::LiveObjectSource source;
            source.tracks.push_back({.track_name = kCatalogTrackName});
            source.tracks.push_back({.track_name = mediaTrackName.toStdString()});
            for (const QString& trackName : sideTrackNames) {
                source.tracks.push_back({.track_name = trackName.toStdString()});
            }

            const int64_t objectsAtStart = state->objects.load(std::memory_order_acquire);
            const auto connectionStart = std::chrono::steady_clock::now();
            // The first Object of a connection is the catalog: the latest one,
            // which a PSI change may have replaced.
            bool catalogSent = false;
            // final_in_subgroup must mark the last object of a group ON ITS OWN
            // TRACK, and next_object() interleaves the media, catalog and timeline
            // tracks (and, for a multi-program source, several media tracks).
            // ObjectLookahead holds back one object per track until the next object
            // of that track shows whether its group ended, so a track that stalls
            // never holds back another track's objects.
            source.next_object = [this, state, lookahead, catalogSent, connection]() mutable -> std::optional<openmoq::publisher::LiveObject> {
                if (!catalogSent) {
                    catalogSent = true;
                    if (m_connectionStartHook) {
                        if (std::optional<QByteArray> newer = m_connectionStartHook(connection)) {
                            state->catalog = *newer;
                        }
                    }
                    const int64_t objects = state->objects.fetch_add(1, std::memory_order_acq_rel) + 1;
                    const int64_t bytes = state->bytes.fetch_add(state->catalog.size(), std::memory_order_acq_rel) +
                                          state->catalog.size();
                    emit framePublished(QStringLiteral("catalog"), bytes, objects);
                    m_lastCatalogGroup = nextCatalogGroup(
                        m_lastCatalogGroup, static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch()));
                    return openmoq::publisher::LiveObject{
                        .track_name = kCatalogTrackName,
                        .group_id = m_lastCatalogGroup,
                        .subgroup_id = 0,
                        .object_id = 0,
                        .media_time_us = 0,
                        .media_duration_us = 0,
                        .payload = toVector(state->catalog),
                        .subgroup_contains_group_largest = true,
                        .final_in_subgroup = true,
                    };
                }

                for (;;) {
                    // None for the end of the source, and for "nothing yet":
                    // moqxr then serves the relay and asks again (see
                    // is_finished below).
                    std::optional<ReadyObject> ready = state->sourceEnd.take(lookahead->next());
                    if (!ready.has_value()) {
                        return std::nullopt;
                    }
                    const PublishedObject& current = ready->object;
                    const std::string track = current.trackName.toStdString();
                    const std::size_t groupId = static_cast<std::size_t>(current.groupId);
                    // After a reconnection, what remains of the Groups that the
                    // lost connection had started is not sent: the publish
                    // continues with the next Group.
                    const auto skip = state->skipUpTo.find(track);
                    if (skip != state->skipUpTo.end() && groupId <= skip->second && !current.endsBroadcast) {
                        continue;
                    }
                    std::size_t& highest = state->highestGroup[track];
                    highest = std::max(highest, groupId);
                    // The pipeline numbers catalog Groups from 0 in each
                    // session; on the wire they follow the connection's first.
                    std::size_t wireGroupId = groupId;
                    if (track == kCatalogTrackName) {
                        // A reconnection sends this one first.
                        state->catalog = current.payload;
                        // The connection's first Object set m_lastCatalogGroup.
                        wireGroupId = ++m_lastCatalogGroup;
                    }
                    const int64_t objects = state->objects.fetch_add(1, std::memory_order_acq_rel) + 1;
                    const int64_t bytes = state->bytes.fetch_add(current.payload.size(), std::memory_order_acq_rel) +
                                          current.payload.size();
                    emit framePublished(current.trackName, bytes, objects);
                    if (isMediaTrack(current.trackName)) {
                        const auto [opened, first] = state->openedGroup.try_emplace(track, wireGroupId);
                        if (first || opened->second != wireGroupId) {
                            opened->second = wireGroupId;
                            emit groupOpened(current.trackName, wireGroupId);
                        }
                    }

                    return openmoq::publisher::LiveObject{
                        .track_name = track,
                        .group_id = wireGroupId,
                        // One subgroup per Group: see subgroup_contains_group_largest.
                        .subgroup_id = 0,
                        .object_id = static_cast<std::size_t>(current.objectId),
                        .media_time_us = current.mediaTimeUs,
                        .media_duration_us = current.mediaDurationUs,
                        .payload = toVector(current.payload),
                        // One subgroup per Group, so it holds the Group's largest
                        // Object. moqxr writes the flag into the subgroup header from
                        // the first Object, and the subgroup FIN then ends the Group.
                        .subgroup_contains_group_largest = true,
                        .final_in_subgroup = ready->finalInGroup,
                        .ends_broadcast = ready->object.endsBroadcast,
                    };
                }
            };

            // No Object from next_object means the end only once the source has
            // ended; until then moqxr keeps reading control messages.
            source.is_finished = [state] { return state->sourceEnd.finished(); };

            // The setup token, opaque here: moqxr sends it as the relay's
            // token type. The file is read at each connection, so that a
            // rotated token takes effect. A token that cannot be used ends the
            // publish, and the error names its source, never the token.
            if (!cfg.authToken.isEmpty() || !cfg.authTokenFile.isEmpty()) {
                const QString source = cfg.authTokenFile.isEmpty() ? QStringLiteral("relay.auth_token")
                                                                   : cfg.authTokenFile;
                QByteArray token = cfg.authToken;
                if (!cfg.authTokenFile.isEmpty()) {
                    QFile file(cfg.authTokenFile);
                    if (!file.open(QIODevice::ReadOnly)) {
                        emit publishError(QStringLiteral("Cannot read the authorization token file %1: %2")
                                              .arg(source, file.errorString()));
                        return false;
                    }
                    token = file.readAll();
                }
                namespace cat4moq = openmoq::publisher::cat4moq;
                try {
                    const auto* bytes = reinterpret_cast<const std::uint8_t*>(token.constData());
                    publisherConfig.authorization.setup_credential = cat4moq::Credential{
                        .cwt = cat4moq::decode_credential_bytes({bytes, static_cast<std::size_t>(token.size())}),
                        .profile = cat4moq::Profile::kMoqxCompat,
                        .token_type = cfg.authTokenType,
                    };
                } catch (const std::exception& error) {
                    emit publishError(QStringLiteral("The authorization token in %1 cannot be used: %2")
                                          .arg(source, QString::fromUtf8(error.what())));
                    return false;
                }
            }
            auto activePublisher = std::make_shared<openmoq::publisher::Publisher>(publisherConfig);
            {
                QMutexLocker locker(&m_mutex);
                m_activePublisher = activePublisher;
            }

            openmoq::publisher::transport::TlsConfig tls;
            tls.insecure_skip_verify = cfg.insecure;
            openmoq::publisher::transport::EndpointConfig endpoint = parseEndpoint(cfg.moqEndpoint);
            endpoint.idle_timeout_ms = static_cast<std::uint32_t>(cfg.quicIdleTimeoutMs);
            const auto status = activePublisher->publish_live_objects(source, endpoint, tls, false);
            // Every connection that carried Objects counts, also one that a
            // PAT change ends without a failure. So does one that stayed up
            // past the time a failing attempt takes: a publisher that waits
            // for its first subscriber carries no Object, and a relay outage
            // must not end it as if it had never connected.
            if (state->objects.load(std::memory_order_acquire) - objectsAtStart > 1 ||
                std::chrono::steady_clock::now() - connectionStart >= kEstablishedConnection) {
                m_reconnectPolicy.worked();
            }
            // A stop request: running turned false, or stop() ended the publish.
            // The CLI stops the publisher before the pipeline on SIGINT/SIGTERM,
            // so running can still be true here after an interrupt.
            bool publisherStopped = false;
            {
                QMutexLocker locker(&m_mutex);
                publisherStopped = !m_connected;
            }
            const bool sourceEnded = state->sourceEnd.finished();
            const bool stillRunning = running.load(std::memory_order_acquire);
            if (!status.ok && stillRunning && !publisherStopped) {
                // The failed connection's count joins the totals before the
                // next one starts from 0, as on the success path below. From
                // moqxr v0.4.21 (keep_session_totals), stats() keeps what the
                // session sent after a failure. Earlier releases return 0 here,
                // since each connection has its own Publisher, so the fold adds
                // nothing and never a stale count. The count moves to
                // m_sentEnded* in the same locked step that drops
                // m_activePublisher, so sentSoFar() never counts it twice or
                // not at all.
                const auto failedStats = activePublisher->stats();
                QMutexLocker locker(&m_mutex);
                m_sentEndedObjects += static_cast<int64_t>(failedStats.objects_published);
                m_sentEndedBytes += static_cast<int64_t>(failedStats.bytes_published);
                if (m_activePublisher == activePublisher) {
                    m_activePublisher.reset();
                }
                locker.unlock();
                if (!mayReconnect || sourceEnded) {
                    emit publishError(QString::fromStdString(status.message));
                    return false;
                }
                using openmoq::publisher::transport::FailureKind;
                const bool permanent = status.failure_kind == FailureKind::kFatal ||
                                       status.failure_kind == FailureKind::kEndpointPermanent;
                const std::optional<std::chrono::seconds> delay = m_reconnectPolicy.nextDelay(permanent);
                if (!delay) {
                    emit publishError(permanent ? QString::fromStdString(status.message)
                                                : giveUpReason(QString::fromStdString(status.message)));
                    return false;
                }
                if (permanent) {
                    // After a working session: monitoring can alarm on this.
                    qCritical("The relay connection failed with a permanent error (%s): %s.",
                              status.failure_kind == FailureKind::kFatal ? "kFatal" : "kEndpointPermanent",
                              status.message.c_str());
                }
                if (!prepareReconnect(*state, QString::fromStdString(status.message), m_reconnectPolicy.failedAttempts(), *delay,
                                      running, isStopped)) {
                    return true;   // stopped while waiting
                }
                continue;
            }
            // The relay reads the end of the stream before the close (see
            // CloseDelay.h). stop() takes the publisher and ends the wait.
            if (holdsBeforeClose(status.ok, sourceEnded, cfg.liveSource, state->sourceEnd.endedBroadcast())) {
                waitWhile(std::chrono::milliseconds(cfg.closeDelayMs), [this, &running] {
                    QMutexLocker locker(&m_mutex);
                    return m_connected && running.load(std::memory_order_acquire);
                });
            }
            // Only one thread disconnects a Publisher. stop() takes m_activePublisher
            // first when it interrupts a publish; the disconnect here is for the
            // stream that ended on its own.
            bool ownsDisconnect = false;
            {
                QMutexLocker locker(&m_mutex);
                if (m_activePublisher == activePublisher) {
                    m_activePublisher.reset();
                    ownsDisconnect = true;
                }
            }
            if (ownsDisconnect) {
                const auto disconnectStatus = activePublisher->disconnect(0);
                if (!disconnectStatus.ok) {
                    emit publishError(QString::fromStdString(disconnectStatus.message));
                    return false;
                }
            }

            const auto stats = activePublisher->stats();
            // This connection's count joins those of the ones before it, so that
            // a reconnection does not start the totals again at 0.
            int64_t sentObjects = 0;
            int64_t sentBytes = 0;
            {
                QMutexLocker locker(&m_mutex);
                m_sentEndedObjects += static_cast<int64_t>(stats.objects_published);
                m_sentEndedBytes += static_cast<int64_t>(stats.bytes_published);
                sentObjects = m_sentEndedObjects;
                sentBytes = m_sentEndedBytes;
            }
            // Earlier moqxr releases copy their session counts into stats() only
            // when the publish succeeds; after a failure they are not what it sent.
            if (status.ok) {
                emit sentTotals(sentObjects, sentBytes);
            }
            const QString unexpectedEnd = unexpectedEndReason(cfg.liveSource, stillRunning, publisherStopped, sourceEnded);
            if (!unexpectedEnd.isEmpty()) {
                qWarning("%s (%llu Objects sent%s%s).", qUtf8Printable(unexpectedEnd),
                         static_cast<unsigned long long>(stats.objects_published),
                         stats.last_error.empty() ? "" : "; last error: ", stats.last_error.c_str());
                // The relay closed the session without an error.
                if (mayReconnect && status.ok) {
                    const std::optional<std::chrono::seconds> delay = m_reconnectPolicy.nextDelay(false);
                    if (!delay) {
                        emit publishError(giveUpReason(unexpectedEnd));
                        return false;
                    }
                    if (!prepareReconnect(*state, unexpectedEnd, m_reconnectPolicy.failedAttempts(), *delay, running,
                                          isStopped)) {
                        return true;   // stopped while waiting
                    }
                    continue;
                }
                return false;
            }
            return status.ok;
        }
    } catch (const std::exception& error) {
        QMutexLocker locker(&m_mutex);
        m_activePublisher.reset();
        emit publishError(QString::fromStdString(error.what()));
        return false;
    }
#else
    Q_UNUSED(cfg);
    Q_UNUSED(mediaTrackName);
    Q_UNUSED(sideTrackNames);
    return publishLiveObjectsMock(catalog, std::move(nextObject), running, cfg.fragmentDurationMs);
#endif
}

bool MoqxrPublisher::publishLiveObjectsMock(const QByteArray& catalog,
                                            std::function<std::optional<PublishedObject>()> nextObject,
                                            std::atomic<bool>& running,
                                            int pacingMs) {
    {
        QMutexLocker locker(&m_mutex);
        if (!m_connected) {
            emit publishError("Cannot publish: mock publisher not connected.");
            return false;
        }
    }

    qDebug() << "MOCK MSFTS catalog bytes=" << catalog.size();
    int64_t publisherObjects = 1;
    int64_t publisherBytes = catalog.size();
    emit framePublished(QStringLiteral("catalog"), publisherBytes, publisherObjects);

    // The same look-ahead as the real path, so the mock logs what it would
    // send. It sends what it pulls.
    ObjectLookahead lookahead(std::move(nextObject));
    std::map<QString, std::uint64_t> openedGroup;
    while (running.load(std::memory_order_acquire)) {
        std::optional<ReadyObject> ready = lookahead.next();
        if (!ready.has_value()) {
            break;
        }
        if (ready->object.idle) {
            continue;
        }
        const PublishedObject* object = &ready->object;
        qDebug() << "MOCK MSFTS publish" << object->trackName << "group=" << object->groupId
                 << "object=" << object->objectId << "bytes=" << object->payload.size()
                 << "final=" << ready->finalInGroup
                 << (object->endsBroadcast ? "ends_broadcast" : "");
        ++publisherObjects;
        publisherBytes += object->payload.size();
        emit framePublished(object->trackName, publisherBytes, publisherObjects);
        if (isMediaTrack(object->trackName)) {
            const auto [opened, first] = openedGroup.try_emplace(object->trackName, object->groupId);
            if (first || opened->second != object->groupId) {
                opened->second = object->groupId;
                emit groupOpened(object->trackName, object->groupId);
            }
        }
        if (pacingMs > 0) {
            QThread::msleep(static_cast<unsigned long>(pacingMs));
        }
    }
    emit sentTotals(publisherObjects, publisherBytes);
    return true;
}


bool MoqxrPublisher::sentSoFar(int64_t& objects, int64_t& bytes) const {
#ifdef MOQ2TS_HAS_MOQXR
    std::shared_ptr<openmoq::publisher::Publisher> publisher;
    int64_t endedObjects = 0;
    int64_t endedBytes = 0;
    {
        QMutexLocker locker(&m_mutex);
        publisher = m_activePublisher;
        endedObjects = m_sentEndedObjects;
        endedBytes = m_sentEndedBytes;
    }
    objects = endedObjects;
    bytes = endedBytes;
    if (publisher) {
        const auto stats = publisher->stats();
        objects += static_cast<int64_t>(stats.objects_published);
        bytes += static_cast<int64_t>(stats.bytes_published);
    }
    return true;
#else
    Q_UNUSED(objects);
    Q_UNUSED(bytes);
    return false;
#endif
}

bool MoqxrPublisher::namespaceAccepted() const {
#ifdef MOQ2TS_HAS_MOQXR
    std::shared_ptr<openmoq::publisher::Publisher> publisher;
    {
        QMutexLocker locker(&m_mutex);
        publisher = m_activePublisher;
    }
    return publisher && publisher->stats().namespace_accepted;
#else
    return false;
#endif
}

void MoqxrPublisher::stop() {
#ifdef MOQ2TS_HAS_MOQXR
    std::shared_ptr<openmoq::publisher::Publisher> publisherToStop;
#endif
    {
        QMutexLocker locker(&m_mutex);
        if (!m_connected) {
            return;
        }
        m_connected = false;
#ifdef MOQ2TS_HAS_MOQXR
        // stop() takes the publisher: the pipeline thread, which sees it gone,
        // then does not disconnect it a second time while this one still does.
        publisherToStop = std::move(m_activePublisher);
        m_activePublisher.reset();
#endif
    }
#ifdef MOQ2TS_HAS_MOQXR
    if (publisherToStop) {
        const auto disconnectStatus = publisherToStop->disconnect(0);
        if (!disconnectStatus.ok) {
            emit publishError(QString::fromStdString(disconnectStatus.message));
        }
    }
#endif
    emit connectionStateChanged(false, "Publisher stopped");
}

bool MoqxrPublisher::connected() const {
    QMutexLocker locker(&m_mutex);
    return m_connected;
}

bool MoqxrPublisher::supportsDraft(int draft) {
    return draft == 14 || draft == 16 || draft == 17 || draft == 18 || draft == 21 || draft == 22;
}

QString MoqxrPublisher::supportedDrafts() {
    return QStringLiteral("14, 16, 17, 18, 21 or 22");
}

bool MoqxrPublisher::awaitsSubscriberIndefinitely() {
#ifdef MOQ2TS_HAS_MOQXR
    return kHasAwaitSubscriberIndefinitely<openmoq::publisher::PublisherConfig>;
#else
    return false;
#endif
}

std::chrono::seconds MoqxrPublisher::subscriberTimeout(bool liveSource) {
    if (!liveSource) {
        return std::chrono::seconds(120);
    }
    return awaitsSubscriberIndefinitely() ? std::chrono::seconds(30) : std::chrono::hours(24 * 365 * 10);
}

std::uint64_t MoqxrPublisher::nextCatalogGroup(std::uint64_t lastGroup, std::uint64_t nowMs) {
    return lastGroup == 0 ? nowMs : lastGroup + 1;
}

QString MoqxrPublisher::unexpectedEndReason(bool liveSource, bool running, bool publisherStopped, bool sourceEnded) {
    if (!liveSource || !running || publisherStopped || sourceEnded) {
        return {};
    }
    // moqxr gives no reason with a success: with no subscriber timeout left
    // for a live source, its loop ends on its own when the relay ends the
    // control stream, but other causes cannot be ruled out from here.
    return QStringLiteral("The MOQT session ended while the live source was still running, without an error from "
                          "moqxr (the relay may have closed the session); the publish stops");
}

} // namespace moq2ts
