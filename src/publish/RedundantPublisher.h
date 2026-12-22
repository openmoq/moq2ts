#pragma once

#include <QObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "MoqxrPublisher.h"
#include "PathQueue.h"
#include "PathState.h"

namespace moq2ts {

// Publishes the same Objects to several relays (PublishConfig::moqEndpoints),
// each over its own MoqxrPublisher: a path. The thread that calls
// publishLiveObjects pulls the pipeline's Objects and pushes each one to the
// PathQueue of every path, and each path publishes from its queue on its own
// thread, so a slow or lost relay never holds up the source or the other
// relays. Media and timeline Group and Object IDs come from the pipeline, so
// they are the same on every path; each path numbers its catalog Groups.
//
// A path that fails only logs: the publish fails once every path has failed.
// One relay needs none of this, and the CLI then uses a MoqxrPublisher alone
// (see needed()).
//
// A reloadable publisher (the CLI's --endpoints-file) takes one relay or more,
// and applyEndpoints() adds and removes relays at run time without touching
// the other paths. A path is known by an id that is never reused, and that
// labels its log lines ("path=N").
class RedundantPublisher final : public QObject, public IMoqOutput {
    Q_OBJECT
public:
    // Makes the output of path id. Tests replace the MoqxrPublishers with it.
    using PathFactory = std::function<std::unique_ptr<IMoqOutput>(int id)>;

    // How long a path that waits for an Object waits before it checks for a
    // stop request.
    static constexpr std::chrono::milliseconds kPopWait{100};
    // Once the source has ended, a path that has started to publish and then
    // takes no Object for this long (its relay is down, or it waits to connect
    // again) is stopped, so that it cannot hold up the end of the publish.
    static constexpr std::chrono::seconds kDrainTimeout{5};
    // Once the source has ended, a path that has taken no Object yet (it waits
    // for its first subscriber, or is still connecting), or that has taken the
    // end of its queue and has not finished its session (the final catalog or
    // the FIN is not acknowledged), is given this long before it is stopped.
    // One that has taken the end gets PublishConfig::closeDelayMs on top,
    // since its publisher holds the session that long before it closes it.
    static constexpr std::chrono::seconds kIdleTimeout{30};

    explicit RedundantPublisher(QObject* parent = nullptr);
    RedundantPublisher(PathFactory factory, std::int64_t queueBytes, QObject* parent = nullptr);
    ~RedundantPublisher() override;

    // True when cfg names several relays. With one, the MoqxrPublisher works
    // alone, as before.
    static bool needed(const PublishConfig& cfg) { return cfg.moqEndpoints.size() > 1; }

    // Before connect(): one relay is enough, applyEndpoints() may change the
    // relays, and the producer runs on while no path is left, so that a later
    // applyEndpoints() can add one.
    void setReloadable(bool reloadable) { m_reloadable = reloadable; }

    // Makes one path per relay of cfg.moqEndpoints, on the first call.
    bool connect(const PublishConfig& cfg) override;
    // Makes the relays those of endpoints. A path whose relay is not listed
    // ends at once, without finishing its open Group. A listed relay without a
    // path gets a new one, which starts at the next Group of each track; if
    // the path just removed for that relay has not ended yet, the new path
    // waits for it, so that one relay never has two sessions for the
    // namespace. The other paths are untouched. An empty list changes nothing.
    // Returns a line for the log. Reloadable publishers only; not from a
    // path's thread.
    QString applyEndpoints(const QStringList& endpoints);
    bool publishLiveObjects(const PublishConfig& cfg,
                            const QString& mediaTrackName,
                            const QStringList& sideTrackNames,
                            const QByteArray& catalog,
                            std::function<std::optional<PublishedObject>()> nextObject,
                            std::atomic<bool>& running) override;
    void stop() override;
    bool connected() const override;

    // Replaces the two timeouts above, for a source that ends before its
    // relays are ready, or for tests.
    void setTimeouts(std::chrono::milliseconds drain, std::chrono::milliseconds idle) {
        m_drainTimeout = drain;
        m_idleTimeout = idle;
    }

    // The paths that publish now.
    int pathCount() const;
    // Their ids, in the order they were made; with removed set, the paths
    // already removed too, for the lines printed at exit.
    std::vector<int> pathIds(bool removed = false) const;
    // Whether the relay of path id has accepted the namespace; false for a
    // path whose output is not a MoqxrPublisher, or that is gone.
    bool pathNamespaceAccepted(int path) const;
    // Reads whether path id is up (its relay has accepted the namespace in
    // the current session) and returns the new state when it changed; nothing
    // for a path that is gone. Also samples the path's MoqxrPublisher, which
    // counts its reconnections, so that the lines below have them with the
    // metrics endpoint off. Called from the CLI's poll timer, on the thread
    // that prints the lines below.
    std::optional<bool> observePathState(int path);
    // "path=N sent_objects=… sent_bytes=… dropped_objects=… dropped_bytes=…
    // queued_bytes=… state=up|down reconnects=…" for the periodic line, with
    // what moqxr has sent so far and the state observePathState() last saw.
    QString pathStatsFields(int path);
    // The fields of the aggregate [stats] and [final] lines, summed over the
    // paths, removed ones included: "sent_objects=… sent_bytes=…" and "pulled_objects=… pulled_bytes=…
    // sent_objects=… sent_bytes=…", in the format of a single relay. "unknown"
    // while no path has a sent count.
    QString statsFields();
    QString finalFields() const;
    // "path=N pulled_objects=… pulled_bytes=… sent_objects=… sent_bytes=…
    // dropped_objects=… dropped_bytes=… state=up|down reconnects=…" for the
    // line printed at exit.
    QString pathFinalFields(int path) const;

