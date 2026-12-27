#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."

DISK="local/kronos.img"
KERNEL="local/bzImage-korg"
QEMU="vendor/qemu/build/qemu-system-i386"

[ -f "$DISK" ] || { echo "ERROR: Run 'make disk' first."; exit 1; }
[ -f "$KERNEL" ] || { echo "ERROR: Run 'make disk' first."; exit 1; }
[ -f "$QEMU" ] || { echo "ERROR: Run 'make qemu' first."; exit 1; }

# Sound: AUDIO=none for silence, or any other QEMU audio driver
case "$(uname)" in
    Darwin) AUDIO="${AUDIO:-coreaudio}" ;;
    *)      AUDIO="${AUDIO:-alsa}" ;;
esac

# Raw MIDI bytes written to this socket play the keyboard
rm -f local/midi.sock

# usb-ehci maxframes: limits catching up after a host stall; more overruns the
# guest's interrupt stack. Extra arguments go to QEMU, e.g. -snapshot.
exec "$QEMU" -m 2048 -smp 1 -net none -cpu Westmere,+movbe \
    -kernel "$KERNEL" \
    -append "root=/dev/sda2 max_loop=16 loglevel=5 nosoftlockup fastboot Single raid=noautodetect elevator=noop memmap=0x80000000@0 memmap=384m console=ttyS0,115200 lapic" \
    -device ahci,id=ahci \
    -drive id=disk0,file="$DISK",format=raw,if=none \
    -device ide-hd,drive=disk0,bus=ahci.0 \
    -audiodev "$AUDIO,id=snd" \
    -chardev socket,id=midi,path=local/midi.sock,server=on,wait=off \
    -device usb-ehci,maxframes=8 -device usb-nks4,audiodev=snd,midi=midi \
    -device kronos-keybed \
    -vga none -name "Korg Kronos" -serial stdio -no-reboot "$@"
