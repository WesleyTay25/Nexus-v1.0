// bench: measures the matching engine on one thread
//   bench                 everything, 15 rounds
//   bench drift mixed     only scenarios whose name starts with one of these
//   bench --quick         3 rounds, to check that things work. Not for real results
//   bench --verbose       adds ranges, slow cases per kind of message, the worst cases and details about the machine
//   bench --list          names of all scenarios

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "bench/cache_latency.h"
#include "bench/clock.h"
#include "bench/runner.h"
#include "bench/scenarios.h"
#include "bench/stats.h"
#include "bench/summary.h"
#include "build_info.h"

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define NEXUS_SLOW_BUILD true
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define NEXUS_SLOW_BUILD true
#endif
#endif
#if !defined(NEXUS_SLOW_BUILD) && !defined(__OPTIMIZE__)
#define NEXUS_SLOW_BUILD true
#endif
#if !defined(NEXUS_SLOW_BUILD)
#define NEXUS_SLOW_BUILD false
#endif

using namespace Nexus;
using namespace Nexus::bench;

namespace{

    using Engine = matching::MatchingEngine<1'000'000, 10'000, 262'144, 65'536, HISTORY>;
    static_assert(std::is_same_v<Engine, matching::MatchingEngine<>>, "measure the engine with its normal sizes");

    // ------------------ THE MACHINE ------------------------------

    // Mac cores can't be reserved for one program. This asks for the highest priority, which keeps us on the fast cores
    void ask_for_fast_core(){
#if defined(__APPLE__)
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    }

    // runs a command and returns what it printed. Only used before timing starts
    std::string output_of(const char *command){
        std::string text;
        if (FILE *pipe = popen(command, "r")){
            char buffer[256];
            while (std::fgets(buffer, sizeof buffer, pipe) != nullptr) { text += buffer; }
            pclose(pipe);
        }
        while (!text.empty() && text.back() == '\n') { text.pop_back(); }
        return text;
    }

    struct Machine{
        std::string cpu;
        bool on_battery{false};
        bool low_power{false};
        double load{0}; // how many programs wanted a core during the last minute, on average
        double clock_cost{0}; // ticks
        Noise noise;
        CacheLatency latency;
    };

    Machine inspect_machine(){
        Machine machine;
#if defined(__APPLE__)
        machine.cpu = output_of("sysctl -n machdep.cpu.brand_string");
        machine.on_battery = output_of("pmset -g batt").find("Battery Power") != std::string::npos;
        const std::string mode = output_of("pmset -g | grep lowpowermode");
        machine.low_power = !mode.empty() && mode.back() == '1';
#endif
        double load[1]{};
        if (getloadavg(load, 1) == 1) { machine.load = load[0]; }
        machine.clock_cost = clock_cost_ticks<TickClock>();
        machine.noise = measure_noise<TickClock>(0.5);
        machine.latency = measure_cache_latency<TickClock>(); // after the noise check, so the core is already at full speed
        return machine;
    }

    // reasons why these numbers must not be quoted. Empty means the run is official
    std::vector<std::string> problems(const Machine &machine, int rounds){
        std::vector<std::string> found;
        if (NEXUS_SLOW_BUILD) { found.emplace_back("slow build (sanitizer or no optimisation)"); }
        if (NEXUS_DIRTY) { found.emplace_back("uncommitted changes"); }
        if (machine.on_battery) { found.emplace_back("on battery"); }
        if (machine.low_power) { found.emplace_back("Low Power Mode on"); }
        if (rounds < 15) { found.emplace_back("only " + std::to_string(rounds) + " rounds"); }
        return found;
    }

    // ------------------ MEASURING ------------------------------

    struct Tail{ // nanoseconds, one message
        std::size_t count{0};
        double p99{0};
        double p999{0};
        double worst{0};
    };

    struct Measurement{
        Workload workload;
        std::vector<double> round_ns; // typical ns per operation, one per round
        std::vector<double> round_mean_ns; // the same, but slow samples count too
        std::vector<std::uint32_t> ticks; // every timed message of every round
        std::size_t timed_messages{0}; // per round
    };

    // a new engine with the workload's setup already processed
    std::unique_ptr<Engine> prepared_engine(const Workload &workload, bool &ok){
        const core::Symbol symbol = workload.messages.front().symbol;
        auto engine = std::make_unique<Engine>();
        engine->prepare_symbol({&symbol, 1});
        ok = ok && send_all(*engine, workload.setup) == workload.setup_events;
        return engine;
    }

