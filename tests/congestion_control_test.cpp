// The real moqxr publish path with --cc-algo: the name reaches the connection.
// One that picoquic does not have ends the publish with an error that names it,
// and so does any name with a moqxr that cannot choose a controller.
#include "app/PublishConfig.h"
#include "publish/MoqxrPublisher.h"

#include <atomic>
#include <iostream>
#include <optional>

int main() {
    moq2ts::PublishConfig cfg;
    cfg.moqEndpoint = QStringLiteral("moqt://127.0.0.1:9/moq");
    cfg.namespaceName = QStringLiteral("test/cc");
    cfg.liveSource = true;
    cfg.reconnect = false;
    cfg.insecure = true;
    cfg.quicIdleTimeoutMs = 1000;
    cfg.congestionControl = QStringLiteral("nosuch");
    moq2ts::MoqxrPublisher publisher;
    QString error;
    QObject::connect(&publisher, &moq2ts::MoqxrPublisher::publishError,
                     [&error](const QString& message) { error = message; });
    publisher.connect(cfg);
    std::atomic<bool> running{true};
    const bool published = publisher.publishLiveObjects(
        cfg, QStringLiteral("program-1"), {}, QByteArray(10, 'c'),
        []() -> std::optional<moq2ts::PublishedObject> { return std::nullopt; }, running);
    if (published || !error.contains(QStringLiteral("\"nosuch\""))) {
        std::cerr << "FAIL: expected an error that names the controller (published=" << published
                  << "): " << error.toStdString() << '\n';
        return 1;
    }
    std::cout << "congestion control test passed: " << error.toStdString() << '\n';
    return 0;
}
