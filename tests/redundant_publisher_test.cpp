#include "cli/EndpointsFile.h"
#include "publish/PathQueue.h"
#include "publish/RedundantPublisher.h"

#include <QStringList>

#include <atomic>
#include <chrono>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using moq2ts::IMoqOutput;
using moq2ts::kCatalogTrackName;
using moq2ts::PathQueue;
using moq2ts::PublishConfig;
using moq2ts::PublishedObject;
using moq2ts::RedundantPublisher;

namespace {
bool expect(bool cond, const std::string& msg) {
    if (!cond) { std::cerr << "FAIL: " << msg << '\n'; return false; }
    return true;
}

PublishedObject media(std::uint64_t group, std::uint64_t id) {
    PublishedObject o;
    o.trackName = QStringLiteral("v");
    o.groupId = group;
    o.objectId = id;
    o.startsGroup = id == 0;
    o.payload = QByteArray(100, 'v');
    return o;
}

// The timeline Object of a media Group, as LivePipeline makes it.
PublishedObject timeline(std::uint64_t group) {
    PublishedObject o;
    o.trackName = QStringLiteral("v.timeline");
    o.groupId = group;
    o.finalInGroup = true;
    o.afterTrack = QStringLiteral("v");
    o.payload = QByteArray(20, 't');
    return o;
}

PublishedObject catalog(std::uint64_t group, bool endsBroadcast = false) {
    PublishedObject o;
    o.trackName = QLatin1String(kCatalogTrackName);
    o.groupId = group;
    o.startsGroup = true;
    o.finalInGroup = true;
    o.endsBroadcast = endsBroadcast;
    o.payload = QByteArray(30, static_cast<char>('0' + group));
    return o;
}

PublishedObject endOf(const char* track) {
    PublishedObject o;
    o.trackName = QString::fromLatin1(track);
    o.endsTrack = true;
    return o;
}

// One media Group of 4 Objects of 100 bytes, with its timeline Object of 20
// bytes after the first.
void appendGroup(std::deque<PublishedObject>& objects, std::uint64_t group) {
    objects.push_back(media(group, 0));
    objects.push_back(timeline(group));
    for (std::uint64_t id = 1; id < 4; ++id) {
        objects.push_back(media(group, id));
    }
}

std::string name(const PublishedObject& o) {
    if (o.endsTrack) {
        return o.trackName.toStdString() + "-end";
    }
    if (o.trackName == QLatin1String(kCatalogTrackName)) {
        return "c" + std::to_string(o.groupId) + (o.endsBroadcast ? "E" : "");
    }
    if (!o.afterTrack.isEmpty()) {
        return "t" + std::to_string(o.groupId);
    }
    return "v" + std::to_string(o.groupId) + "/" + std::to_string(o.objectId);
}

std::string names(const std::vector<PublishedObject>& objects) {
    std::string got;
    for (const PublishedObject& o : objects) {
        got += name(o) + " ";
    }
    return got;
}

std::string drain(PathQueue& queue, int most = 1 << 30) {
    std::string got;
    for (int n = 0; n < most; ++n) {
        const std::optional<PublishedObject> o = queue.pop(std::chrono::milliseconds(0));
        if (!o.has_value()) {
            break;
        }
        got += name(*o) + " ";
    }
    return got;
}

// A relay path that publishes whatever it is given. With fails set it fails
// at once; with a gate it takes nothing until the gate opens, as a stalled
// relay does.
class TestPath final : public IMoqOutput {
public:
    explicit TestPath(bool fails = false, const std::atomic<bool>* gate = nullptr)
        : m_fails(fails), m_gate(gate) {}

