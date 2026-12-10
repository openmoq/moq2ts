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

namespace moq2ts {

namespace {

const char* reasonPhrase(int status) {
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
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
    return m_server->listen(address, port);
}

quint16 MetricsServer::port() const {
    return m_server->serverPort();
}

QString MetricsServer::errorString() const {
    return m_server->errorString();
}

MetricsServer::Response MetricsServer::respond(const QByteArray& requestHead) const {
    const int lineEnd = requestHead.indexOf("\r\n");
    const QByteArray requestLine = lineEnd >= 0 ? requestHead.left(lineEnd) : requestHead;
    const QList<QByteArray> parts = requestLine.split(' ');
    if (parts.size() != 3 || !parts[2].startsWith("HTTP/1.")) {
        return textError(400, "bad request");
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
    const int headEnd = buffer.indexOf("\r\n\r\n");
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
