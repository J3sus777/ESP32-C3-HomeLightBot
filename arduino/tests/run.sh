#!/bin/sh
# Тести на комп'ютері (Linux або WSL): sh arduino/tests/run.sh
# Потрібні g++ і cJSON (CJSON_DIR — тека з cJSON.c; немає — завантажить).
set -e
cd "$(dirname "$0")"
OUT=${OUT:-/tmp/hlb_tests}
CJSON=${CJSON_DIR:-$OUT/cjson}
SRC=../HomeLightBot
mkdir -p "$OUT/o" "$CJSON"
for f in cJSON.c cJSON.h; do
    [ -f "$CJSON/$f" ] || curl -sfL -o "$CJSON/$f" "https://raw.githubusercontent.com/DaveGamble/cJSON/v1.7.18/$f"
done
WARN="-std=c++17 -g -Wall -Wextra"
FLAGS="$WARN -fsanitize=address,undefined"
# ASan не дружить із корутинами симулятора, тож тут — лише UBSan
SIM="$WARN -O1 -D_GLIBCXX_ASSERTIONS -fsanitize=undefined -fno-sanitize-recover=undefined -Wno-missing-field-initializers
     -Wno-format-truncation -Isim/stub -I$SRC -I$CJSON"

pids=""
build() { "$@" & pids="$pids $!"; }
build g++ $FLAGS -o "$OUT/power_log" test_power_log.cpp $SRC/power_log.cpp
build g++ $FLAGS -o "$OUT/sched_calc" test_sched_calc.cpp $SRC/sched_calc.cpp
build gcc -g -c -o "$OUT/o/cJSON.o" "$CJSON/cJSON.c"
MODS="power_monitor telegram schedule sched_calc power_log storage app_state auth time_sync dtek_channel ping"
for m in $MODS; do
    build g++ $SIM -c -o "$OUT/o/$m.o" "$SRC/$m.cpp"
done
build g++ $SIM -c -o "$OUT/o/sim.o" sim/sim.cpp
build g++ $SIM -c -o "$OUT/o/test.o" test_scenarios.cpp
for p in $pids; do wait "$p"; done
g++ -fsanitize=undefined -o "$OUT/scenarios" "$OUT"/o/*.o

pids=""
for t in power_log sched_calc "scenarios alerts" "scenarios offline" "scenarios restart" "scenarios pause" \
         "scenarios status" "scenarios group" "scenarios button"; do
    "$OUT"/$t & pids="$pids $!"
done
rc=0
for p in $pids; do wait "$p" || rc=1; done
[ $rc = 0 ] && echo "УСЕ ДОБРЕ" || echo "Є ПОМИЛКИ"
exit $rc
