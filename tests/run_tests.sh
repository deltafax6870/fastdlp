#!/bin/bash
# fastdlp end-to-end / regression tests (headless engine mode).
# Usage: tests/run_tests.sh [path-to-fastdlp-binary]
set -u
cd "$(dirname "$0")/.."
BIN="${1:-./build/fastdlp}"
ROOT="test-output/tests-$(date +%s)"
mkdir -p "$ROOT"
PASS=0; FAIL=0; FAILED_TESTS=""
STARTED_SERVER=""

# Generate synthetic fixtures with FFmpeg/lavfi if absent (no binary fixtures in git)
mkdir -p tests/fixture
if [ ! -f "tests/fixture/clip one.mp4" ]; then
    ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=25:duration=5 -f lavfi -i sine=frequency=440:sample_rate=44100:duration=5 -c:v libx264 -preset ultrafast -crf 23 -c:a aac -shortest "tests/fixture/clip one.mp4"
fi
if [ ! -f 'tests/fixture/clip $&;meta.mp4' ]; then
    cp "tests/fixture/clip one.mp4" 'tests/fixture/clip $&;meta.mp4'
fi
if [ ! -f "tests/fixture/big-slow.mp4" ]; then
    ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc2=size=640x360:rate=10:duration=60 -f lavfi -i sine=frequency=220:sample_rate=44100:duration=60 -c:v libx264 -preset ultrafast -crf 38 -c:a aac -shortest tests/fixture/big-slow.mp4
fi

check_server() {
    curl -s -o /dev/null --max-time 2 "http://127.0.0.1:8765/clip%20one.mp4"
}
if ! check_server; then
    nohup python3 tests/serve.py 8765 tests/fixture > "$ROOT/server.log" 2>&1 &
    STARTED_SERVER=$!
    sleep 1
fi
cleanup() { [ -n "$STARTED_SERVER" ] && kill "$STARTED_SERVER" 2>/dev/null; }
trap cleanup EXIT

ok()   { PASS=$((PASS+1)); echo "PASS: $1"; }
bad()  { FAIL=$((FAIL+1)); FAILED_TESTS="$FAILED_TESTS $1"; echo "FAIL: $1"; }
assert() { # name condition...
    local name="$1"; shift
    if "$@" >/dev/null 2>&1; then ok "$name"; else bad "$name"; fi
}
probe_codecs() { ffprobe -v error -show_entries stream=codec_name -of csv=p=0 "$1" 2>/dev/null | sort -u | tr '\n' ' '; }
has_codec() { probe_codecs "$1" | grep -q "$2"; }

GOOD="http://127.0.0.1:8765/clip%20one.mp4"
META="http://127.0.0.1:8765/clip%20%24%26%3Bmeta.mp4"
SLOW="http://127.0.0.1:8765/slow/big-slow.mp4"
BIG="http://127.0.0.1:8765/big-slow.mp4"
MISSING="http://127.0.0.1:8765/missing.mp4"

# T1 bulk paste validation (mixed valid/invalid)
printf '%s\n%s\n\n  %s  \nnot-a-url\nftp://x/y\n' "$GOOD" "$SLOW" "$META" > "$ROOT/urls.txt"
OUT=$("$BIN" --check-urls "$ROOT/urls.txt" 2>&1)
echo "$OUT" | grep -q "SUMMARY valid=3 invalid=2" && ok "T1 check-urls mixed" || bad "T1 check-urls mixed"

# T2 incompatible + compatible combos (plain-language explanation)
OUT=$("$BIN" --check-combo --muxer webm --venc libx264 --aenc aac 2>&1); RC=$?
{ [ $RC -eq 2 ] && echo "$OUT" | grep -q "WebM needs VP8 or VP9"; } && ok "T2a incompatible webm+h264 explained" || bad "T2a incompatible webm+h264 explained"
OUT=$("$BIN" --check-combo --muxer mp4 --venc libx264 --aenc aac 2>&1); RC=$?
{ [ $RC -eq 0 ] && echo "$OUT" | grep -q COMPATIBLE; } && ok "T2b compatible mp4" || bad "T2b compatible mp4"

