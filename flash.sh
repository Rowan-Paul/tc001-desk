#!/bin/bash
# Build the firmware and flash it to the clock.
#
#   ./flash.sh [serial port]
#
# Two quirks of this board are handled here, which `pio run -t upload` does not:
# - While the chip sits in download mode our firmware isn't running, so the buzzer
#   pin (GPIO15) is pulled high and the buzzer sounds. We drive the pin low through
#   the ROM loader before flashing.
# - The chip sometimes enters download mode with the flash at the wrong voltage and
#   then can't talk to it. Nothing is written in that case, so we just try again.
set -u
cd "$(dirname "$0")" || exit 1

PORT=${1:-$(ls /dev/cu.usbserial-* 2>/dev/null | head -n 1)}
[ -n "$PORT" ] || { echo "no USB serial port found; is the clock plugged in?"; exit 1; }
ESPTOOL=.venv/bin/esptool.py
FIRMWARE=.pio/build/tc001/firmware.bin
# Resets the "which slot boots" record to the first slot, where we write. Without it the
# clock would keep booting a version that was installed over Wi-Fi into the second slot.
BOOT_APP0=$HOME/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin
TRIES=12

.venv/bin/pio run >/dev/null 2>&1 || { echo "build failed; run .venv/bin/pio run to see why"; exit 1; }

# Write one register through the ROM loader and stay in download mode.
poke() {
  "$ESPTOOL" --port "$PORT" --no-stub --before "$1" --after no_reset write_mem "$2" "$3" >/dev/null 2>&1
}

mute_buzzer() {
  poke default_reset 0x3FF4903C 0x2880 && # IO_MUX GPIO15: plain GPIO, pull-down, no pull-up
    poke no_reset 0x3FF4456C 0x100 &&     # GPIO15 output driven by the GPIO_OUT register
    poke no_reset 0x3FF4400C 0x8000 &&    # GPIO_OUT: clear bit 15
    poke no_reset 0x3FF44024 0x8000       # GPIO_ENABLE: set bit 15
}

for try in $(seq 1 "$TRIES"); do
  if mute_buzzer; then
    out=$("$ESPTOOL" --port "$PORT" --baud 230400 --before no_reset --after hard_reset \
      write_flash -z 0xe000 "$BOOT_APP0" 0x10000 "$FIRMWARE" 2>&1)
    if [ "$(echo "$out" | grep -c "Hash of data verified")" = 2 ] && ! echo "$out" | grep -q "Failed to communicate"; then
      # esptool's own reset can leave the chip in download mode after a no_reset
      # start, so restart it into the firmware ourselves: DTR released, pulse RTS.
      .venv/bin/python -c "
import serial, sys, time
port = serial.Serial(sys.argv[1]); port.dtr = False; port.rts = True; time.sleep(0.2); port.rts = False
" "$PORT"
      echo "flashed on try $try"
      exit 0
    fi
  fi
  echo "try $try failed, retrying"
  # Leave download mode before the next attempt.
  "$ESPTOOL" --port "$PORT" --no-stub --after hard_reset read_mac >/dev/null 2>&1
  sleep 2
done
echo "gave up after $TRIES tries"
exit 1
