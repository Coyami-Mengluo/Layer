#!/system/bin/sh
set -eu
# Run from a separate shell-writable directory containing the stamp tool.
# Set LAYER_SIZE to the active physical display, e.g. 1672x2364.
# Usage: sh android_profile.sh TAG SECONDS rest|tap X Y|swipe X Y U V MS
case "${LAYER_SIZE:-}" in *[!0-9x]*|'') exit 2;; esac
case "$1" in *[!a-zA-Z0-9]*|'') exit 2;; esac
case "$2" in *[!0-9]*|'') exit 2;; esac
test "$2" -ge 2 && test "$2" -le 120 || exit 2
test ! -e "$1.ns" || exit 2
case "$3" in
  swipe) test "$#" -eq 8;;
  tap) test "$#" -eq 5;;
  rest) test "$#" -eq 3;;
  *) exit 2;;
esac
front(){
    dumpsys window policy|grep 'showing=false' >/dev/null &&
    dumpsys window|grep 'mCurrentFocus=Window{.* dev.layer.vm/dev.layer.vm.ConsoleActivity}' >/dev/null &&
    dumpsys activity activities|grep 'topResumedActivity=.*dev.layer.vm/.ConsoleActivity' >/dev/null &&
    wm size|grep -Fx "Physical size: $LAYER_SIZE" >/dev/null
}
layer=$(dumpsys SurfaceFlinger --list|grep -oE '[0-9a-f]+ SurfaceView\[dev.layer.vm/dev.layer.vm.ConsoleActivity\]\(BLAST\)#[0-9]+'|tail -1)
test -n "$layer"
pid=$(pidof dev.layer.vm)
test -n "$pid"
tag=$1
duration=$2
awake(){
   dumpsys power|grep 'mWakefulness=Awake' >/dev/null
}
frames(){
   dumpsys SurfaceFlinger --latency "$layer"
}
front || exit 3
if ! awake; then
  # A mirrored, unlocked, focused console can still be used for CPU
  # attribution. Never turn this into a physical display result.
  test "${LAYER_CPU_ONLY:-0}" = 1 && dumpsys power|grep 'mWakefulness=Hangup' >/dev/null || exit 4
fi
frames > "$tag.before"
test -s "$tag.before"
snap(){
  if test "${LAYER_CPU_ONLY:-0}" = 1; then echo screen-off; fi
  i=0
  while test "$i" -lt "$duration";do
   sleep 1
   frames
   if test "$((i%3))" = 0; then
     if ! front;then echo lost-focus;fi
   fi
   if ! awake;then echo screen-off;fi
   i=$((i+1))
  done
}
snap > "$tag.sf" &
job=$!
front || exit 3
./stamp > "$tag.ns"
case $3 in
 swipe) input swipe "$4" "$5" "$6" "$7" "$8";;
 tap) input tap "$4" "$5";;
 rest) :;;
 *) exit 2;;
esac
./stamp >> "$tag.ns"
wait "$job"
./stamp >> "$tag.ns"
sleep 1.3
frames >> "$tag.sf"
logcat --pid="$pid" -b main -d -v raw -s LayerPerf:I |grep ^endNs |tail -n "$((duration+6))" > "$tag.perf"
# The additional channels exist only in a CPU profiling build. Preserve
# every opcode bucket; ranking within a second would bias merged Top 20s.
logcat --pid="$pid" -b main -d -v raw -s LayerCPU:I LayerOps:I |grep ^endNs |tail -n "$(((duration+6)*72))" > "$tag.cpu"
test -s "$tag.perf"
echo "$layer $tag"
cat "$tag.ns"
wc -l "$tag.perf"
front || echo lost-focus >> "$tag.sf"
awake || echo screen-off >> "$tag.sf"
grep -c -E 'lost-focus|screen-off' "$tag.sf" || true
dumpsys battery|grep temperature
dumpsys power|grep mWakefulness=
if grep -q lost-focus "$tag.sf"; then exit 5; fi
if test "${LAYER_CPU_ONLY:-0}" != 1 && grep -q screen-off "$tag.sf"; then exit 5; fi