    bool connect(const PublishConfig& cfg) override {
        config = cfg;
        m_connected = true;
        return true;
    }
    bool publishLiveObjects(const PublishConfig& cfg, const QString&, const QStringList&, const QByteArray&,
                            std::function<std::optional<PublishedObject>()> nextObject,
                            std::atomic<bool>&) override {
        config = cfg;
        publishes.fetch_add(1);
        if (m_fails || failTimes.fetch_sub(1) > 0) {
            m_connected = false;
            return false;
        }
        while (m_gate != nullptr && !m_gate->load() && m_connected) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        while (std::optional<PublishedObject> object = nextObject()) {
            if (object->idle) {
                idles.fetch_add(1);
                continue;
            }
            const bool hangs = (stallAfter >= 0 && static_cast<int>(objects.size()) + 1 == stallAfter) ||
                               (hangAtEnd && object->endsBroadcast);
            objects.push_back(std::move(*object));
            received.fetch_add(1);
            // A relay that goes quiet holds the publish until it is stopped.
            while (hangs && m_connected) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        // As a MoqxrPublisher that holds its session open before the close.
        for (const auto until = std::chrono::steady_clock::now() + holdAfterEnd;
             std::chrono::steady_clock::now() < until && m_connected;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        stoppedBeforeReturn = !m_connected;
        // A session that takes time to close, even once stopped.
        while (exitGate != nullptr && !exitGate->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        returned.store(true);
        return true;
    }
    void stop() override {
        m_connected = false;
        // As a MoqxrPublisher whose relay does not answer the close.
        std::this_thread::sleep_for(stopTakes);
    }
    bool connected() const override { return m_connected; }
    void restart() override { restarts.fetch_add(1); }

    // How long stop() takes.
    std::chrono::milliseconds stopTakes{0};
    // How often restart() was called.
    std::atomic<int> restarts{0};

    // Read once the publish has returned: its threads have ended then.
    PublishConfig config;
    std::vector<PublishedObject> objects;
    std::atomic<int> received{0};
    // How often its source said it had no Object yet.
    std::atomic<int> idles{0};
    // Goes quiet after taking this many Objects, or after the end of the
    // broadcast, until stop().
    int stallAfter = -1;
    bool hangAtEnd = false;
    // How long it takes to return once its source has ended.
    std::chrono::milliseconds holdAfterEnd{0};
    bool stoppedBeforeReturn = false;
    // When set, the publish returns only once it is true.
    const std::atomic<bool>* exitGate = nullptr;
    std::atomic<bool> returned{false};
    // Its first failTimes publishes fail at once; publishes counts them all.
    std::atomic<int> failTimes{0};
    std::atomic<int> publishes{0};

private:
    bool m_fails = false;
    const std::atomic<bool>* m_gate = nullptr;
    std::atomic<bool> m_connected{false};
};

// The output a publisher owns, over a TestPath that the test keeps: a
// removed path's output is freed once it has ended, and the test still reads
// what it received.
class SharedPath final : public IMoqOutput {
public:
    explicit SharedPath(std::shared_ptr<TestPath> path) : m_path(std::move(path)) {}
    bool connect(const PublishConfig& cfg) override { return m_path->connect(cfg); }
    bool publishLiveObjects(const PublishConfig& cfg, const QString& media, const QStringList& side,
                            const QByteArray& catalog, std::function<std::optional<PublishedObject>()> next,
                            std::atomic<bool>& running) override {
        return m_path->publishLiveObjects(cfg, media, side, catalog, std::move(next), running);
    }
    void stop() override { m_path->stop(); }
    bool connected() const override { return m_path->connected(); }
    void restart() override { m_path->restart(); }

private:
    std::shared_ptr<TestPath> m_path;
};

// Paths made by a factory, by id. The factory runs on the thread that adds a
// path, so the map is guarded.
struct PathBook {
    std::mutex mutex;
    std::map<int, TestPath*> paths;
    std::vector<std::shared_ptr<TestPath>> kept;
    std::function<void(int, TestPath&)> setUp;
    RedundantPublisher::PathFactory factory() {
        return [this](int id) -> std::unique_ptr<IMoqOutput> {
            auto path = std::make_shared<TestPath>();
            if (setUp) {
                setUp(id, *path);
            }
            std::lock_guard lock(mutex);
            paths[id] = path.get();
            kept.push_back(path);
            return std::make_unique<SharedPath>(path);
        };
    }
    TestPath* at(int id) {
        std::lock_guard lock(mutex);
        const auto it = paths.find(id);
        return it == paths.end() ? nullptr : it->second;
    }
};

bool waitFor(const std::function<bool()>& cond, int ms = 3000) {
    for (int i = 0; i < ms / 5 && !cond(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return cond();
}

PublishConfig twoRelays() {
    PublishConfig cfg;
    cfg.moqEndpoints = {QStringLiteral("moqt://a.example:4433"), QStringLiteral("moqt://b.example:4433")};
    cfg.moqEndpoint = cfg.moqEndpoints.first();
    cfg.liveSource = true;
    return cfg;
}
}  // namespace

int main() {
    bool ok = true;

    // The relay URLs a publish takes, and those it refuses: endpointError()
    // applies the publish's own rules.
    for (const char* usable : {"moqt://a.example:4433", "moqt://a.example:4433/moq-relay", "moqt://[::1]:4433/x",
                               "https://a.example:443", "http://a.example:80/moq", "a.example:4433", "mock://a",
                               "moqt://a.example:65535"}) {
        ok &= expect(moq2ts::endpointError(QString::fromLatin1(usable)).isEmpty(),
                     std::string("endpoints: usable: ") + usable);
    }
    for (const char* unusable : {"moqt://relay", "moqt://relay:", "moqt://:4433/x", "moqt://[]:4433",
                                 "moqt://a.example:0", "moqt://a.example:65536", "moqt://a.example:abc",
                                 "moqt://a.example:44x3", "https://a.example", "moqt://a.example:99999999999"}) {
        ok &= expect(!moq2ts::endpointError(QString::fromLatin1(unusable)).isEmpty(),
                     std::string("endpoints: refused: ") + unusable);
    }

    // One relay keeps the MoqxrPublisher alone; several need the composite.
    {
        PublishConfig one;
        one.moqEndpoint = QStringLiteral("moqt://a.example:4433");
        ok &= expect(!RedundantPublisher::needed(one), "one endpoint: no RedundantPublisher");
        ok &= expect(RedundantPublisher::needed(twoRelays()), "two endpoints: RedundantPublisher");
        RedundantPublisher publisher([](int) { return std::make_unique<TestPath>(); }, moq2ts::kPathQueueBytes);
        ok &= expect(!publisher.connect(one), "the composite refuses one endpoint");
    }

    // While its queue is empty and open, a path's source says "nothing yet",
    // so that its publisher can serve the relay. The producer's own "nothing
    // yet" is not queued.
    {
        std::vector<TestPath*> paths;
        RedundantPublisher publisher(
            [&paths](int) {
                auto path = std::make_unique<TestPath>();
                paths.push_back(path.get());
                return path;
            },
            moq2ts::kPathQueueBytes);
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "idle: two paths connect");
        std::atomic<bool> running{true};
        int step = 0;
        bool quietSeen = false;
        const auto source = [&]() -> std::optional<PublishedObject> {
            if (step++ == 0) {
                // Wait for both paths to report a quiet queue.
                for (int i = 0; i < 400 && !(paths[0]->idles > 0 && paths[1]->idles > 0); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                quietSeen = paths[0]->idles > 0 && paths[1]->idles > 0;
                PublishedObject nothing;
                nothing.idle = true;
                return nothing;
            }
            if (step == 2) {
                PublishedObject media;
                media.trackName = QStringLiteral("program-1");
                media.payload = QByteArray(10, 'x');
                media.startsGroup = true;
                return media;
            }
            return std::nullopt;
        };
        ok &= expect(publisher.publishLiveObjects(cfg, QStringLiteral("program-1"), {}, QByteArray("{}"), source,
                                                  running),
                     "idle: publish succeeds");
        ok &= expect(quietSeen, "idle: a quiet queue reaches the path as idle");
        for (TestPath* path : paths) {
            ok &= expect(path->objects.size() == 1 && !path->objects.front().idle,
                         "idle: the producer's idle Object is not queued");
        }
    }

    // Both paths get every Object, with the same Group and Object IDs, in
    // order, and with the payload shared rather than copied. Each path gets
    // its own relay only.
    {
        std::vector<TestPath*> paths;
        RedundantPublisher publisher(
            [&paths](int) {
                auto path = std::make_unique<TestPath>();
                paths.push_back(path.get());
                return path;
            },
            moq2ts::kPathQueueBytes);
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "two paths connect");
        std::deque<PublishedObject> script;
        for (std::uint64_t group = 0; group < 10; ++group) {
            appendGroup(script, group);
        }
        script.push_back(catalog(1, true));
        const std::vector<PublishedObject> sent(script.begin(), script.end());
        std::atomic<bool> running{true};
        const bool published = publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
            [&script]() -> std::optional<PublishedObject> {
                if (script.empty()) {
                    return std::nullopt;
                }
                PublishedObject next = script.front();
                script.pop_front();
                return next;
            },
            running);
        ok &= expect(published, "the publish succeeds");
        ok &= expect(paths.size() == 2, "one path per relay");
        if (paths.size() == 2) {
            ok &= expect(paths[0]->config.moqEndpoint == cfg.moqEndpoints.at(0) &&
                             paths[1]->config.moqEndpoint == cfg.moqEndpoints.at(1),
                         "each path publishes to its own relay");
            ok &= expect(paths[0]->config.moqEndpoints.isEmpty() && paths[1]->config.moqEndpoints.isEmpty(),
                         "a path sees one relay");
            ok &= expect(names(paths[0]->objects) == names(sent), "path 0 gets everything: " + names(paths[0]->objects));
            ok &= expect(names(paths[1]->objects) == names(sent), "path 1 gets everything: " + names(paths[1]->objects));
            bool shared = paths[0]->objects.size() == sent.size() && paths[1]->objects.size() == sent.size();
            for (std::size_t n = 0; shared && n < sent.size(); ++n) {
                shared = paths[0]->objects[n].payload.constData() == sent[n].payload.constData() &&
                         paths[1]->objects[n].payload.constData() == sent[n].payload.constData();
            }
            ok &= expect(shared, "both paths share the payloads");
        }
    }

    // A stalled path: its queue (1000 bytes here) drops whole Groups that do
    // not fit, with their timeline Objects, and keeps the catalogs. It never
    // sends part of a Group. The other path gets everything, and the producer
    // never waits for the stalled one.
    {
        std::vector<TestPath*> paths;
        std::atomic<bool> sourceEnded{false};
        RedundantPublisher publisher(
            [&paths, &sourceEnded](int index) {
                auto path = std::make_unique<TestPath>(false, index == 1 ? &sourceEnded : nullptr);
                paths.push_back(path.get());
                return path;
            },
            1000);
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "stalled: two paths connect");
        std::deque<PublishedObject> script;
        for (std::uint64_t group = 0; group < 5; ++group) {
            appendGroup(script, group);
            if (group == 2) {
                script.push_back(catalog(1));
            }
        }
        script.push_back(catalog(2, true));
        const std::vector<PublishedObject> sent(script.begin(), script.end());
        int handed = 0;
        std::atomic<bool> running{true};
        const bool published = publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
            [&]() -> std::optional<PublishedObject> {
                // Path 0 keeps up: the next Object comes once it has the last.
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (paths[0]->received.load() < handed && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (script.empty()) {
                    sourceEnded.store(true);
                    return std::nullopt;
                }
                PublishedObject next = script.front();
                script.pop_front();
                ++handed;
                return next;
            },
            running);
        ok &= expect(published, "stalled: the publish succeeds");
        if (paths.size() == 2) {
            ok &= expect(names(paths[0]->objects) == names(sent), "stalled: path 0 gets everything: " +
                                                                      names(paths[0]->objects));
            const std::string expected = "v0/0 t0 v0/1 v0/2 v0/3 v1/0 t1 v1/1 v1/2 v1/3 c1 c2E ";
            ok &= expect(names(paths[1]->objects) == expected, "stalled: path 1 gets " + names(paths[1]->objects));
            ok &= expect(publisher.pathFinalFields(0).contains(QStringLiteral("dropped_objects=0 ")),
                         "stalled: path 0 drops nothing: " + publisher.pathFinalFields(0).toStdString());
            ok &= expect(publisher.pathFinalFields(1).contains(QStringLiteral("dropped_objects=15 ")),
                         "stalled: path 1 counts 15 drops: " + publisher.pathFinalFields(1).toStdString());
        }
    }

    // A queue that has room again takes the next Group from its start.
    {
        PathQueue fast(1000);
        PathQueue slow(1000);
        std::string fastGot;
        const auto push = [&](const PublishedObject& o) {
            fast.push(o);
            slow.push(o);
            fastGot += drain(fast);
        };
        std::deque<PublishedObject> stream;
        for (std::uint64_t group = 0; group < 5; ++group) {
            appendGroup(stream, group);
            if (group == 2) {
                stream.push_back(catalog(1));
            }
        }
        for (const PublishedObject& o : stream) {
            push(o);
        }
        ok &= expect(slow.counters().queuedBytes <= 1000, "queue: the bound holds");
        ok &= expect(drain(slow, 5) == "v0/0 t0 v0/1 v0/2 v0/3 ", "queue: Group 0 goes out");
        std::deque<PublishedObject> more;
        appendGroup(more, 5);
        more.push_back(catalog(2, true));
        for (const PublishedObject& o : more) {
            push(o);
        }
        const std::string slowGot = drain(slow);
        ok &= expect(slowGot == "v1/0 t1 v1/1 v1/2 v1/3 c1 v5/0 t5 v5/1 v5/2 v5/3 c2E ",
                     "queue: the slow path resumes at Group 5: " + slowGot);
        ok &= expect(fastGot.find("v3/0 t3 v3/1") != std::string::npos && fastGot.find("v4/3 v5/0") != std::string::npos,
                     "queue: the fast path gets everything: " + fastGot);
        ok &= expect(fast.counters().droppedObjects == 0 && slow.counters().droppedObjects == 15,
                     "queue: only the slow path drops");
    }

    // A Group the path has started is finished even past the bound, and the
    // next Group that does not fit is dropped whole: no Group is ever cut.
    {
        PathQueue queue(250);
        std::deque<PublishedObject> stream;
        appendGroup(stream, 0);
        appendGroup(stream, 1);
        queue.push(stream.front());  // v0/0
        stream.pop_front();
        const std::string first = drain(queue, 1);
        ok &= expect(first == "v0/0 ", "started: the path starts Group 0: " + first);
        for (const PublishedObject& o : stream) {
            queue.push(o);
        }
        ok &= expect(queue.counters().queuedBytes > 250, "started: the bound gives way to finish Group 0");
        const std::string rest = drain(queue);
        ok &= expect(rest == "t0 v0/1 v0/2 v0/3 ", "started: Group 0 is finished, Group 1 is dropped: " + rest);
        ok &= expect(queue.counters().droppedObjects == 5, "started: Group 1 counts 5 drops");
    }

    // A new connection drops the queued media and timeline Objects and the
    // rest of their Groups, hands back the latest catalog, and keeps the
    // markers. The path goes on at the next Group.
    {
        PathQueue queue(1000);
        const PublishedObject newer = catalog(1);
        for (const PublishedObject& o : {media(0, 0), timeline(0), media(0, 1), newer, media(1, 0), media(1, 1),
                                         endOf("w")}) {
            queue.push(o);
        }
        const std::optional<QByteArray> flushed = queue.flushForResume();
        ok &= expect(flushed.has_value() && *flushed == newer.payload, "flush: the latest catalog comes back");
        ok &= expect(drain(queue) == "w-end ", "flush: only the marker stays");
        for (const PublishedObject& o : {media(1, 2), timeline(1), media(2, 0), timeline(2), media(2, 1)}) {
            queue.push(o);
        }
        const std::string got = drain(queue);
        ok &= expect(got == "v2/0 t2 v2/1 ", "flush: the path goes on at Group 2: " + got);
    }

    // One path that fails does not fail the publish; every path failing does.
    for (const bool bothFail : {false, true}) {
        std::vector<TestPath*> paths;
        RedundantPublisher publisher(
            [&paths, bothFail](int index) {
                auto path = std::make_unique<TestPath>(index == 1 || bothFail);
                paths.push_back(path.get());
                return path;
            },
            moq2ts::kPathQueueBytes);
        int errors = 0;
        QObject::connect(&publisher, &RedundantPublisher::publishError, [&errors](const QString&) { ++errors; });
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "failing: two paths connect");
        std::deque<PublishedObject> script;
        for (std::uint64_t group = 0; group < 3; ++group) {
            appendGroup(script, group);
        }
        std::atomic<bool> running{true};
        const bool published = publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
            [&script]() -> std::optional<PublishedObject> {
                if (script.empty()) {
                    return std::nullopt;
                }
                PublishedObject next = script.front();
                script.pop_front();
                return next;
            },
            running);
        if (bothFail) {
            ok &= expect(!published && errors == 1, "every path failing fails the publish");
        } else {
            ok &= expect(published && errors == 0, "one path failing does not fail the publish");
            ok &= expect(paths.size() == 2 && paths[0]->objects.size() == 15, "the other path gets everything");
        }
    }

