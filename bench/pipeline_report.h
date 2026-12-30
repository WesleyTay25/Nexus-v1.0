// The report of the pipeline benchmark. Builds text instead of printing it, so the tests can check it

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include "bench/stats.h"
#include "bench/summary.h"

namespace Nexus::bench{

    // "bare engine" for 0 workers, otherwise "2 workers"
    [[nodiscard]] inline std::string setup_name(std::size_t workers){
        return workers == 0 ? "bare engine" : std::to_string(workers) + (workers == 1 ? " worker" : " workers");
    }

    // ------------------ THROUGHPUT ------------------------------

    struct ThroughputRow{
        std::size_t workers{0}; // 0: the bare engine
        double ns_per_order{0}; // middle of all rounds
        Range range;
        double dispatcher_waited{0};
        double workers_waited{0};
    };

    struct ThroughputGroup{ // one input
        std::string name;
        std::string description;
        std::vector<ThroughputRow> rows; // the first one is the bare engine
    };

    // 100 ns per order -> "10.0", in million orders per second
    [[nodiscard]] inline std::string millions(double ns_per_order) { return with_commas(1'000 / ns_per_order, 1); }

    // How many times as fast as the bare engine: "1.58x"
    [[nodiscard]] inline std::string speed(const ThroughputRow &bare, const ThroughputRow &row) { return with_commas(bare.ns_per_order / row.ns_per_order, 2) + "x"; }

    // All bars share one scale, the longest one is 30 characters. So bars of different inputs can be compared too
    [[nodiscard]] inline std::string throughput_chart(const std::vector<ThroughputGroup> &groups){
        constexpr std::size_t LONGEST = 30;
        double fastest = 0; // orders per ns
        for (const ThroughputGroup &group : groups){
            for (const ThroughputRow &row : group.rows) { fastest = std::max(fastest, 1 / row.ns_per_order); }
        }
        std::string text = "THROUGHPUT    million orders per second, longer is better\n\n";
        for (const ThroughputGroup &group : groups){
            text += "  " + group.name + "    " + group.description + "\n";
            for (const ThroughputRow &row : group.rows){
                const auto length = std::clamp<std::size_t>(static_cast<std::size_t>(std::lround(LONGEST / row.ns_per_order / fastest)), 1, LONGEST);
                text += right(setup_name(row.workers), 15) + "  ";
                for (std::size_t i = 0; i < length; ++i) { text += "█"; }
                text += std::string(LONGEST - length, ' ') + right(millions(row.ns_per_order) + " M", 8) + right(speed(group.rows.front(), row), 9) + "\n";
            }
            text += "\n";
        }
        return text;
    }

    // For --verbose: how much the rounds differed, and which stage had to wait for the next one
    [[nodiscard]] inline std::string throughput_details(const std::vector<ThroughputGroup> &groups){
        std::string text = "THROUGHPUT    range of the rounds in million orders per second, and how often a queue was full\n\n";
        for (const ThroughputGroup &group : groups){
            text += "  " + group.name + "\n" + right("", 15) + right("range", 16) + right("dispatcher waited", 21) + right("workers waited", 18) + "\n";
            for (const ThroughputRow &row : group.rows){
                text += right(setup_name(row.workers), 15) + right(millions(row.range.high) + " - " + millions(row.range.low), 16); // the most ns is the fewest orders per second
                text += right(row.workers == 0 ? "-" : with_commas(row.dispatcher_waited * 100, 1) + "%", 21);
                text += right(row.workers == 0 ? "-" : with_commas(row.workers_waited * 100, 1) + "%", 18) + "\n";
            }
            text += "\n";
        }
        return text;
    }

    // ------------------ LATENCY ------------------------------

    struct LatencyCell{
        int rounds_kept_up{0};
        double p50{0}; // ns, middle of all rounds
        double p99{0};
        double p999{0};
    };

    // cells[rate][setup]
    struct LatencyResults{
        std::vector<std::size_t> setups; // number of workers, 0 is the bare engine and comes first
        std::vector<double> rates; // orders per second, slowest first
        std::vector<std::vector<LatencyCell>> cells;
        int rounds{0};
    };

    // If orders arrive faster than a setup can handle them, its latency only shows how long we kept going. Such a number must not be shown
    // One bad round is allowed, because macOS may have interrupted it
    enum class Verdict { GOOD, UNSTABLE, OVERLOADED };
    [[nodiscard]] inline Verdict verdict(int rounds_kept_up, int rounds){
        if (2 * rounds_kept_up <= rounds) { return Verdict::OVERLOADED; }
        return rounds_kept_up >= rounds - 1 ? Verdict::GOOD : Verdict::UNSTABLE;
    }

    [[nodiscard]] inline std::string rounds_text(const LatencyCell &cell, int rounds) { return std::to_string(cell.rounds_kept_up) + "/" + std::to_string(rounds); }

    // a row per arrival rate, a column per setup. `show` turns a cell into text
    template<typename Show>
    [[nodiscard]] std::string latency_grid(const LatencyResults &results, const Show &show){
        std::string text = right("orders/s", 11);
        for (const std::size_t workers : results.setups) { text += right(setup_name(workers), 17); }
        text += "\n";
        for (std::size_t rate = 0; rate < results.rates.size(); ++rate){
            text += right(with_commas(results.rates[rate] / 1e6, 1) + " M", 11);
            for (const LatencyCell &cell : results.cells[rate]) { text += right(show(cell), 17); }
            text += "\n";
        }
        return text + "\n";
    }

    // the numbers of a cell, or why there are none
    template<typename Show>
    [[nodiscard]] std::string if_good(const LatencyCell &cell, int rounds, const Show &show){
        switch (verdict(cell.rounds_kept_up, rounds)){
            case Verdict::GOOD: return show(cell);
            case Verdict::UNSTABLE: return "unstable " + rounds_text(cell, rounds);
            case Verdict::OVERLOADED: break;
        }
        return "overloaded";
    }

    [[nodiscard]] inline std::string latency_table(const LatencyResults &results){
        std::string text = "LATENCY    typical / p99 in ns, balanced input, shorter is better\n\n";
        text += latency_grid(results, [&](const LatencyCell &cell) {
            return if_good(cell, results.rounds, [](const LatencyCell &good) { return with_commas(good.p50, 0) + " / " + with_commas(good.p99, 0); });
        });
        // the exact rules, see verdict() above and kept_up() in pipeline_runner.h
        const std::string rounds = std::to_string(results.rounds);
        text += "  A round keeps up if its last order is done on time. At most 0.2% + 100 microseconds late is still on time\n";
        text += "  overloaded: only " + std::to_string(results.rounds / 2) + " or fewer of the " + rounds + " rounds kept up. Orders arrive faster than this setup can handle them\n";
        for (const auto &row : results.cells){
            for (const LatencyCell &cell : row){
                if (verdict(cell.rounds_kept_up, results.rounds) != Verdict::UNSTABLE) { continue; }
                const std::string example = rounds_text(cell, results.rounds);
                return text + "  unstable " + example + ": only " + std::to_string(cell.rounds_kept_up) + " of the " + rounds + " rounds kept up, so there is no reliable number. At least " + std::to_string(results.rounds - 1) + " are needed\n\n";
            }
        }
        return text + "\n";
    }

    // For --verbose
    [[nodiscard]] inline std::string latency_details(const LatencyResults &results){
        std::string text = "P99.9    1 in 1,000 orders is slower than this, in ns\n\n";
        text += latency_grid(results, [&](const LatencyCell &cell) {
            return if_good(cell, results.rounds, [](const LatencyCell &good) { return with_commas(good.p999, 0); });
        });
        text += "KEPT UP    in how many rounds the orders were handled as fast as they arrived\n\n";
        return text + latency_grid(results, [&](const LatencyCell &cell) { return rounds_text(cell, results.rounds); });
    }

    // ------------------ SUMMARY ------------------------------

    // The lowest rate from which the pipeline has the lower p99, whatever its number of workers. 0 if there is none
    // A setup without a reliable number can't win, but it can lose. "From" is a promise about all higher rates: the bare engine must not win at any of them
    [[nodiscard]] inline double pipeline_wins_from(const LatencyResults &results){
        double from = 0;
        for (std::size_t rate = results.rates.size(); rate-- > 0;){
            const std::vector<LatencyCell> &cells = results.cells[rate];
            const auto good = [&](const LatencyCell &cell) { return verdict(cell.rounds_kept_up, results.rounds) == Verdict::GOOD; };
            const LatencyCell &bare = cells.front();
            const bool wins = std::any_of(cells.begin() + 1, cells.end(), [&](const LatencyCell &cell) { return good(cell) && (!good(bare) || cell.p99 < bare.p99); });
            if (wins) { from = results.rates[rate]; }
            else if (good(bare)) { break; }
        }
        return from;
    }

    // The most important answers, all worked out from the results. Leave out what wasn't measured: nullptr for no throughput, no cells for no latency
    [[nodiscard]] inline std::string pipeline_summary(const ThroughputGroup *balanced, const LatencyResults &latency){
        std::string text = "SUMMARY\n";
        if (balanced != nullptr){
            const auto best = std::min_element(balanced->rows.begin(), balanced->rows.end(), [](const ThroughputRow &a, const ThroughputRow &b) { return a.ns_per_order < b.ns_per_order; });
            text += "  Highest throughput     " + millions(best->ns_per_order) + " M orders/s with ";
            text += best->workers == 0 ? "the bare engine, the pipeline is never faster" : setup_name(best->workers) + ", " + speed(balanced->rows.front(), *best) + " the bare engine";
            text += " (balanced input)\n";
        }
        if (!latency.cells.empty()){
            // the smallest pipeline at a quiet moment, so this is only the price of passing an order on, not of waiting in a queue
            const auto rate = std::find(latency.rates.begin(), latency.rates.end(), 1e6);
            const auto one = std::find(latency.setups.begin(), latency.setups.end(), 1U);
            if (rate != latency.rates.end() && one != latency.setups.end()){
                const std::vector<LatencyCell> &cells = latency.cells[static_cast<std::size_t>(rate - latency.rates.begin())];
                const LatencyCell &bare = cells.front();
                const LatencyCell &worker = cells[static_cast<std::size_t>(one - latency.setups.begin())];
                const bool known = verdict(bare.rounds_kept_up, latency.rounds) == Verdict::GOOD && verdict(worker.rounds_kept_up, latency.rounds) == Verdict::GOOD;
                const double cost = worker.p50 - bare.p50;
                text += "  Cost of the pipeline   " + (known ? (cost < 0 ? "" : "+") + with_commas(cost, 0) + " ns on a typical order" : std::string("unknown, a setup did not keep up")) + " (1 worker, 1 M orders/s)\n";
            }
            const double from = pipeline_wins_from(latency);
            text += "  Pipeline has lower p99 " + (from > 0 ? "from " + with_commas(from / 1e6, 1) + " M orders/s (of the rates tested)" : std::string("at no tested rate")) + "\n";
        }
        return text + "\n";
    }
}