    // One round uses two new engines: one for typical cost, one for slow cases. Returns false if an engine misbehaved
    bool run_round(Measurement &measurement){
        const Workload &workload = measurement.workload;
        bool ok = true;
        {
            const auto engine = prepared_engine(workload, ok);
            const BatchResult result = time_blocks<TickClock>(*engine, workload);
            double sum = 0;
            for (const double sample : result.samples) { sum += sample; }
            measurement.round_ns.push_back(median(result.samples));
            measurement.round_mean_ns.push_back(sum / static_cast<double>(result.samples.size()));
            ok = ok && result.events == workload.timed_events;
        }
        {
            const auto engine = prepared_engine(workload, ok);
            ok = ok && time_each_message<TickClock>(*engine, workload, measurement.ticks) == workload.timed_events;
        }
        return ok;
    }

    Tail tail_of(std::vector<std::uint32_t> ticks){
        const double ns = TickClock::ns_per_tick();
        std::sort(ticks.begin(), ticks.end());
        return {.count = ticks.size(), .p99 = percentile(ticks, 99) * ns, .p999 = percentile(ticks, 99.9) * ns,
            .worst = percentile(ticks, 100) * ns};
    }

    // ------------------ REPORTING ------------------------------

    struct KindResult{
        std::string name;
        Tail tail;
        double repeatable{0};
    };

    // everything we know about one scenario, worked out once and used by the short report, --verbose and the results file
    struct Result{
        const Workload *workload{nullptr};
        const std::vector<double> *round_ns{nullptr};
        double ns{0}; // middle of all rounds
        Range range;
        double mean_ns{0};
        Tail tail;
        double repeatable{0};
        std::vector<KindResult> kinds; // only for mixed and market, the others do one or two things

        // from the mean and not the middle, because slow moments cost throughput too
        [[nodiscard]] double millions_per_second() const { return 1'000.0 * static_cast<double>(workload->messages_per_operation) / mean_ns; }
    };

    Result evaluate(const Measurement &measurement, int rounds){
        const double ns = TickClock::ns_per_tick();
        Result result{.workload = &measurement.workload, .round_ns = &measurement.round_ns, .ns = median(measurement.round_ns),
            .range = median_range(measurement.round_ns), .mean_ns = median(measurement.round_mean_ns), .tail = tail_of(measurement.ticks),
            .repeatable = slowest_repeatable(measurement.ticks, measurement.timed_messages) * ns, .kinds = {}};
        if (measurement.workload.name != "mixed" && measurement.workload.name != "market") { return result; }

        const std::vector<Kind> kinds = timed_kinds(measurement.workload);
        for (std::size_t kind = 0; kind < KIND_NAMES.size(); ++kind){
            std::vector<std::uint32_t> ticks;
            for (std::size_t i = 0; i < measurement.ticks.size(); ++i){
                if (kinds[i % kinds.size()] == static_cast<Kind>(kind)) { ticks.push_back(measurement.ticks[i]); }
            }
            if (ticks.empty()) { continue; }
            result.kinds.push_back({KIND_NAMES[kind], tail_of(ticks), slowest_repeatable(ticks, ticks.size() / static_cast<std::size_t>(rounds)) * ns});
        }
        return result;
    }

    // Progress goes to the terminal only, on one line that overwrites itself, so it never ends up in a saved report
    void show_progress(const char *text, std::size_t now, std::size_t total){
        if (isatty(STDERR_FILENO) != 0) { std::fprintf(stderr, "\r\033[K%s %zu of %zu", text, now, total); }
    }
    void clear_progress(){
        if (isatty(STDERR_FILENO) != 0) { std::fprintf(stderr, "\r\033[K"); }
    }

    void print_header(const Machine &machine, const std::vector<std::string> &found){
        std::printf("\nNEXUS BENCHMARK    %s    commit %s\n", machine.cpu.c_str(), NEXUS_COMMIT);
        if (found.empty()){
            std::printf("Official run\n");
            return;
        }
        std::printf("NOT OFFICIAL: ");
        for (std::size_t i = 0; i < found.size(); ++i) { std::printf("%s%s", i == 0 ? "" : ", ", found[i].c_str()); }
        std::printf("\n");
    }

