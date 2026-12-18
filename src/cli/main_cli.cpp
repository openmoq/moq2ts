// Headless MSFTS publisher CLI.
//
// Reuses the exact streaming core the GUI drives (LivePipeline + MoqxrPublisher)
// but under a QCoreApplication, so it runs on a Linux server with no display. It
// accepts a seekable .ts file or a live stream (FIFO / /dev/stdin) as its source
// and publishes draft-gregoire-moq-msfts objects to a MOQ relay.

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <memory>
#include <set>
#include <thread>

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QTimer>

#ifdef MOQ2TS_HAS_SRT
#include <unistd.h>

#include "media/SrtSource.h"
#endif
#include "media/SourceGapLog.h"

#include "app/PublishConfig.h"
#include "app/PublisherMetrics.h"
#include "cli/EndpointsFile.h"
#include "publish/EndpointLog.h"
#include "media/LivePipeline.h"
#include "publish/MoqxrPublisher.h"
#include "publish/RedundantPublisher.h"

#ifdef MOQ2TS_HAS_MPTS
#include "app/PublisherSpec.h"
#include "media/MptsPipeline.h"
#endif

#ifdef MOQ2TS_HAS_METRICS_SERVER
#include <QHostAddress>

#include "app/MetricsServer.h"
#endif

namespace {

// Set from the async signal handler; polled by a QTimer on the Qt thread because a
// raw signal handler cannot safely call Qt methods.
std::atomic<bool> g_interrupted{false};

void handleSignal(int) {
    g_interrupted.store(true, std::memory_order_release);
}

// SIGHUP with --endpoints-file: reread the file. Polled as g_interrupted is.
std::atomic<bool> g_reload{false};

#ifdef SIGHUP
void handleReload(int) {
    g_reload.store(true, std::memory_order_release);
}
#endif

void logLine(std::FILE* stream, const char* tag, const QString& message) {
    std::fprintf(stream, "[%s] %s\n", tag, message.toLocal8Bit().constData());
    std::fflush(stream);
}

// The relays of an --endpoints-file: one URL per line; blank lines are
// skipped, and '#' starts a comment (see endpointsFileLine). Empty, with
// error set, when the file cannot be read, lists no relay, lists one twice,
// or lists a URL that a publish would refuse.
QStringList readEndpointsFile(const QString& path, QString* error) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        *error = QStringLiteral("Cannot read the endpoints file %1.").arg(path);
        return {};
    }
    QStringList endpoints;
    for (const QByteArray& raw : file.readAll().split('\n')) {
        const QString line = moq2ts::endpointsFileLine(QString::fromUtf8(raw));
        if (line.isEmpty()) {
            continue;
        }
        // A line that is not a relay URL makes the whole file unusable.
        static const char* const kSchemes[] = {"moqt://", "https://", "http://", "mock://"};
        if (std::none_of(std::begin(kSchemes), std::end(kSchemes),
                         [&line](const char* scheme) { return line.startsWith(QLatin1String(scheme)); })) {
            *error = QStringLiteral("The endpoints file %1 has a line that is not a relay URL: %2").arg(path, moq2ts::endpointForLog(line));
            return {};
        }
        // So does a relay URL that the publish would refuse, before any
        // relay changes.
        const QString unusable = moq2ts::endpointError(line);
        if (!unusable.isEmpty()) {
            *error = QStringLiteral("The endpoints file %1 has a relay URL that cannot be used: %2 (%3).")
                         .arg(path, moq2ts::endpointForLog(line), unusable);
            return {};
        }
        if (endpoints.contains(line)) {
            *error = QStringLiteral("The endpoints file %1 names %2 twice.").arg(path, moq2ts::endpointForLog(line));
            return {};
        }
        endpoints << line;
    }
    if (endpoints.isEmpty()) {
        *error = QStringLiteral("The endpoints file %1 names no relay.").arg(path);
    }
    return endpoints;
}

// Several relays, or an --endpoints-file (reloadable): the composite output,
// with its errors and connection states logged as those of a MoqxrPublisher
// are. Null for one --endpoint, which keeps the MoqxrPublisher alone.
std::unique_ptr<moq2ts::RedundantPublisher> makeRedundantPublisher(QCoreApplication& app, const moq2ts::PublishConfig& cfg,
                                                                  std::atomic<bool>& failed, bool reloadable = false) {
    if (!moq2ts::RedundantPublisher::needed(cfg) && !reloadable) {
        return nullptr;
    }
    // One set of credentials serves every relay, so the token goes to all of them.
    if (!cfg.authToken.isEmpty() || !cfg.authTokenFile.isEmpty()) {
        logLine(stderr, "warn", QStringLiteral("The authorization token is sent to each of the %1 relays.")
                                    .arg(cfg.moqEndpoints.size()));
    }
    auto redundant = std::make_unique<moq2ts::RedundantPublisher>();
    redundant->setReloadable(reloadable);
    QObject::connect(redundant.get(), &moq2ts::RedundantPublisher::publishError, &app, [&failed](const QString& m) {
        failed.store(true, std::memory_order_release);
        logLine(stderr, "error", m);
    });
    QObject::connect(redundant.get(), &moq2ts::RedundantPublisher::connectionStateChanged, &app,
                     [](bool, const QString& m) { logLine(stderr, "conn", m); });
    return redundant;
}

// Prints "[ready] namespace accepted" on stdout, once per relay, when the relay
// accepts the namespace, so that a supervisor can tell that publishing has
// started. A relay that accepts again after a reconnection is not reported
// again; a path added at run time is reported once it is accepted. With
// several relays, it also prints "[conn] path=N up" or "[conn] path=N down"
// each time a path changes state, so that a supervisor does not wait for the
// next [stats] line. Called from the poll timer; one relay is a single
// MoqxrPublisher.
class ReadyReporter {
public:
    ReadyReporter(const moq2ts::MoqxrPublisher& publisher, moq2ts::RedundantPublisher* redundant)
        : m_publisher(publisher),
          m_redundant(redundant) {}

    void poll() {
        if (m_redundant == nullptr) {
            if (!m_single && m_publisher.namespaceAccepted()) {
                m_single = true;
                std::fprintf(stdout, "[ready] namespace accepted\n");
                std::fflush(stdout);
            }
            return;
        }
        for (const int path : m_redundant->pathIds()) {
            const std::optional<bool> change = m_redundant->observePathState(path);
            if (change.has_value()) {
                std::fprintf(stdout, "[conn] path=%d %s\n", path, *change ? "up" : "down");
                std::fflush(stdout);
            }
        }
        for (const int path : m_redundant->pathIds()) {
            if (m_reported.count(path) != 0 || !m_redundant->pathNamespaceAccepted(path)) {
                continue;
            }
            m_reported.insert(path);
            std::fprintf(stdout, "[ready] path=%d namespace accepted\n", path);
            std::fflush(stdout);
        }
    }

private:
    const moq2ts::MoqxrPublisher& m_publisher;
    moq2ts::RedundantPublisher* m_redundant;
    bool m_single = false;
    std::set<int> m_reported;
};

// One line per relay path, tagged [stats] or [final]; the [final] lines
// include the paths removed at run time.
void printPathLines(const char* tag, moq2ts::RedundantPublisher& redundant, bool final) {
    for (const int path : redundant.pathIds(final)) {
        const QString fields = final ? redundant.pathFinalFields(path) : redundant.pathStatsFields(path);
        std::fprintf(stdout, "[%s] %s\n", tag, qUtf8Printable(fields));
    }
    std::fflush(stdout);
}

