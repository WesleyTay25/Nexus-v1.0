// The short report: one small table per question. bench --verbose adds everything else
// Builds text instead of printing it, so the tests can check it

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "bench/cache_latency.h"

namespace Nexus::bench{

    // the numbers of one scenario that the short report needs
    struct Headline{
        double ns{0}; // typical time of one operation
        double p99{0};
        double p999{0};
        double millions_per_second{0}; // messages
    };
    using Headlines = std::map<std::string, Headline>; // by scenario name. Scenarios that didn't run are missing

    // 23188.34 -> "23,188.3"
    [[nodiscard]] inline std::string with_commas(double value, int decimals){
        char buffer[64];
        std::snprintf(buffer, sizeof buffer, "%.*f", decimals, value);
        std::string text = buffer;
        const std::size_t point = text.find('.');
        const std::size_t start = text.front() == '-' ? 1 : 0;
        for (std::size_t i = point == std::string::npos ? text.size() : point; i > start + 3; i -= 3) { text.insert(i - 3, ","); }
        return text;
    }

    // text pushed to the right edge of a column
    [[nodiscard]] inline std::string right(const std::string &text, std::size_t width){
        return text.size() >= width ? " " + text : std::string(width - text.size(), ' ') + text;
    }

    // A title in the middle of a line of dashes, 89 characters wide: ------ ENGINE ------
    [[nodiscard]] inline std::string banner(const std::string &title){
        const std::size_t dashes = 87 - std::min<std::size_t>(title.size(), 87);
        return std::string(dashes / 2, '-') + " " + title + " " + std::string(dashes - dashes / 2, '-') + "\n";
    }

    struct Row{
        double size; // how many orders, levels, stops or prices
        std::string scenario;
    };

    // Shows how the time grows with the size. The last two columns, "size" and "time", compare with the first row whose size isn't 0:
    // if both grow equally the cost per item stays the same, if time is far ahead the engine gets slower per item
    // `each` adds a column with the time per item, leave it empty when that has no meaning
    // Rows that weren't measured are left out, and so is the whole table if nothing is left
    [[nodiscard]] inline std::string table(const std::string &title, const std::string &unit, const std::string &each, const std::vector<Row> &rows, const Headlines &results){
        const auto base = std::find_if(rows.begin(), rows.end(), [](const Row &row) { return row.size > 0; });
        const auto base_result = base == rows.end() ? results.end() : results.find(base->scenario);

        std::string body;
        for (const Row &row : rows){
            const auto result = results.find(row.scenario);
            if (result == results.end()) { continue; }
            const bool comparable = row.size > 0 && base_result != results.end();
            body += right(with_commas(row.size, 0), 16) + right(with_commas(result->second.ns, 1) + " ns", 16);
            body += right(each.empty() ? "" : with_commas(result->second.ns / row.size, 1) + " ns", 16);
            body += right(comparable ? with_commas(row.size / base->size, 1) + "x" : "-", 9);
            body += right(comparable ? with_commas(result->second.ns / base_result->second.ns, 1) + "x" : "-", 9) + "\n";
        }
        if (body.empty()) { return ""; }
        return title + "\n" + right(unit, 16) + right("time", 16) + right(each, 16) + right("size", 9) + right("time", 9) + "\n" + body + "\n";
    }

    [[nodiscard]] inline std::string summary(const Headlines &results, const CacheLatency &latency){
        char line[160];
        std::string flow;
        const auto add_flow = [&](const char *name, const char *description) {
            const auto result = results.find(name);
            if (result == results.end()) { return; }
            const Headline &h = result->second;
            std::snprintf(line, sizeof line, "  %-8s%-23s%12.2f M%7.0f ns%7.0f ns%7.0f ns\n", name, description, h.millions_per_second, h.ns, h.p99, h.p999);
            flow += line;
        };
        add_flow("market", "95% of orders cancelled");
        add_flow("mixed", "14% of messages trade");

        std::string text;
        if (!flow.empty()){
            text += "REALISTIC FLOW\n" + right("messages/s", 47) + right("typical", 10) + right("p99", 10) + right("p99.9", 10) + "\n" + flow + "\n";
        }
        text += table("BOOK    cancel + add, by number of live orders", "live orders", "",
            {{1'000, "book-1000"}, {10'000, "book-10000"}, {100'000, "book-100000"}, {300'000, "book-300000"}}, results);
        text += table("BOOK-FULL    same, once the finished ID history is full", "live orders", "",
            {{1'000, "book-full-1000"}, {10'000, "book-full-10000"}, {100'000, "book-full-100000"}, {300'000, "book-full-300000"}}, results);
        text += table("SWEEP    one order clearing several price levels", "levels", "per level",
            {{1, "sweep-1"}, {10, "sweep-10"}, {100, "sweep-100"}}, results);
        text += table("CASCADE    one trade setting off several stops", "stops", "per stop",
            {{1, "cascade-1"}, {10, "cascade-10"}, {100, "cascade-100"}}, results);
        text += table("STOP-CANCEL    cancel + add, by number of waiting stops", "waiting stops", "",
            {{1'000, "stop-cancel-1000"}, {10'000, "stop-cancel-10000"}}, results);
        // drift-25000 is only in --verbose: it shows the same thing as 10,000
        text += table("DRIFT    add + cancel, after the price has moved", "old prices", "",
            {{0, "drift-0"}, {100, "drift-100"}, {1'000, "drift-1000"}, {10'000, "drift-10000"}}, results);
        text += table("BOUNCE    add + cancel, price standing still (1) or moving up and down over 5 levels", "levels used", "",
            {{1, "bounce-1"}, {5, "bounce-5"}}, results);

        std::snprintf(line, sizeof line, "MEMORY    this computer, not the engine\n  L1 cache %.1f ns    L2 cache %.1f ns    main memory %.1f ns\n\n", latency.l1, latency.l2, latency.memory);
        return text + line;
    }
}
