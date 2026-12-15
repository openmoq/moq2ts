// The publisher's namespace and track labels must be exactly what the moqx
// relay's /metrics/track produces for the same names, or a query that joins
// the two returns nothing, silently. The vectors of safeName() are those of
// moqx's own test/SafeTrackNameTest.cpp; the namespace ones follow how moqxr
// splits the configured namespace into tuple fields on the wire
// (split_track_namespace in moqt_control_messages.cpp).

#include <cstdio>
#include <string>
#include <string_view>

#include "app/MetricsSnapshot.h"

namespace {

int g_failures = 0;

void expectEq(const std::string& actual, const std::string& expected, const char* what) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL: %s: got \"%s\", expected \"%s\"\n", what, actual.c_str(), expected.c_str());
        ++g_failures;
    }
}

} // namespace

int main() {
    using moq2ts::safeName;
    using moq2ts::safeNamespace;
    using moq2ts::endpointLabel;

    // moqx test/SafeTrackNameTest.cpp.
    expectEq(safeName("abcXYZ019_"), "abcXYZ019_", "pass-through set");
    expectEq(safeName("a.b"), "a.2eb", "dot");
    expectEq(safeName("a/b"), "a.2fb", "slash");
    expectEq(safeName(" "), ".20", "space");
    expectEq(safeName("\n"), ".0a", "newline");
    expectEq(safeName("\xff"), ".ff", "high byte");
    expectEq(safeName(std::string_view("\0", 1)), ".00", "NUL");
    expectEq(safeName("a-b"), "a.2db", "dash is encoded, since it joins tuple fields");
    expectEq(safeName("video-1"), "video.2d1", "moqx track video-1");

    // The track names moq2ts publishes.
    expectEq(safeName("catalog"), "catalog", "catalog track");
    expectEq(safeName("mux-1"), "mux.2d1", "unmodified track");
    expectEq(safeName("program-101"), "program.2d101", "per-program track");
    expectEq(safeName("program-101.timeline"), "program.2d101.2etimeline", "timeline track");
    expectEq(safeName("\xc3\xa9"), ".c3.a9", "UTF-8 bytes one by one");

    // Namespaces, as moqx joins the tuple fields with '-'.
    expectEq(safeNamespace("conf.example.com/room 1"), "conf.2eexample.2ecom-room.201",
             "moqx docs/metrics.md example");
    expectEq(safeNamespace("conf/room1/layer0"), "conf-room1-layer0", "three fields");
    expectEq(safeNamespace("live/ch1"), "live-ch1", "two fields");
    expectEq(safeNamespace("live"), "live", "one field");
    expectEq(safeNamespace("live//ch1/"), "live-ch1", "empty fields are not sent");
    expectEq(safeNamespace("/live"), "live", "leading slash");
    expectEq(safeNamespace("/"), ".2f", "no field left: the whole string is one");
    expectEq(safeNamespace(""), "", "empty");
    expectEq(safeNamespace("a-b/c d"), "a.2db-c.20d", "dash and space inside fields");
    expectEq(safeNamespace("conf.example.com/bin\xff\x01"), "conf.2eexample.2ecom-bin.ff.01",
             "moqx full-name vector, namespace part");

    // The relay endpoint label: no query, fragment or user:password@.
    expectEq(endpointLabel("mock://local?token=secret"), "mock://local", "query removed");
    expectEq(endpointLabel("https://relay.example:443/moq#frag"), "https://relay.example:443/moq", "fragment removed");
    expectEq(endpointLabel("moqt://user:pw@relay:4443/moq?token=x"), "moqt://relay:4443/moq",
             "userinfo and query removed");
    expectEq(endpointLabel("moqt://a@b@relay:4443"), "moqt://relay:4443", "the last '@' ends the userinfo");
    expectEq(endpointLabel("relay.example:4443"), "relay.example:4443", "bare host:port unchanged");
    expectEq(endpointLabel("user@relay.example:4443/moq"), "relay.example:4443/moq", "userinfo without a scheme");
    expectEq(endpointLabel("moqt://[::1]:4443/moq?t=1"), "moqt://[::1]:4443/moq", "IPv6 literal kept");
    expectEq(endpointLabel("https://relay/path@x"), "https://relay/path@x", "an '@' in the path is not userinfo");
    expectEq(endpointLabel("  mock://local  "), "mock://local", "whitespace trimmed");
    expectEq(endpointLabel(""), "", "empty");

    if (g_failures == 0) {
        std::printf("metrics label encoding tests passed\n");
        return 0;
    }
    return 1;
}