// Where --metrics-port (or "metrics" in a --config file) asks for the
// /metrics endpoint. port 0: none.
struct MetricsEndpoint {
    QString address = QStringLiteral("127.0.0.1");
    int port = 0;
};

// The /metrics and /info endpoint, on the main thread, where scrapes are
// answered inside app.exec(). A port that cannot be opened (one in use) is
// logged once and tried again every kRetryIntervalMs: the channel stays on air,
// monitoring sees the target down meanwhile, and the endpoint comes up without
// a restart once the port is free.
class MetricsEndpointRunner {
public:
    static constexpr int kRetryIntervalMs = 5000;

    MetricsEndpointRunner(MetricsEndpoint endpoint, const moq2ts::PublisherMetrics& metrics)
        : m_endpoint(std::move(endpoint)),
          m_metrics(metrics) {}

    // Opens the endpoint, or does nothing when no port is set. False, after
    // logging it, for a setting that can never work: an address that is not
    // one, or a build without the endpoint.
    bool start() {
        if (!enabled()) {
            return true;
        }
#ifdef MOQ2TS_HAS_METRICS_SERVER
        if (m_endpoint.address.compare(QStringLiteral("localhost"), Qt::CaseInsensitive) == 0) {
            m_address = QHostAddress(QHostAddress::LocalHost);
        } else if (!m_address.setAddress(m_endpoint.address)) {
            logLine(stderr, "error", QStringLiteral("--metrics-address %1 is not an IP address.").arg(m_endpoint.address));
            return false;
        }
        const moq2ts::PublisherMetrics& metrics = m_metrics;
        m_server = std::make_unique<moq2ts::MetricsServer>(moq2ts::MetricsServer::Handlers{
            .metrics = [&metrics](bool omitMetadata) {
                return moq2ts::renderPrometheusMetrics(metrics.collect(), omitMetadata);
            },
            .info = [&metrics] { return moq2ts::renderMetricsInfo(metrics.collect()); },
        });
        if (listen()) {
            return true;
        }
        logLine(stderr, "error", QStringLiteral("Cannot open the metrics endpoint on %1:%2: %3. Publishing without it; "
                                                "trying again every %4 s.")
                                     .arg(m_endpoint.address)
                                     .arg(m_endpoint.port)
                                     .arg(m_server->errorString())
                                     .arg(kRetryIntervalMs / 1000));
        m_retry.setInterval(kRetryIntervalMs);
        QObject::connect(&m_retry, &QTimer::timeout, m_server.get(), [this] {
            if (listen()) {
                m_retry.stop();
            }
        });
        m_retry.start();
        return true;
#else
        logLine(stderr, "error", QStringLiteral("This build has no metrics endpoint (Qt Network was not found when it "
                                                "was configured)."));
        return false;
#endif
    }

    // Whether a port was asked for. The metrics are then sampled whether the
    // endpoint is up or not, so that its first scrape after a retry has every
    // count since the start.
    bool enabled() const { return m_endpoint.port != 0; }

private:
#ifdef MOQ2TS_HAS_METRICS_SERVER
    bool listen() {
        if (!m_server->listen(m_address, static_cast<quint16>(m_endpoint.port))) {
            return false;
        }
        logLine(stderr, "metrics", QStringLiteral("Serving /metrics and /info on http://%1:%2")
                                       .arg(m_endpoint.address.contains(QLatin1Char(':'))
                                                ? QLatin1Char('[') + m_endpoint.address + QLatin1Char(']')
                                                : m_endpoint.address)
                                       .arg(m_server->port()));
        return true;
    }
#endif

    MetricsEndpoint m_endpoint;
    // Read by the endpoint only (unused in a build without one).
    [[maybe_unused]] const moq2ts::PublisherMetrics& m_metrics;
#ifdef MOQ2TS_HAS_METRICS_SERVER
    QHostAddress m_address;
    std::unique_ptr<moq2ts::MetricsServer> m_server;
    QTimer m_retry;
#endif
};

#ifdef MOQ2TS_HAS_SRT
// SRT ingest into a pipe: a receive thread writes the TS it receives to the
// write end, and the pipeline reads readPath(). stop() and the destructor stop
// and join the thread, then close the socket and the read end; the destructor
// also shuts the SRT library down. Each step is guarded, so running twice is
// harmless. Declare it before the publisher and the pipeline, so it outlives
// them on every exit path: srt_startup() happens inside connect()/listen(),
// and leaving it unpaired crashes in libsrt's exit-time destructors.
class SrtIngest {
public:
    SrtIngest() = default;
    SrtIngest(const SrtIngest&) = delete;
    SrtIngest& operator=(const SrtIngest&) = delete;
    ~SrtIngest() {
        stop();
        moq2ts::SrtSource::shutdown();
    }

    // Connects out (caller) or binds (listener), opens the pipe, and starts
    // the receive thread. After a drop the stream resumes at a random access
    // point on resyncPid when it is set and >= 0, and gaps records where it
    // skipped ahead. Returns an empty string on success, the error otherwise.
    QString start(const moq2ts::SrtSource::Config& cfg, std::shared_ptr<std::atomic<int>> resyncPid,
                  std::shared_ptr<moq2ts::SourceGapLog> gaps) {
        const bool listener = cfg.mode == moq2ts::SrtSource::Config::Mode::Listener;
        const QString err = listener ? moq2ts::SrtSource::listen(cfg, m_sock) : moq2ts::SrtSource::connect(cfg, m_sock);
        if (!err.isEmpty()) {
            return err;
        }
        int fds[2] = {-1, -1}; // [0]=read, [1]=write
        if (::pipe(fds) != 0) {
            return QStringLiteral("Failed to create pipe for SRT: %1").arg(strerror(errno));
        }
        m_readFd = fds[0];
        m_thread = std::make_unique<std::thread>(
            [sock = m_sock, listener, writeFd = fds[1], stop = &m_stop, resyncPid, gaps, linkStats = &m_linkStats]() {
                if (listener) {
                    moq2ts::SrtSource::listenLoop(sock, writeFd, *stop, resyncPid.get(), gaps.get(), linkStats);
                } else {
                    moq2ts::SrtSource::receiveLoop(sock, writeFd, *stop, resyncPid.get(), gaps.get(), nullptr,
                                                   linkStats);
                }
                ::close(writeFd); // close write end to signal EOF to reader
            });
        return {};
    }

    // The read end of the pipe, as a path the pipeline opens.
    QString readPath() const { return QStringLiteral("/dev/fd/%1").arg(m_readFd); }

    // The SRT link figures of the current connection, none without one.
    std::optional<moq2ts::SrtSource::LinkStats> linkStats() const { return m_linkStats.load(); }

    // For /metrics: the link of the current connection, the packet counts of
    // every connection, and what the receive ring discarded.
    moq2ts::SrtMetrics metrics() const {
        moq2ts::SrtMetrics out;
        if (const auto link = m_linkStats.load()) {
            out.connected = true;
            out.rttSeconds = link->rttMs / 1000.0;
            out.bufferSeconds = static_cast<double>(link->bufferMs) / 1000.0;
        }
        const moq2ts::SrtSource::LinkTotals totals = m_linkStats.totals();
        out.packetsReceived = static_cast<std::uint64_t>(totals.received);
        out.packetsLost = static_cast<std::uint64_t>(totals.lost);
        out.packetsRetransmitted = static_cast<std::uint64_t>(totals.retransmitted);
        out.packetsDropped = static_cast<std::uint64_t>(totals.dropped);
        out.ringDroppedBytes = m_linkStats.ringDroppedBytes();
        return out;
    }

