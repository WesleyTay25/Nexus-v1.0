// What both benchmark programs need to know about the computer they run on, and whether their numbers may be quoted

#pragma once

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "bench/cache_latency.h"
#include "bench/clock.h"
#include "bench/summary.h"
#include "build_info.h"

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

namespace Nexus::bench{

    // runs a command and returns what it printed. Only used before timing starts
    inline std::string output_of(const char *command){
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

    inline Machine inspect_machine(){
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
    inline std::vector<std::string> problems(const Machine &machine, int rounds){
        std::vector<std::string> found;
        if (NEXUS_SLOW_BUILD) { found.emplace_back("slow build (sanitizer or no optimisation)"); }
        if (NEXUS_DIRTY) { found.emplace_back("uncommitted changes"); }
        if (machine.on_battery) { found.emplace_back("on battery"); }
        if (machine.low_power) { found.emplace_back("Low Power Mode on"); }
        if (rounds < 15) { found.emplace_back("only " + std::to_string(rounds) + " rounds"); }
        return found;
    }

    // Progress goes to the terminal only, on one line that overwrites itself, so it never ends up in a saved report
    // The cursor goes back to the start of the line, so whatever is printed next writes over it. With run.sh that can arrive before clear_progress() does
    inline void show_progress(const char *text, std::size_t now, std::size_t total){
        if (isatty(STDERR_FILENO) != 0) { std::fprintf(stderr, "\r\033[K%s %zu of %zu\r", text, now, total); }
    }
    inline void clear_progress(){
        if (isatty(STDERR_FILENO) != 0) { std::fprintf(stderr, "\r\033[K"); }
    }

    inline void print_header(const char *title, const Machine &machine, const std::vector<std::string> &found){
        std::printf("\n%s\n%s    commit %s\n", banner(title).c_str(), machine.cpu.c_str(), NEXUS_COMMIT);
        if (found.empty()){
            std::printf("Official run\n");
            return;
        }
        std::printf("NOT OFFICIAL: ");
        for (std::size_t i = 0; i < found.size(); ++i) { std::printf("%s%s", i == 0 ? "" : ", ", found[i].c_str()); }
        std::printf("\n");
    }

    inline std::string json_escape(std::string_view text){
        std::string escaped;
        for (const char c : text){
            if (c == '"' || c == '\\') { escaped += '\\'; }
            escaped += c;
        }
        return escaped;
    }
}