    // everything the short report leaves out
    void print_details(const std::vector<Result> &results, const Machine &machine, int rounds){
        const double ns = TickClock::ns_per_tick();
        std::printf("---------------------------------------- DETAILS ----------------------------------------\n\n");
        std::printf("MACHINE\n");
        std::printf("  compiler  %s\n", __VERSION__);
        std::printf("  flags     %s\n", NEXUS_FLAGS);
        std::printf("  load      %.1f programs wanted a core during the last minute\n", machine.load);
        std::printf("  clock     1 tick = %.2f ns, one reading costs %.1f ns\n", ns, machine.clock_cost * ns);
        std::printf("  noise     doing nothing for 0.5 s: longest interruption %.1f us, %.3f%% of the time lost\n\n",
            static_cast<double>(machine.noise.longest_gap) * ns / 1'000, machine.noise.lost_share * 100);

        std::printf("TYPICAL COST: whole blocks timed together. Middle of %d rounds, and %s\n\n", rounds,
            rounds >= 6 ? "the 95% range for this run (separate runs can differ by more, see EXPERIMENTS.md)" : "the lowest and highest round");
        std::printf("  %-17s %11s  %-13s %12s   %s\n", "scenario", "live orders", "one operation", "ns", rounds >= 6 ? "95% range" : "lowest - highest");
        for (const Result &result : results){
            std::printf("  %-17s %11zu  %-13s %12s   %s - %s\n", result.workload->name.c_str(), result.workload->live_orders, result.workload->operation.c_str(),
                with_commas(result.ns, 1).c_str(), with_commas(result.range.low, 1).c_str(), with_commas(result.range.high, 1).c_str());
        }

        std::printf("\nSLOW CASES: every message timed on its own, in ns (steps of %.0f ns, includes about %.0f ns for reading the clock)\n\n", ns, machine.clock_cost * ns);
        std::printf("  %-17s %-7s %10s %10s %10s %12s %12s\n", "scenario", "kind", "timed", "p99", "p99.9", "repeatable", "worst seen");
        const auto line = [](const std::string &scenario, const std::string &kind, const Tail &tail, double repeatable) {
            std::printf("  %-17s %-7s %10s %10s %10s %12s %12s\n", scenario.c_str(), kind.c_str(), with_commas(static_cast<double>(tail.count), 0).c_str(),
                with_commas(tail.p99, 0).c_str(), with_commas(tail.p999, 0).c_str(), with_commas(repeatable, 0).c_str(), with_commas(tail.worst, 0).c_str());
        };
        for (const Result &result : results){
            line(result.workload->name, "all", result.tail, result.repeatable);
            for (const KindResult &kind : result.kinds) { line("", kind.name, kind.tail, kind.repeatable); }
        }
        std::printf("\n  repeatable: the slowest message after taking each message's middle time over all rounds. Points at our code\n");
        std::printf("  worst seen: the slowest single measurement. Includes macOS interrupting us\n\n");
    }

    std::string json_escape(std::string_view text){
        std::string escaped;
        for (const char c : text){
            if (c == '"' || c == '\\') { escaped += '\\'; }
            escaped += c;
        }
        return escaped;
    }

    // Adds one line of JSON per scenario to the results file, so results from different days can be compared later. Returns false if that failed
    bool save(const std::vector<Result> &results, const Machine &machine, bool official){
        const std::filesystem::path folder = std::filesystem::path(NEXUS_SOURCE_DIR) / "results";
        std::error_code error;
        std::filesystem::create_directories(folder, error);
        std::FILE *file = std::fopen((folder / "runs.jsonl").c_str(), "a");
        if (file == nullptr) { return false; }

        char time[32]{};
        const std::time_t now = std::time(nullptr);
        std::strftime(time, sizeof time, "%Y-%m-%dT%H:%M:%S%z", std::localtime(&now));
        const auto write_tail = [file](const Tail &tail, double repeatable) {
            std::fprintf(file, "\"p99\":%.0f,\"p999\":%.0f,\"repeatable\":%.0f,\"worst\":%.0f", tail.p99, tail.p999, repeatable, tail.worst);
        };

        for (const Result &result : results){
            const Workload &workload = *result.workload;
            std::fprintf(file, "{\"time\":\"%s\",\"commit\":\"%s\",\"dirty\":%s,\"official\":%s,", time, NEXUS_COMMIT, NEXUS_DIRTY ? "true" : "false", official ? "true" : "false");
            std::fprintf(file, "\"cpu\":\"%s\",\"compiler\":\"%s\",\"flags\":\"%s\",\"battery\":%s,\"load\":%.2f,", json_escape(machine.cpu).c_str(),
                json_escape(__VERSION__).c_str(), json_escape(NEXUS_FLAGS).c_str(), machine.on_battery ? "true" : "false", machine.load);
            std::fprintf(file, "\"interruption_ns\":%.0f,\"l1_ns\":%.2f,\"l2_ns\":%.2f,\"memory_ns\":%.2f,",
                static_cast<double>(machine.noise.longest_gap) * TickClock::ns_per_tick(), machine.latency.l1, machine.latency.l2, machine.latency.memory);
            std::fprintf(file, "\"scenario\":\"%s\",\"input\":\"%016llx\",\"live\":%zu,\"operation\":\"%s\",", workload.name.c_str(),
                static_cast<unsigned long long>(workload.hash), workload.live_orders, workload.operation.c_str());
            std::fprintf(file, "\"ns\":%.2f,\"low\":%.2f,\"high\":%.2f,\"mean_ns\":%.2f,", result.ns, result.range.low, result.range.high, result.mean_ns);
            write_tail(result.tail, result.repeatable);
            std::fprintf(file, ",\"kinds\":{");
            for (std::size_t i = 0; i < result.kinds.size(); ++i){
                std::fprintf(file, "%s\"%s\":{\"timed\":%zu,", i == 0 ? "" : ",", result.kinds[i].name.c_str(), result.kinds[i].tail.count);
                write_tail(result.kinds[i].tail, result.kinds[i].repeatable);
                std::fprintf(file, "}");
            }
            std::fprintf(file, "},\"rounds\":[");
            for (std::size_t i = 0; i < result.round_ns->size(); ++i) { std::fprintf(file, "%s%.2f", i == 0 ? "" : ",", (*result.round_ns)[i]); }
            std::fprintf(file, "]}\n");
        }
        return std::fclose(file) == 0;
    }
}

int main(int argc, char **argv){
    int rounds = 15;
    bool verbose = false;
    std::vector<std::string_view> wanted;
    for (int i = 1; i < argc; ++i){
        const std::string_view argument = argv[i];
        if (argument == "--quick") { rounds = 3; }
        else if (argument == "--verbose") { verbose = true; }
        else if (argument == "--list"){
            for (const Scenario &scenario : all_scenarios()) { std::printf("%s\n", scenario.name.c_str()); }
            return 0;
        }
        else if (argument.starts_with("-")){
            std::printf("usage: bench [--quick] [--verbose] [--list] [scenario ...]\n");
            return argument == "--help" ? 0 : 1;
        }
        else { wanted.push_back(argument); }
    }

    std::vector<Scenario> scenarios = all_scenarios();
    if (!wanted.empty()){
        std::erase_if(scenarios, [&](const Scenario &scenario) {
            return std::none_of(wanted.begin(), wanted.end(), [&](std::string_view name) { return scenario.name.starts_with(name); });
        });
        if (scenarios.empty()){
            std::printf("no scenario starts with that name, see bench --list\n");
            return 1;
        }
    }

    std::setvbuf(stdout, nullptr, _IOLBF, 0); // show every line immediately, also when the output goes to a file
    ask_for_fast_core();
    const Machine machine = inspect_machine();
    const std::vector<std::string> found = problems(machine, rounds);
    print_header(machine, found);

    // 1. prepare the orders and check the engine's answers, before any timing
    std::vector<Measurement> measurements;
    std::vector<std::string> wrong;
    for (const Scenario &scenario : scenarios){
        show_progress("Checking scenario", measurements.size() + 1, scenarios.size());
        Measurement measurement{.workload = scenario.make()};
        const core::Symbol symbol = measurement.workload.messages.front().symbol;
        const auto engine = std::make_unique<Engine>();
        engine->prepare_symbol({&symbol, 1});
        if (!matches_reference(*engine, measurement.workload) || engine->find_book(symbol)->live_orders() != measurement.workload.live_orders_end){
            wrong.push_back(scenario.name);
        }
        measurement.timed_messages = timed_kinds(measurement.workload).size();
        measurement.ticks.reserve(measurement.timed_messages * static_cast<std::size_t>(rounds));
        measurements.push_back(std::move(measurement));
    }
    clear_progress();
    std::printf("Engine check: %zu of %zu scenarios match the reference book\n\n", scenarios.size() - wrong.size(), scenarios.size());
    if (!wrong.empty()){
        std::printf("WRONG ANSWERS in:");
        for (const std::string &name : wrong) { std::printf(" %s", name.c_str()); }
        std::printf("\nNothing was timed. Run the fuzz test to find the bug\n");
        return 1;
    }

    // 2. Every round runs every scenario once. If the Mac slows down for a while, all scenarios share it instead of one looking bad
    for (int round = 1; round <= rounds; ++round){
        show_progress("Timing round", static_cast<std::size_t>(round), static_cast<std::size_t>(rounds));
        for (Measurement &measurement : measurements){
            if (!run_round(measurement)){
                clear_progress();
                std::printf("%s produced a different number of events while being timed, stopping\n", measurement.workload.name.c_str());
                return 1;
            }
        }
    }
    clear_progress();

    // 3. results
    std::vector<Result> results;
    Headlines headlines;
    for (const Measurement &measurement : measurements){
        const Result result = evaluate(measurement, rounds);
        headlines[measurement.workload.name] = {.ns = result.ns, .p99 = result.tail.p99, .p999 = result.tail.p999, .millions_per_second = result.millions_per_second()};
        results.push_back(result);
    }
    std::printf("%s", summary(headlines, machine.latency).c_str());
    if (verbose) { print_details(results, machine, rounds); }

    std::printf("%s%s\n", save(results, machine, found.empty()) ? "Saved to results/runs.jsonl" : "Could not write results/runs.jsonl, nothing was saved",
        verbose ? "" : "    More detail: --verbose");
    return 0;
}