    void stop() {
        m_stop.store(true, std::memory_order_release);
        // The receive thread must be gone before srt_cleanup() tears down libsrt.
        if (m_thread && m_thread->joinable()) {
            m_thread->join();
        }
        if (m_sock >= 0) {
            moq2ts::SrtSource::close(m_sock);
            m_sock = -1;
        }
        if (m_readFd >= 0) {
            ::close(m_readFd);
            m_readFd = -1;
        }
    }

private:
    std::atomic<bool> m_stop{false};
    moq2ts::SrtSource::LinkStatsSnapshot m_linkStats;
    std::unique_ptr<std::thread> m_thread;
    int m_sock = -1;
    int m_readFd = -1;
};
#endif  // MOQ2TS_HAS_SRT

#ifdef MOQ2TS_HAS_MPTS
// --config: publishes the programs of one live multi-program source as
// per-program tracks (draft "Per-Program") in one session, as the JSON
// configuration at path states (see PublisherSpec.h).
int runConfig(QCoreApplication& app, const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        logLine(stderr, "error", QStringLiteral("Cannot open the configuration %1: %2").arg(path, file.errorString()));
        return 1;
    }
    moq2ts::PublisherSpec spec;
    QString specError;
    if (!moq2ts::parsePublisherSpec(file.readAll(), &spec, &specError)) {
        logLine(stderr, "error", QStringLiteral("%1: %2").arg(path, specError));
        return 2;
    }
    moq2ts::MptsConfig mpts;
    mpts.sourcePath = spec.sourcePath;
    mpts.programs = spec.programs;
    mpts.targetSegmentBytes = spec.segmentBytes;
    mpts.strictStart = spec.strictStart;

    const bool useSrt = !spec.srt.mode.isEmpty();
    moq2ts::PublisherMetrics metrics(spec.relay, MOQ2TS_VERSION, "mpts");
#ifndef MOQ2TS_HAS_SRT
    if (useSrt) {
        logLine(stderr, "error",
                QStringLiteral("This build has no SRT support (libsrt was not found when it was "
                               "configured, or the platform is unsupported). Use an \"ingest\" "
                               "\"path\" (a FIFO) instead."));
        return 2;
    }
#else
    SrtIngest srtIngest;
    if (useSrt) {
        const bool listener = spec.srt.mode == QStringLiteral("listener");
        moq2ts::SrtSource::Config srtCfg;
        srtCfg.mode = listener ? moq2ts::SrtSource::Config::Mode::Listener : moq2ts::SrtSource::Config::Mode::Caller;
        srtCfg.host = spec.srt.host.toStdString();
        srtCfg.port = static_cast<uint16_t>(spec.srt.port);
        srtCfg.latencyMs = spec.srt.latencyMs;
        logLine(stderr, "srt", QStringLiteral("%1 srt://%2:%3 (latency=%4ms)...")
                                   .arg(listener ? QStringLiteral("Listener: waiting for a caller on")
                                                 : QStringLiteral("Caller: connecting to"),
                                        spec.srt.host)
                                   .arg(spec.srt.port)
                                   .arg(spec.srt.latencyMs));
        // Every program starts a Group where the receive thread skipped ahead.
        auto sourceGaps = std::make_shared<moq2ts::SourceGapLog>();
        // No resync PID: no one program's PID suits every program, so after a
        // drop the ring resumes at the newest random access point of any PID,
        // and each program then drops to its own next random access point.
        const QString err = srtIngest.start(srtCfg, nullptr, sourceGaps);
        if (!err.isEmpty()) {
            logLine(stderr, "error", err);
            return 1;
        }
        mpts.sourcePath = srtIngest.readPath();
        mpts.sourceGaps = sourceGaps;
        metrics.setSrtSource([&srtIngest] { return srtIngest.metrics(); });
        metrics.setGapSource([sourceGaps] { return sourceGaps->recordedCount(); });
    }
