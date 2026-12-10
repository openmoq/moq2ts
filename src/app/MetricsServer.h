#pragma once

#include <QHostAddress>
#include <QObject>
#include <QString>

#include <functional>
#include <string>

class QTcpServer;
class QTcpSocket;

namespace moq2ts {

// A small HTTP/1.1 server for monitoring, on the thread that owns it (the
// CLI's main thread; no thread of its own). It answers GET /metrics in the
// Prometheus text format and GET /info in JSON, as the moqx relay's admin
// server does, and nothing else: 404 for another path, 405 for another
// method, 400 for a request it cannot read. One request per connection
// (Connection: close). A request may hold at most 8 KiB, and a client that
// has not sent it whole within 5 s is dropped.
//
// It has no authentication: bind it to the loopback address or to a
// management network, never to a public one.
class MetricsServer final : public QObject {
    Q_OBJECT
public:
    struct Handlers {
        // The /metrics body; omitMetadata from ?omit_metadata=1 (or true).
        std::function<std::string(bool omitMetadata)> metrics;
        // The /info body.
        std::function<std::string()> info;
    };

    static constexpr int kMaxRequestBytes = 8 * 1024;
    static constexpr int kRequestTimeoutMs = 5000;

    explicit MetricsServer(Handlers handlers, QObject* parent = nullptr);
    ~MetricsServer() override;

    // Listens on address:port (port 0 picks a free one). False with
    // errorString() set when the port cannot be opened.
    bool listen(const QHostAddress& address, quint16 port);
    quint16 port() const;
    QString errorString() const;

    // The status line and body for one request, without the socket: the
    // request head (up to the blank line). Public for tests.
    struct Response {
        int status = 200;
        std::string contentType;
        std::string body;
    };
    Response respond(const QByteArray& requestHead) const;

private:
    void onNewConnection();
    void onReadyRead(QTcpSocket* socket);
    static void send(QTcpSocket* socket, const Response& response);

    Handlers m_handlers;
    QTcpServer* m_server = nullptr;
};

} // namespace moq2ts