    // The /metrics figures of path id: its MoqxrPublisher's (see
    // MoqxrPublisher::fillPathMetrics), what it pulled, and its queue.
    void fillPathMetrics(int path, PathMetrics& out) const;
    // The MoqxrPublisher of path id, null for a test path or a path that is
    // gone. The first paths exist once connect() has run; pathAdded() tells
    // of the later ones. A removed path frees it: only connect to its signals.
    MoqxrPublisher* pathPublisher(int path) const;
    // MoqxrPublisher::sample() of every path that publishes, from any thread.
    void samplePaths() const;

signals:
    // A path's state carries its "path=N" label.
    void connectionStateChanged(bool connected, const QString& message);
    // Only when no path can publish: a path's own errors are logged.
    void publishError(const QString& error);
    // As MoqxrPublisher::groupOpened, once for all the paths: when the first
    // path opens the Group. Emitted from a path's thread.
    void groupOpened(const QString& track, qulonglong groupId);
    // A path added by applyEndpoints(), before it publishes; publisher is null
    // for a test path. Emitted with the paths locked: a slot must not call
    // this publisher back.
    void pathAdded(int id, MoqxrPublisher* publisher);

private:
    std::mutex m_groupMutex;
    std::map<QString, qulonglong> m_openedGroup;
    struct Path {
        explicit Path(std::int64_t queueBytes)
            : queue(queueBytes) {}
        int id = 0;
        QString endpoint;
        // Shared, so that a stop outside m_pathsMutex keeps it alive; released
        // once a removed path has ended (its totals stay).
        std::shared_ptr<IMoqOutput> output;
        // output, when it is a MoqxrPublisher.
        MoqxrPublisher* moqxr = nullptr;
        PathQueue queue;
        // What the path pulled and what moqxr sent, from its signals.
        PublishTotals totals;
        // Up or down, from observePathState(). The reconnections in the
        // lines are moqxr->reconnects(), as in /metrics; state's own count
        // only stands in for a path whose output is not a MoqxrPublisher.
        PathState state;
        // moqxr->reconnects() when a removed path was freed, for its [final] line.
        std::optional<std::uint64_t> finalReconnects;
        // The path's publish of the current call has ended, and how.
        std::atomic<bool> done{false};
        std::atomic<bool> ok{false};
        // Runs the path's publish of the current call.
        std::thread thread;
        // A removed path's stop, which may wait for its relay: it runs here so
        // that applyEndpoints() returns at once. stopped is its last step.
        std::thread stopper;
        std::atomic<bool> stopped{false};
    };
    using PathPtr = std::shared_ptr<Path>;

    // The publish under way, for a path that joins it. Under m_pathsMutex.
    struct Session {
        bool active = false;
        PublishConfig cfg;
        QString mediaTrackName;
        QStringList sideTrackNames;
        // The latest catalog: the call's, or a later one the producer pushed.
        QByteArray catalog;
        std::atomic<bool>* running = nullptr;
        // The Group of the last media Object pushed on each track.
        std::map<QString, std::uint64_t> lastGroup;
    };

    PathPtr makePath(int id, const QString& endpoint);
    // cfg for a path: its relay only.
    static PublishConfig pathConfig(const PublishConfig& cfg, const QString& endpoint);
    // The rest take m_pathsMutex held. addPathLocked makes a path for
    // endpoint, started at once when a publish is under way.
    void addPathLocked(const QString& endpoint);
    // Opens the path's session if need be and starts its thread.
    void startPathLocked(const PathPtr& path);
    // Moves the removed paths that have ended to m_retired, and starts the
    // paths that waited for them.
    void reapLocked();
    // A path made, removed, or ended, by id; null when unknown.
    const Path* findLocked(int id) const;
    // Waits until every path of paths has ended, stopping one that holds up
    // the end.
    void waitForPaths(const std::vector<PathPtr>& paths);

    PathFactory m_factory;
    std::int64_t m_queueBytes = kPathQueueBytes;
    std::chrono::milliseconds m_drainTimeout{kDrainTimeout};
    std::chrono::milliseconds m_idleTimeout{kIdleTimeout};
    // PublishConfig::closeDelayMs of the current publish.
    std::chrono::milliseconds m_closeDelay{0};
    // The endpoints the paths were made for.
    QStringList m_endpoints;
    bool m_reloadable = false;
    // Guards everything below. The producer holds it while it pushes an
    // Object to every path (pushes never wait).
    mutable std::mutex m_pathsMutex;
    // The paths that publish. Made by the first connect(); a later connect()
    // of a publisher that is not reloadable must name the same endpoints.
    std::vector<PathPtr> m_paths;
    // Removed paths whose publish has not ended yet, then those that have.
    std::vector<PathPtr> m_retiring;
    std::vector<PathPtr> m_retired;
    // The relays of the last applyEndpoints(), and those of them that wait
    // for their old path to end.
    QStringList m_wanted;
    QStringList m_deferred;
    int m_nextId = 0;
    Session m_session;
    std::atomic<bool> m_connected{false};
};

} // namespace moq2ts