#endif  // MOQ2TS_HAS_SRT
    MetricsEndpointRunner metricsEndpoint(MetricsEndpoint{spec.metrics.address, spec.metrics.port}, metrics);
    if (!metricsEndpoint.start()) {
        return 1;
    }

    std::atomic<bool> failed{false};
    moq2ts::MoqxrPublisher publisher;
    const std::unique_ptr<moq2ts::RedundantPublisher> redundant = makeRedundantPublisher(app, spec.relay, failed);
    moq2ts::IMoqOutput* output = redundant ? static_cast<moq2ts::IMoqOutput*>(redundant.get()) : &publisher;
    moq2ts::MptsPipeline pipeline;

    QObject::connect(&pipeline, &moq2ts::MptsPipeline::status, &app, [](const QString& m) {
        logLine(stderr, "status", m);
    });
    // moq_publisher_media_objects_total and _bytes_total: emitted from the
    // publish thread, hence direct.
    QObject::connect(&pipeline, &moq2ts::MptsPipeline::mediaTotals, &app,
                     [&metrics](qint64 objects, qint64 bytes) { metrics.setMediaTotals(objects, bytes); },
                     Qt::DirectConnection);
    QObject::connect(&pipeline, &moq2ts::MptsPipeline::error, &app, [&failed](const QString& m) {
        failed.store(true, std::memory_order_release);
        logLine(stderr, "error", m);
    });
    // A read error of one program ends that program's track only; it still
    // makes the exit code 1.
    QObject::connect(&pipeline, &moq2ts::MptsPipeline::programEnded, &app, [&failed](int, const QString& m) {
        failed.store(true, std::memory_order_release);
        logLine(stderr, "error", m);
    });
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::publishError, &app, [&failed](const QString& m) {
        failed.store(true, std::memory_order_release);
        logLine(stderr, "error", m);
    });
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::connectionStateChanged, &app,
                     [](bool, const QString& m) { logLine(stderr, "conn", m); });
    // What the publisher pulled and what moqxr sent, for the line printed at
    // exit (written from the publish thread, hence direct).
    auto publishTotals = std::make_shared<moq2ts::PublishTotals>();
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::framePublished, &app,
                     [publishTotals](const QString&, int64_t bytes, int64_t objects) {
                         publishTotals->recordPulled(objects, bytes);
                     },
                     Qt::DirectConnection);
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::sentTotals, &app,
                     [publishTotals](int64_t objects, int64_t bytes) { publishTotals->recordSent(objects, bytes); },
                     Qt::DirectConnection);

    if (!output->connect(spec.relay)) {
        logLine(stderr, "error", QStringLiteral("Could not open MOQ publish session."));
        return 1;
    }
    // The metrics follow the publish only when the endpoint was asked for:
    // otherwise each Object would pay for a lock and a map lookup for nothing.
    if (metricsEndpoint.enabled()) {
        metrics.watch(publisher, redundant.get());
    }
    pipeline.start(spec.relay, mpts, output);

    // As in main(): poll for SIGINT/SIGTERM and for the end of every program.
    // Local, so it cannot fire after the pipeline it reads has gone.
    ReadyReporter ready(publisher, redundant.get());
    QTimer poll;
    poll.setInterval(200);
    QObject::connect(&poll, &QTimer::timeout, &app, [&]() {
        ready.poll();
        if (metricsEndpoint.enabled()) {
            metrics.sample();
        }
        if (g_interrupted.load(std::memory_order_acquire)) {
            logLine(stderr, "status", QStringLiteral("Interrupted; stopping."));
            app.quit();
            return;
        }
        if (!pipeline.running()) {
            app.quit();
        }
    });
    poll.start();

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&]() {
        // The publisher first: it ends a publish that waits for a subscriber,
        // which MptsPipeline::stop() leaves to its caller.
        output->stop();
        pipeline.stop();
#ifdef MOQ2TS_HAS_SRT
        srtIngest.stop();
#endif  // MOQ2TS_HAS_SRT
        if (redundant) {
            // The totals are summed over the relays; one line per relay follows.
            std::fprintf(stdout, "[final] %s\n", qUtf8Printable(redundant->finalFields()));
            printPathLines("final", *redundant, true);
            return;
        }
        std::fprintf(stdout, "[final] %s\n", qUtf8Printable(publishTotals->finalFields()));
        std::fflush(stdout);
    });

    const int rc = app.exec();
    return (rc != 0 || failed.load(std::memory_order_acquire)) ? 1 : 0;
}
#endif  // MOQ2TS_HAS_MPTS

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    // int64_t is not a built-in Qt metatype; LivePipeline::stats and
    // MoqxrPublisher::framePublished are emitted from the worker thread, so their
    // connections are queued and would be dropped without this registration.
    qRegisterMetaType<int64_t>("int64_t");
    QCoreApplication::setOrganizationName(QStringLiteral("moq2ts"));
    QCoreApplication::setApplicationName(QStringLiteral("moq2ts-cli"));
    QCoreApplication::setApplicationVersion(QStringLiteral(MOQ2TS_VERSION));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Headless MSFTS (MPEG-TS over MOQ) publisher. Reads a .ts file, a\n"
                       "live stream (FIFO / /dev/stdin), or a live SRT feed, and publishes\n"
                       "to a MOQ relay."));
    parser.addHelpOption();
    parser.addVersionOption();

    const auto addValue = [&parser](const QString& name, const QString& desc,
                                    const QString& valueName, const QString& def = QString()) {
        parser.addOption(QCommandLineOption(name, desc, valueName, def));
    };

    // Session.
    addValue(QStringLiteral("endpoint"), QStringLiteral("MOQ relay endpoint (mock://... for mock builds). Give it "
                                                        "twice to publish the same Objects to two relays."),
             QStringLiteral("url"), QStringLiteral("mock://local"));
    addValue(QStringLiteral("endpoints-file"),
             QStringLiteral("File of MOQ relay endpoints, one per line ('#' at the start of a line or "
                            "after a space starts a comment), in place of --endpoint. SIGHUP rereads it: a "
                            "relay added gets a new session, a relay removed loses its own, and the other "
                            "sessions go on."),
             QStringLiteral("path"));
    addValue(QStringLiteral("namespace"), QStringLiteral("MOQ track namespace."),
             QStringLiteral("ns"), QStringLiteral("live/ch1"));
    // Source (one of).
    addValue(QStringLiteral("video"), QStringLiteral("TS/M2TS source: seekable file, FIFO, or /dev/stdin."),
             QStringLiteral("path"));
    addValue(QStringLiteral("audio"), QStringLiteral("Alternate TS/M2TS source path (single multiplexed stream)."),
             QStringLiteral("path"));
    addValue(QStringLiteral("camera"), QStringLiteral("Capture device id (alternative to a TS source)."),
             QStringLiteral("id"));
    addValue(QStringLiteral("mic"), QStringLiteral("Microphone device id."), QStringLiteral("id"));
    // Video / audio params (defaults mirror PublishConfig).
    addValue(QStringLiteral("width"), QStringLiteral("Capture width."), QStringLiteral("px"), QStringLiteral("1920"));
    addValue(QStringLiteral("height"), QStringLiteral("Capture height."), QStringLiteral("px"), QStringLiteral("1080"));
    addValue(QStringLiteral("fps"), QStringLiteral("Capture frame rate."), QStringLiteral("n"), QStringLiteral("30"));
    addValue(QStringLiteral("video-bitrate"), QStringLiteral("Video target bitrate (kbps)."), QStringLiteral("kbps"), QStringLiteral("2500"));
    addValue(QStringLiteral("sample-rate"), QStringLiteral("Audio sample rate."), QStringLiteral("hz"), QStringLiteral("48000"));
    addValue(QStringLiteral("channels"), QStringLiteral("Audio channels."), QStringLiteral("n"), QStringLiteral("2"));
    addValue(QStringLiteral("audio-bitrate"), QStringLiteral("Audio target bitrate (kbps)."), QStringLiteral("kbps"), QStringLiteral("160"));
    addValue(QStringLiteral("audio-codec"), QStringLiteral("Audio codec: aac or opus."), QStringLiteral("codec"), QStringLiteral("aac"));
    // Objectization.
    addValue(QStringLiteral("fragment-ms"), QStringLiteral("Fragment/group cadence (ms)."), QStringLiteral("ms"), QStringLiteral("250"));
    addValue(QStringLiteral("segment-bytes"), QStringLiteral("Target object size (bytes)."), QStringLiteral("bytes"), QStringLiteral("65536"));
    addValue(QStringLiteral("program"), QStringLiteral("MPEG program number. Per-program: the program to carry (0 = first). "
                                                        "Unmodified multiplex: the reference program that the catalog "
                                                        "names (0 = none)."),
             QStringLiteral("n"), QStringLiteral("0"));
    // MSFTS carriage-profile options (msfts#7).
    addValue(QStringLiteral("mux-rate"), QStringLiteral("Advisory source mux rate (bits/s); 0 omits the catalog hint. Dropped when an unmodified source lists several programs."),
             QStringLiteral("bps"), QStringLiteral("0"));
    // --transparent is the original name, kept so existing scripts still work.
    // --publish-multiplex names the SRT carriage choice (draft "Unmodified Multiplex").
    parser.addOption(QCommandLineOption(QStringList{QStringLiteral("unmodified"), QStringLiteral("transparent"),
                                                    QStringLiteral("publish-multiplex")},
        QStringLiteral("Unmodified carriage: forward every source packet unchanged. The track is "
                       "unmodified-program for a single-program source and unmodified-multiplex "
                       "otherwise. --transparent and --publish-multiplex are aliases; SRT ingest "
                       "uses this carriage by default.")));
    parser.addOption(QCommandLineOption(QStringLiteral("announce-early"),
        QStringLiteral("With --unmodified: publish the catalog as soon as the PAT and PMT arrive, without "
                       "waiting for media. The catalog then does not declare random access.")));
    addValue(QStringLiteral("initial-group-id"),
             QStringLiteral("The Group ID of the first Group of the media track, from 0 to 2^62 - 1: a publisher "
                            "that takes over from another starts above its Groups."),
             QStringLiteral("id"), QStringLiteral("0"));
    parser.addOption(QCommandLineOption(QStringLiteral("log-groups"),
        QStringLiteral("Print a [group] line for each Group of a media track.")));
    parser.addOption(QCommandLineOption(QStringLiteral("paced"),
        QStringLiteral("Pace file-source publishing at media-time rate (prevents dumping all data at wire speed).")));
    addValue(QStringLiteral("draft"), QStringLiteral("MOQT transport draft version: 14, 16, 17, 18, 21 or 22. The relay must list it."),
             QStringLiteral("version"), QStringLiteral("22"));
    parser.addOption(QCommandLineOption(QStringLiteral("insecure"),
        QStringLiteral("Do not verify the relay certificate. For a local or test relay with a self-signed "
                       "certificate; by default the certificate is verified against $SSL_CERT_FILE or the system "
                       "CA bundle.")));
    parser.addOption(QCommandLineOption(QStringLiteral("no-reconnect"),
        QStringLiteral("Exit when the relay connection ends. By default a live publish connects to the relay "
                       "again after 2 s, then 2 s longer after each failed attempt up to 60 s, and goes on from the next "
                       "Group. It exits with status 1 when 10 attempts fail before any connection has worked.")));
    addValue(QStringLiteral("auth-token-file"),
             QStringLiteral("A file that holds the authorization token that the session setup carries, as raw bytes "
                            "or as text that starts with \"base64:\" or \"hex:\". moq2ts never logs it. With several "
                            "--endpoint values the same token, token type and --insecure go to every relay."),
             QStringLiteral("path"));
    addValue(QStringLiteral("auth-token-type"),
             QStringLiteral("The token type of the authorization token, as the relay expects it (moqx: "
                            "auth.token_type)."),
             QStringLiteral("type"), QStringLiteral("16"));
    addValue(QStringLiteral("close-delay"),
             QStringLiteral("Time in ms that the session stays open after the whole source went out, so that the "
                            "relay reads the end of it before the close. 0 closes at once."),
             QStringLiteral("ms"), QStringLiteral("2000"));
    addValue(QStringLiteral("quic-idle-timeout"),
             QStringLiteral("The QUIC idle timeout offered to the relay, in ms: a relay that vanished, for example "
                            "after a restart, is noticed within it. Below 5000 ms it also shortens each "
                            "connection attempt. 0 keeps the default, 30 s."),
             QStringLiteral("ms"), QStringLiteral("0"));
    addValue(QStringLiteral("cc-algo"),
             QStringLiteral("The QUIC congestion controller: %1. Default: newreno.")
                 .arg(moq2ts::congestionControls().join(QStringLiteral(", "))),
             QStringLiteral("name"));
    addValue(QStringLiteral("accessible-window"),
             QStringLiteral("Live sources: the window in seconds that the media timeline covers. The catalog declares it as "
                            "accessibleWindowTime and the timeline track keeps the records inside it, so that it stops "
                            "growing with the broadcast. 0 declares no window and keeps every record."),
             QStringLiteral("seconds"), QStringLiteral("300"));
    parser.addOption(QCommandLineOption(QStringLiteral("no-timeline"),
        QStringLiteral("Publish no media timeline track (MSF makes it optional).")));
    parser.addOption(QCommandLineOption(QStringLiteral("retain-si"),
        QStringLiteral("Per-program mode: also keep DVB SI PIDs (NIT/SDT/EIT/TDT-TOT), with the SDT and EIT reduced to the carried service.")));
    addValue(QStringLiteral("si"),
             QStringLiteral("Per-program mode: keep these DVB SI tables, a comma-separated list of nit, sdt, bat, "
                            "eit-pf, eit-schedule, tdt-tot, or all. Cannot be combined with --retain-si."),
             QStringLiteral("list"));
    parser.addOption(QCommandLineOption(QStringLiteral("retain-null"),
        QStringLiteral("Per-program mode: also keep null (0x1FFF) packets.")));
    // SRT ingest source (alternative to --video file).
    // Uses a JSON config file matching moqxr's format:
    //   { "srt_callers": [{ "id": "...", "srt": { "mode": "caller", "host": "...", "port": N, "latency_ms": N } }] }
    addValue(QStringLiteral("srt-config"), QStringLiteral("SRT config JSON file (moqxr-compatible format)."),
             QStringLiteral("path"));
    addValue(QStringLiteral("metrics-port"),
             QStringLiteral("Serve Prometheus metrics on GET /metrics, and GET /info, on this TCP port (1-65535). "
                            "Off by default. The endpoint has no authentication: keep it on the loopback address or a "
                            "management network."),
             QStringLiteral("port"));
    addValue(QStringLiteral("metrics-address"),
             QStringLiteral("The address --metrics-port binds."),
             QStringLiteral("ip"), QStringLiteral("127.0.0.1"));
    addValue(QStringLiteral("config"),
             QStringLiteral("Publish several programs of one live source as per-program tracks, as this JSON "
                            "configuration states (relay, ingest, programs). Takes no other option."),
             QStringLiteral("file"));

    parser.process(app);

    // The configuration states the relay, the source, and the programs, so
    // another option would be ignored or contradict it.
    if (parser.isSet(QStringLiteral("config"))) {
        for (const QString& name : parser.optionNames()) {
            if (name != QStringLiteral("config")) {
                logLine(stderr, "error", QStringLiteral("--config cannot be combined with --%1.").arg(name));
                return 2;
            }
        }
#ifdef MOQ2TS_HAS_MPTS
        return runConfig(app, parser.value(QStringLiteral("config")));
#else
        // Built without per-program publishing: the platform is unsupported.
        logLine(stderr, "error",
                QStringLiteral("This build has no per-program (--config) support (the platform is "
                               "unsupported, or MOQ2TS_ENABLE_MPTS was off when it was configured)."));
        return 2;
#endif  // MOQ2TS_HAS_MPTS
    }

    moq2ts::PublishConfig cfg;
    QStringList endpoints = parser.values(QStringLiteral("endpoint"));
    // With --endpoints-file, the file names the relays, and SIGHUP rereads it.
    const QString endpointsFile = parser.value(QStringLiteral("endpoints-file"));
    if (!endpointsFile.isEmpty()) {
        if (parser.isSet(QStringLiteral("endpoint"))) {
            logLine(stderr, "error", QStringLiteral("--endpoint and --endpoints-file cannot be combined."));
            return 2;
        }
        QString error;
        endpoints = readEndpointsFile(endpointsFile, &error);
        if (endpoints.isEmpty()) {
            logLine(stderr, "error", error);
            return 2;
        }
#ifndef SIGHUP
        // Windows has no SIGHUP, so nothing could make moq2ts reread the file.
        logLine(stderr, "error", QStringLiteral("--endpoints-file needs SIGHUP to reload the relays, and this "
                                                "platform has none. Use --endpoint instead."));
        return 2;
#endif
    }
    cfg.moqEndpoint = endpoints.value(0);
    // Several relays get the same Objects (RedundantPublisher), as do those
    // of a file, however many.
    if (endpoints.size() > 1 || !endpointsFile.isEmpty()) {
        cfg.moqEndpoints = endpoints;
    }
    cfg.namespaceName = parser.value(QStringLiteral("namespace"));
    cfg.videoSource = parser.value(QStringLiteral("video"));
    cfg.audioSource = parser.value(QStringLiteral("audio"));
    cfg.cameraDeviceId = parser.value(QStringLiteral("camera"));
    cfg.microphoneDeviceId = parser.value(QStringLiteral("mic"));
    cfg.videoWidth = parser.value(QStringLiteral("width")).toInt();
    cfg.videoHeight = parser.value(QStringLiteral("height")).toInt();
    cfg.videoFramerate = parser.value(QStringLiteral("fps")).toInt();
    cfg.videoTargetBitrateKbps = parser.value(QStringLiteral("video-bitrate")).toInt();
    cfg.audioSampleRate = parser.value(QStringLiteral("sample-rate")).toInt();
    cfg.audioChannels = parser.value(QStringLiteral("channels")).toInt();
    cfg.audioTargetBitrateKbps = parser.value(QStringLiteral("audio-bitrate")).toInt();
    cfg.audioCodec = parser.value(QStringLiteral("audio-codec")).compare(QStringLiteral("opus"), Qt::CaseInsensitive) == 0
                         ? moq2ts::AudioCodecPreset::Opus
                         : moq2ts::AudioCodecPreset::AAC;
    cfg.fragmentDurationMs = parser.value(QStringLiteral("fragment-ms")).toInt();
    cfg.targetSegmentBytes = parser.value(QStringLiteral("segment-bytes")).toInt();
    cfg.programNumber = parser.value(QStringLiteral("program")).toInt();
    cfg.mpeg2tsMuxRateBps = parser.value(QStringLiteral("mux-rate")).toInt();
    cfg.transparentMode = parser.isSet(QStringLiteral("unmodified"));
    cfg.pacedFileSource = parser.isSet(QStringLiteral("paced"));
    cfg.announceEarly = parser.isSet(QStringLiteral("announce-early"));
    {
        bool idOk = false;
        const qulonglong id = parser.value(QStringLiteral("initial-group-id")).toULongLong(&idOk);
        if (!idOk || id > (1ULL << 62) - 1) {
            logLine(stderr, "error", QStringLiteral("--initial-group-id must be an integer from 0 to 2^62 - 1."));
            return 2;
        }
        cfg.initialGroupId = id;
    }
    cfg.draftVersion = parser.value(QStringLiteral("draft")).toInt();
    cfg.insecure = parser.isSet(QStringLiteral("insecure"));
    cfg.reconnect = !parser.isSet(QStringLiteral("no-reconnect"));
    cfg.timelineTrack = !parser.isSet(QStringLiteral("no-timeline"));
    cfg.authTokenFile = parser.value(QStringLiteral("auth-token-file"));
    {
        bool typeOk = false;
        cfg.authTokenType = parser.value(QStringLiteral("auth-token-type")).toULongLong(&typeOk);
        if (!typeOk || cfg.authTokenType > static_cast<quint64>(moq2ts::kMaxAuthTokenType)) {
            logLine(stderr, "error", QStringLiteral("--auth-token-type must be an integer from 0 to 2^62 - 1."));
            return 2;
        }
    }
    {
        bool idleOk = false;
        cfg.quicIdleTimeoutMs = parser.value(QStringLiteral("quic-idle-timeout")).toInt(&idleOk);
        if (!idleOk || cfg.quicIdleTimeoutMs < 0 || cfg.quicIdleTimeoutMs > moq2ts::kMaxQuicIdleTimeoutMs ||
            (cfg.quicIdleTimeoutMs != 0 && cfg.quicIdleTimeoutMs < moq2ts::kMinQuicIdleTimeoutMs)) {
            logLine(stderr, "error", QStringLiteral("--quic-idle-timeout must be 0 or a number of ms from %1 to %2.")
                                         .arg(moq2ts::kMinQuicIdleTimeoutMs)
                                         .arg(moq2ts::kMaxQuicIdleTimeoutMs));
            return 2;
        }
    }
    if (parser.isSet(QStringLiteral("cc-algo"))) {
        cfg.congestionControl = parser.value(QStringLiteral("cc-algo"));
        if (!moq2ts::congestionControls().contains(cfg.congestionControl)) {
            logLine(stderr, "error", QStringLiteral("--cc-algo must be one of %1.")
                                         .arg(moq2ts::congestionControls().join(QStringLiteral(", "))));
            return 2;
        }
    }
    {
        bool delayOk = false;
        cfg.closeDelayMs = parser.value(QStringLiteral("close-delay")).toInt(&delayOk);
        if (!delayOk || cfg.closeDelayMs < 0 || cfg.closeDelayMs > moq2ts::kMaxCloseDelayMs) {
            logLine(stderr, "error", QStringLiteral("--close-delay must be a number of ms from 0 to %1.")
                                         .arg(moq2ts::kMaxCloseDelayMs));
            return 2;
        }
    }
    {
        bool windowOk = false;
        const double windowSeconds = parser.value(QStringLiteral("accessible-window")).toDouble(&windowOk);
        if (!windowOk || windowSeconds < 0 || windowSeconds > 2000000.0) {
            logLine(stderr, "error", QStringLiteral("--accessible-window must be a number of seconds from 0 to 2000000."));
            return 2;
        }
        cfg.accessibleWindowMs = static_cast<int>(windowSeconds * 1000.0);
    }
    if (!moq2ts::MoqxrPublisher::supportsDraft(cfg.draftVersion)) {
        logLine(stderr, "error", QStringLiteral("--draft %1 is not supported; use %2.")
                                     .arg(parser.value(QStringLiteral("draft")),
                                          moq2ts::MoqxrPublisher::supportedDrafts()));
        return 2;
    }
    const bool retainSi = parser.isSet(QStringLiteral("retain-si"));
    if (retainSi) {
        cfg.siTables = moq2ts::allSiTables();
    }
    if (parser.isSet(QStringLiteral("si"))) {
        if (retainSi) {
            logLine(stderr, "error", QStringLiteral("--si and --retain-si cannot be combined; --retain-si means --si all."));
            return 2;
        }
        QString siError;
        if (!moq2ts::parseSiTables(parser.value(QStringLiteral("si")), &cfg.siTables, &siError)) {
            logLine(stderr, "error", QStringLiteral("--si: %1").arg(siError));
            return 2;
        }
    }
    cfg.retainNullPackets = parser.isSet(QStringLiteral("retain-null"));
    MetricsEndpoint metricsEndpoint;
    metricsEndpoint.address = parser.value(QStringLiteral("metrics-address"));
    if (parser.isSet(QStringLiteral("metrics-port"))) {
        bool portOk = false;
        metricsEndpoint.port = parser.value(QStringLiteral("metrics-port")).toInt(&portOk);
        if (!portOk || metricsEndpoint.port < 1 || metricsEndpoint.port > 65535) {
            logLine(stderr, "error", QStringLiteral("--metrics-port must be a port from 1 to 65535."));
            return 2;
        }
    } else if (parser.isSet(QStringLiteral("metrics-address"))) {
        logLine(stderr, "error", QStringLiteral("--metrics-address needs --metrics-port."));
        return 2;
    }
    // The SRT ingest's gap log, for /metrics.
    std::shared_ptr<moq2ts::SourceGapLog> metricsGaps;

    // SRT ingest: if --srt-config is set, parse the JSON, connect to the first
    // SRT caller entry, and pipe TS data to M2tsPacketizer via a FIFO.
    const QString srtConfigPath = parser.value(QStringLiteral("srt-config"));
    const bool useSrt = !srtConfigPath.isEmpty();
