// The /metrics HTTP endpoint over a real loopback socket: GET /metrics gives
// 200 with the Prometheus content type, omit_metadata reaches the handler,
// /info returns JSON, another path gives 404, another method 405, a malformed
// request 400, an oversized one 431, a client that never finishes its request
// is dropped, and a port in use cannot be opened.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpSocket>
#include <QTimer>

#include <cstdio>
#include <string>

#include "app/MetricsServer.h"
#include "app/MetricsSnapshot.h"

namespace {

int g_failures = 0;

void expect(bool condition, const std::string& what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

// Sends raw bytes, then reads until the server closes the connection or
// timeoutMs passes. Runs the event loop meanwhile, as the server shares it.
QByteArray exchange(quint16 port, const QByteArray& request, int timeoutMs = 3000, bool* closed = nullptr) {
    QTcpSocket socket;
    QByteArray answer;
    QEventLoop loop;
    bool done = false;
    QObject::connect(&socket, &QTcpSocket::readyRead, &loop, [&] { answer += socket.readAll(); });
    QObject::connect(&socket, &QTcpSocket::disconnected, &loop, [&] {
        answer += socket.readAll();
        done = true;
        loop.quit();
    });
    QObject::connect(&socket, &QTcpSocket::connected, &loop, [&] { socket.write(request); });
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    socket.connectToHost(QHostAddress::LocalHost, port);
    loop.exec();
    if (closed != nullptr) {
        *closed = done;
    }
    return answer;
}

int status(const QByteArray& answer) {
    return answer.startsWith("HTTP/1.1 ") ? answer.mid(9, 3).toInt() : -1;
}

QByteArray header(const QByteArray& answer, const QByteArray& name) {
    const int headEnd = answer.indexOf("\r\n\r\n");
    for (const QByteArray& line : answer.left(headEnd).split('\n')) {
        if (line.toLower().startsWith(name.toLower() + ":")) {
            return line.mid(name.size() + 1).trimmed();
        }
    }
    return {};
}

QByteArray body(const QByteArray& answer) {
    const int headEnd = answer.indexOf("\r\n\r\n");
    return headEnd < 0 ? QByteArray() : answer.mid(headEnd + 4);
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    bool lastOmit = false;
    int scrapes = 0;
    moq2ts::MetricsServer server(moq2ts::MetricsServer::Handlers{
        .metrics = [&](bool omitMetadata) {
            lastOmit = omitMetadata;
            ++scrapes;
            moq2ts::MetricsInputs in;
            in.version = "1.4.0";
            in.trackNamespace = "live/ch1";
            moq2ts::PathMetrics path;
            path.endpoint = "relay:4443";
            path.sentObjects = 42;
            path.sentBytes = 4200;
            in.paths.push_back(path);
            return moq2ts::renderPrometheusMetrics(in, omitMetadata);
        },
        .info = [] {
            moq2ts::MetricsInputs in;
            in.version = "1.4.0";
            in.sdkVersion = "0.4.26";
            in.startTimeUnixSeconds = 1765104000;
            in.uptimeSeconds = 5;
            return moq2ts::renderMetricsInfo(in);
        },
    });
    expect(server.listen(QHostAddress::LocalHost, 0), "listen on a free loopback port");
    const quint16 port = server.port();
    expect(port != 0, "a port was picked");

    QByteArray answer = exchange(port, "GET /metrics HTTP/1.1\r\nHost: x\r\n\r\n");
    expect(status(answer) == 200, "GET /metrics gives 200");
    expect(header(answer, "Content-Type") == moq2ts::kPrometheusContentType,
           "the Prometheus content type, got " + header(answer, "Content-Type").toStdString());
    expect(header(answer, "Connection") == "close", "one request per connection");
    expect(header(answer, "Content-Length").toInt() == body(answer).size(), "Content-Length matches the body");
    expect(body(answer).contains("# TYPE moq_publisher_objects_sent_total counter"), "metadata by default");
    expect(body(answer).contains("moq_publisher_objects_sent_total{path=\"0\",namespace=\"live-ch1\"} 42"),
           "the sent counter");
    expect(!lastOmit, "omit_metadata off by default");

    answer = exchange(port, "GET /metrics?omit_metadata=1 HTTP/1.1\r\n\r\n");
    expect(status(answer) == 200 && lastOmit && !body(answer).contains("# HELP"), "omit_metadata=1");
    answer = exchange(port, "GET /metrics?omit_metadata=true HTTP/1.0\r\n\r\n");
    expect(status(answer) == 200 && lastOmit, "omit_metadata=true, HTTP/1.0");

    answer = exchange(port, "GET /info HTTP/1.1\r\n\r\n");
    expect(status(answer) == 200, "GET /info gives 200");
    expect(header(answer, "Content-Type") == "application/json", "/info is JSON");
    const QJsonDocument info = QJsonDocument::fromJson(body(answer));
    expect(info.isObject() && info.object().value(QStringLiteral("service")).toString() == QStringLiteral("moq2ts") &&
               info.object().value(QStringLiteral("uptime_seconds")).toInt() == 5,
           "/info is valid JSON with the service and uptime");

    const int before = scrapes;
    expect(status(exchange(port, "GET /other HTTP/1.1\r\n\r\n")) == 404, "another path gives 404");
    expect(status(exchange(port, "GET /metricsx HTTP/1.1\r\n\r\n")) == 404, "a longer path gives 404");
    expect(status(exchange(port, "POST /metrics HTTP/1.1\r\nContent-Length: 0\r\n\r\n")) == 405, "POST gives 405");
    expect(status(exchange(port, "HEAD /info HTTP/1.1\r\n\r\n")) == 405, "HEAD gives 405");
    expect(status(exchange(port, "garbage\r\n\r\n")) == 400, "a malformed request gives 400");
    expect(status(exchange(port, "GET /metrics FTP/1.0\r\n\r\n")) == 400, "another protocol gives 400");
    expect(scrapes == before, "refused requests never reach the handler");

    // Over 8 KiB without the end of the head.
    expect(status(exchange(port, "GET /metrics HTTP/1.1\r\nX-Pad: " + QByteArray(9000, 'a'))) == 431,
           "an oversized request is refused");

    // A client that sends half a request is dropped after 5 s.
    QElapsedTimer clock;
    clock.start();
    bool closed = false;
    answer = exchange(port, "GET /metr", moq2ts::MetricsServer::kRequestTimeoutMs + 3000, &closed);
    expect(closed && answer.isEmpty(), "a slow client is dropped without an answer");
    expect(clock.elapsed() >= moq2ts::MetricsServer::kRequestTimeoutMs - 500, "after the request timeout");

    // The server still answers afterwards.
    expect(status(exchange(port, "GET /metrics HTTP/1.1\r\n\r\n")) == 200, "still serving");

    // The port is taken: a second server cannot open it.
    moq2ts::MetricsServer second(moq2ts::MetricsServer::Handlers{});
    expect(!second.listen(QHostAddress::LocalHost, port), "a port in use cannot be opened");
    expect(!second.errorString().isEmpty(), "with an error message");

    if (g_failures == 0) {
        std::printf("metrics server tests passed\n");
        return 0;
    }
    std::fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
}
