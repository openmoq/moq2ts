#pragma once

#include <QByteArray>
#include <QMutex>
#include <QObject>
#include <QStringList>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../app/MetricsSnapshot.h"
#include "../app/PublishConfig.h"
#include "ReconnectPolicy.h"

#ifdef MOQ2TS_HAS_MOQXR
namespace openmoq::publisher {
class Publisher;
}
#endif

namespace moq2ts {

// Why a relay URL cannot be published to, or empty when it can, by the rules
// of the publish itself. mock:// (the test transport) is always usable.
QString endpointError(const QString& endpoint);

// The Track Name of the catalog track: MSF -01 Section 5 makes it "catalog".
inline constexpr char kCatalogTrackName[] = "catalog";

struct PublishedObject {
    QString trackName;
    QByteArray payload;
    std::uint64_t groupId = 0;
    std::uint64_t objectId = 0;
    std::uint64_t mediaTimeUs = 0;
    std::uint64_t mediaDurationUs = 0;
    // True when this object contains a random-access point and therefore opens a
    // new group. Carried explicitly rather than derived from objectId == 0: the
    // very first object of a stream has objectId 0 without any RAP
    // (M2tsPacketizer.cpp:465 only bumps the group once sawFirstRap), so deriving
    // it would mislabel exactly one object per run.
    bool startsGroup = false;
    // True when no later object shares this group (a timeline or catalog
    // object), so the publisher closes the group without looking ahead.
    bool finalInGroup = false;
    // A marker, never sent: the track named trackName has no more Objects, so
    // its last Object closes its Group (see ObjectLookahead).
    bool endsTrack = false;
    // The track this Object describes, which must go out first: a timeline
    // Object records a media Object (MSF -01 Section 7: data about previously
    // published Groups). Empty when it depends on none.
    QString afterTrack;
    // The closing catalog of MSF -01 Section 11.3, the source's last object:
    // moqxr ends every other track (PUBLISH_DONE) before sending it.
    bool endsBroadcast = false;
    // A marker, never sent: the source has no Object yet. A live source
    // returns it instead of blocking while its input is quiet, so that the
    // publisher keeps serving the relay. None at all means the source ended.
    bool idle = false;
};

// The totals of a publish, for the CLI's [final] line: what the publisher
// pulled from the pipeline and handed to moqxr (framePublished), and what
// moqxr wrote (sentTotals). They differ while nobody subscribes, as moqxr
// drops what it pulls. The sent counts are unknown when moqxr gave none, as
// after a failed publish. Thread-safe.
class PublishTotals {
public:
    // objects and bytes count from the start of the current publish.
    void recordPulled(std::int64_t objects, std::int64_t bytes) {
        m_pulledObjects.store(m_pulledObjectsBefore + objects, std::memory_order_relaxed);
        m_pulledBytes.store(m_pulledBytesBefore + bytes, std::memory_order_relaxed);
    }
    // Before a new publish of the same output (a restarted path), whose
    // counts start again from 0: the pulls of the earlier ones stay. Not
    // while a publish records its pulls.
    void startPublish() {
        m_pulledObjectsBefore = m_pulledObjects.load(std::memory_order_relaxed);
        m_pulledBytesBefore = m_pulledBytes.load(std::memory_order_relaxed);
    }
    void recordSent(std::int64_t objects, std::int64_t bytes) {
        m_sentObjects.store(objects, std::memory_order_relaxed);
        m_sentBytes.store(bytes, std::memory_order_relaxed);
    }
    // A reading of what moqxr has sent so far, while the publish runs. The
    // counts only grow, so a reading that is lower than an earlier one (the
    // publisher of a session just ended, not yet added to the totals) is
    // ignored.
    void observeSent(std::int64_t objects, std::int64_t bytes) {
        raise(m_observedObjects, objects);
        raise(m_observedBytes, bytes);
    }
    std::int64_t pulledObjects() const { return m_pulledObjects.load(std::memory_order_relaxed); }
    std::int64_t pulledBytes() const { return m_pulledBytes.load(std::memory_order_relaxed); }
    // The latest reading of the sent counts, -1 before the first.
    std::int64_t observedObjects() const { return m_observedObjects.load(std::memory_order_relaxed); }
    std::int64_t observedBytes() const { return m_observedBytes.load(std::memory_order_relaxed); }
    // The sent counts that finalFields() prints: the final ones, or the latest
    // reading when moqxr gave none, -1 when there is neither.
    std::int64_t finalSentObjects() const {
        const std::int64_t value = m_sentObjects.load(std::memory_order_relaxed);
        return value >= 0 ? value : observedObjects();
    }
    std::int64_t finalSentBytes() const {
        const std::int64_t value = m_sentBytes.load(std::memory_order_relaxed);
        return value >= 0 ? value : observedBytes();
    }
    // "sent_objects=N sent_bytes=B" for the periodic line: the latest reading,
    // "unknown" before the first one.
    QString sentFields() const {
        return QStringLiteral("sent_objects=%1 sent_bytes=%2")
            .arg(countText(m_observedObjects.load(std::memory_order_relaxed)),
                 countText(m_observedBytes.load(std::memory_order_relaxed)));
    }
    // "pulled_objects=N pulled_bytes=B sent_objects=N sent_bytes=B", with
    // "unknown" for a sent count moqxr did not give. After a publish that ended
    // without one, the last reading taken while it ran stands in.
    QString finalFields() const {
        const auto sent = [](const std::atomic<std::int64_t>& final, const std::atomic<std::int64_t>& observed) {
            const std::int64_t value = final.load(std::memory_order_relaxed);
            return countText(value >= 0 ? value : observed.load(std::memory_order_relaxed));
        };
        return QStringLiteral("pulled_objects=%1 pulled_bytes=%2 sent_objects=%3 sent_bytes=%4")
            .arg(m_pulledObjects.load(std::memory_order_relaxed))
            .arg(m_pulledBytes.load(std::memory_order_relaxed))
            .arg(sent(m_sentObjects, m_observedObjects), sent(m_sentBytes, m_observedBytes));
    }

private:
    std::atomic<std::int64_t> m_pulledObjects{0};
    std::atomic<std::int64_t> m_pulledBytes{0};
    std::int64_t m_pulledObjectsBefore = 0;
    std::int64_t m_pulledBytesBefore = 0;
    std::atomic<std::int64_t> m_sentObjects{-1};
    std::atomic<std::int64_t> m_sentBytes{-1};
    std::atomic<std::int64_t> m_observedObjects{-1};
    std::atomic<std::int64_t> m_observedBytes{-1};