# T3 original download, ffprobe-verified
mkdir -p "$ROOT/t3"
timeout 60 "$BIN" --run-url "$GOOD" --out "$ROOT/t3" --preset original > "$ROOT/t3.log" 2>&1; RC=$?
{ [ $RC -eq 0 ] && has_codec "$ROOT/t3/clip one.mp4" h264 && has_codec "$ROOT/t3/clip one.mp4" aac; } \
    && ok "T3 original download verified h264+aac" || bad "T3 original download verified h264+aac"

# T4 MP4 conversion with automatic encoder selection
mkdir -p "$ROOT/t4"
timeout 90 "$BIN" --run-url "$GOOD" --out "$ROOT/t4" --preset mp4 > "$ROOT/t4.log" 2>&1; RC=$?
{ [ $RC -eq 0 ] && has_codec "$ROOT/t4/clip one.mp4" h264 && has_codec "$ROOT/t4/clip one.mp4" aac; } \
    && ok "T4 mp4 preset verified" || bad "T4 mp4 preset verified"

# T5 MP3 audio extraction: audio stream only
mkdir -p "$ROOT/t5"
timeout 60 "$BIN" --run-url "$GOOD" --out "$ROOT/t5" --preset mp3 > "$ROOT/t5.log" 2>&1; RC=$?
{ [ $RC -eq 0 ] && has_codec "$ROOT/t5/clip one.mp3" mp3 && ! probe_codecs "$ROOT/t5/clip one.mp3" | grep -q h264; } \
    && ok "T5 mp3 audio-only verified" || bad "T5 mp3 audio-only verified"

# T6 WebM VP9+Opus
mkdir -p "$ROOT/t6"
timeout 120 "$BIN" --run-url "$GOOD" --out "$ROOT/t6" --preset webm > "$ROOT/t6.log" 2>&1; RC=$?
{ [ $RC -eq 0 ] && has_codec "$ROOT/t6/clip one.webm" vp9 && has_codec "$ROOT/t6/clip one.webm" opus; } \
    && ok "T6 webm vp9+opus verified" || bad "T6 webm vp9+opus verified"

# T7 filename with spaces + shell metacharacters (argv safety)
mkdir -p "$ROOT/t7"
timeout 60 "$BIN" --run-url "$META" --out "$ROOT/t7" --preset original > "$ROOT/t7.log" 2>&1; RC=$?
{ [ $RC -eq 0 ] && [ -f "$ROOT/t7/clip \$&;meta.mp4" ]; } \
    && ok "T7 metachar filename preserved" || bad "T7 metachar filename preserved"

# T8 output collision preserves existing file
mkdir -p "$ROOT/t8"
timeout 60 "$BIN" --run-url "$GOOD" --out "$ROOT/t8" --preset original > /dev/null 2>&1
timeout 60 "$BIN" --run-url "$GOOD" --out "$ROOT/t8" --preset original > /dev/null 2>&1; RC=$?
{ [ $RC -eq 0 ] && [ -f "$ROOT/t8/clip one.mp4" ] && [ -f "$ROOT/t8/clip one (1).mp4" ]; } \
    && ok "T8 collision preserved as (1)" || bad "T8 collision preserved as (1)"

# T9 failed download does not stop the queue
mkdir -p "$ROOT/t9"
printf '%s\n%s\n' "$MISSING" "$GOOD" > "$ROOT/t9-urls.txt"
timeout 90 "$BIN" --run-queue "$ROOT/t9-urls.txt" --out "$ROOT/t9" --preset original > "$ROOT/t9.log" 2>&1; RC=$?
{ [ $RC -eq 1 ] && [ -f "$ROOT/t9/clip one.mp4" ] && grep -q "FAILED" "$ROOT/t9.log"; } \
    && ok "T9 failure followed by success" || bad "T9 failure followed by success"