#ifndef MOQ2TS_HAS_SRT
    // Built without SRT: libsrt was absent at configure time, or the platform has no
    // POSIX sockets. Say so rather than accepting the option and ingesting nothing.
    if (useSrt) {
        logLine(stderr, "error",
                QStringLiteral("This build has no SRT support (libsrt was not found when it was "
                               "configured, or the platform is unsupported). Use --video with a "
                               "file or FIFO instead."));
        return 2;
    }
#else
    // Declared before the publisher/pipeline so it is destroyed after them, on
    // EVERY exit path including the early returns below.
    SrtIngest srtIngest;

    if (useSrt) {
        // Parse the JSON config file (moqxr-compatible format)
        QFile configFile(srtConfigPath);
        if (!configFile.open(QIODevice::ReadOnly)) {
            logLine(stderr, "error", QStringLiteral("Cannot open SRT config: %1").arg(srtConfigPath));
            return 1;
        }
        const QByteArray jsonData = configFile.readAll();
        configFile.close();

        // Minimal JSON parsing for the srt_callers[0] entry
        const QJsonDocument doc = QJsonDocument::fromJson(jsonData);
        if (!doc.isObject()) {
            logLine(stderr, "error", QStringLiteral("SRT config is not valid JSON"));
            return 1;
        }
        const QJsonArray callers = doc.object().value(QStringLiteral("srt_callers")).toArray();
        if (callers.isEmpty()) {
            logLine(stderr, "error", QStringLiteral("SRT config has no srt_callers entries"));
            return 1;
        }
        const QJsonObject caller = callers[0].toObject();
        const QJsonObject srtObj = caller.value(QStringLiteral("srt")).toObject();
        const QString callerId = caller.value(QStringLiteral("id")).toString(QStringLiteral("default"));

        moq2ts::SrtSource::Config srtCfg;
        const QString modeStr = srtObj.value(QStringLiteral("mode")).toString(QStringLiteral("caller"));
        if (modeStr != QStringLiteral("caller") && modeStr != QStringLiteral("listener")) {
            logLine(stderr, "error",
                    QStringLiteral("SRT config: unknown mode '%1' (use \"caller\" or \"listener\")").arg(modeStr));
            return 1;
        }
        const bool listener = modeStr == QStringLiteral("listener");
        srtCfg.mode = listener ? moq2ts::SrtSource::Config::Mode::Listener : moq2ts::SrtSource::Config::Mode::Caller;
        // A listener binds host; by default every interface.
        srtCfg.host = srtObj.value(QStringLiteral("host"))
                          .toString(listener ? QStringLiteral("0.0.0.0") : QStringLiteral("127.0.0.1"))
                          .toStdString();
        srtCfg.port = static_cast<uint16_t>(srtObj.value(QStringLiteral("port")).toInt(9000));
        srtCfg.latencyMs = srtObj.value(QStringLiteral("latency_ms")).toInt(120);
        // Optional receive-headroom overrides; absent keys keep the built-in defaults.
        srtCfg.rcvBufBytes = srtObj.value(QStringLiteral("rcvbuf_bytes")).toInt(srtCfg.rcvBufBytes);
        srtCfg.udpRcvBufBytes =
            srtObj.value(QStringLiteral("udp_rcvbuf_bytes")).toInt(srtCfg.udpRcvBufBytes);

        if (listener) {
            logLine(stderr, "srt", QStringLiteral("Listener '%1': waiting for a caller on srt://%2:%3 (latency=%4ms)...")
                                       .arg(callerId)
                                       .arg(QString::fromStdString(srtCfg.host))
                                       .arg(srtCfg.port)
                                       .arg(srtCfg.latencyMs));
        } else {
            logLine(stderr, "srt", QStringLiteral("Caller '%1': connecting to srt://%2:%3 (latency=%4ms)...")
                                       .arg(callerId)
                                       .arg(QString::fromStdString(srtCfg.host))
                                       .arg(srtCfg.port)
                                       .arg(srtCfg.latencyMs));
        }

        // After a drop the SRT receive thread resyncs on the PID whose random
        // access points start Groups, which the pipeline sets.
        auto resyncPid = std::make_shared<std::atomic<int>>(-1);
        cfg.resyncPid = resyncPid;
        // The packetizer starts a Group where the receive thread skipped ahead.
        auto sourceGaps = std::make_shared<moq2ts::SourceGapLog>();
        cfg.sourceGaps = sourceGaps;
        metricsGaps = sourceGaps;
        const QString err = srtIngest.start(srtCfg, resyncPid, sourceGaps);
        if (!err.isEmpty()) {
            logLine(stderr, "error", err);
            return 1;
        }
        if (!listener) {
            logLine(stderr, "srt", QStringLiteral("Connected to SRT source"));
        }
        // Point the video source at the read end of the pipe
        cfg.videoSource = srtIngest.readPath();

        // SRT is a live source - no pacing needed (real-time from encoder)
        cfg.pacedFileSource = false;
        // Force unmodified carriage for SRT. An SRT contribution feed is forwarded
        // as received, so deriving one program from it is not what this path is
        // for. Say so rather than overriding in silence: the per-program options
        // otherwise appear to be accepted and then do nothing, which is
        // indistinguishable from a bug in the filter itself.
        if (!cfg.transparentMode) {
            QStringList ignored;
            if (retainSi) {
                ignored << QStringLiteral("--retain-si");
            } else if (!cfg.siTables.isEmpty()) {
                ignored << QStringLiteral("--si");
            }
            if (cfg.retainNullPackets) {
                ignored << QStringLiteral("--retain-null");
            }
            if (!ignored.isEmpty()) {
                logLine(stderr, "warn",
                        QStringLiteral("%1 %2 only meaningful in per-program mode; SRT ingest always "
                                       "forwards the source unmodified, so %3 ignored.")
                            .arg(ignored.join(QStringLiteral(", ")),
                                 ignored.size() == 1 ? QStringLiteral("is") : QStringLiteral("are"),
                                 ignored.size() == 1 ? QStringLiteral("it is") : QStringLiteral("they are")));
            }
        }
        cfg.transparentMode = true;
    }
