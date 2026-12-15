#include "media/LivePipeline.h"
#include "publish/MoqxrPublisher.h"
#include "ts_test_builder.h"
#include "media/SourceGapLog.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using moq2ts::IMoqOutput;
using moq2ts::PublishConfig;
using moq2ts::PublishedObject;
namespace tb = moq2ts::test;

namespace {
bool expect(bool cond, const std::string& msg) {
    if (!cond) { std::cerr << "FAIL: " << msg << '\n'; return false; }
    return true;
}

const auto kWait = std::chrono::seconds(20);

QByteArray pcrPacket(int pid, std::int64_t pcr, int cc) {
    const std::int64_t base = pcr / 300;
    const int extension = static_cast<int>(pcr % 300);
    QByteArray packet;
    packet.append(char(0x47));
    packet.append(static_cast<char>((pid >> 8) & 0x1F));
    packet.append(static_cast<char>(pid & 0xFF));
    packet.append(static_cast<char>(0x30 | (cc & 0x0F)));
    packet.append(char(7));
    packet.append(char(0x10));
    packet.append(static_cast<char>((base >> 25) & 0xFF));
    packet.append(static_cast<char>((base >> 17) & 0xFF));
    packet.append(static_cast<char>((base >> 9) & 0xFF));
    packet.append(static_cast<char>((base >> 1) & 0xFF));
    packet.append(static_cast<char>(((base & 0x01) << 7) | 0x7E | ((extension >> 8) & 0x01)));
    packet.append(static_cast<char>(extension & 0xFF));
    packet.append(QByteArray(188 - packet.size(), char(0)));
    return packet;
}

struct Program {
    int number;
    int pmtPid;
    int videoPid;
};

// Rounds of 0.1 s of PCR time. Each repeats the PAT, which lists programs, and
// the PMT, the PCR, a PES packet (a random access point unless randomAccess is
// false) and eight more video packets of every program. firstRound continues
// the clock across calls.
QByteArray rounds(const std::vector<Program>& programs, int firstRound, int count, bool randomAccess = true) {
    static int patCc = 0;
    static int pmtCc = 0;
    static int videoCc = 0;
    QList<std::pair<int, int>> pat;
    for (const Program& program : programs) {
        pat.append({program.number, program.pmtPid});
    }
    QByteArray ts;
    for (int round = firstRound; round < firstRound + count; ++round) {
        ts += tb::psiPacket(0, tb::patSection(pat), patCc++ & 0x0F);
        for (const Program& program : programs) {
            ts += tb::psiPacket(program.pmtPid, tb::pmtSection(program.number, program.videoPid, {{0x1B, program.videoPid}}),
                                pmtCc++ & 0x0F);
        }
        for (const Program& program : programs) {
            ts += pcrPacket(program.videoPid, static_cast<std::int64_t>(round) * 2700000, videoCc++ & 0x0F);
            ts += tb::tsPacket(program.videoPid, true, tb::pesHeaderWithPts(static_cast<std::uint64_t>(round) * 9000),
                               videoCc++ & 0x0F, randomAccess ? 0x40 : 0x00);
            for (int k = 0; k < 8; ++k) {
                ts += tb::tsPacket(program.videoPid, false, QByteArray(184, char(k)), videoCc++ & 0x0F);
            }
        }
    }
    return ts;
}

int openWriter(const QString& path) {
    const auto deadline = std::chrono::steady_clock::now() + kWait;
    int fd = -1;
    while (fd < 0 && std::chrono::steady_clock::now() < deadline) {
        fd = ::open(path.toLocal8Bit().constData(), O_WRONLY | O_NONBLOCK);
        if (fd < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    if (fd >= 0) {
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    }
    return fd;
}

void writeAll(int fd, const QByteArray& data) {
    qsizetype done = 0;
    while (done < data.size()) {
        const ssize_t n = ::write(fd, data.constData() + done, data.size() - done);
        if (n <= 0) {
            break;
        }
        done += n;
    }
}

// One publishLiveObjects call: the media track, the catalog it started with,
// and the Objects of the media track.
struct Session {
    QString track;
    QByteArray catalog;
    int mediaObjects = 0;
    int timelineObjects = 0;
    QByteArray lastTimeline;
    qint64 mediaBytes = 0;
};

class TestPublisher final : public IMoqOutput {
public:
    bool connect(const PublishConfig&) override {
        m_connected = true;
        return true;
    }
    bool connected() const override { return m_connected; }
    void stop() override { m_connected = false; }

    bool publishLiveObjects(const PublishConfig&, const QString& mediaTrack, const QStringList&, const QByteArray& catalog,
                            std::function<std::optional<PublishedObject>()> nextObject,
                            std::atomic<bool>& running) override {
        Session session;
        session.track = mediaTrack;
        session.catalog = catalog;
        while (running.load(std::memory_order_acquire)) {
            std::optional<PublishedObject> object = nextObject();
            if (!object.has_value()) {
                break;
            }
            if (object->trackName == mediaTrack) {
                ++session.mediaObjects;
                session.mediaBytes += object->payload.size();
                if (session.mediaObjects == 1 && onFirstMedia) {
                    std::exchange(onFirstMedia, nullptr)();
                }
            } else if (object->trackName == mediaTrack + QStringLiteral(".timeline")) {
                ++session.timelineObjects;
                session.lastTimeline = object->payload;
            }
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sessions.push_back(std::move(session));
        return true;
    }

    std::vector<Session> sessions() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_sessions;
    }

    // Runs once, at the first media Object of the first session.
    std::function<void()> onFirstMedia;

private:
    bool m_connected = false;
    mutable std::mutex m_mutex;
    std::vector<Session> m_sessions;
};

QJsonObject mediaTrack(const QByteArray& catalog, const QString& name) {
    for (const QJsonValue& track : QJsonDocument::fromJson(catalog).object().value(QStringLiteral("tracks")).toArray()) {
        if (track.toObject().value(QStringLiteral("name")).toString() == name) {
            return track.toObject();
        }
    }
    return {};
}

int timelineTrackCount(const QByteArray& catalog) {
    int count = 0;
    for (const QJsonValue& track : QJsonDocument::fromJson(catalog).object().value(QStringLiteral("tracks")).toArray()) {
        count += track.toObject().value(QStringLiteral("packaging")).toString() == QLatin1String("mediatimeline") ? 1 : 0;
    }
    return count;
}

int trackCount(const QByteArray& catalog) {
    int count = 0;
    for (const QJsonValue& track : QJsonDocument::fromJson(catalog).object().value(QStringLiteral("tracks")).toArray()) {
        count += track.toObject().value(QStringLiteral("packaging")).toString() == QLatin1String("mpeg2ts") ? 1 : 0;
    }
    return count;
}

// What LivePipeline::stats reported, in order: the media Objects and bytes.
struct StatsReading {
    std::int64_t objects = 0;
    std::int64_t bytes = 0;
};

// Runs an unmodified live publish of data through a FIFO. With a pace, the
// writer sends paceBytes at a time, pace apart. statsOut, if given, receives
// every stats() reading.
std::vector<Session> publish(const QString& fifo, const QByteArray& data,
                             const std::function<void(PublishConfig&)>& adjust = {},
                             qsizetype paceBytes = 0, std::chrono::milliseconds pace = {},
                             std::function<void()> onFirstMedia = {},
                             std::vector<StatsReading>* statsOut = nullptr) {
    ::mkfifo(fifo.toLocal8Bit().constData(), 0600);
    std::thread writer([&] {
        const int fd = openWriter(fifo);
        if (fd >= 0) {
            const qsizetype chunk = paceBytes > 0 ? paceBytes : data.size();
            for (qsizetype offset = 0; offset < data.size(); offset += chunk) {
                writeAll(fd, data.mid(offset, chunk));
                std::this_thread::sleep_for(pace);
            }
            ::close(fd);
        }
    });
    TestPublisher publisher;
    publisher.onFirstMedia = std::move(onFirstMedia);
    PublishConfig cfg;
    cfg.moqEndpoint = QStringLiteral("mock://local");
    cfg.videoSource = fifo;
    cfg.transparentMode = true;
    cfg.fragmentDurationMs = 0;
    cfg.targetSegmentBytes = 4 * 188;
    if (adjust) {
        adjust(cfg);
    }
    publisher.connect(cfg);
    moq2ts::LivePipeline pipeline;
    std::mutex statsMutex;
    if (statsOut != nullptr) {
        QObject::connect(&pipeline, &moq2ts::LivePipeline::stats, &pipeline,
                         [&](int64_t objects, int64_t bytes, int64_t) {
                             std::lock_guard<std::mutex> lock(statsMutex);
                             statsOut->push_back({objects, bytes});
                         },
                         Qt::DirectConnection);
    }
    pipeline.start(cfg, &publisher);
    const auto deadline = std::chrono::steady_clock::now() + kWait;
    while (pipeline.running() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    pipeline.stop();
    writer.join();
    return publisher.sessions();
}
}  // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN);
    bool ok = true;
    QTemporaryDir dir;
    const Program one{1, 0x1000, 0x100};
    const Program two{2, 0x1100, 0x200};

    // The single program changes its number: a new session with a new
    // unmodified-program track for program 2, and the old track is not in it.
    {
        const QByteArray data = rounds({one}, 0, 40) + rounds({two}, 40, 40);
        const std::vector<Session> sessions = publish(dir.filePath("renumber.fifo"), data);
        if (expect(sessions.size() == 2, "renumber: two sessions")) {
            ok &= expect(sessions[0].track == "program-1", "renumber: first track program-1");
            ok &= expect(mediaTrack(sessions[0].catalog, "program-1").value("mpeg2tsProgramNumber").toInt() == 1,
                         "renumber: first track is program 1");
            ok &= expect(sessions[0].mediaObjects > 0, "renumber: first session publishes");
            ok &= expect(sessions[1].track == "program-2", "renumber: second track program-2");
            const QJsonObject track = mediaTrack(sessions[1].catalog, "program-2");
            ok &= expect(track.value("mpeg2tsMode").toString() == "unmodified-program", "renumber: unmodified-program");
            ok &= expect(track.value("mpeg2tsProgramNumber").toInt() == 2, "renumber: new track is program 2");
            ok &= expect(trackCount(sessions[1].catalog) == 1 && mediaTrack(sessions[1].catalog, "program-1").isEmpty(),
                         "renumber: the old track is gone from the new catalog");
            ok &= expect(sessions[1].mediaObjects > 0, "renumber: second session publishes");
        }
    }

    // stats() counts up across the sessions: the second session goes on from
    // the totals of the first instead of starting again at 0, so that
    // moq_publisher_media_objects_total and _bytes_total never go down.
    {
        std::vector<StatsReading> readings;
        const QByteArray data = rounds({one}, 0, 40) + rounds({two}, 40, 40);
        const std::vector<Session> sessions = publish(dir.filePath("totals.fifo"), data, {}, 0,
                                                      std::chrono::milliseconds(0), {}, &readings);
        if (expect(sessions.size() == 2, "totals: two sessions") && expect(!readings.empty(), "totals: readings")) {
            bool rising = true;
            for (std::size_t i = 1; i < readings.size(); ++i) {
                rising &= readings[i].objects == readings[i - 1].objects + 1 &&
                          readings[i].bytes > readings[i - 1].bytes;
            }
            ok &= expect(rising, "totals: every reading is one Object more than the one before");
            const std::int64_t mediaObjects = sessions[0].mediaObjects + sessions[1].mediaObjects;
            const std::int64_t mediaBytes = sessions[0].mediaBytes + sessions[1].mediaBytes;
            ok &= expect(readings.back().objects == mediaObjects,
                         "totals: the last reading counts both sessions' media Objects, " +
                             std::to_string(readings.back().objects) + " vs " + std::to_string(mediaObjects));
            ok &= expect(readings.back().bytes == mediaBytes,
                         "totals: the last reading counts both sessions' media bytes, " +
                             std::to_string(readings.back().bytes) + " vs " + std::to_string(mediaBytes));
        }
    }

    // The PAT lists a second program: the new track is an unmodified multiplex.
    {
        const QByteArray data = rounds({one}, 0, 40) + rounds({one, two}, 40, 40);
        const std::vector<Session> sessions = publish(dir.filePath("second.fifo"), data);
        if (expect(sessions.size() == 2, "second program: two sessions")) {
            ok &= expect(sessions[1].track.startsWith("mux-2"), "second program: multiplex track mux-2");
            const QJsonObject track = mediaTrack(sessions[1].catalog, sessions[1].track);
            ok &= expect(track.value("mpeg2tsMode").toString() == "unmodified-multiplex", "second program: unmodified-multiplex");
            ok &= expect(trackCount(sessions[1].catalog) == 1, "second program: one mpeg2ts track");
            ok &= expect(sessions[1].mediaObjects > 0, "second program: second session publishes");
        }
    }

    // SRT ingest records gaps at their offset in the pipe. A gap 20 rounds into
    // the program-2 part, recorded while session 1 publishes (as while the next
    // session waits for a subscriber), is where session 2 starts: it publishes
    // the 20 rounds after the gap.
    {
        constexpr qint64 round = 12 * 188;
        auto gaps = std::make_shared<moq2ts::SourceGapLog>();
        const QByteArray data = rounds({one}, 0, 40) + rounds({two}, 40, 40);
        const std::vector<Session> sessions = publish(
            dir.filePath("gap.fifo"), data, [&](PublishConfig& cfg) { cfg.sourceGaps = gaps; },
            0, std::chrono::milliseconds(0), [&] { gaps->record(static_cast<std::uint64_t>(60 * round)); });
        ok &= expect(sessions.size() == 2, "gap after restart: two sessions");
        if (sessions.size() == 2) {
            ok &= expect(sessions[1].mediaBytes >= 19 * round && sessions[1].mediaBytes <= 20 * round,
                         "gap after restart: session 2 publishes the 20 rounds after the gap, not " +
                             std::to_string(sessions[1].mediaBytes) + " bytes");
        }
    }

    // The PAT changes in what session 1 read ahead while it looked for a random
    // access point. Session 2 publishes what session 1 read but did not use.
    {
        constexpr qint64 round = 12 * 188;
        const QByteArray data = rounds({one}, 0, 5, false) + rounds({two}, 5, 40);
        const std::vector<Session> sessions = publish(dir.filePath("read-ahead.fifo"), data);
        ok &= expect(sessions.size() == 2, "read-ahead: two sessions");
        if (sessions.size() == 2) {
            ok &= expect(sessions[1].mediaBytes >= 39 * round,
                         "read-ahead: session 2 publishes the program-2 rounds, not " +
                             std::to_string(sessions[1].mediaBytes) + " bytes");
        }
    }

    // No PAT change: one session, as before.
    {
        const std::vector<Session> sessions = publish(dir.filePath("steady.fifo"), rounds({one}, 0, 60));
        ok &= expect(sessions.size() == 1 && sessions[0].track == "program-1", "steady: one session, program-1");
    }

    // The media timeline: the catalog declares the accessible window, which
    // the timeline is trimmed to; the window and the track can be turned off.
    {
        const QByteArray data = rounds({one}, 0, 40);
        const std::vector<Session> byDefault = publish(dir.filePath("timeline-default.fifo"), data);
        if (expect(byDefault.size() == 1, "timeline: one session")) {
            ok &= expect(mediaTrack(byDefault[0].catalog, "program-1").value("accessibleWindowTime").toInt() == 300000,
                         "timeline: the default window is 300 s");
            ok &= expect(timelineTrackCount(byDefault[0].catalog) == 1, "timeline: the track is published");
            ok &= expect(byDefault[0].timelineObjects > 0, "timeline: the publish path sends timeline Objects");
        }
        const std::vector<Session> unbounded = publish(dir.filePath("timeline-unbounded.fifo"), data,
                                                       [](PublishConfig& cfg) { cfg.accessibleWindowMs = 0; });
        if (expect(unbounded.size() == 1, "unbounded: one session")) {
            ok &= expect(!mediaTrack(unbounded[0].catalog, "program-1").contains("accessibleWindowTime"),
                         "unbounded: no window declared");
        }
        const std::vector<Session> none = publish(dir.filePath("timeline-none.fifo"), data,
                                                  [](PublishConfig& cfg) { cfg.timelineTrack = false; });
        if (expect(none.size() == 1, "no timeline: one session")) {
            ok &= expect(timelineTrackCount(none[0].catalog) == 0, "no timeline: no mediatimeline track");
            ok &= expect(none[0].mediaObjects > 0, "no timeline: the media still publishes");
            ok &= expect(none[0].timelineObjects == 0, "no timeline: no timeline Object is sent");
        }
        // The publish path trims the timeline to the window: one Group per
        // round, written 30 ms apart, against a 100 ms window.
        constexpr qsizetype round = 12 * 188;
        const std::vector<Session> windowed = publish(dir.filePath("timeline-window.fifo"), data,
                                                      [](PublishConfig& cfg) { cfg.accessibleWindowMs = 100; },
                                                      round, std::chrono::milliseconds(30));
        ok &= expect(windowed.size() == 1, "window: one session");
        if (windowed.size() == 1) {
            const qsizetype records = QJsonDocument::fromJson(windowed[0].lastTimeline).array().size();
            ok &= expect(windowed[0].timelineObjects >= 30, "window: a timeline Object per Group");
            ok &= expect(records >= 1 && records <= 15,
                         "window: the last timeline Object holds the records of the window, not " +
                             std::to_string(records));
        }
    }

    return ok ? 0 : 1;
}
