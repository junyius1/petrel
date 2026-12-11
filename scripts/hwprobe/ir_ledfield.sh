#!/bin/bash
# Targeted writable-region toggle. Per-control writable bytes (from readback test):
#   sel3: 0,1   sel4: 0,1   sel5: 3..10
# Toggle each between ZERO / MAX / restore, measure whole-frame YAVG (AE fixed).
DEV=/dev/v4l/by-id/usb-C-ASPIRE_EP17LM_NIR_ASPIREIR2105280141-video-index0
CTRL=/tmp/ir_ctrl
N=24
vctl() { v4l2-ctl -d "$DEV" "$@"; }
yavg() {
  timeout 12 ffmpeg -hide_banner -f v4l2 -input_format mjpeg -video_size 640x480 \
    -i "$DEV" -frames:v $N -vf signalstats,metadata=print -f null - 2>&1 \
    | grep -o "signalstats.YAVG=[0-9.]*" | cut -d= -f2 \
    | python3 -c "import sys; v=[float(x) for x in sys.stdin]; print('%.1f'%(sum(v)/len(v)) if v else 'NA')"
}
vctl --set-ctrl=exposure_auto=1 >/dev/null 2>&1; sleep 0.3
vctl --set-ctrl=exposure_absolute=157 >/dev/null 2>&1
echo "AE fixed manual=157"

BASE=$(yavg); echo "baseline YAVG=$BASE"

toggle() {
  local sel=$1; shift
  local orig; orig=$($CTRL get $sel)
  local -a bytes; read -ra bytes <<< "$orig"
  echo "  sel$sel orig=[$orig]"
  local y_on=$(yavg)
  local -a vzero=("${bytes[@]}") vmax=("${bytes[@]}")
  for idx in "$@"; do
    local pos=$((idx-1)); vzero[$pos]=00; vmax[$pos]=ff
  done
  $CTRL set $sel "${vzero[@]}" >/dev/null 2>&1; sleep 1
  local y_zero=$(yavg)
  $CTRL set $sel "${vmax[@]}" >/dev/null 2>&1; sleep 1
  local y_max=$(yavg)
  $CTRL set $sel "${bytes[@]}" >/dev/null 2>&1; sleep 1
  local y_back=$(yavg)
  echo "  sel$sel [toggle bytes $*] ON=$y_on ZERO=$y_zero MAX=$y_max RESTORED=$y_back"
}

toggle 3 1 2
toggle 4 1 2
toggle 5 4 5 6 7 8 9 10 11   # sel5 writable = 1-based 4..11 (0-based 3..10)

vctl --set-ctrl=exposure_auto=3 >/dev/null 2>&1; sleep 1
echo "AE restored auto(3)"
echo "DONE baseline=$BASE"
