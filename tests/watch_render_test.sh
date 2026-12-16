#!/bin/sh
# Rendering regression test for `high --watch`.
#
# Runs the real router (llm.lua) and checks what watch renders:
#   * thinking is wrapped in  thinking...</think> exactly once per block
#   * a code fence opens on its own line and is closed again
#     (the bug was an unclosed fence that inverted colours afterwards)
#   * the model's text arrives at all
#
# Needs LLM_API_KEY for the backend; skips itself when it is not set.
set -eu
HIGH="${HIGH:-/usr/local/bin/high}"
ROUTER="${ROUTER:-http://127.0.0.1:8042}"
MODEL="${LLM_MODEL:-DeepSeek-V4.1-Flash-1017}"

if [ -z "${LLM_API_KEY:-}" ]; then
    echo "SKIP: set LLM_API_KEY to run this test"
    exit 0
fi

OUT=$(mktemp)
"$HIGH" --watch "$ROUTER" > "$OUT" 2>&1 &
WATCH=$!
sleep 2
curl -s --max-time 60 -X POST "$ROUTER/v1/messages" \
     -H 'Content-Type: application/json' -H "Authorization: Bearer $LLM_API_KEY" \
     -d "{\"model\":\"$MODEL\",\"stream\":true,\"max_tokens\":200,
          \"messages\":[{\"role\":\"user\",\"content\":\"Reply with a short bash snippet inside a fenced code block, nothing else.\"}]}" >/dev/null
sleep 12
kill -INT $WATCH 2>/dev/null || true
wait $WATCH 2>/dev/null || true

fail=0
check() {
    if grep -q "$2" "$OUT"; then
        echo "ok   $1"
    else
        echo "FAIL $1 (missing: $2)"; fail=$((fail+1))
    fi
}

echo "--- rendered output ---"
sed 's/\x1b\[[0-9;]*m//g' "$OUT" | grep -v '^$' | head -25
echo "-----------------------"

check "model text is shown"        '```'
fences=$(grep -c '```' "$OUT" || true)
if [ "$((fences % 2))" -eq 0 ] && [ "$fences" -gt 0 ]; then
    echo "ok   fences are balanced ($fences markers)"
else
    echo "FAIL unbalanced code fences ($fences markers)"; fail=$((fail+1))
fi
if grep -q 'thinking' "$OUT"; then
    opens=$(grep -o ' thinking' "$OUT" | wc -l)
    closes=$(grep -o '</think>' "$OUT" | wc -l)
    if [ "$opens" -eq "$closes" ]; then
        echo "ok   think tags balanced ($opens/$closes)"
    else
        echo "FAIL unbalanced think tags ($opens open, $closes close)"; fail=$((fail+1))
    fi
fi
rm -f "$OUT"
exit $fail