    // A Group larger than the bound is still sent whole, and the Group after
    // it, while it is queued, is dropped whole.
    {
        PathQueue queue(150);
        std::deque<PublishedObject> stream;
        appendGroup(stream, 0);
        appendGroup(stream, 1);
        std::size_t n = 0;
        for (const PublishedObject& o : stream) {
            queue.push(o);
            if (++n == 5) {
                break;  // Group 0, 420 bytes, with nothing else queued
            }
        }
        std::deque<PublishedObject> next;
        appendGroup(next, 1);
        for (const PublishedObject& o : next) {
            queue.push(o);
        }
        const std::string got = drain(queue);
        ok &= expect(got == "v0/0 t0 v0/1 v0/2 v0/3 ", "oversized: Group 0 is sent whole: " + got);
        ok &= expect(queue.counters().droppedObjects == 5, "oversized: Group 1 is dropped whole");
        for (const PublishedObject& o : {media(2, 0), timeline(2), media(2, 1)}) {
            queue.push(o);
        }
        ok &= expect(drain(queue) == "v2/0 t2 v2/1 ", "oversized: Group 2 goes on once Group 0 has gone");
    }

    // After a flush, a timeline Object of a dropped media Group goes, and one
    // of the next Group stays even when it comes before its media Object.
    {
        PathQueue queue(1000);
        for (const PublishedObject& o : {media(0, 0), timeline(0), media(0, 1)}) {
            queue.push(o);
        }
        queue.flushForResume();
        for (const PublishedObject& o : {timeline(0), timeline(1), media(1, 0), media(1, 1)}) {
            queue.push(o);
        }
        const std::string got = drain(queue);
        ok &= expect(got == "t1 v1/0 v1/1 ", "flush: timeline Objects follow their media Groups: " + got);
    }