    static QString countText(std::int64_t value) {
        return value < 0 ? QStringLiteral("unknown") : QString::number(value);
    }
    static void raise(std::atomic<std::int64_t>& target, std::int64_t value) {
        std::int64_t current = target.load(std::memory_order_relaxed);
        while (value > current && !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
        }
    }
};

class IMoqOutput {
public:
    virtual ~IMoqOutput() = default;
    virtual bool connect(const PublishConfig& cfg) = 0;
    virtual bool publishLiveObjects(const PublishConfig& cfg,
                                    const QString& mediaTrackName,
                                    const QStringList& sideTrackNames,
                                    const QByteArray& catalog,
                                    std::function<std::optional<PublishedObject>()> nextObject,
                                    std::atomic<bool>& running) = 0;
    virtual void stop() = 0;
    virtual bool connected() const = 0;
    // Before a publish that starts a failed output again: its earlier failed
    // connection attempts no longer count.
    virtual void restart() {}
};

class MoqxrPublisher final : public QObject, public IMoqOutput {
    Q_OBJECT
public:
    explicit MoqxrPublisher(QObject* parent = nullptr);
    ~MoqxrPublisher() override;

    bool connect(const PublishConfig& cfg) override;
    bool publishLiveObjects(const PublishConfig& cfg,
                            const QString& mediaTrackName,
                            const QStringList& sideTrackNames,
                            const QByteArray& catalog,
                            std::function<std::optional<PublishedObject>()> nextObject,
                            std::atomic<bool>& running) override;
    void stop() override;
    // Resets the reconnection policy: the next publish gets the attempts of a
    // new one. Not while a publish runs.
    void restart() override;
    // What moqxr has sent so far over all the connections of this run, read
    // while the publish runs. False before any connection exists. Thread-safe.
    bool sentSoFar(int64_t& objects, int64_t& bytes) const;
    // Whether the relay has accepted the namespace in the current session
    // (moqxr's namespace_accepted). False before the answer, after a rejection,
    // while no session exists, and in a build without moqxr. Thread-safe.
    bool namespaceAccepted() const;
    bool connected() const override;

