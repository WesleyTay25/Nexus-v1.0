// pipeline_bench: measures the multi-worker pipeline and compares it with the bare engine on the same orders
//   pipeline_bench                 throughput and latency, 15 rounds
//   pipeline_bench throughput      only one of the two (or: latency)
//   pipeline_bench --verbose       also p99.9, ranges, queue waits, "fewer books" and how many rounds kept up
//   pipeline_bench --quick         3 rounds, to check that things work. Not for real results
//   pipeline_bench --no-save       don't add the results to results/pipeline.jsonl

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bench/clock.h"
#include "bench/machine.h"
#include "bench/pipeline_report.h"
#include "bench/pipeline_runner.h"
#include "bench/stats.h"
#include "bench/streams.h"
#include "build_info.h"
#include "core/thread_priority.h"
#include "support/rng.h"

using namespace Nexus;
using namespace Nexus::bench;

namespace{

    using Engine = matching::MatchingEngine<>; // the normal sizes, the same as in bench

    const std::vector<std::size_t> SETUPS{0, 1, 2, 4}; // number of workers, 0 is the bare engine
    const std::vector<double> RATES{0.5e6, 1e6, 2e6, 4e6, 6e6, 8e6, 10e6}; // orders per second, slowest first
    constexpr double LATENCY_SECONDS = 0.25; // how long one latency run lasts at most

    struct ThroughputSeries{
        const Stream *stream{nullptr};
        std::size_t workers{0};
        std::vector<double> ns; // one per round
        std::vector<double> dispatcher_waited;
        std::vector<double> workers_waited;
    };

    struct LatencySeries{
        double rate{0};
        std::size_t workers{0};
        std::size_t expected_events{0};
        std::vector<double> p50; // one per round
        std::vector<double> p99;
        std::vector<double> p999;
        std::vector<double> kept_up; // 1 if this round kept up, otherwise 0
        double worst{0}; // of all rounds

        [[nodiscard]] int rounds_kept_up() const { return static_cast<int>(std::count(kept_up.begin(), kept_up.end(), 1.0)); }
    };

    // Adds JSON lines to results/pipeline.jsonl, all with the same information about the machine
    class ResultsFile{
        public:
        ResultsFile(const Machine &machine, bool official, int rounds){
            const std::filesystem::path folder = std::filesystem::path(NEXUS_SOURCE_DIR) / "results";
            std::error_code error;
            std::filesystem::create_directories(folder, error);
            file_ = std::fopen((folder / "pipeline.jsonl").c_str(), "a");
            char time[32]{};
            const std::time_t now = std::time(nullptr);
            std::strftime(time, sizeof time, "%Y-%m-%dT%H:%M:%S%z", std::localtime(&now));
            char numbers[160];
            std::snprintf(numbers, sizeof numbers, "\"battery\":%s,\"load\":%.2f,\"interruption_ns\":%.0f,\"rounds\":%d,", machine.on_battery ? "true" : "false", machine.load,
                static_cast<double>(machine.noise.longest_gap) * TickClock::ns_per_tick(), rounds);
            start_ = std::string("{\"time\":\"") + time + "\",\"commit\":\"" NEXUS_COMMIT "\",\"dirty\":" + (NEXUS_DIRTY ? "true" : "false") + ",\"official\":" + (official ? "true" : "false") +
                ",\"cpu\":\"" + json_escape(machine.cpu) + "\",\"compiler\":\"" + json_escape(__VERSION__) + "\",\"flags\":\"" + json_escape(NEXUS_FLAGS) + "\"," + numbers;
        }

        void add(const ThroughputSeries &series){
            if (file_ == nullptr) { return; }
            std::fprintf(file_, "%s\"kind\":\"throughput\",\"stream\":\"%s\",\"input\":\"%016llx\",\"workers\":%zu,\"ns_per_order\":%.2f,\"dispatcher_waited\":%.4f,\"workers_waited\":%.4f,\"each_round\":%s}\n",
                start_.c_str(), series.stream->name.c_str(), static_cast<unsigned long long>(series.stream->hash), series.workers, median(series.ns), median(series.dispatcher_waited), median(series.workers_waited),
                list(series.ns, 2).c_str());
        }
        void add(const LatencySeries &series, const Stream &stream){
            if (file_ == nullptr) { return; }
            std::fprintf(file_, "%s\"kind\":\"latency\",\"stream\":\"%s\",\"input\":\"%016llx\",\"workers\":%zu,\"rate\":%.0f,\"rounds_kept_up\":%d,\"p50\":%.0f,\"p99\":%.0f,\"p999\":%.0f,\"worst\":%.0f,",
                start_.c_str(), stream.name.c_str(), static_cast<unsigned long long>(stream.hash), series.workers, series.rate, series.rounds_kept_up(),
                median(series.p50), median(series.p99), median(series.p999), series.worst);
            std::fprintf(file_, "\"each_round\":{\"kept_up\":%s,\"p50\":%s,\"p99\":%s,\"p999\":%s}}\n", list(series.kept_up, 0).c_str(), list(series.p50, 0).c_str(),
                list(series.p99, 0).c_str(), list(series.p999, 0).c_str());
        }