# T10 cancellation during download cleans partials, keeps other files
mkdir -p "$ROOT/t10"; echo "keep-me" > "$ROOT/t10/pre-existing.txt"
timeout 60 "$BIN" --run-url "$SLOW" --out "$ROOT/t10" --preset mp4 --cancel-after 3 > "$ROOT/t10.log" 2>&1; RC=$?
LEFTOVER=$(find "$ROOT/t10" -name "*.mp4" -o -name "*.part" | wc -l)
{ [ $RC -eq 3 ] && [ "$LEFTOVER" -eq 0 ] && [ -f "$ROOT/t10/pre-existing.txt" ]; } \
    && ok "T10 cancel during download" || bad "T10 cancel during download (rc=$RC leftover=$LEFTOVER)"

# T11 cancellation during conversion (slow VP9 encode of 60s clip)
mkdir -p "$ROOT/t11"
timeout 90 "$BIN" --run-url "$BIG" --out "$ROOT/t11" --preset webm --accel cpu --cancel-after 4 > "$ROOT/t11.log" 2>&1; RC=$?
LEFTOVER=$(find "$ROOT/t11" -name "*.webm" | wc -l)
{ [ $RC -eq 3 ] && [ "$LEFTOVER" -eq 0 ]; } \
    && ok "T11 cancel during conversion" || bad "T11 cancel during conversion (rc=$RC)"

# T12 retry path: fail once, retry same job via retry_job()
mkdir -p "$ROOT/t12"
OUT=$(timeout 60 "$BIN" --self-test-retry "http://127.0.0.1:9/nope.mp4" --out "$ROOT/t12" 2>&1); RC=$?
{ [ $RC -eq 0 ] && echo "$OUT" | grep -q "RETRY_TEST PASS"; } && ok "T12 retry_job reruns failed job" || bad "T12 retry_job reruns failed job"

# T13 unsupported conversion rejected before work starts
mkdir -p "$ROOT/t13"
OUT=$(timeout 30 "$BIN" --run-url "$GOOD" --out "$ROOT/t13" --preset mp4 --muxer webm --venc libx264 --aenc aac 2>&1); RC=$?
{ [ $RC -eq 2 ] && echo "$OUT" | grep -q INCOMPATIBLE; } && ok "T13 unsupported combo rejected" || bad "T13 unsupported combo rejected"

# T14 encoding completes with automatic fallback when needed
mkdir -p "$ROOT/t14"
timeout 90 "$BIN" --run-url "$GOOD" --out "$ROOT/t14" --preset mp4 --accel nvenc > "$ROOT/t14.log" 2>&1; RC=$?
if grep -q "hardware encoding failed" "$ROOT/t14.log"; then
    { [ $RC -eq 0 ] && [ -f "$ROOT/t14/clip one.mp4" ]; } \
        && ok "T14 HW(NVENC) fail -> software fallback completes" || bad "T14 HW fallback completes"
else
    # An available encoder can complete without a fallback.
    { [ $RC -eq 0 ] && [ -f "$ROOT/t14/clip one.mp4" ]; } \
        && ok "T14 NVENC directly available (no fallback needed)" || bad "T14 NVENC path"
fi

# T15 hardware probe reports real encode results
OUT=$(timeout 30 "$BIN" --probe-hw 2>&1)
echo "$OUT" | grep -q "^VAAPI=" && echo "$OUT" | grep -q "^NVENC=" && ok "T15 probe-hw reports" || bad "T15 probe-hw reports"
echo "  probe: $(echo "$OUT" | tr '\n' ' ')"

echo "----------------------------------------"
echo "RESULT: pass=$PASS fail=$FAIL${FAILED_TESTS:+ failed:$FAILED_TESTS}"
echo "artifacts: $ROOT"
[ "$FAIL" -eq 0 ]
