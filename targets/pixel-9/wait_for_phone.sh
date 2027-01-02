#!/bin/zsh
# Wait for the phone to come back after a trial that hung: either the loader's
# read-only gadget (which serves the log it has written so far) or Fastboot.
cd /Users/nass/code/VioletOS-pixel9-7.1-radio-probe || exit 2
out=build/tokay/logs/recover.txt
: > "$out"
for i in $(seq 1 180); do
  if ioreg -p IOUSB -w0 2>/dev/null | grep -q 'Tokay Probe'; then
    echo "gadget present after $((i*5)) s" >> "$out"
    build/tokay/tokay-host log >> "$out" 2>&1
    echo "--- log read at $(date +%T)" >> "$out"
    continue
  fi
  if timeout 15 fastboot devices 2>/dev/null | grep -q .; then
    echo "fastboot after $((i*5)) s" >> "$out"
    exit 0
  fi
  if timeout 15 adb devices 2>/dev/null | grep -q 'device$'; then
    echo "adb after $((i*5)) s" >> "$out"
    exit 1
  fi
  sleep 5
done
echo "nothing after 900 s" >> "$out"
exit 3
