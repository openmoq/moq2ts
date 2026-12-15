#include "MetricsServer.h"

#include "MetricsSnapshot.h"

#include <QByteArray>
#include <QList>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>

namespace moq2ts {

namespace {

const char* reasonPhrase(int status) {
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 421: return "Misdirected Request";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    default: return "Error";
    }
}

MetricsServer::Response textError(int status, const char* message) {
    return {status, "text/plain; charset=utf-8", std::string(message) + "\n"};
}

bool truthy(const QString& value) {
    return value == QStringLiteral("1") || value.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0;
}

} // namespace

MetricsServer::MetricsServer(Handlers handlers, QObject* parent)
    : QObject(parent),
      m_handlers(std::move(handlers)),
      m_server(new QTcpServer(this)) {
    QObject::connect(m_server, &QTcpServer::newConnection, this, &MetricsServer::onNewConnection);
}

MetricsServer::~MetricsServer() = default;

bool MetricsServer::listen(const QHostAddress& address, quint16 port) {
    m_address = address;
    m_loopback = address.isLoopback();
    return m_server->listen(address, port);
}

bool MetricsServer::hostAllowed(const QByteArray& host) const {
    if (!m_loopback || host.isEmpty()) {
        return true;  // HTTP/1.0 may leave Host out; a browser never does
    }
    // The host without its port: "[::1]:9464" -> "::1", "localhost:9464" -> "localhost".
    QByteArray name = host;
    if (name.startsWith('[')) {
        const int close = name.indexOf(']');
        name = close > 0 ? name.mid(1, close - 1) : QByteArray();
    } else if (name.count(':') == 1) {
        name = name.left(name.indexOf(':'));
    }
    if (name.compare("localhost", Qt::CaseInsensitive) == 0) {
        return true;
    }
    const QHostAddress address(QString::fromLatin1(name));
    return !address.isNull() && (address.isLoopback() || address.isEqual(m_address));
}

quint16 MetricsServer::port() const {
    return m_server->serverPort();
}

QString MetricsServer::errorString() const {
    return m_server->errorString();
}

MetricsServer::Response MetricsServer::respond(const QByteArray& requestHead) const {
    // Lines end with CRLF, or with a bare LF, which RFC 9112 2.2 allows.
    QList<QByteArray> lines = requestHead.split('\n');
    for (QByteArray& line : lines) {
        if (line.endsWith('\r')) {
            line.chop(1);
        }
    }
    const QList<QByteArray> parts = lines.value(0).split(' ');
    if (parts.size() != 3 || !parts[2].startsWith("HTTP/1.")) {
        return textError(400, "bad request");
    }
    QByteArray host;
    for (qsizetype i = 1; i < lines.size(); ++i) {
        const int colon = lines[i].indexOf(':');
        if (colon > 0 && lines[i].left(colon).trimmed().compare("host", Qt::CaseInsensitive) == 0) {
            host = lines[i].mid(colon + 1).trimmed();
            break;
        }
    }
    if (!hostAllowed(host)) {
        return textError(421, "misdirected request");
    }
    const QUrl url(QString::fromLatin1(parts[1]));
    if (!url.isValid() || !parts[1].startsWith('/')) {
        return textError(400, "bad request");
    }
    const QString path = url.path();
    if (path != QStringLiteral("/metrics") && path != QStringLiteral("/info")) {
        return textError(404, "not found");
    }
    if (parts[0] != "GET") {
        return textError(405, "method not allowed");
    }
    if (path == QStringLiteral("/info")) {
        return {200, "application/json", m_handlers.info ? m_handlers.info() : std::string("{}\n")};
    }
    const bool omitMetadata = truthy(QUrlQuery(url).queryItemValue(QStringLiteral("omit_metadata")));
    return {200, kPrometheusContentType, m_handlers.metrics ? m_handlers.metrics(omitMetadata) : std::string()};
}

void MetricsServer::onNewConnection() {
    while (QTcpSocket* socket = m_server->nextPendingConnection()) {
        socket->setParent(this);
        if (m_openConnections >= kMaxConnections) {
            socket->abort();
            socket->deleteLater();
            continue;
        }
        ++m_openConnections;
        QObject::connect(socket, &QObject::destroyed, this, [this] { --m_openConnections; });
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        QObject::connect(socket, &QTcpSocket::readyRead, this, [this, socket] { onReadyRead(socket); });
        // A client that does not send its request in time is dropped.
        QPointer<QTcpSocket> guarded(socket);
        QTimer::singleShot(kRequestTimeoutMs, this, [guarded] {
            if (guarded) {
                guarded->abort();
                guarded->deleteLater();
            }
        });
        if (socket->bytesAvailable() > 0) {
            onReadyRead(socket);
        }
    }
}

void MetricsServer::onReadyRead(QTcpSocket* socket) {
    if (socket->property("answered").toBool()) {
        socket->readAll();  // one request per connection
        return;
    }
    QByteArray buffer = socket->property("request").toByteArray();
    buffer += socket->read(kMaxRequestBytes + 1 - buffer.size());
    // The head ends at a blank line: CRLF CRLF, or LF LF from a client that
    // ends its lines with a bare LF.
    const int crlfEnd = buffer.indexOf("\r\n\r\n");
    const int lfEnd = buffer.indexOf("\n\n");
    const int headEnd = crlfEnd < 0 ? lfEnd : lfEnd < 0 ? crlfEnd : std::min(crlfEnd, lfEnd);
    if (headEnd < 0) {
        if (buffer.size() > kMaxRequestBytes) {
            socket->setProperty("answered", true);
            send(socket, textError(431, "request too large"));
            return;
        }
        socket->setProperty("request", buffer);
        return;
    }
    socket->setProperty("answered", true);
    Response response;
    try {
        response = respond(buffer.left(headEnd));
    } catch (const std::exception&) {
        response = textError(500, "internal error");
    }
    send(socket, response);
}

void MetricsServer::send(QTcpSocket* socket, const Response& response) {
    QByteArray head = QByteArrayLiteral("HTTP/1.1 ") + QByteArray::number(response.status) + ' ' +
                      reasonPhrase(response.status) + "\r\n";
    head += "Content-Type: " + QByteArray::fromStdString(response.contentType) + "\r\n";
    head += "Content-Length: " + QByteArray::number(static_cast<qsizetype>(response.body.size())) + "\r\n";
    head += "Connection: close\r\n\r\n";
    socket->write(head);
    socket->write(response.body.data(), static_cast<qint64>(response.body.size()));
    socket->disconnectFromHost();
}

} // namespace moq2ts
