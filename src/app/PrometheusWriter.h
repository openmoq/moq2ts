#pragma once

// A small writer for the Prometheus text exposition format 0.0.4
// (https://prometheus.io/docs/instrumenting/exposition_formats/), modelled on
// the moqx relay's stats/PrometheusFormat.h so that the publisher and the
// relay answer scrapes the same way. No Qt: the GUI and tests use it too.

#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace moq2ts {

// Escapes a label value: the format defines only \\, \" and \n.
inline std::string escapePrometheusLabelValue(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        default: out += c;
        }
    }
    return out;
}

using PrometheusLabels = std::vector<std::pair<std::string, std::string>>;

class PrometheusWriter {
public:
    // omitMetadata drops the # HELP / # TYPE lines, as moqx's omit_metadata.
    explicit PrometheusWriter(bool omitMetadata = false)
        : m_omitMetadata(omitMetadata) {}

    // Labels added to every sample, after its own.
    void setCommonLabels(PrometheusLabels labels) { m_common = std::move(labels); }

    // Starts a metric family: its samples must follow, all of them together.
    void family(std::string_view name, std::string_view type, std::string_view help) {
        if (m_omitMetadata) {
            return;
        }
        m_out += "# HELP ";
        m_out += name;
        m_out += ' ';
        m_out += help;
        m_out += "\n# TYPE ";
        m_out += name;
        m_out += ' ';
        m_out += type;
        m_out += '\n';
    }

    void sample(std::string_view name, const PrometheusLabels& labels, std::int64_t value) {
        line(name, labels);
        m_out += std::to_string(value);
        m_out += '\n';
    }
    void sample(std::string_view name, const PrometheusLabels& labels, std::uint64_t value) {
        line(name, labels);
        m_out += std::to_string(value);
        m_out += '\n';
    }
    void sample(std::string_view name, const PrometheusLabels& labels, int value) {
        sample(name, labels, static_cast<std::int64_t>(value));
    }
    void sample(std::string_view name, const PrometheusLabels& labels, bool value) {
        sample(name, labels, static_cast<std::int64_t>(value ? 1 : 0));
    }
    void sample(std::string_view name, const PrometheusLabels& labels, double value) {
        line(name, labels);
        m_out += formatDouble(value);
        m_out += '\n';
    }

    const std::string& text() const { return m_out; }
    std::string take() { return std::move(m_out); }

    // Shortest text that reads back as the same double; integers have no
    // fraction, timestamps keep milliseconds. Always with a '.': the format
    // allows no other decimal separator, and std::to_chars, unlike printf,
    // ignores the locale (QCoreApplication sets the system's on Unix, a ','
    // in de_DE for example).
    static std::string formatDouble(double value) {
        if (std::isnan(value)) {
            return "NaN";
        }
        if (std::isinf(value)) {
            return value > 0 ? "+Inf" : "-Inf";
        }
        char buffer[64];
        const bool integral = value == std::floor(value) && std::fabs(value) < 1e15;
        const std::to_chars_result result =
            integral ? std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed, 0)
                     : std::to_chars(buffer, buffer + sizeof(buffer), value);
        return std::string(buffer, result.ptr);
    }

private:
    void line(std::string_view name, const PrometheusLabels& labels) {
        m_out += name;
        if (labels.empty() && m_common.empty()) {
            m_out += ' ';
            return;
        }
        m_out += '{';
        bool first = true;
        const auto add = [&](const std::pair<std::string, std::string>& label) {
            if (!first) {
                m_out += ',';
            }
            first = false;
            m_out += label.first;
            m_out += "=\"";
            m_out += escapePrometheusLabelValue(label.second);
            m_out += '"';
        };
        for (const auto& label : labels) {
            add(label);
        }
        for (const auto& label : m_common) {
            add(label);
        }
        m_out += "} ";
    }

    bool m_omitMetadata = false;
    PrometheusLabels m_common;
    std::string m_out;
};

} // namespace moq2ts
