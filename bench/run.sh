#!/bin/zsh
# Builds, runs every test, and then both benchmarks
#   zsh bench/run.sh            15 rounds, about 10 minutes
#   zsh bench/run.sh --quick    3 rounds, about 2 minutes, to try things out
# It runs in any conditions. The results only count as official with the charger in, Low Power Mode off, everything committed and 15 rounds
# The full report is saved as results/official-<date>.txt or results/trial-<date>.txt

cd "${0:A:h}/.." || exit 1
stop() { echo "STOP: $1"; exit 1 }

quick=()
[[ $# == 0 || ( $# == 1 && "$1" == "--quick" ) ]] || stop "usage: zsh bench/run.sh [--quick]"
[[ $# == 1 ]] && quick=(--quick)

# 1. would these results be official? Only a warning, it runs either way
reasons=()
if [[ "$(uname)" == Darwin ]]; then
    pmset -g batt | grep -q "AC Power" || reasons+=("on battery")
    pmset -g | grep -q "lowpowermode *1" && reasons+=("Low Power Mode on")
    caffeinate -i -w $$ & # keeps the Mac awake until this script ends
fi
[[ -z "$(git status --porcelain)" ]] || reasons+=("uncommitted changes")
(( ${#quick} )) && reasons+=("only 3 rounds")
if (( ${#reasons} )); then
    kind=trial
    echo "TRIAL RUN, not official: ${(j:, :)reasons}"
else
    kind=official
    echo "OFFICIAL RUN"
fi

# 2. build and test. Wrong answers must never be measured
echo "Building..."
cmake --preset release >/dev/null && cmake --build --preset release >/dev/null || stop "the build failed"
echo "Testing..."
ctest --preset release -j5 >/dev/null || stop "a test failed, run: ctest --preset release"
echo "All tests passed"

# 3. measure
if [[ "$kind" == official ]]; then
    echo "Close other programs and don't use the Mac now. Starting in 60 seconds, so it can calm down..."
    sleep 60
fi
mkdir -p results
report="results/$kind-$(date +%Y-%m-%d-%H%M).txt"
{ ./build/bench --verbose $quick && ./build/pipeline_bench --verbose $quick } | tee "$report"
[[ "${pipestatus[1]}" == 0 ]] || stop "a benchmark failed, see above"
echo "Report saved in $report"
