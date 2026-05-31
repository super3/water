#!/usr/bin/env sh
# Measure line coverage of water_core via gcov.
#
#   sh coverage.sh              print the percentage
#   sh coverage.sh badge.json   also write a shields.io endpoint badge JSON
#
# Uses only gcc/gcov (no lcov), so it runs anywhere a C compiler does.
set -eu

cd "$(dirname "$0")"
CC="${CC:-cc}"
OUT="${1:-}"

cleanup() { rm -f cov cov-*.gcda cov-*.gcno *.gcov; }
trap cleanup EXIT
cleanup

$CC -std=c11 --coverage -O0 ../src/c/water_core.c test_water_core.c -o cov
./cov >/dev/null

# gcov prints "Lines executed:NN.NN% of M" for water_core.c.
PCT=$(gcov -o . cov-water_core.gcda 2>/dev/null \
  | grep -m1 'Lines executed' \
  | grep -oE '[0-9]+\.[0-9]+' | head -1)

[ -n "${PCT:-}" ] || { echo "could not parse coverage from gcov" >&2; exit 1; }
echo "water_core line coverage: ${PCT}%"

if [ -n "$OUT" ]; then
  INT=${PCT%.*}
  if   [ "$INT" -ge 90 ]; then COLOR=brightgreen
  elif [ "$INT" -ge 75 ]; then COLOR=green
  elif [ "$INT" -ge 60 ]; then COLOR=yellowgreen
  elif [ "$INT" -ge 40 ]; then COLOR=yellow
  elif [ "$INT" -ge 20 ]; then COLOR=orange
  else                         COLOR=red
  fi
  printf '{"schemaVersion":1,"label":"pebble coverage","message":"%s%%","color":"%s"}\n' \
    "$PCT" "$COLOR" > "$OUT"
  echo "wrote badge JSON -> $OUT"
fi
