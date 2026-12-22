#pragma once

#include <QString>

namespace moq2ts {

// One line of an --endpoints-file without its comment, trimmed: a '#' at the
// start of the line or after a space or a tab starts a comment that runs to
// the end of the line. A '#' inside a URL (a fragment) stays. Empty for a
// blank line or a line that holds only a comment.
inline QString endpointsFileLine(const QString& raw) {
    QString line = raw;
    for (qsizetype n = 0; n < line.size(); ++n) {
        if (line.at(n) == QLatin1Char('#') && (n == 0 || line.at(n - 1) == QLatin1Char(' ') ||
                                               line.at(n - 1) == QLatin1Char('\t'))) {
            line.truncate(n);
            break;
        }
    }
    return line.trimmed();
}

}  // namespace moq2ts
