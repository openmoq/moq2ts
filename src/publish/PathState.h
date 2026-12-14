#pragma once

#include <optional>

namespace moq2ts {

// Whether one relay path is up, and how often it came back. A path is up
// while its relay has accepted the namespace in the current session; it is
// down before the first acceptance and after a session ends. observe() takes
// one reading of that flag (the CLI reads it every 200 ms, so a session
// shorter than that may go unseen). Every rise after the first is a
// reconnection.
class PathState {
public:
    // Records a reading. Returns the new state when it differs from the
    // last one, nothing otherwise.
    std::optional<bool> observe(bool up) {
        if (up == m_up) {
            return std::nullopt;
        }
        m_up = up;
        if (up) {
            if (m_wasUp) {
                ++m_reconnects;
            }
            m_wasUp = true;
        }
        return up;
    }

    bool up() const { return m_up; }

    // The sessions accepted after the first one.
    int reconnects() const { return m_reconnects; }

private:
    bool m_up = false;
    bool m_wasUp = false;
    int m_reconnects = 0;
};

} // namespace moq2ts