#endif  // MOQ2TS_HAS_SRT

    if (cfg.announceEarly && useSrt) {
        logLine(stderr, "error", QStringLiteral("--announce-early cannot be combined with SRT ingest."));
        return 2;
    }
    if (cfg.announceEarly && !cfg.transparentMode) {
        logLine(stderr, "error", QStringLiteral("--announce-early needs --unmodified."));
        return 2;
    }

    // The capture path numbers its own Groups.
    if (cfg.initialGroupId != 0 && (!cfg.cameraDeviceId.isEmpty() || !cfg.microphoneDeviceId.isEmpty())) {
        logLine(stderr, "error", QStringLiteral("--initial-group-id cannot be combined with --camera or --mic."));
        return 2;
    }

    // Validation mirrors the GUI guards.
    const bool hasSource = useSrt || !cfg.videoSource.isEmpty() || !cfg.audioSource.isEmpty() ||
                           !cfg.cameraDeviceId.isEmpty() || !cfg.microphoneDeviceId.isEmpty();
    if (!hasSource) {
        logLine(stderr, "error", QStringLiteral("A source is required: --video/--audio (TS path), --camera/--mic, or --srt."));
        return 2;
    }
    if (cfg.moqEndpoint.isEmpty() || cfg.namespaceName.isEmpty() || cfg.moqEndpoints.contains(QString())) {
        logLine(stderr, "error", QStringLiteral("--endpoint and --namespace must be non-empty."));
        return 2;
    }
    if (cfg.moqEndpoints.removeDuplicates() > 0) {
        logLine(stderr, "error", QStringLiteral("--endpoint names the same relay twice."));
        return 2;
    }

    moq2ts::PublisherMetrics metrics(cfg, MOQ2TS_VERSION, cfg.transparentMode ? "transparent" : "per_program");