    // The end of the publish waits for a slow path, not for one that has
    // stopped. A path that took nothing is given the idle time, one that
    // stalled after starting the drain time, one that took the end of the
    // queue and hangs the idle time again.
    struct Case {
        const char* label;
        int stallAfter;
        bool hangAtEnd;
        bool gated;
        std::chrono::milliseconds least;
        std::chrono::milliseconds most;
    };
    for (const Case& c : {Case{"idle", -1, false, true, std::chrono::milliseconds(380), std::chrono::milliseconds(3000)},
                          Case{"stalled", 4, false, false, std::chrono::milliseconds(100), std::chrono::milliseconds(300)},
                          Case{"at end", -1, true, false, std::chrono::milliseconds(380), std::chrono::milliseconds(3000)}}) {
        std::vector<TestPath*> paths;
        const std::atomic<bool> never{false};
        RedundantPublisher publisher(
            [&](int index) {
                auto path = std::make_unique<TestPath>(false, index == 1 && c.gated ? &never : nullptr);
                if (index == 1) {
                    path->stallAfter = c.stallAfter;
                    path->hangAtEnd = c.hangAtEnd;
                }
                paths.push_back(path.get());
                return path;
            },
            moq2ts::kPathQueueBytes);
        publisher.setTimeouts(std::chrono::milliseconds(120), std::chrono::milliseconds(400));
        PublishConfig cfg = twoRelays();
        cfg.closeDelayMs = 0;
        ok &= expect(publisher.connect(cfg), std::string("timeout ") + c.label + ": connects");
        std::deque<PublishedObject> script;
        appendGroup(script, 0);
        appendGroup(script, 1);
        script.push_back(catalog(1, true));
        std::atomic<bool> running{true};
        const auto began = std::chrono::steady_clock::now();
        const bool published = publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
            [&script]() -> std::optional<PublishedObject> {
                if (script.empty()) {
                    return std::nullopt;
                }
                PublishedObject next = script.front();
                script.pop_front();
                return next;
            },
            running);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began);
        ok &= expect(published, std::string("timeout ") + c.label + ": the other path publishes");
        ok &= expect(took >= c.least && took <= c.most,
                     std::string("timeout ") + c.label + ": the hung path is stopped after its limit, not before or never (" +
                         std::to_string(took.count()) + " ms)");
    }

    // A path that has taken the end holds its session for the close delay
    // before it finishes: that time does not count as hanging.
    {
        std::vector<TestPath*> paths;
        RedundantPublisher publisher(
            [&paths](int) {
                auto path = std::make_unique<TestPath>();
                path->holdAfterEnd = std::chrono::milliseconds(700);
                paths.push_back(path.get());
                return path;
            },
            moq2ts::kPathQueueBytes);
        publisher.setTimeouts(std::chrono::milliseconds(120), std::chrono::milliseconds(400));
        PublishConfig cfg = twoRelays();
        cfg.closeDelayMs = 600;
        ok &= expect(publisher.connect(cfg), "close delay: connects");
        std::deque<PublishedObject> script;
        appendGroup(script, 0);
        script.push_back(catalog(1, true));
        std::atomic<bool> running{true};
        publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
            [&script]() -> std::optional<PublishedObject> {
                if (script.empty()) {
                    return std::nullopt;
                }
                PublishedObject next = script.front();
                script.pop_front();
                return next;
            },
            running);
        for (const TestPath* path : paths) {
            ok &= expect(!path->stoppedBeforeReturn, "close delay: a path is not stopped while it holds its session");
        }
    }

    // The relays of a publisher stay those of its first connect().
    {
        RedundantPublisher publisher([](int) { return std::make_unique<TestPath>(); }, moq2ts::kPathQueueBytes);
        int errors = 0;
        QObject::connect(&publisher, &RedundantPublisher::publishError, [&errors](const QString&) { ++errors; });
        PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "endpoints: first connect");
        ok &= expect(publisher.connect(cfg), "endpoints: the same relays connect again");
        cfg.moqEndpoints = {QStringLiteral("moqt://a.example:4433"), QStringLiteral("moqt://c.example:4433")};
        ok &= expect(!publisher.connect(cfg) && errors == 1, "endpoints: other relays are refused");
        ok &= expect(publisher.statsFields() == QStringLiteral("sent_objects=unknown sent_bytes=unknown"),
                     "stats: no sent count is unknown: " + publisher.statsFields().toStdString());
    }


    // Runtime relays (--endpoints-file): a reloadable publisher takes one
    // relay; applyEndpoints() is refused by one that is not.
    {
        PublishConfig one;
        one.moqEndpoints = {QStringLiteral("moqt://a.example:4433")};
        one.moqEndpoint = one.moqEndpoints.first();
        RedundantPublisher reloadable([](int) { return std::make_unique<TestPath>(); }, moq2ts::kPathQueueBytes);
        reloadable.setReloadable(true);
        ok &= expect(reloadable.connect(one), "runtime: a reloadable publisher takes one relay");
        ok &= expect(reloadable.pathIds() == std::vector<int>{0}, "runtime: one path, id 0");
        const QString empty = reloadable.applyEndpoints({});
        ok &= expect(reloadable.pathIds() == std::vector<int>{0} && empty.contains(QStringLiteral("empty")),
                     "runtime: an empty list changes nothing: " + empty.toStdString());
        // A relay URL that a publish would refuse (no port) leaves every
        // path as it was: relay b is not removed for it.
        RedundantPublisher pair([](int) { return std::make_unique<TestPath>(); }, moq2ts::kPathQueueBytes);
        pair.setReloadable(true);
        const PublishConfig ab = twoRelays();
        ok &= expect(pair.connect(ab), "runtime: a reloadable publisher takes two relays");
        const QString refused = pair.applyEndpoints({ab.moqEndpoints.at(0), QStringLiteral("moqt://relay")});
        ok &= expect(pair.pathIds() == (std::vector<int>{0, 1}) && refused.contains(QStringLiteral("moqt://relay")) &&
                         refused.contains(QStringLiteral("stay as they are")),
                     "runtime: an unusable relay changes nothing: " + refused.toStdString());
        pair.applyEndpoints(ab.moqEndpoints);
        ok &= expect(pair.pathIds() == (std::vector<int>{0, 1}), "runtime: the same relays afterwards keep both paths");
        RedundantPublisher fixed([](int) { return std::make_unique<TestPath>(); }, moq2ts::kPathQueueBytes);
        ok &= expect(fixed.connect(twoRelays()), "runtime: fixed publisher connects");
        fixed.applyEndpoints({QStringLiteral("moqt://c.example:4433")});
        ok &= expect(fixed.pathIds() == (std::vector<int>{0, 1}), "runtime: a fixed publisher keeps its relays");
    }

    // Runtime relays: during a publish, relay c is added and relay b removed.
    // Path a gets every Object and is never restarted. Path c starts at the
    // next Group, after the latest catalog. Path b ends at once, and stays in
    // the lines printed at exit.
    {
        PathBook book;
        RedundantPublisher publisher(book.factory(), moq2ts::kPathQueueBytes);
        publisher.setReloadable(true);
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "runtime add/remove: connect");
        std::deque<PublishedObject> script;
        for (std::uint64_t group = 0; group < 8; ++group) {
            appendGroup(script, group);
            if (group == 1) {
                script.push_back(catalog(1));
            }
        }
        script.push_back(catalog(2, true));
        const std::vector<PublishedObject> sent(script.begin(), script.end());
        std::size_t handed = 0;
        QString addLine;
        QString removeLine;
        std::atomic<bool> running{true};
        const bool published = publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
            [&]() -> std::optional<PublishedObject> {
                // Path a keeps up, so that the steps below fall where planned.
                waitFor([&] { return book.at(0)->received.load() >= static_cast<int>(handed); });
                // In the middle of Group 3 (its second Object): add c.
                if (handed == 3 * 5 + 2) {
                    addLine = publisher.applyEndpoints({cfg.moqEndpoints.at(0), cfg.moqEndpoints.at(1),
                                                        QStringLiteral("moqt://c.example:4433")});
                }
                // At Group 5: remove b.
                if (handed == 5 * 5 + 1) {
                    removeLine = publisher.applyEndpoints({cfg.moqEndpoints.at(0), QStringLiteral("moqt://c.example:4433")});
                }
                if (script.empty()) {
                    return std::nullopt;
                }
                ++handed;
                PublishedObject next = script.front();
                script.pop_front();
                return next;
            },
            running);
        ok &= expect(published, "runtime add/remove: the publish succeeds");
        TestPath* a = book.at(0);
        TestPath* b = book.at(1);
        TestPath* c = book.at(2);
        ok &= expect(a != nullptr && names(a->objects) == names(sent),
                     "runtime add/remove: path a gets everything: " + (a ? names(a->objects) : std::string()));
        ok &= expect(addLine.contains(QStringLiteral("c.example")) && removeLine.contains(QStringLiteral("path=1")),
                     "runtime add/remove: the log lines name the changes: " + addLine.toStdString() + " / " +
                         removeLine.toStdString());
        if (c != nullptr && b != nullptr) {
            const std::string got = names(c->objects);
            ok &= expect(got.rfind("v4/0 t4 ", 0) == 0,
                         "runtime add/remove: path c starts at the next Group: " + got);
            ok &= expect(c->config.moqEndpoint == QStringLiteral("moqt://c.example:4433"),
                         "runtime add/remove: path c publishes to its relay");
            ok &= expect(got.find("c2E") != std::string::npos, "runtime add/remove: path c gets the end");
            ok &= expect(b->stoppedBeforeReturn || b->objects.size() < sent.size(),
                         "runtime add/remove: path b ends at once");
            const std::string bGot = names(b->objects);
            ok &= expect(bGot.find("v6/") == std::string::npos, "runtime add/remove: path b gets no later Group: " + bGot);
        } else {
            ok &= expect(false, "runtime add/remove: paths b and c exist");
        }
        ok &= expect(publisher.pathIds() == (std::vector<int>{0, 2}), "runtime add/remove: paths a and c publish");
        ok &= expect(publisher.pathIds(true) == (std::vector<int>{0, 1, 2}),
                     "runtime add/remove: the exit lines include path b");
    }

    // Runtime relays: a relay removed and listed again while its old session
    // still closes gets a new path only once the old one has ended.
    {
        PathBook book;
        std::atomic<bool> oldMayEnd{false};
        book.setUp = [&oldMayEnd](int id, TestPath& path) {
            if (id == 1) {
                path.exitGate = &oldMayEnd;
            }
        };
        RedundantPublisher publisher(book.factory(), moq2ts::kPathQueueBytes);
        publisher.setReloadable(true);
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "runtime re-add: connect");
        int step = 0;
        bool deferredSeen = false;
        bool newPathAfterEnd = false;
        QString reAddLine;
        std::atomic<bool> running{true};
        publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {}, QByteArray("{}"),
            [&]() -> std::optional<PublishedObject> {
                ++step;
                if (step == 2) {
                    publisher.applyEndpoints({cfg.moqEndpoints.at(0)});
                    reAddLine = publisher.applyEndpoints(cfg.moqEndpoints);
                    deferredSeen = publisher.pathIds() == std::vector<int>{0};
                    oldMayEnd.store(true);
                }
                if (step == 3) {
                    // Not yet: the old path has to end first.
                    waitFor([&] { return book.at(1)->returned.load(); });
                }
                if (step == 6) {
                    // The producer has started the waiting path between Objects.
                    newPathAfterEnd = publisher.pathIds() == std::vector<int>{0, 2} && book.at(1)->returned.load();
                }
                if (step > 40) {
                    return std::nullopt;
                }
                return media(static_cast<std::uint64_t>(step / 4), static_cast<std::uint64_t>(step % 4));
            },
            running);
        ok &= expect(deferredSeen && reAddLine.contains(QStringLiteral("moqt://b.example:4433 waiting")),
                     "runtime re-add: the new path waits: " + reAddLine.toStdString());
        ok &= expect(newPathAfterEnd, "runtime re-add: the new path starts after the old one ended");
    }

    // Runtime relays: with every path failed, a reloadable publisher keeps
    // pulling the source, so that a relay added later still gets Objects.
    {
        PathBook book;
        book.setUp = [](int, TestPath&) {};
        RedundantPublisher publisher(
            [&book](int id) -> std::unique_ptr<IMoqOutput> {
                auto path = std::make_shared<TestPath>(id == 0);  // path 0 fails at once
                std::lock_guard lock(book.mutex);
                book.paths[id] = path.get();
                book.kept.push_back(path);
                return std::make_unique<SharedPath>(path);
            },
            moq2ts::kPathQueueBytes);
        publisher.setReloadable(true);
        PublishConfig one;
        one.moqEndpoints = {QStringLiteral("moqt://a.example:4433")};
        one.moqEndpoint = one.moqEndpoints.first();
        one.liveSource = true;
        ok &= expect(publisher.connect(one), "runtime revive: connect");
        int step = 0;
        std::atomic<bool> running{true};
        const bool published = publisher.publishLiveObjects(
            one, QStringLiteral("v"), {}, QByteArray("{}"),
            [&]() -> std::optional<PublishedObject> {
                ++step;
                if (step == 2) {
                    waitFor([&] { return book.at(0) != nullptr && publisher.pathCount() == 1; }, 200);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // path 0 has failed
                    publisher.applyEndpoints({QStringLiteral("moqt://a.example:4433"), QStringLiteral("moqt://b.example:4433")});
                }
                if (step > 2) {
                    waitFor([&] { return book.at(1) != nullptr && book.at(1)->received.load() >= step - 10; }, 500);
                }
                if (step > 21) {
                    return std::nullopt;
                }
                return media(static_cast<std::uint64_t>(step / 4), static_cast<std::uint64_t>(step % 4));
            },
            running);
        ok &= expect(step > 21, "runtime revive: the producer ran to the end of the source with no live path");
        ok &= expect(book.at(1) != nullptr && !book.at(1)->objects.empty() && book.at(1)->objects.front().objectId == 0,
                     "runtime revive: the added path gets Objects from a Group start");
        ok &= expect(published, "runtime revive: the publish succeeds through the added path");
    }

    // Runtime relays: a relay removed while the publish waits for its paths
    // to end (the source has ended, and path b holds its session) is stopped
    // there, and the publish returns.
    {
        PathBook book;
        book.setUp = [](int id, TestPath& path) {
            if (id == 1) {
                path.hangAtEnd = true;
            }
        };
        RedundantPublisher publisher(book.factory(), moq2ts::kPathQueueBytes);
        publisher.setReloadable(true);
        publisher.setTimeouts(std::chrono::milliseconds(5000), std::chrono::milliseconds(5000));
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "runtime wait-remove: connect");
        std::deque<PublishedObject> script;
        appendGroup(script, 0);
        script.push_back(catalog(1, true));
        std::thread remover([&] {
            waitFor([&] { return book.at(1) != nullptr && book.at(1)->received.load() == 6; });
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            publisher.applyEndpoints({cfg.moqEndpoints.at(0)});
        });
        std::atomic<bool> running{true};
        const auto start = std::chrono::steady_clock::now();
        publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
            [&script]() -> std::optional<PublishedObject> {
                if (script.empty()) {
                    return std::nullopt;
                }
                PublishedObject next = script.front();
                script.pop_front();
                return next;
            },
            running);
        remover.join();
        const auto took = std::chrono::steady_clock::now() - start;
        ok &= expect(took < std::chrono::seconds(3), "runtime wait-remove: the removal ends the wait, not the timeout");
        ok &= expect(publisher.pathIds() == std::vector<int>{0} && publisher.pathIds(true) == (std::vector<int>{0, 1}),
                     "runtime wait-remove: path b is removed");
    }

    // Runtime relays across a new session (a PAT change calls
    // publishLiveObjects again): a reload between the two calls takes effect
    // in the second, and a moment with no path (every listed relay waits for
    // its old session) does not fail connect().
    {
        PathBook book;
        std::atomic<bool> oldMayEnd{false};
        book.setUp = [&oldMayEnd](int id, TestPath& path) {
            if (id == 0) {
                path.exitGate = &oldMayEnd;
            }
        };
        RedundantPublisher publisher(book.factory(), moq2ts::kPathQueueBytes);
        publisher.setReloadable(true);
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "runtime sessions: connect");
        const auto session = [&](int groups, const std::function<void(int)>& atStep) {
            std::deque<PublishedObject> script;
            for (int group = 0; group < groups; ++group) {
                appendGroup(script, static_cast<std::uint64_t>(group));
            }
            int step = 0;
            std::atomic<bool> running{true};
            return publisher.publishLiveObjects(
                cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
                [&]() -> std::optional<PublishedObject> {
                    atStep(++step);
                    if (script.empty()) {
                        return std::nullopt;
                    }
                    PublishedObject next = script.front();
                    script.pop_front();
                    return next;
                },
                running);
        };
        // First session: remove a (its session closes slowly), then list only
        // a: it waits, so no path is left; connect() still succeeds.
        bool emptyConnected = false;
        session(2, [&](int step) {
            if (step == 3) {
                publisher.applyEndpoints({cfg.moqEndpoints.at(1)});
                publisher.applyEndpoints({cfg.moqEndpoints.at(0)});
                emptyConnected = publisher.pathIds().empty() && publisher.connect(cfg);
                oldMayEnd.store(true);
            }
        });
        ok &= expect(emptyConnected, "runtime sessions: connect() with every relay waiting succeeds");
        // Between the sessions: list a and c. a is the path that waited.
        publisher.applyEndpoints({cfg.moqEndpoints.at(0), QStringLiteral("moqt://c.example:4433")});
        const auto pathFor = [&](const QString& endpoint) -> TestPath* {
            for (const int id : publisher.pathIds()) {
                TestPath* p = book.at(id);
                if (p != nullptr && p->config.moqEndpoint == endpoint) {
                    return p;
                }
            }
            return nullptr;
        };
        const bool second = session(2, [](int) {});
        // Read after the session: a path started by it has its relay set then.
        TestPath* a = pathFor(cfg.moqEndpoints.at(0));
        TestPath* c = pathFor(QStringLiteral("moqt://c.example:4433"));
        ok &= expect(publisher.pathIds().size() == 2, "runtime sessions: relays a and c have paths");
        ok &= expect(second && c != nullptr && names(c->objects).rfind("v0/0 t0 ", 0) == 0,
                     "runtime sessions: relay c, added between sessions, gets the second session from its start");
        ok &= expect(a != nullptr && names(a->objects).find("v1/3") != std::string::npos,
                     "runtime sessions: the path that waited publishes the second session");
    }

    // Runtime relays: a reload restarts a failed path whose relay is still
    // listed, and only that one.
    {
        PathBook book;
        book.setUp = [](int id, TestPath& path) {
            if (id == 0) {
                path.failTimes = 1;
            }
        };
        RedundantPublisher publisher(book.factory(), moq2ts::kPathQueueBytes);
        publisher.setReloadable(true);
        const PublishConfig cfg = twoRelays();
        ok &= expect(publisher.connect(cfg), "runtime revive-listed: connect");
        std::deque<PublishedObject> script;
        for (std::uint64_t group = 0; group < 6; ++group) {
            appendGroup(script, group);
        }
        const std::vector<PublishedObject> sent(script.begin(), script.end());
        std::size_t handed = 0;
        QString line;
        std::atomic<bool> running{true};
        publisher.publishLiveObjects(
            cfg, QStringLiteral("v"), {QStringLiteral("v.timeline")}, QByteArray("{}"),
            [&]() -> std::optional<PublishedObject> {
                waitFor([&] { return book.at(1)->received.load() >= static_cast<int>(handed); });
                if (handed == 2 * 5 + 2) {
                    waitFor([&] { return book.at(0)->publishes.load() == 1 && !book.at(0)->connected(); });
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    line = publisher.applyEndpoints(cfg.moqEndpoints);
                }
                if (script.empty()) {
                    return std::nullopt;
                }
                ++handed;
                PublishedObject next = script.front();
                script.pop_front();
                return next;
            },
            running);
        TestPath* a = book.at(0);
        TestPath* b = book.at(1);
        ok &= expect(line.contains(QStringLiteral("restarted path=0")), "runtime revive-listed: the log names the restart: " +
                                                                           line.toStdString());
        ok &= expect(a->publishes.load() == 2 && names(a->objects).rfind("v3/0 t3 ", 0) == 0,
                     "runtime revive-listed: path a restarts at the next Group: " + names(a->objects));
        ok &= expect(b->publishes.load() == 1 && names(b->objects) == names(sent),
                     "runtime revive-listed: path b is untouched and gets everything");
        // The restarted path's output forgets its failed attempts (for a
        // MoqxrPublisher, its reconnection policy), so that it gets the
        // attempts of a new publish. The healthy path is not restarted.
        ok &= expect(a->restarts.load() == 1 && b->restarts.load() == 0,
                     "runtime revive-listed: only the failed path's output is restarted");
        ok &= expect(publisher.pathIds() == (std::vector<int>{0, 1}), "runtime revive-listed: the ids stay");
    }

    // Runtime relays: removing a path whose stop waits for its relay (the
    // close drain of a relay that does not answer) returns at once. The
    // other path goes on meanwhile, and the stop ends on its own thread.
    {
        PathBook book;
        book.setUp = [](int id, TestPath& path) {
            if (id == 1) {
                path.stopTakes = std::chrono::milliseconds(1500);
            }
        };
        std::chrono::steady_clock::duration applyTook{};
        {
            RedundantPublisher publisher(book.factory(), moq2ts::kPathQueueBytes);
            publisher.setReloadable(true);
            const PublishConfig cfg = twoRelays();
            ok &= expect(publisher.connect(cfg), "runtime slow stop: connect");
            int step = 0;
            int aAfterRemove = -1;
            std::atomic<bool> running{true};
            publisher.publishLiveObjects(
                cfg, QStringLiteral("v"), {}, QByteArray("{}"),
                [&]() -> std::optional<PublishedObject> {
                    ++step;
                    if (step == 5) {
                        const auto start = std::chrono::steady_clock::now();
                        publisher.applyEndpoints({cfg.moqEndpoints.at(0)});
                        applyTook = std::chrono::steady_clock::now() - start;
                    }
                    if (step == 12) {
                        // Path a takes Objects after the removal.
                        waitFor([&] { return book.at(0)->received.load() >= 11; }, 500);
                        aAfterRemove = book.at(0)->received.load();
                    }
                    if (step > 20) {
                        return std::nullopt;
                    }
                    return media(static_cast<std::uint64_t>(step / 4), static_cast<std::uint64_t>(step % 4));
                },
                running);
            ok &= expect(aAfterRemove >= 11, "runtime slow stop: path a goes on after the removal");
            ok &= expect(publisher.pathIds() == std::vector<int>{0}, "runtime slow stop: path b is removed");
        }
        ok &= expect(applyTook < std::chrono::milliseconds(500),
                     "runtime slow stop: the removal returns before the stop ends: " +
                         std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(applyTook).count()) +
                         " ms");
        ok &= expect(book.at(1)->returned.load(), "runtime slow stop: path b's publish has ended");
    }

    // A path restarted by a reload counts its pulls on from its earlier
    // publish, which counted from 0 (MoqxrPublisher's framePublished).
    {
        moq2ts::PublishTotals totals;
        totals.recordPulled(10, 1000);
        totals.startPublish();
        totals.recordPulled(3, 300);
        ok &= expect(totals.pulledObjects() == 13 && totals.pulledBytes() == 1300,
                     "totals: a restarted path keeps its earlier pulls");
    }

    // A reopened queue counts as one that has taken nothing yet, so that the
    // end of the publish gives a restarted path the longer wait.
    {
        PathQueue queue(1 << 20);
        queue.push(media(0, 0));
        queue.pop(std::chrono::milliseconds(0));
        queue.reopen();
        ok &= expect(queue.counters().popped == 0, "queue: reopen() starts the popped count again");
    }

    // An --endpoints-file line: '#' at the start or after a space or a tab
    // starts a comment; a '#' inside a URL stays.
    {
        using moq2ts::endpointsFileLine;
        ok &= expect(endpointsFileLine(QStringLiteral("moqt://127.0.0.1:24433/moq-relay   # primary")) ==
                         QStringLiteral("moqt://127.0.0.1:24433/moq-relay"),
                     "endpoints file: an inline comment after spaces is dropped");
        ok &= expect(endpointsFileLine(QStringLiteral("moqt://a.example:4433\t#b")) ==
                         QStringLiteral("moqt://a.example:4433"),
                     "endpoints file: an inline comment after a tab is dropped");
        ok &= expect(endpointsFileLine(QStringLiteral("  # a relay")).isEmpty() &&
                         endpointsFileLine(QStringLiteral("#moqt://a.example:4433")).isEmpty() &&
                         endpointsFileLine(QStringLiteral("   ")).isEmpty(),
                     "endpoints file: comment and blank lines are empty");
        ok &= expect(endpointsFileLine(QStringLiteral("moqt://a.example:4433/relay#x")) ==
                         QStringLiteral("moqt://a.example:4433/relay#x"),
                     "endpoints file: a '#' inside the URL stays");
    }

    if (ok) {
        std::cout << "redundant publisher tests passed\n";
    }
    return ok ? 0 : 1;
}
