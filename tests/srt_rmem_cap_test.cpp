#include "media/SrtSource.h"

#include <iostream>
#include <string>

using moq2ts::SrtSource;

namespace {
bool expect(bool cond, const std::string& msg) {
    if (!cond) { std::cerr << "FAIL: " << msg << '\n'; return false; }
    return true;
}
} // namespace

int main() {
    bool ok = true;

    // A limit below the request: the warning names the limit, the request, the
    // size the socket gets (twice the limit), and the size it asked for (twice
    // the request).
    const auto capped = SrtSource::rmemCapWarning(8388608, 212992);
    ok &= expect(capped.has_value(), "a 212992 limit under an 8388608 request warns");
    if (capped) {
        const std::string text = capped->toStdString();
        ok &= expect(text == "net.core.rmem_max=212992 caps udp_rcvbuf_bytes=8388608: the UDP receive "
                             "buffer gets 425984 bytes instead of 16777216; raise net.core.rmem_max",
                     "the warning reads: " + text);
    }

    // A limit at or above the request: no warning.
    ok &= expect(!SrtSource::rmemCapWarning(8388608, 8388608), "a limit equal to the request is quiet");
    ok &= expect(!SrtSource::rmemCapWarning(8388608, 16777216), "a limit above the request is quiet");

    // An unknown limit (unreadable or unparsed file) or no request: no warning.
    ok &= expect(!SrtSource::rmemCapWarning(8388608, 0), "an unknown limit is quiet");
    ok &= expect(!SrtSource::rmemCapWarning(8388608, -1), "a negative limit is quiet");
    ok &= expect(!SrtSource::rmemCapWarning(0, 212992), "no request is quiet");

    if (!ok) return 1;
    std::cout << "srt rmem cap tests passed\n";
    return 0;
}
