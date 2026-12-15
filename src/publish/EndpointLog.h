#pragma once

#include "../app/MetricsSnapshot.h"

#include <QString>

namespace moq2ts {

// The relay endpoint as a log line or an error message shows it: without the
// query, the fragment and any user:password@, which may carry a token. The same
// text as the endpoint label of /metrics.
inline QString endpointForLog(const QString& endpoint) {
    return QString::fromStdString(endpointLabel(endpoint.toStdString()));
}

}  // namespace moq2ts
