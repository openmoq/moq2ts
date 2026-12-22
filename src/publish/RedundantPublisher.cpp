#include "RedundantPublisher.h"
#include "EndpointLog.h"

#include <QDebug>
#include <QThread>

#include <algorithm>
#include <thread>

namespace moq2ts {

RedundantPublisher::RedundantPublisher(QObject* parent)
    : RedundantPublisher([](int) { return std::make_unique<MoqxrPublisher>(); }, kPathQueueBytes, parent) {}

RedundantPublisher::RedundantPublisher(PathFactory factory, std::int64_t queueBytes, QObject* parent)
    : QObject(parent),
      m_factory(std::move(factory)),
      m_queueBytes(queueBytes) {}

RedundantPublisher::~RedundantPublisher() {
    stop();
    // A removed path's stop may still run.
    std::vector<std::thread> stoppers;
    {
        std::lock_guard lock(m_pathsMutex);
        for (const PathPtr& path : m_retiring) {
            if (path->stopper.joinable()) {
                stoppers.push_back(std::move(path->stopper));
            }
        }
    }
    for (std::thread& stopper : stoppers) {
        stopper.join();
    }
}

RedundantPublisher::PathPtr RedundantPublisher::makePath(int id, const QString& endpoint) {
    auto path = std::make_shared<Path>(m_queueBytes);
    path->id = id;
    path->endpoint = endpoint;
    path->output = std::shared_ptr<IMoqOutput>(m_factory(id));
    path->moqxr = dynamic_cast<MoqxrPublisher*>(path->output.get());
    if (path->moqxr != nullptr) {
        Path* raw = path.get();
        // Emitted from the path's thread, hence direct.
        QObject::connect(path->moqxr, &MoqxrPublisher::framePublished, this,
                         [raw](const QString&, int64_t bytes, int64_t objects) {
                             raw->totals.recordPulled(objects, bytes);
                         },
                         Qt::DirectConnection);
        QObject::connect(path->moqxr, &MoqxrPublisher::groupOpened, this,
                         [this](const QString& track, qulonglong group) {
                             std::lock_guard lock(m_groupMutex);
                             const auto [opened, first] = m_openedGroup.try_emplace(track, group);
                             if (first || group > opened->second) {
                                 opened->second = group;
                                 emit groupOpened(track, group);
                             }
                         },
                         Qt::DirectConnection);
        QObject::connect(path->moqxr, &MoqxrPublisher::sentTotals, this,
                         [raw](int64_t objects, int64_t bytes) { raw->totals.recordSent(objects, bytes); },
                         Qt::DirectConnection);
        // One path that fails does not fail the publish: its error is logged.
        QObject::connect(path->moqxr, &MoqxrPublisher::publishError, this,
                         [id](const QString& message) {
                             qWarning("path=%d: %s", id, qUtf8Printable(message));
                         },
                         Qt::DirectConnection);
        QObject::connect(path->moqxr, &MoqxrPublisher::connectionStateChanged, this,
                         [this, id](bool connected, const QString& message) {
                             emit connectionStateChanged(connected, QStringLiteral("path=%1: %2").arg(id).arg(message));
                         },
                         Qt::DirectConnection);
        // A new connection after a lost one goes on at the next Group, from
        // what the queue receives then: what queued up meanwhile is stale.
        path->moqxr->setLogLabel(QStringLiteral("path=%1: ").arg(id));
        path->moqxr->setConnectionStartHook([raw](int connection) -> std::optional<QByteArray> {
            if (connection == 0) {
                return std::nullopt;
            }
            return raw->queue.flushForResume();
        });
    }
    return path;
}

PublishConfig RedundantPublisher::pathConfig(const PublishConfig& cfg, const QString& endpoint) {
    PublishConfig path = cfg;
    path.moqEndpoint = endpoint;
    path.moqEndpoints.clear();
    return path;
}

bool RedundantPublisher::connect(const PublishConfig& cfg) {
    std::vector<PathPtr> paths;
    std::vector<std::shared_ptr<IMoqOutput>> outputs;
    {
        std::lock_guard lock(m_pathsMutex);
        if (m_paths.empty() && m_retiring.empty() && m_retired.empty()) {
            for (const QString& endpoint : cfg.moqEndpoints) {
                m_paths.push_back(makePath(m_nextId++, endpoint));
            }
            m_endpoints = cfg.moqEndpoints;
            m_wanted = cfg.moqEndpoints;
        } else if (!m_reloadable && cfg.moqEndpoints != m_endpoints) {
            // The paths and their queues belong to the first call's relays.
            emit publishError(QStringLiteral("The relays of a publisher cannot change: it was made for %1.")
                                  .arg(m_endpoints.join(QStringLiteral(", "))));
            return false;
        }
        paths = m_paths;
        for (const PathPtr& path : paths) {
            outputs.push_back(path->output);
        }
    }
    // A reloadable publisher may have no path for a moment (every relay
    // waits for its old session to end); reapLocked() adds them.
    if (!m_reloadable && paths.size() < 2) {
        emit publishError(QStringLiteral("Publishing to several relays needs two endpoints or more."));
        return false;
    }
    // connect() only checks the settings, so a path that refuses them is an
    // error of the whole publish.
    for (std::size_t n = 0; n < paths.size(); ++n) {
        if (!outputs[n]->connect(pathConfig(cfg, paths[n]->endpoint))) {
            emit publishError(QStringLiteral("path=%1: cannot open the publish session to %2.").arg(paths[n]->id).arg(endpointForLog(paths[n]->endpoint)));
            for (const auto& other : outputs) {
                other->stop();
            }
            return false;
        }
    }
    m_connected.store(true, std::memory_order_release);
    QStringList endpoints;
    for (const PathPtr& path : paths) {
        endpoints << endpointForLog(path->endpoint);
    }
    emit connectionStateChanged(true, QStringLiteral("Publishing the same Objects to %1 relays: %2")
                                          .arg(paths.size())
                                          .arg(endpoints.join(QStringLiteral(", "))));
    return true;
}

void RedundantPublisher::addPathLocked(const QString& endpoint) {
    PathPtr path = makePath(m_nextId++, endpoint);
    m_paths.push_back(path);
    emit connectionStateChanged(true, QStringLiteral("path=%1: added for %2").arg(path->id).arg(endpointForLog(endpoint)));
    emit pathAdded(path->id, path->moqxr);
    if (m_session.active) {
        // It joins a publish under way: it starts at the next Group.
        path->queue.reopen();
        path->queue.startAfter(m_session.lastGroup);
        startPathLocked(path);
    }
}

void RedundantPublisher::startPathLocked(const PathPtr& path) {
    const PublishConfig pathCfg = pathConfig(m_session.cfg, path->endpoint);
    path->ok.store(false, std::memory_order_release);
    // After stop(), which has collected the paths it stops, none starts.
    if (!m_connected.load(std::memory_order_acquire)) {
        path->queue.close(true);
        path->done.store(true, std::memory_order_release);
        return;
    }
    path->done.store(false, std::memory_order_release);
    // Each publish counts its pulls from 0: those of the earlier ones stay.
    path->totals.startPublish();
    // A path that the end of an earlier session stopped (a PAT change starts
    // a new one), or a new one, connects.
    if (!path->output->connected() && !path->output->connect(pathCfg)) {
        qWarning("path=%d: cannot open the publish session to %s.", path->id, qUtf8Printable(endpointForLog(path->endpoint)));
        path->queue.close(true);
        path->done.store(true, std::memory_order_release);
        return;
    }
    std::atomic<bool>* running = m_session.running;
    path->thread = std::thread([this, path, pathCfg, running, media = m_session.mediaTrackName,
                                side = m_session.sideTrackNames, catalog = m_session.catalog]() {
        PathQueue* queue = &path->queue;
        auto next = [this, queue, running]() -> std::optional<PublishedObject> {
            if (!running->load(std::memory_order_acquire) || !m_connected.load(std::memory_order_acquire)) {
                return std::nullopt;
            }
            if (std::optional<PublishedObject> object = queue->pop(kPopWait)) {
                return object;
            }
            if (queue->drained()) {
                return std::nullopt;
            }
            PublishedObject nothingYet;
            nothingYet.idle = true;
            return nothingYet;
        };
        const bool ok = path->output->publishLiveObjects(pathCfg, media, side, catalog, std::move(next), *running);
        path->ok.store(ok, std::memory_order_release);
        // Nobody takes from the queue of a path that has ended.
        path->queue.close(true);
        if (!ok) {
            qWarning("path=%d: the publish to %s failed; the other relays carry on.", path->id,
                     qUtf8Printable(endpointForLog(path->endpoint)));
        }
        path->done.store(true, std::memory_order_release);
    });
}

void RedundantPublisher::reapLocked() {
    for (auto it = m_retiring.begin(); it != m_retiring.end();) {
        Path& path = **it;
        if (!path.done.load(std::memory_order_acquire) ||
            (path.stopper.joinable() && !path.stopped.load(std::memory_order_acquire))) {
            ++it;
            continue;
        }
        // done and stopped are the threads' last steps, so the joins do not wait.
        if (path.thread.joinable()) {
            path.thread.join();
        }
        if (path.stopper.joinable()) {
            path.stopper.join();
        }
        // Only the totals of a removed path are read from now on.
        if (path.moqxr != nullptr) {
            path.finalReconnects = path.moqxr->reconnects();
        }
        path.moqxr = nullptr;
        path.output.reset();
        m_retired.push_back(*it);
        it = m_retiring.erase(it);
    }
    for (auto it = m_deferred.begin(); it != m_deferred.end();) {
        const QString endpoint = *it;
        const bool oldLeft = std::any_of(m_retiring.begin(), m_retiring.end(),
                                         [&](const PathPtr& path) { return path->endpoint == endpoint; });
        if (oldLeft) {
            ++it;
            continue;
        }
        it = m_deferred.erase(it);
        const bool hasPath = std::any_of(m_paths.begin(), m_paths.end(),
                                         [&](const PathPtr& path) { return path->endpoint == endpoint; });
        if (m_wanted.contains(endpoint) && !hasPath) {
            addPathLocked(endpoint);
        }
    }
}

QString RedundantPublisher::applyEndpoints(const QStringList& requested) {
    if (!m_reloadable) {
        return QStringLiteral("The relays of this publisher cannot change.");
    }
    QStringList endpoints = requested;
    endpoints.removeDuplicates();
    if (endpoints.isEmpty() || endpoints.contains(QString())) {
        return QStringLiteral("The endpoint list is empty; the relays stay as they are.");
    }
    // Every relay is checked before any path changes: a URL that a publish
    // would refuse leaves all the relays as they are.
    for (const QString& endpoint : endpoints) {
        const QString error = endpointError(endpoint);
        if (!error.isEmpty()) {
            return QStringLiteral("The relay %1 cannot be used (%2); the relays stay as they are.").arg(endpointForLog(endpoint), error);
        }
    }
    QStringList added;
    QStringList removed;
    QStringList waiting;
    QStringList restarted;
    {
        std::lock_guard lock(m_pathsMutex);
        m_wanted = endpoints;
        for (auto it = m_paths.begin(); it != m_paths.end();) {
            if (endpoints.contains((*it)->endpoint)) {
                ++it;
                continue;
            }
            PathPtr path = *it;
            it = m_paths.erase(it);
            // It ends at once: what it has queued is dropped.
            path->queue.close(true);
            if (!path->thread.joinable()) {
                path->done.store(true, std::memory_order_release);
            }
            // Its [final] line shows it down.
            path->state.observe(false);
            // A stop may wait for a relay that does not answer (the close
            // drain): it runs on its own thread, and reapLocked() waits for it.
            path->stopper = std::thread([raw = path.get(), output = path->output]() {
                output->stop();
                raw->stopped.store(true, std::memory_order_release);
            });
            m_retiring.push_back(path);
            removed << QStringLiteral("path=%1 (%2)").arg(path->id).arg(endpointForLog(path->endpoint));
        }
    }
    {
        std::lock_guard lock(m_pathsMutex);
        reapLocked();
        for (const QString& endpoint : endpoints) {
            const auto has = [&](const std::vector<PathPtr>& list) {
                return std::any_of(list.begin(), list.end(), [&](const PathPtr& p) { return p->endpoint == endpoint; });
            };
            const auto listed = std::find_if(m_paths.begin(), m_paths.end(),
                                             [&](const PathPtr& p) { return p->endpoint == endpoint; });
            if (listed != m_paths.end()) {
                // A path whose publish failed during this call starts again,
                // at the next Group. A healthy path is untouched.
                Path& path = **listed;
                if (m_session.active && path.done.load(std::memory_order_acquire) &&
                    !path.ok.load(std::memory_order_acquire)) {
                    if (path.thread.joinable()) {
                        path.thread.join();  // done is its last step
                    }
                    path.queue.reopen();
                    path.queue.startAfter(m_session.lastGroup);
                    // Its earlier failed attempts do not count against it.
                    path.output->restart();
                    startPathLocked(*listed);
                    restarted << QStringLiteral("path=%1").arg(path.id);
                }
                continue;
            }
            if (has(m_retiring)) {
                if (!m_deferred.contains(endpoint)) {
                    m_deferred << endpoint;
                }
                waiting << endpointForLog(endpoint);
                continue;
            }
            addPathLocked(endpoint);
            added << endpointForLog(endpoint);
        }
    }
    return QStringLiteral("Relays reloaded: %1 added, %2 removed, %3 waiting for their old session to end, "
                          "restarted %4.")
        .arg(added.isEmpty() ? QStringLiteral("none") : added.join(QStringLiteral(", ")))
        .arg(removed.isEmpty() ? QStringLiteral("none") : removed.join(QStringLiteral(", ")))
        .arg(waiting.isEmpty() ? QStringLiteral("none") : waiting.join(QStringLiteral(", ")))
        .arg(restarted.isEmpty() ? QStringLiteral("none") : restarted.join(QStringLiteral(", ")));
}

bool RedundantPublisher::publishLiveObjects(const PublishConfig& cfg,
                                            const QString& mediaTrackName,
                                            const QStringList& sideTrackNames,
                                            const QByteArray& catalog,
                                            std::function<std::optional<PublishedObject>()> nextObject,
                                            std::atomic<bool>& running) {
    if (!m_connected.load(std::memory_order_acquire)) {
        emit publishError(QStringLiteral("Cannot publish: no active relay session."));
        return false;
    }

    {
        std::lock_guard lock(m_pathsMutex);
        m_session = Session{.active = true,
                            .cfg = cfg,
                            .mediaTrackName = mediaTrackName,
                            .sideTrackNames = sideTrackNames,
                            .catalog = catalog,
                            .running = &running,
                            .lastGroup = {}};
        reapLocked();
        for (const PathPtr& path : m_paths) {
            path->queue.reopen();
            startPathLocked(path);
        }
    }

    // The producer: every Object goes to the queue of every path, which
    // shares its payload. It stops once no path publishes, unless the
    // publisher is reloadable: a path may still be added.
    while (m_connected.load(std::memory_order_acquire)) {
        {
            std::lock_guard lock(m_pathsMutex);
            reapLocked();
            const bool anyPathLeft = std::any_of(m_paths.begin(), m_paths.end(), [](const PathPtr& path) {
                return !path->done.load(std::memory_order_acquire);
            });
            if (!anyPathLeft && !m_reloadable) {
                break;
            }
        }
        std::optional<PublishedObject> object = nextObject();
        if (!object.has_value()) {
            break;
        }
        // Each path says so itself when its own queue is empty.
        if (object->idle) {
            continue;
        }
        std::lock_guard lock(m_pathsMutex);
        if (PathQueue::isMedia(*object)) {
            m_session.lastGroup[object->trackName] = object->groupId;
        } else if (object->trackName == QLatin1String(kCatalogTrackName) && !object->payload.isEmpty()) {
            m_session.catalog = object->payload;
        }
        for (const PathPtr& path : m_paths) {
            path->queue.push(*object);
        }
    }

    std::vector<PathPtr> paths;
    {
        std::lock_guard lock(m_pathsMutex);
        m_session.active = false;
        m_closeDelay = std::chrono::milliseconds(cfg.closeDelayMs);
        for (const PathPtr& path : m_paths) {
            path->queue.close();
        }
        paths = m_paths;
    }
    waitForPaths(paths);
    // The threads have ended (a path removed meanwhile was stopped): join
    // them outside the lock.
    std::vector<std::thread> threads;
    {
        std::lock_guard lock(m_pathsMutex);
        for (const auto* list : {&m_paths, &m_retiring}) {
            for (const PathPtr& path : *list) {
                if (path->thread.joinable()) {
                    threads.push_back(std::move(path->thread));
                }
            }
        }
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    {
        std::lock_guard lock(m_pathsMutex);
        for (const PathPtr& path : m_retiring) {
            path->done.store(true, std::memory_order_release);
        }
        reapLocked();
    }

    bool anyOk = false;
    for (const PathPtr& path : paths) {
        anyOk = anyOk || path->ok.load(std::memory_order_acquire);
    }
    if (!anyOk && m_connected.load(std::memory_order_acquire)) {
        emit publishError(QStringLiteral("The publish failed on every relay."));
    }
    return anyOk;
}

void RedundantPublisher::waitForPaths(const std::vector<PathPtr>& paths) {
    const std::size_t count = paths.size();
    std::vector<std::shared_ptr<IMoqOutput>> outputs;
    {
        std::lock_guard lock(m_pathsMutex);
        for (const PathPtr& path : paths) {
            outputs.push_back(path->output);
        }
    }
    const auto start = std::chrono::steady_clock::now();
    std::vector<std::int64_t> popped(count, 0);
    std::vector<std::chrono::steady_clock::time_point> progress(count, start);
    std::vector<bool> endSeen(count, false);
    std::vector<bool> stopped(count, false);
    for (;;) {
        bool waiting = false;
        const auto now = std::chrono::steady_clock::now();
        for (std::size_t index = 0; index < count; ++index) {
            Path& path = *paths[index];
            if (path.done.load(std::memory_order_acquire)) {
                continue;
            }
            waiting = true;
            // stop() stops every path.
            if (!m_connected.load(std::memory_order_acquire) || stopped[index]) {
                continue;
            }
            const PathQueue::Counters counters = path.queue.counters();
            if (counters.popped != popped[index]) {
                popped[index] = counters.popped;
                progress[index] = now;
            }
            if (counters.endTaken && !endSeen[index]) {
                endSeen[index] = true;  // the clock for the end of its session starts now
                progress[index] = now;
            }
            // A path that is publishing and stalls is stopped soon. One that
            // has taken nothing yet, or has taken the end and not finished,
            // may only be slow (no subscriber yet, a session that ends), so it
            // gets longer.
            const bool slowToStart = counters.popped == 0 || endSeen[index];
            std::chrono::milliseconds limit = slowToStart ? m_idleTimeout : m_drainTimeout;
            if (endSeen[index]) {
                limit += m_closeDelay;
            }
            if (now - progress[index] >= limit) {
                qWarning("path=%d: %s %s for %lld ms after the source ended (%lld Objects left); stopping it.",
                         path.id, qUtf8Printable(endpointForLog(path.endpoint)),
                         endSeen[index] ? "did not finish its session"
                                        : (counters.popped == 0 ? "took no Object" : "took no further Object"),
                         static_cast<long long>(limit.count()), static_cast<long long>(counters.queuedObjects));
                stopped[index] = true;
                if (outputs[index]) {
                    outputs[index]->stop();
                }
            }
        }
        if (!waiting) {
            return;
        }
        QThread::msleep(20);
    }
}

void RedundantPublisher::stop() {
    if (!m_connected.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    std::vector<PathPtr> paths;
    std::vector<std::shared_ptr<IMoqOutput>> outputs;
    {
        std::lock_guard lock(m_pathsMutex);
        paths = m_paths;
        paths.insert(paths.end(), m_retiring.begin(), m_retiring.end());
        for (const PathPtr& path : paths) {
            outputs.push_back(path->output);
        }
    }
    for (std::size_t n = 0; n < paths.size(); ++n) {
        if (outputs[n]) {
            outputs[n]->stop();
        }
        paths[n]->queue.close();
    }
    emit connectionStateChanged(false, QStringLiteral("Publisher stopped"));
}

bool RedundantPublisher::connected() const {
    return m_connected.load(std::memory_order_acquire);
}

int RedundantPublisher::pathCount() const {
    std::lock_guard lock(m_pathsMutex);
    return static_cast<int>(m_paths.size());
}

std::vector<int> RedundantPublisher::pathIds(bool removed) const {
    std::lock_guard lock(m_pathsMutex);
    std::vector<int> ids;
    for (const PathPtr& path : m_paths) {
        ids.push_back(path->id);
    }
    if (removed) {
        for (const auto* list : {&m_retiring, &m_retired}) {
            for (const PathPtr& path : *list) {
                ids.push_back(path->id);
            }
        }
        std::sort(ids.begin(), ids.end());
    }
    return ids;
}

const RedundantPublisher::Path* RedundantPublisher::findLocked(int id) const {
    for (const auto* list : {&m_paths, &m_retiring, &m_retired}) {
        for (const PathPtr& path : *list) {
            if (path->id == id) {
                return path.get();
            }
        }
    }
    return nullptr;
}

bool RedundantPublisher::pathNamespaceAccepted(int id) const {
    std::lock_guard lock(m_pathsMutex);
    const auto live = std::find_if(m_paths.begin(), m_paths.end(), [id](const PathPtr& p) { return p->id == id; });
    return live != m_paths.end() && (*live)->moqxr != nullptr && (*live)->moqxr->namespaceAccepted();
}

std::optional<bool> RedundantPublisher::observePathState(int id) {
    std::lock_guard lock(m_pathsMutex);
    const auto live = std::find_if(m_paths.begin(), m_paths.end(), [id](const PathPtr& p) { return p->id == id; });
    if (live == m_paths.end()) {
        return std::nullopt;
    }
    MoqxrPublisher* moqxr = (*live)->moqxr;
    if (moqxr != nullptr) {
        moqxr->sample();
    }
    const bool up = moqxr != nullptr && moqxr->namespaceAccepted();
    return (*live)->state.observe(up);
}

namespace {

// The reconnections of a path for its [stats] and [final] lines: those of
// its MoqxrPublisher, the same count as moq_publisher_reconnects_total, or
// the count taken when a removed path freed it.
std::uint64_t pathReconnects(const MoqxrPublisher* moqxr, const std::optional<std::uint64_t>& final,
                             const PathState& state) {
    return moqxr != nullptr ? moqxr->reconnects()
                            : final.value_or(static_cast<std::uint64_t>(state.reconnects()));
}

} // namespace

QString RedundantPublisher::statsFields() {
    std::lock_guard lock(m_pathsMutex);
    int64_t objects = -1;
    int64_t bytes = -1;
    for (const auto* list : {&m_paths, &m_retiring, &m_retired}) {
        for (const PathPtr& path : *list) {
            int64_t pathObjects = 0;
            int64_t pathBytes = 0;
            if (path->moqxr != nullptr && path->moqxr->sentSoFar(pathObjects, pathBytes)) {
                path->totals.observeSent(pathObjects, pathBytes);
            }
            pathObjects = path->totals.observedObjects();
            pathBytes = path->totals.observedBytes();
            if (pathObjects >= 0) {
                objects = std::max<int64_t>(objects, 0) + pathObjects;
                bytes = std::max<int64_t>(bytes, 0) + pathBytes;
            }
        }
    }
    const auto text = [](int64_t value) { return value < 0 ? QStringLiteral("unknown") : QString::number(value); };
    return QStringLiteral("sent_objects=%1 sent_bytes=%2").arg(text(objects), text(bytes));
}

QString RedundantPublisher::finalFields() const {
    std::lock_guard lock(m_pathsMutex);
    PublishTotals sum;
    int64_t pulledObjects = 0;
    int64_t pulledBytes = 0;
    int64_t sentObjects = -1;
    int64_t sentBytes = -1;
    for (const auto* list : {&m_paths, &m_retiring, &m_retired}) {
        for (const PathPtr& path : *list) {
            pulledObjects += path->totals.pulledObjects();
            pulledBytes += path->totals.pulledBytes();
            const int64_t objects = path->totals.finalSentObjects();
            if (objects >= 0) {
                sentObjects = std::max<int64_t>(sentObjects, 0) + objects;
                sentBytes = std::max<int64_t>(sentBytes, 0) + path->totals.finalSentBytes();
            }
        }
    }
    sum.recordPulled(pulledObjects, pulledBytes);
    if (sentObjects >= 0) {
        sum.recordSent(sentObjects, sentBytes);
    }
    return sum.finalFields();
}

QString RedundantPublisher::pathStatsFields(int id) {
    std::lock_guard lock(m_pathsMutex);
    Path* path = const_cast<Path*>(findLocked(id));
    if (path == nullptr) {
        return QStringLiteral("path=%1 gone").arg(id);
    }
    int64_t objects = 0;
    int64_t bytes = 0;
    if (path->moqxr != nullptr && path->moqxr->sentSoFar(objects, bytes)) {
        path->totals.observeSent(objects, bytes);
    }
    const PathQueue::Counters counters = path->queue.counters();
    return QStringLiteral("path=%1 %2 dropped_objects=%3 dropped_bytes=%4 queued_bytes=%5 state=%6 reconnects=%7")
        .arg(id)
        .arg(path->totals.sentFields())
        .arg(counters.droppedObjects)
        .arg(counters.droppedBytes)
        .arg(counters.queuedBytes)
        .arg(path->state.up() ? "up" : "down")
        .arg(pathReconnects(path->moqxr, path->finalReconnects, path->state));
}

QString RedundantPublisher::pathFinalFields(int id) const {
    std::lock_guard lock(m_pathsMutex);
    const Path* path = findLocked(id);
    if (path == nullptr) {
        return QStringLiteral("path=%1 gone").arg(id);
    }
    const PathQueue::Counters counters = path->queue.counters();
    return QStringLiteral("path=%1 %2 dropped_objects=%3 dropped_bytes=%4 state=%5 reconnects=%6")
        .arg(id)
        .arg(path->totals.finalFields())
        .arg(counters.droppedObjects)
        .arg(counters.droppedBytes)
        .arg(path->state.up() ? "up" : "down")
        .arg(pathReconnects(path->moqxr, path->finalReconnects, path->state));
}

void RedundantPublisher::fillPathMetrics(int id, PathMetrics& out) const {
    std::lock_guard lock(m_pathsMutex);
    const Path* path = findLocked(id);
    out.index = id;
    if (path == nullptr) {
        return;
    }
    if (path->moqxr != nullptr) {
        path->moqxr->fillPathMetrics(out);
    }
    out.endpoint = path->endpoint.toStdString();
    out.pulledObjects = path->totals.pulledObjects();
    out.pulledBytes = path->totals.pulledBytes();
    const PathQueue::Counters counters = path->queue.counters();
    out.hasQueue = true;
    out.queueBytes = counters.queuedBytes;
    out.droppedObjects = counters.droppedObjects;
    out.droppedBytes = counters.droppedBytes;
}

void RedundantPublisher::samplePaths() const {
    std::lock_guard lock(m_pathsMutex);
    for (const PathPtr& path : m_paths) {
        if (path->moqxr != nullptr) {
            path->moqxr->sample();
        }
    }
}

MoqxrPublisher* RedundantPublisher::pathPublisher(int id) const {
    std::lock_guard lock(m_pathsMutex);
    const Path* path = findLocked(id);
    return path != nullptr ? path->moqxr : nullptr;
}

} // namespace moq2ts