#ifdef MOQ2TS_HAS_SRT
    if (useSrt) {
        metrics.setSrtSource([&srtIngest] { return srtIngest.metrics(); });
    }
#endif
    if (metricsGaps) {
        metrics.setGapSource([metricsGaps] { return metricsGaps->recordedCount(); });
    }
    // Scrapes are answered on this thread, inside app.exec(), so never once
    // what they read has gone.
    MetricsEndpointRunner metricsRunner(metricsEndpoint, metrics);
    if (!metricsRunner.start()) {
        return 1;
    }

    std::atomic<bool> failed{false};
    moq2ts::MoqxrPublisher publisher;
    // Declared before the pipeline, so that it outlives it.
    const std::unique_ptr<moq2ts::RedundantPublisher> redundant =
        makeRedundantPublisher(app, cfg, failed, !endpointsFile.isEmpty());
    moq2ts::IMoqOutput* output = redundant ? static_cast<moq2ts::IMoqOutput*>(redundant.get()) : &publisher;
    if (parser.isSet(QStringLiteral("log-groups"))) {
        const auto logGroup = [](const QString& track, qulonglong group) {
            logLine(stdout, "group", QStringLiteral("track=%1 id=%2").arg(track).arg(group));
        };
        // One relay publishes through publisher, several through redundant.
        if (redundant) {
            QObject::connect(redundant.get(), &moq2ts::RedundantPublisher::groupOpened, &app, logGroup,
                             Qt::DirectConnection);
        } else {
            QObject::connect(&publisher, &moq2ts::MoqxrPublisher::groupOpened, &app, logGroup,
                             Qt::DirectConnection);
        }
    }
    moq2ts::LivePipeline pipeline;

    QObject::connect(&pipeline, &moq2ts::LivePipeline::status, &app, [](const QString& m) {
        logLine(stderr, "status", m);
    });
    QObject::connect(&pipeline, &moq2ts::LivePipeline::error, &app, [&failed](const QString& m) {
        failed.store(true, std::memory_order_release);
        logLine(stderr, "error", m);
    });
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::publishError, &app, [&failed](const QString& m) {
        failed.store(true, std::memory_order_release);
        logLine(stderr, "error", m);
    });
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::connectionStateChanged, &app,
                     [](bool, const QString& m) { logLine(stderr, "conn", m); });

    // The latest totals, kept for the line printed at exit: the periodic line below
    // is throttled and comes before the last Group goes out. The pipeline counts
    // the media Objects it hands over; the publisher counts what it pulled and
    // handed to moqxr (those plus the catalog and timeline Objects), and what
    // moqxr sent. All are written from the worker threads, so these
    // connections are direct.
    struct Totals {
        std::atomic<int64_t> objects{0};
        std::atomic<int64_t> bytes{0};
        std::atomic<int64_t> groups{0};
        moq2ts::PublishTotals publish;
    };
    auto totals = std::make_shared<Totals>();
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::framePublished, &app,
                     [totals](const QString&, int64_t bytes, int64_t objects) {
                         totals->publish.recordPulled(objects, bytes);
                     },
                     Qt::DirectConnection);
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::sentTotals, &app,
                     [totals](int64_t objects, int64_t bytes) { totals->publish.recordSent(objects, bytes); },
                     Qt::DirectConnection);
    QObject::connect(&pipeline, &moq2ts::LivePipeline::stats, &app,
                     [totals, &metrics](int64_t objects, int64_t bytes, int64_t groups) {
                         metrics.setMediaTotals(objects, bytes);
                         totals->objects.store(objects, std::memory_order_relaxed);
                         totals->bytes.store(bytes, std::memory_order_relaxed);
                         totals->groups.store(groups, std::memory_order_relaxed);
                     },
                     Qt::DirectConnection);

    // Throttle stats to roughly one line per second to keep server logs readable.
    auto* statsClock = new QElapsedTimer();
    statsClock->start();
    // The sent counts are what moqxr wrote, read from it while the publish runs:
    // the pulled ones in [final] are those handed to it, which differ while
    // nobody subscribes.
    // With several relays, one line per path follows, with the path's counts.
    QObject::connect(&pipeline, &moq2ts::LivePipeline::stats, &app,
                     [statsClock, totals, &publisher, redundant = redundant.get()](int64_t objects, int64_t bytes,
                                                                                    int64_t groups) {
                         if (statsClock->elapsed() < 1000) {
                             return;
                         }
                         statsClock->restart();
                         if (redundant != nullptr) {
                             std::fprintf(stdout, "[stats] objects=%lld bytes=%lld groups=%lld %s\n",
                                          static_cast<long long>(objects), static_cast<long long>(bytes),
                                          static_cast<long long>(groups), qUtf8Printable(redundant->statsFields()));
                             printPathLines("stats", *redundant, false);
                             return;
                         }
                         int64_t sentObjects = 0;
                         int64_t sentBytes = 0;
                         if (publisher.sentSoFar(sentObjects, sentBytes)) {
                             totals->publish.observeSent(sentObjects, sentBytes);
                         }
                         std::fprintf(stdout, "[stats] objects=%lld bytes=%lld groups=%lld %s\n",
                                      static_cast<long long>(objects), static_cast<long long>(bytes),
                                      static_cast<long long>(groups), qUtf8Printable(totals->publish.sentFields()));
                         std::fflush(stdout);
                     });
