#!/usr/bin/env bash
# Model-check every spec in specs/ with TLC. Downloads tla2tools.jar once into specs/.tools.
#
#   specs/check.sh            # all specs
#   specs/check.sh Lifecycle  # specs whose module name contains "Lifecycle"
#
# A spec whose first comment block contains "Expected result: TLC finds a violation" is a
# record of a known-bad design: the script passes when TLC finds that violation.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
JAR="$HERE/.tools/tla2tools.jar"
if [ ! -f "$JAR" ]; then
  mkdir -p "$HERE/.tools"
  curl -sSL -o "$JAR" https://github.com/tlaplus/tlaplus/releases/download/v1.8.0/tla2tools.jar
fi

# Resolve a working JDK (macOS /usr/bin/java is a stub when JAVA_HOME is unset).
JAVA=""
if [ -n "${JAVA_HOME:-}" ] && [ -x "$JAVA_HOME/bin/java" ]; then
  JAVA="$JAVA_HOME/bin/java"
elif java -version >/dev/null 2>&1; then
  JAVA="java"
elif [ -x "/Applications/Android Studio.app/Contents/jbr/Contents/Home/bin/java" ]; then
  JAVA="/Applications/Android Studio.app/Contents/jbr/Contents/Home/bin/java"
else
  echo "FAIL  no working java runtime found (set JAVA_HOME or install a JDK)" >&2
  exit 1
fi

filter="${1:-}"
status=0
for tla in "$HERE"/*/*.tla; do
  mod="$(basename "$tla" .tla)"
  [ -n "$filter" ] && [[ "$mod" != *"$filter"* ]] && continue
  [ -f "${tla%.tla}.cfg" ] || continue
  expectViolation=0
  grep -q "Expected result: TLC finds a violation" "$tla" && expectViolation=1
  out="$(cd "$(dirname "$tla")" && "$JAVA" -XX:+UseParallelGC -cp "$JAR" tlc2.TLC -noGenerateSpecTE -workers auto -coverage 1 -metadir "$(mktemp -d)" -deadlock "$mod.tla" 2>&1 || true)"
  if grep -q "Model checking completed. No error has been found." <<<"$out"; then
    result=pass
  elif grep -qE "is violated|Deadlock reached|Temporal properties were violated" <<<"$out"; then
    result=violation
  else
    result=error
  fi
  if { [ $expectViolation = 1 ] && [ $result = violation ]; } || { [ $expectViolation = 0 ] && [ $result = pass ]; }; then
    if [ $expectViolation = 0 ]; then
      # Verify action coverage: every non-Done action must have > 0 hits (prevents dead actions
      # and vacuously true invariants). Action lines look like:
      #   <ActionName line 35, col 1 to line 35, col 8 of module Mod>: <distinct>:<total>
      cov_check="$(awk '
        /^The coverage statistics/ { in_cov = 1; next }
        /^End of statistics\./ { in_cov = 0; next }
        in_cov && /^<[^ ]+ line .*: [0-9]+:[0-9]+$/ {
          actions++
          name = $1
          sub(/^</, "", name)
          split($NF, counts, ":")
          total = counts[2] + 0
          if (name != "Done" && total == 0) {
            dead = dead (dead ? ", " : "") name
          }
        }
        END {
          if (actions == 0) print "NO_COVERAGE"
          else if (dead != "") print "DEAD:" dead
          else print "OK:" actions
        }
      ' <<<"$out")"
      if [[ "$cov_check" == OK:* ]]; then
        echo "ok    $mod ($result, ${cov_check#OK:} actions covered)"
      elif [ "$cov_check" = "NO_COVERAGE" ]; then
        echo "FAIL  $mod (TLC produced no action coverage statistics)"
        status=1
      else
        echo "FAIL  $mod (0-hit dead action(s): ${cov_check#DEAD:})"
        status=1
      fi
    else
      echo "ok    $mod ($result, as expected)"
    fi
  else
    echo "FAIL  $mod ($result)"; echo "$out" | grep -E "Error|violated|line" | head -20
    status=1
  fi
done
exit $status
