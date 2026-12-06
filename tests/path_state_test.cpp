#include "publish/PathState.h"

#include <iostream>
#include <string>

using moq2ts::PathState;

namespace {
bool expect(bool cond, const std::string& msg) {
    if (!cond) { std::cerr << "FAIL: " << msg << '\n'; return false; }
    return true;
}

// A path starts down, and its first acceptance is not a reconnection.
bool firstAcceptanceIsNotAReconnection() {
    PathState path;
    bool ok = expect(!path.up(), "a new path is down");
    ok &= expect(!path.observe(false).has_value(), "down while down is no change");
    ok &= expect(path.observe(true) == true, "the first acceptance brings the path up");
    ok &= expect(path.up() && path.reconnects() == 0, "up, with no reconnection");
    return ok;
}

// Each time the path comes back up counts once, however many readings follow.
bool eachReturnCountsOnce() {
    PathState path;
    path.observe(true);
    bool ok = expect(path.observe(false) == false, "a lost session brings the path down");
    ok &= expect(path.observe(true) == true, "an accepted session brings it up again");
    ok &= expect(!path.observe(true).has_value(), "up while up is no change");
    path.observe(false);
    path.observe(true);
    ok &= expect(path.reconnects() == 2, "two returns are two reconnections, not " + std::to_string(path.reconnects()));
    return ok;
}

// A path that never came up has no reconnection, however often it is read.
bool neverUpNeverReconnects() {
    PathState path;
    for (int i = 0; i < 5; ++i) {
        path.observe(false);
    }
    return expect(!path.up() && path.reconnects() == 0, "a path never accepted stays down with 0 reconnections");
}
} // namespace

int main() {
    bool ok = firstAcceptanceIsNotAReconnection();
    ok &= eachReturnCountsOnce();
    ok &= neverUpNeverReconnects();
    if (!ok) {
        return 1;
    }
    std::cout << "path state tests passed\n";
    return 0;
}