        [[nodiscard]] bool close(){ return file_ != nullptr && std::fclose(file_) == 0; }

        private:
        // one value per round: [1.25,1.50]
        [[nodiscard]] static std::string list(const std::vector<double> &values, int decimals){
            std::string text = "[";
            for (const double value : values){
                char number[32];
                std::snprintf(number, sizeof number, "%s%.*f", text.size() == 1 ? "" : ",", decimals, value);
                text += number;
            }
            return text + "]";
        }

        std::FILE *file_{nullptr};
        std::string start_;
    };

    [[nodiscard]] Throughput measure_throughput(const Stream &stream, std::size_t workers){
        return workers == 0 ? engine_throughput<TickClock, Engine>(stream) : pipeline_throughput<TickClock, Engine>(stream, workers);
    }

    [[nodiscard]] std::size_t orders_at(const Stream &stream, double rate){
        return std::min(stream.messages.size(), static_cast<std::size_t>(rate * LATENCY_SECONDS));
    }

    [[nodiscard]] Latencies measure_latency(const Stream &stream, std::size_t workers, double rate){
        const std::size_t orders = orders_at(stream, rate);
        const double interval = 1e9 / rate / TickClock::ns_per_tick();
        if (workers > 0) { return pipeline_latency<TickClock, Engine>(stream, workers, orders, interval); }
        Engine engine;
        engine.prepare_symbol(stream.symbols);
        send_all(engine, stream.setup);
        return engine_latency<TickClock>(engine, std::span(stream.messages).first(orders), interval);
    }

    // One series per rate and setup, each with the number of events it must cause
    // A slow rate only uses the first part of the stream, so the reference book's total can't be used for all of them. Counted by the engine, before any timing
    [[nodiscard]] std::vector<LatencySeries> prepare_latency(const Stream &stream){
        Engine engine;
        engine.prepare_symbol(stream.symbols);
        send_all(engine, stream.setup);
        std::vector<LatencySeries> all;
        std::size_t sent = 0;
        std::size_t events = 0;
        for (const double rate : RATES){
            const std::size_t orders = orders_at(stream, rate);
            events += send_all(engine, std::span(stream.messages).subspan(sent, orders - sent));
            sent = orders;
            for (const std::size_t workers : SETUPS) { all.push_back({.rate = rate, .workers = workers, .expected_events = events}); }
        }
        return all;
    }

    int stopped(const char *what){
        clear_progress();
        std::printf("%s produced a wrong number of events while being timed, stopping\n", what);
        return 1;
    }
}