#ifdef MOQ2TS_HAS_SRT
    // The health of the SRT link, once per second, also while no Object flows.
    QTimer srtStats;
    QObject::connect(&srtStats, &QTimer::timeout, &app, [&srtIngest] {
        const auto link = srtIngest.linkStats();
        std::fprintf(stdout, "[srt] %s\n",
                     link ? qUtf8Printable(moq2ts::SrtSource::formatLinkStats(*link)) : "not connected");
        std::fflush(stdout);
    });
    if (useSrt) {
        srtStats.start(1000);
    }
#endif

    if (!output->connect(cfg)) {
        logLine(stderr, "error", QStringLiteral("Could not open MOQ publish session."));
        return 1;
    }
    // As above: only when the endpoint was asked for.
    if (metricsRunner.enabled()) {
        metrics.watch(publisher, redundant.get());
    }

    pipeline.start(cfg, output);

    // Poll for SIGINT/SIGTERM and for natural completion (the worker flips
    // running() false at EOF). started only after start() so running() is true.
    // Local, so it cannot fire after the pipeline it reads has gone.
    ReadyReporter ready(publisher, redundant.get());
    QTimer poll;
    poll.setInterval(200);
    QObject::connect(&poll, &QTimer::timeout, &app, [&]() {
        // A SIGHUP rereads the endpoints file; a file that cannot be used
        // changes nothing.
        if (redundant && !endpointsFile.isEmpty() && g_reload.exchange(false, std::memory_order_acq_rel)) {
            QString error;
            const QStringList reloaded = readEndpointsFile(endpointsFile, &error);
            if (reloaded.isEmpty()) {
                logLine(stderr, "error", error + QStringLiteral(" The relays stay as they are."));
            } else {
                logLine(stderr, "conn", redundant->applyEndpoints(reloaded));
            }
        }
        ready.poll();
        if (metricsRunner.enabled()) {
            metrics.sample();
        }
        if (g_interrupted.load(std::memory_order_acquire)) {
            logLine(stderr, "status", QStringLiteral("Interrupted; stopping."));
            pipeline.requestStop();
            app.quit();
            return;
        }
        if (!pipeline.running()) {
            app.quit();
        }
    });
    poll.start();

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    // Without a file, SIGHUP keeps its default action (the process ends).
#ifdef SIGHUP
    if (!endpointsFile.isEmpty()) {
        std::signal(SIGHUP, handleReload);
    }
#endif

    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&]() {
        output->stop();
        pipeline.requestStop();
#ifdef MOQ2TS_HAS_SRT
        // Stop SRT thread if running. srt_cleanup() itself is left to the
        // SrtIngest destructor, which runs on every exit path.
        srtIngest.stop();
#endif  // MOQ2TS_HAS_SRT
        pipeline.waitForStopped(); // bounded (3s) + detach fallback
        if (redundant) {
            // The sent and pulled totals are summed over the relays; one line per
            // relay follows.
            std::fprintf(stdout, "[final] objects=%lld bytes=%lld groups=%lld %s\n",
                         static_cast<long long>(totals->objects.load(std::memory_order_relaxed)),
                         static_cast<long long>(totals->bytes.load(std::memory_order_relaxed)),
                         static_cast<long long>(totals->groups.load(std::memory_order_relaxed)),
                         qUtf8Printable(redundant->finalFields()));
            printPathLines("final", *redundant, true);
            return;
        }
        std::fprintf(stdout, "[final] objects=%lld bytes=%lld groups=%lld %s\n",
                     static_cast<long long>(totals->objects.load(std::memory_order_relaxed)),
                     static_cast<long long>(totals->bytes.load(std::memory_order_relaxed)),
                     static_cast<long long>(totals->groups.load(std::memory_order_relaxed)),
                     qUtf8Printable(totals->publish.finalFields()));
        std::fflush(stdout);
    });

    const int rc = app.exec();
    return (rc != 0 || failed.load(std::memory_order_acquire)) ? 1 : 0;
}
