#pragma once

#include <QSet>
#include <QString>
#include <QStringList>

#include <atomic>
#include <memory>

#include "../media/SiTables.h"

namespace moq2ts {

class SourceGapLog;

enum class AudioCodecPreset {
    AAC,
    Opus,
};

// The largest token type: a MOQT integer holds at most 2^62 - 1.
inline constexpr qint64 kMaxAuthTokenType = (qint64{1} << 62) - 1;

// The QUIC idle timeout that --quic-idle-timeout and the configuration
// accept, besides 0: from 1 s, below which a connection attempt may time
// out, to 10 minutes.
inline constexpr int kMinQuicIdleTimeoutMs = 1000;
inline constexpr int kMaxQuicIdleTimeoutMs = 600000;

// The congestion controllers that --cc-algo and the configuration accept, by
// their picoquic names.
inline QStringList congestionControls() {
    return {QStringLiteral("newreno"), QStringLiteral("cubic"), QStringLiteral("dcubic"), QStringLiteral("fast"),
            QStringLiteral("bbr"),     QStringLiteral("bbr1"),  QStringLiteral("prague"), QStringLiteral("c4")};
}

// The largest --close-delay.
inline constexpr int kMaxCloseDelayMs = 60000;

struct PublishConfig {
    QString moqEndpoint = "mock://local";
    // The relays to publish to when there are several (--endpoint given more
    // than once, or a relay.endpoint list): RedundantPublisher sends the same
    // Objects to each, and moqEndpoint is the first. Empty for one relay.
    QStringList moqEndpoints;
    QString namespaceName = "live/paul1";

    QString videoSource = QString(); // M2TS file/pipe/URL for H.264 source
    QString audioSource = QString(); // M2TS file/pipe/URL for audio source (optional)
    QString cameraDeviceId = QString(); // UI-selected capture device id
    QString microphoneDeviceId = QString(); // UI-selected capture device id

    int videoWidth = 1920;
    int videoHeight = 1080;
    int videoFramerate = 30;
    int videoTargetBitrateKbps = 2500;
    int keyframeIntervalMs = 1000;  // live H.264 IDR cadence; MOQT group cadence follows it
    bool paceEgress = true; // pace capture object release on real media time

    int audioSampleRate = 48000;
    int audioChannels = 2;
    int audioTargetBitrateKbps = 160;
    AudioCodecPreset audioCodec = AudioCodecPreset::AAC;

    int fragmentDurationMs = 250;
    int targetSegmentBytes = 64 * 1024;
    int programNumber = 0; // 0 selects the first nonzero PAT program

    // MSFTS carriage-profile options (draft-gregoire-moq-msfts feedback, msfts#7).
    // Defaults preserve the historical filtered single-program behavior.
    bool transparentMode = false;   // carry the whole multiplex verbatim (no filter/rewrite)
    // filtered path: the SI tables to keep (--si, or all of them for
    // --retain-si); none when empty.
    QSet<SiTable> siTables;
    bool retainNullPackets = false; // filtered path: also keep null (0x1FFF) packets
    int mpeg2tsMuxRateBps = 0;      // advisory source mux rate; 0 omits the catalog hint
    // Declare the track from the PAT and PMT alone, before media arrives
    // (unmodified carriage).
    bool announceEarly = false;
    // The Group ID of the first Group of each media track.
    std::uint64_t initialGroupId = 0;
    bool pacedFileSource = false;    // pace file-source publishing at media-time rate
    int draftVersion = 22;              // MOQT transport draft version
    bool insecure = false;              // skip verifying the relay certificate (--insecure)
    // A live publish connects to the relay again when the connection ends,
    // and goes on from the next Group (--no-reconnect turns it off).
    bool reconnect = true;
    // The authorization token that the session setup carries, opaque to
    // moq2ts: authToken holds it, or authTokenFile names the file that does.
    // Either may start with "base64:" or "hex:", as moqx-issuer writes it.
    // authTokenType is the token type that the relay expects (moqx:
    // auth.token_type). Never logged.
    QByteArray authToken;
    QString authTokenFile;
    quint64 authTokenType = 16;
    // The QUIC idle timeout offered to the relay, in ms: a relay that vanished
    // is noticed within it. 0 keeps the moqxr default, 30 s.
    int quicIdleTimeoutMs = 0;
    // The congestion controller of the relay connection, one of
    // congestionControls(). Empty keeps the picoquic default, newreno.
    QString congestionControl;
    // How long the session stays open after the whole source went out, before
    // the publisher closes it (--close-delay; see CloseDelay.h). 0 closes at
    // once.
    int closeDelayMs = 2000;
    // The media timeline track of a live track. The editor's copy of MSF asks a
    // publisher to trim it to the track's accessibleWindowTime; the catalog
    // declares that window, and the timeline keeps the records inside it. 0
    // declares nothing and keeps every record. A record weighs about 36 bytes,
    // and every Group repeats the whole timeline.
    int accessibleWindowMs = 300000;
    // False publishes no timeline track (MSF 7 makes it optional).
    bool timelineTrack = true;
    // Set by the pipeline: the source is live (capture, FIFO, pipe, or SRT),
    // so the publish waits for subscribers for as long as it runs, and a
    // session that ends before the source does is an error.
    bool liveSource = false;
    // Set by the pipeline to the PID whose random access points start Groups;
    // the SRT ring buffer resyncs on it after a drop. Null outside SRT ingest.
    std::shared_ptr<std::atomic<int>> resyncPid;
    // Where the SRT ring buffer skipped ahead in the bytes it wrote; the
    // packetizer starts a Group at each gap. Null outside SRT ingest.
    std::shared_ptr<SourceGapLog> sourceGaps;

    bool forceRealtime = true;
    bool useOpenh264 = true;
    bool useLibAvTranscode = true;
    bool useLibOpusFallback = false;
};

} // namespace moq2ts