    // The figures of /metrics for this publisher's relay: sent counts,
    // namespace state, reconnects and failures, the session state, and what
    // the moqxr built against reports beyond that (per-track counts, QUIC
    // path, subscriptions, relay refusals), summed over every connection of
    // the run. Leaves index, pulled counts and the queue fields alone.
    // Thread-safe.
    void fillPathMetrics(PathMetrics& out) const;
    // Reads the current connection once for what /metrics cannot read after
    // the connection has ended: its QUIC packet counts, and whether the relay
    // accepted the namespace after a reconnection. The CLI calls it every
    // 200 ms while the endpoint is on, and each fillPathMetrics() reads too,
    // so a connection loses at most its last 200 ms of packets. Thread-safe.
    void sample() const;
    // The sessions the relay accepted after a session it had accepted was
    // lost (moq_publisher_reconnects_total), as of the last sample() or
    // fillPathMetrics(). A new publish after a PAT change is not one.
    std::uint64_t reconnects() const { return m_reconnects.load(std::memory_order_relaxed); }

    // The version of the moqxr SDK built against, empty without one.
    static std::string sdkVersion();
    // Which /metrics figures the moqxr SDK built against can report.
    static bool sdkReportsTrackStats();
    static bool sdkReportsPathQuality();

    // Called at the start of each connection of a live publish to a relay,
    // with its index from 0 in that publish, before the catalog goes out. A
    // RedundantPublisher drops there what the path can no longer send in
    // order. A catalog it returns is newer than the one the connection would
    // send first, and replaces it. Set it before the publish starts.
    using ConnectionStartHook = std::function<std::optional<QByteArray>(int connection)>;
    void setConnectionStartHook(ConnectionStartHook hook) { m_connectionStartHook = std::move(hook); }
    // Put at the start of the reconnection warnings, such as "path=1: " for
    // one relay of several. Set it before the publish starts.
    void setLogLabel(const QString& label) { m_logLabel = label; }

    // The MOQT drafts that --draft accepts with the pinned moqxr SDK.
    // A relay accepts only the drafts in its config, so an
    // unsupported value is refused rather than replaced by another draft.
    static bool supportsDraft(int draft);
    static QString supportedDrafts();

    // True when the moqxr built against has
    // PublisherConfig::await_subscriber_indefinitely, which a live source
    // sets: the wait for a subscriber then has no deadline.
    static bool awaitsSubscriberIndefinitely();
    // PublisherConfig::subscriber_timeout. A live source waits for as long as
    // it runs: subscribers come and go, and the time without one has no
    // bound. With await_subscriber_indefinitely, the timeout only bounds
    // request-stream reads and keeps the moqxr default, 30 s. Without it
    // (moqxr v0.4.8 and v0.4.10), moqxr ends the publish with success once
    // the timeout passes without a subscriber, and has no "no timeout" value
    // (0 ends the wait at once), so it is 10 years, which still fits a
    // steady_clock deadline. A file keeps a bounded wait.
    static std::chrono::seconds subscriberTimeout(bool liveSource);
    // Why a publish that moqxr ended without an error ended too soon, or empty
    // when it ended as moq2ts asked: running turned false, publisherStopped
    // (stop() ended it, as the CLI does first on SIGINT/SIGTERM, while running
    // is still true), or sourceEnded (the source had no more Objects). Only a
    // live source ends too soon: a file publish ends after its bounded wait,
    // as before.
    static QString unexpectedEndReason(bool liveSource, bool running, bool publisherStopped, bool sourceEnded);
    // The Group of the catalog Object that starts a connection, after
    // lastGroup (0 before the first): one more, across connections and
    // sessions too. MSF -01 Section
    // 6.1: a restarted publisher starts above every Group it published. The
    // first one of a process is the wallclock in ms, so that it also starts
    // above the Groups of an earlier process, which a relay may still cache.
    static std::uint64_t nextCatalogGroup(std::uint64_t lastGroup, std::uint64_t nowMs);

signals:
    void connectionStateChanged(bool connected, const QString& message);
    // Each Object handed to moqxr, with the running totals: what was
    // pulled, which moqxr may drop while nobody subscribes. The totals add
    // up across connections and across publishes (a PAT change starts a new
    // one), so they never go down.
    void framePublished(const QString& track, int64_t bytes, int64_t objects);
    // The first Object of a new Group of a media track was handed to moqxr,
    // with the Group ID it has on the wire. Not for the catalog or timelines.
    void groupOpened(const QString& track, qulonglong groupId);
    // A publish starts with these tracks (the media track and its side
    // tracks), which take the place of those of the publish before it: a
    // PAT change ends a publish and starts one with new tracks.
    void tracksStarted(const QStringList& tracks);
    // What moqxr wrote, from its statistics, once a publish ends without an
    // error. Not emitted after a failed publish: moqxr then keeps no count.
    void sentTotals(int64_t objects, int64_t bytes);
    void publishError(const QString& error);

private:
    bool connectMock(const PublishConfig& cfg);
    bool publishLiveObjectsMock(const QByteArray& catalog,
                                std::function<std::optional<PublishedObject>()> nextObject,
                                std::atomic<bool>& running,
                                int pacingMs);

