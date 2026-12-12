#!/usr/bin/env bash
# Runs ON the ARM64 Linux device (tools/run-arm64.sh copies it there): boot the
# game from ~/hdfury, press CROSS through the front end until a race loads,
# start the race and hold CROSS (accelerate), dump a frame every 10 s, stop
# <seconds> after InGame. Same pad logic as tools/drive-to-race.sh.
#   drive.sh [seconds after InGame]   (default 60)
# Expects ~/hdfury/hdfury and ~/hdfury/data/{elf/EBOOT.elf,extracted/disc,hdd0}.
# Output in ~/hdfury/out: race.log, ff_NNN.ppm.
set -uo pipefail
cd "$HOME/hdfury"

# Never two games at once: they fill the device's memory between them and it
# swaps until everything freezes. Found by executable, not by name (the game
# renames its main thread, which renames the process, so pkill -x misses it).
# A game already running (the player's, or a stuck test) is left alone and
# this run does not start.
for p in /proc/[0-9]*; do
    exe=$(readlink "$p/exe" 2>/dev/null) || continue
    case "$(basename "${exe% (deleted)}")" in
        hdfury)
            echo "[drive] not starting: a game is already running (pid ${p#/proc/}, $(ps -o etimes= -p "${p#/proc/}" | tr -d ' ') s, $exe)" >&2
            exit 3 ;;
    esac
done

AFTER="${1:-60}"
OUT="$PWD/out"
rm -rf "$OUT"; mkdir -p "$OUT"
PAD="$OUT/pad.txt"; LOG="$OUT/race.log"; : > "$PAD"

PAD_FILE="$PAD" PS3RECOMP_VK_DUMP="$OUT/ff.ppm" PS3RECOMP_VK_DUMP_EVERY="${PS3RECOMP_VK_DUMP_EVERY:-600}" \
HDFURY_FPS="${HDFURY_FPS:-1}" \
    ./hdfury data/elf/EBOOT.elf data/extracted/disc data/hdd0 > "$LOG" 2>&1 &
PID=$!
# Clocks and temperatures every 5 s (docs: log the clock with every timing run):
# seconds, then per CPU cluster the mean current MHz, then the hottest CPU and
# GPU zones in degrees C.
( t0=$SECONDS; while kill -0 "$PID" 2>/dev/null; do
      line="$((SECONDS - t0))"
      for pol in /sys/devices/system/cpu/cpufreq/policy*; do
          line+=" $(basename "$pol")=$(( $(cat "$pol/scaling_cur_freq") / 1000 ))"
      done
      cpu=0; gpu=0
      for z in /sys/class/thermal/thermal_zone*; do
          ty=$(cat "$z/type" 2>/dev/null); t=$(cat "$z/temp" 2>/dev/null || echo 0)
          case "$ty" in cpu*) [ "$t" -gt "$cpu" ] && cpu=$t ;; gpu*) [ "$t" -gt "$gpu" ] && gpu=$t ;; esac
      done
      echo "$line cpuC=$((cpu / 1000)) gpuC=$((gpu / 1000))" >> "$OUT/clock.txt"
      sleep 5
  done ) & CLOCKER=$!
( i=0; while kill -0 "$PID" 2>/dev/null; do
      sleep 10; i=$((i + 1))
      [ -f "$OUT/ff.ppm" ] && cp "$OUT/ff.ppm" "$OUT/ff_$(printf %03d $i).ppm"
  done ) & DUMPER=$!

last=""
deadline=$((SECONDS + 900))
while kill -0 "$PID" 2>/dev/null && [ $SECONDS -lt $deadline ]; do
    sleep 2
    screen=$(grep -aoE 'Switching Screen "[^"]*" to "[^"]*"' "$LOG" | tail -1 | sed -E 's/.* to "([^"]*)"/\1/')
    [ "$screen" != "$last" ] && { echo "[drive] screen: $screen"; last="$screen"; }
    case "$screen" in
        InGame|HUD) break ;;
        *) [ -s "$PAD" ] || echo 0x4000 > "$PAD" ;;   # CROSS through every menu
    esac
done
if ! kill -0 "$PID" 2>/dev/null; then
    echo "[drive] the game exited before the race; tail of the log:"
    tail -20 "$LOG"
    kill $DUMPER $CLOCKER 2>/dev/null
    exit 1
fi
echo "[drive] in game; running ${AFTER}s more"
end=$((SECONDS + AFTER))
if [ "${DRIVE_RACE_INPUT:-1}" != 0 ]; then
    sleep 5
    for _ in 1 2 3; do echo 0x4000 > "$PAD"; sleep 2; done
    echo "[drive] race started (CROSS); holding CROSS to accelerate"
    while [ $SECONDS -lt $end ] && kill -0 "$PID" 2>/dev/null; do
        [ -s "$PAD" ] || echo "0x4000 600" > "$PAD"
        sleep 1
    done
fi
[ $SECONDS -lt $end ] && sleep $((end - SECONDS))
# The process's CPU time over the last 30 s (all threads: the SPU workers
# included), as cores busy: work saved shows here even when the frame rate is
# held at vsync. Sampled over a 30 s window that ends now.
cpu_ticks() { awk '{print $14 + $15}' "/proc/$PID/stat" 2>/dev/null; }
c0=$(cpu_ticks); s0=$(date +%s.%N); sleep 30; c1=$(cpu_ticks); s1=$(date +%s.%N)
[ -n "$c0" ] && [ -n "$c1" ] && awk -v a="$c0" -v b="$c1" -v t0="$s0" -v t1="$s1" -v hz="$(getconf CLK_TCK)" \
    'BEGIN { printf "cores busy %.2f over %.1f s\n", (b - a) / hz / (t1 - t0), t1 - t0 }' > "$OUT/cpu.txt"
kill "$PID" 2>/dev/null; sleep 2; kill -9 "$PID" 2>/dev/null
kill $DUMPER $CLOCKER 2>/dev/null
rm -f "$OUT/ff.ppm" "$PAD"
echo "[drive] done"
