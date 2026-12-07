#!/usr/bin/env bash
# Runs a command with its output captured, and on failure posts the lines that name the error as
# GitHub annotations. Annotations are readable through the API without the raw job log,
# which keeps the feedback loop short when the log itself is out of reach.
#
# A step keeps the first 10 annotations of each level, so the distinct errors are spread over
# error, warning and notice (30), and whatever is still left goes into one digest notice.
# Errors are keyed on file + message without line and column: one wrong type name in a file
# otherwise spends every slot on itself.
set -uo pipefail

log="${WOS_CI_LOG:-/tmp/wos-step.log}"
"$@" 2>&1 | tee "$log"
status=${PIPESTATUS[0]}
if [ "$status" -eq 0 ]; then
  exit 0
fi

echo "--- exited with $status; error lines follow as annotations ---"

all=/tmp/wos-errors-all.txt
distinct=/tmp/wos-errors-distinct.txt
priority='error:|CMake Error|fatal error|What went wrong|Execution failed'
# Configure probes ("Looking for x - not found") are not errors; keep the lines that are.
grep -n -E "CMake Error|error:|FAILED:|fatal error|undefined reference|No such file|Could NOT|What went wrong|Execution failed|Exception|Error: |^FAIL|tests failed|\*\*\*|Segmentation|core dumped|Assertion" "$log" \
  | grep -v -E "warning:|Looking for|- not found|Check if compiler|Checks for working|Detecting" > "$all" || true
{
  grep -E "$priority" "$all" || true
  grep -v -E "$priority" "$all" || true
} | awk '{ key=$0; sub(/^[0-9]+:/, "", key); sub(/^.*\//, "", key); sub(/:[0-9]+:[0-9]+:/, ":", key); if (!seen[key]++) print }' > "$distinct" || true

count=$(wc -l < "$distinct")
emit() {  # emit <level> <ordinal> <entry>
  local level=$1 n=$2 entry=$3 line_number rest text following
  line_number="${entry%%:*}"
  rest="${entry#*:}"
  following="$(sed -n "$((line_number + 1))p" "$log" | sed 's/^[[:space:]]*//' | cut -c1-200)"
  text="$(printf '%s' "$rest" | sed 's/^[[:space:]]*//' | cut -c1-300)"
  if [ -n "$following" ]; then
    printf '::%s title=%s,file=%s,line=%s::%s ⏎ %s\n' "$level" "build error $n" "step log" "$line_number" "$text" "$following"
  else
    printf '::%s title=%s,file=%s,line=%s::%s\n' "$level" "build error $n" "step log" "$line_number" "$text"
  fi
}

n=0
while IFS= read -r entry; do
  n=$((n + 1))
  if [ "$n" -le 10 ]; then
    emit error "$n" "$entry"
  elif [ "$n" -le 20 ]; then
    emit warning "$n" "$entry"
  elif [ "$n" -le 30 ]; then
    emit notice "$n" "$entry"
  else
    break
  fi
done < "$distinct"

if [ "$n" -gt 30 ]; then
  digest="$(tail -n +31 "$distinct" | sed -E 's/^[0-9]+://; s/^.*\///' | cut -c1-160 | paste -sd '|' | cut -c1-6000)"
  printf '::notice title=%s::%d more distinct errors: %s\n' "build error digest" "$((count - 30))" "$digest"
fi

if [ "$status" -eq 124 ]; then
  # Killed by timeout(1): the tail of the log says where it stopped.
  tail -n 8 "$log" | cut -c1-300 | while IFS= read -r line; do
    printf '::error title=timed out::%s\n' "$line"
  done
elif [ "$n" -eq 0 ]; then
  echo "::error::The step failed with exit code $status and no line named the error; see the job log."
  tail -n 5 "$log" | cut -c1-300 | while IFS= read -r line; do
    printf '::notice title=log tail::%s\n' "$line"
  done
elif [ "$n" -le 20 ]; then
  # The lines above name an error but not always the one that ended the step (a script's own
  # message, a package manager's), so the log's last lines follow as notices while the notice
  # budget is free (the tiers above only reach notices past the 20th distinct error).
  tail -n 6 "$log" | cut -c1-300 | while IFS= read -r line; do
    printf '::notice title=log tail::%s\n' "$line"
  done
fi
exit "$status"