    bool m_connected = false;
    QString m_namespace;
    QString m_endpoint;
    mutable QMutex m_mutex;
    // The last catalog Group sent, across connections and sessions. Only the
    // publish thread touches it, one publish at a time.
    std::uint64_t m_lastCatalogGroup = 0;
    // Outlives one publish, so that a new session after a PAT change keeps
    // the retry rule of a process whose connection has worked. Only the
    // publish thread touches it, one publish at a time.
    ReconnectPolicy m_reconnectPolicy;
    QString m_logLabel;
    // Empty unless a RedundantPublisher owns this publisher.
    ConnectionStartHook m_connectionStartHook;
    // What the connections that ended sent, summed. Guarded by m_mutex.
    int64_t m_sentEndedObjects = 0;
    int64_t m_sentEndedBytes = 0;
    // What the publishes that ended pulled, summed, which the next publish
    // goes on from (framePublished). Only the publish thread touches them,
    // one publish at a time.
    int64_t m_pulledEndedObjects = 0;
    int64_t m_pulledEndedBytes = 0;

    // For /metrics. Written by the publish thread, except m_reconnects:
    // sample() counts a reconnection once the relay accepts its namespace.
    mutable std::atomic<std::uint64_t> m_reconnects{0};
    std::array<std::atomic<std::uint64_t>, kSessionFailureKinds.size()> m_failures{};
    std::atomic<bool> m_reconnecting{false};
    std::atomic<bool> m_mockPublishing{false};
    void countFailure(std::size_t kind) { m_failures[kind].fetch_add(1, std::memory_order_relaxed); }
    // A reconnection starts: the next connection the relay accepts counts.
    void markReconnectPending();
    // What the moqxr Publishers of the connections that ended reported per
    // track and of the relay's answers, summed. Guarded by m_mutex.
    std::map<std::string, TrackSentMetrics> m_tracksEnded;
    std::map<std::pair<std::string, std::string>, std::uint64_t> m_rejectionsEnded;
    std::uint64_t m_goawayEnded = 0;
    // The QUIC packet counts, which restart with each connection. Guarded
    // by m_mutex; advanced by each sample(). m_quicObserved: a connection has
    // reported them, so the totals are exported between connections too.
    mutable ResettableCounter m_quicSent;
    mutable ResettableCounter m_quicLost;
    mutable bool m_quicObserved = false;
    // Which connection is which, for m_reconnects. Guarded by m_mutex.
    // m_connectionSerial numbers m_activePublisher, from 1;
    // m_acceptedConnection is the last one seen with its namespace accepted
    // (0: none yet); m_reconnectPending says that a reconnection started
    // after it and no connection since has been seen accepted.
    std::uint64_t m_connectionSerial = 0;
    mutable std::uint64_t m_acceptedConnection = 0;
    mutable bool m_reconnectPending = false;
    // Adds the final statistics of a connection's moqxr Publisher to the
    // above. Called with m_mutex held.
    template <typename Stats>
    void foldEndedSdkStats(const Stats& stats);
#ifdef MOQ2TS_HAS_MOQXR
    std::shared_ptr<openmoq::publisher::Publisher> m_activePublisher;
    // Records one reading (live) of publisher, if it is still the current
    // connection: the QUIC packet counts and an accepted reconnection. Takes
    // m_mutex.
    template <typename Stats>
    void observeConnection(const std::shared_ptr<openmoq::publisher::Publisher>& publisher, const Stats& live) const;
    // The part of fillPathMetrics() that moqxr reports: a template on its
    // PublisherStats, so that the if constexpr branches for the figures an
    // older SDK lacks are discarded, not compiled. Returns whether a moqxr
    // Publisher holds a session.
    template <typename Stats>
    bool fillSdkPathMetrics(PathMetrics& out, bool running) const;
#endif
};

} // namespace moq2ts