int main(int argc, char **argv){
    int rounds = 15;
    bool save = true;
    bool verbose = false;
    bool throughput = false;
    bool latency = false;
    for (int i = 1; i < argc; ++i){
        const std::string_view argument = argv[i];
        if (argument == "--quick") { rounds = 3; }
        else if (argument == "--no-save") { save = false; }
        else if (argument == "--verbose") { verbose = true; }
        else if (argument == "throughput") { throughput = true; }
        else if (argument == "latency") { latency = true; }
        else {
            std::printf("usage: pipeline_bench [--quick] [--verbose] [--no-save] [throughput] [latency]\n");
            return argument == "--help" ? 0 : 1;
        }
    }
    if (!throughput && !latency) { throughput = latency = true; }

    std::setvbuf(stdout, nullptr, _IOLBF, 0); // show every line immediately, also when the output goes to a file
    core::prefer_fast_core(); // this thread is the bare engine, and the pipeline's dispatcher
    const Machine machine = inspect_machine();
    const std::vector<std::string> found = problems(machine, rounds);
    print_header("PIPELINE", machine, found);

    // 1. prepare the orders and check the pipeline's answers, before any timing
    std::vector<Stream> streams{make_balanced()}; // latency only uses this one
    if (throughput){
        streams.push_back(make_hot());
        streams.push_back(make_single());
    }
    std::size_t checks = 0;
    std::size_t right_answers = 0;
    for (const Stream &stream : streams){
        for (const std::size_t workers : SETUPS){
            if (workers == 0) { continue; }
            show_progress("Checking", ++checks, streams.size() * (SETUPS.size() - 1));
            if (pipeline_matches_reference<Engine>(stream, workers)) { ++right_answers; }
            else {
                clear_progress();
                std::printf("WRONG ANSWERS: %s with %s\n", stream.name.c_str(), setup_name(workers).c_str());
            }
        }
    }
    clear_progress();
    std::printf("Check: %zu of %zu combinations match the reference books\n\n", right_answers, checks);
    if (right_answers != checks){
        std::printf("Nothing was timed. Run the pipeline tests to find the bug\n");
        return 1;
    }

    // 2. Every round measures everything once with new engines, in a new random order. If the Mac slows down for a while, all of them share it
    support::Rng rng(1);
    const Stream share = share_of_worker(streams.front(), 0, SETUPS.back());
    std::vector<ThroughputSeries> throughputs;
    if (throughput){
        for (const Stream &stream : streams){
            for (const std::size_t workers : SETUPS) { throughputs.push_back({.stream = &stream, .workers = workers}); }
        }
        throughputs.push_back({.stream = &share, .workers = 0});
    }
    for (int round = 1; throughput && round <= rounds; ++round){
        show_progress("Throughput, round", static_cast<std::size_t>(round), static_cast<std::size_t>(rounds));
        for (const std::size_t i : shuffled(throughputs.size(), rng)){
            ThroughputSeries &series = throughputs[i];
            const Throughput result = measure_throughput(*series.stream, series.workers);
            if (!result.correct) { return stopped(setup_name(series.workers).c_str()); }
            series.ns.push_back(result.ns_per_order);
            series.dispatcher_waited.push_back(result.dispatcher_waited);
            series.workers_waited.push_back(result.workers_waited);
        }
    }

    const Stream &balanced = streams.front();
    std::vector<LatencySeries> latencies;
    if (latency) { latencies = prepare_latency(balanced); }
    const double ns = TickClock::ns_per_tick();
    for (int round = 1; latency && round <= rounds; ++round){
        show_progress("Latency, round", static_cast<std::size_t>(round), static_cast<std::size_t>(rounds));
        for (const std::size_t i : shuffled(latencies.size(), rng)){
            LatencySeries &series = latencies[i];
            Latencies result = measure_latency(balanced, series.workers, series.rate);
            if (result.events != series.expected_events) { return stopped(setup_name(series.workers).c_str()); }
            series.kept_up.push_back(result.kept_up(ns) ? 1 : 0);
            std::sort(result.ticks.begin(), result.ticks.end());
            series.p50.push_back(percentile(result.ticks, 50) * ns);
            series.p99.push_back(percentile(result.ticks, 99) * ns);
            series.p999.push_back(percentile(result.ticks, 99.9) * ns);
            series.worst = std::max(series.worst, result.ticks.back() * ns);
        }
    }
    clear_progress();

    // 3. the report. The series are stored per input or rate, with one entry for each of SETUPS
    std::vector<ThroughputGroup> groups;
    for (std::size_t stream = 0; throughput && stream < streams.size(); ++stream){
        ThroughputGroup group{.name = streams[stream].name, .description = streams[stream].description, .rows = {}};
        for (char &c : group.name) { c = static_cast<char>(std::toupper(static_cast<unsigned char>(c))); }
        for (std::size_t setup = 0; setup < SETUPS.size(); ++setup){
            const ThroughputSeries &series = throughputs[stream * SETUPS.size() + setup];
            group.rows.push_back({.workers = series.workers, .ns_per_order = median(series.ns), .range = median_range(series.ns),
                .dispatcher_waited = median(series.dispatcher_waited), .workers_waited = median(series.workers_waited)});
        }
        groups.push_back(std::move(group));
    }
    LatencyResults results{.setups = SETUPS, .rates = RATES, .cells = {}, .rounds = rounds};
    for (std::size_t i = 0; i < latencies.size(); ++i){
        const LatencySeries &series = latencies[i];
        if (i % SETUPS.size() == 0) { results.cells.emplace_back(); }
        results.cells.back().push_back({.rounds_kept_up = series.rounds_kept_up(), .p50 = median(series.p50), .p99 = median(series.p99), .p999 = median(series.p999)});
    }

    std::printf("%s", pipeline_summary(throughput ? &groups.front() : nullptr, results).c_str());
    if (throughput) { std::printf("%s", throughput_chart(groups).c_str()); }
    if (latency) { std::printf("%s", latency_table(results).c_str()); }
    if (verbose){
        std::printf("%s\n", banner("DETAILS").c_str());
        if (throughput){
            std::printf("%s", throughput_details(groups).c_str());
            // With 4 workers each engine has only 2 books, which fit better into the caches. That part of the gain doesn't come from working in parallel
            std::printf("FEWER BOOKS    the bare engine with all 8 symbols: %.1f ns per order, with only the 2 symbols of one worker: %.1f ns\n\n",
                median(throughputs.front().ns), median(throughputs.back().ns));
        }
        if (latency) { std::printf("%s", latency_details(results).c_str()); }
    }

    if (save){
        ResultsFile file(machine, found.empty(), rounds);
        for (const ThroughputSeries &series : throughputs) { file.add(series); }
        for (const LatencySeries &series : latencies) { file.add(series, balanced); }
        std::printf("%s", file.close() ? "Saved to results/pipeline.jsonl" : "Could not write results/pipeline.jsonl, nothing was saved");
    }
    if (!verbose) { std::printf("%sMore detail: --verbose", save ? "    " : ""); }
    std::printf("\n");
    return 0;
}
