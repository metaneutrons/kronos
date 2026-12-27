#!/bin/bash
#
# Build a deterministic QEMU disk image for Korg Kronos emulation.
#
# Downloads the KRONOS 3.2.2 update from Korg's CDN (419MB), extracts
# the system, decrypts filesystem images, and applies minimal patches.
#
# Usage: ./qemu/build-disk.sh
#
# Requirements: curl, 7z, python3 (pycryptodome), objdump, sudo
#
set -euo pipefail
cd "$(dirname "$0")/.."

# --- Configuration ---
DVD1_URL="https://storage.korg.com/kronos_dvd/KRONOS3/KronosDVD1_3_2_1.iso"
DVD1_SHA256="b7550e50dd7b9b319864b283d5876f7ec5b895320f01fd89957806f0d69bb8bf"
DVD1_FILE="downloads/KronosDVD1_3_2_1.iso"

UPDATE_URL="https://cdn.korg.com/us/support/download/files/59180c871025155934ae1d5cb7e237bc.zip?response-content-disposition=attachment%3Bfilename%2A%3DUTF-8%27%27KRONOS_Update_3_2_2.zip&response-content-type=application%2Foctet-stream%3B"
UPDATE_SHA256="19d7b6bbb1ce3895377a576d2324d65c44a78aa0da556a9969af23d46afcf6fd"
UPDATE_ZIP="downloads/KRONOS_Update_3_2_2.zip"

DISK="local/kronos.img"
REAUTH="$(ls local/*.reauth 2>/dev/null | head -1 || true)"

# AES-256-CBC keys (identical across all Kronos versions)
KEY_EVA="342ee59d549c7d329d835537be0540d"
KEY_MOD="a336a15cd841ec8926b99e7c3884eaa"
KEY_WAV="3e72c0e59fc017a9eb7d7e1168a4cdb"

echo "=== Korg Kronos QEMU Disk Builder (3.2.2) ==="

# --- Step 1: Download ---
mkdir -p downloads
if [ ! -f "$DVD1_FILE" ]; then
    echo "[1/7] Downloading KRONOS 3.2.1 DVD1 (7.8GB)..."
    curl -L -o "$DVD1_FILE.tmp" "$DVD1_URL" --progress-bar
    mv "$DVD1_FILE.tmp" "$DVD1_FILE"
else
    echo "[1/7] DVD1 already present."
fi
echo "  Verifying DVD1 checksum..."
echo "$DVD1_SHA256  $DVD1_FILE" | sha256sum -c --quiet

if [ ! -f "$UPDATE_ZIP" ]; then
    echo "  Downloading KRONOS 3.2.2 update (419MB)..."
    curl -L -o "$UPDATE_ZIP.tmp" "$UPDATE_URL" --progress-bar
    mv "$UPDATE_ZIP.tmp" "$UPDATE_ZIP"
fi
echo "  Verifying update checksum..."
echo "$UPDATE_SHA256  $UPDATE_ZIP" | sha256sum -c --quiet

# --- Step 2: Extract system ---
echo "[2/7] Extracting base system from DVD1 + 3.2.2 update..."
TMPDIR=$(mktemp -d)
trap "rm -rf $TMPDIR" EXIT

7z e "$DVD1_FILE" -o"$TMPDIR" system.tar.gz sounds.tar.gz -y >/dev/null
unzip -o -j "$UPDATE_ZIP" "KRONOS_Update_3_2_2/KRONOS_Update_3_2_2.tar.gz" -d "$TMPDIR" >/dev/null

# --- Step 3: Create disk image ---
echo "[3/7] Creating 60GB disk image..."
mkdir -p local
rm -f "$DISK"
qemu-img create -f raw "$DISK" 60G >/dev/null
sfdisk "$DISK" >/dev/null 2>&1 <<'PARTS'
label: dos
p1 : start=2048, size=65536, type=83, bootable
p2 : start=67584, size=4194304, type=83
p3 : start=4261888, size=1048576, type=82
p4 : start=5310464, size=120518656, type=5
p5 : start=5312512, size=2097152, type=83
p6 : start=7411712, size=118417408, type=83
PARTS

# --- Step 4: Format and populate ---
echo "[4/7] Formatting and extracting system..."
LOOP=$(sudo losetup --find --show --partscan "$DISK")
sudo mkfs.ext2 -q "${LOOP}p2"
sudo mkfs.ext2 -q -L /korg/ro "${LOOP}p5"
sudo mkfs.ext3 -q -L /korg/rw "${LOOP}p6"
sudo mkswap -L swap "${LOOP}p3" >/dev/null

ROOT="/tmp/kronos_root_$$"
sudo mkdir -p "$ROOT"
sudo mount "${LOOP}p2" "$ROOT"
# Same layout as real hardware: /etc/OA.si mounts sda5 on /korg/ro and sda6 on /korg/rw
sudo mkdir -p "$ROOT/korg/ro" "$ROOT/korg/rw"
sudo mount "${LOOP}p5" "$ROOT/korg/ro"
sudo mount "${LOOP}p6" "$ROOT/korg/rw"

# Extract base system from DVD1
# Archive paths are all under mnt/
sudo tar xzf "$TMPDIR/system.tar.gz" -C "$ROOT" --strip-components=1

# Factory programs/combis/set lists (/korg/rw/PRELOAD); archive paths start with ./mnt/
sudo tar xzf "$TMPDIR/sounds.tar.gz" -C "$ROOT" --strip-components=2

# Sample banks for the SGX pianos (11 GB). The HD-1 ROM samples are not on DVD1.
printf '%s\n' 06 06_1 06_2 07 07_1 07_2 214 | xargs -P 4 -I{} bash -c \
    'set -o pipefail; 7z x -so "$1" PCMBank{}.tar.gz 2>/dev/null | sudo tar xz -C "$2" --strip-components=1' \
    _ "$DVD1_FILE" "$ROOT"

# Overlay 3.2.2 update (newer kernel, modules, images)
sudo tar xzf "$TMPDIR/KRONOS_Update_3_2_2.tar.gz" -C "$ROOT" --strip-components=1

# Extract kernel
mkdir -p local
cp "$ROOT/boot/bzImage" local/bzImage-korg 2>/dev/null || true

# --- Step 5: Decrypt filesystem images ---
echo "[5/7] Decrypting filesystem images..."
sudo mkdir -p "$ROOT/korg/ro"
for img_name in Eva.img Mod.img WaveMotion.img; do
    src="$ROOT/korg/ro/$img_name"
    [ -f "$src" ] || continue
    sudo cp "$src" "$TMPDIR/$img_name"
    sudo chown $(id -u):$(id -g) "$TMPDIR/$img_name"
    case "$img_name" in
        Eva.img)        key="$KEY_EVA" ;;
        Mod.img)        key="$KEY_MOD" ;;
        WaveMotion.img) key="$KEY_WAV" ;;
    esac
    python3 -c "
from Crypto.Cipher import AES
import sys
key = b'${key}\x00' if '${key}' else sys.exit(1)
with open('$TMPDIR/$img_name', 'rb') as f:
    data = f.read()
dec = bytearray()
for i in range(0, len(data), 512):
    iv = (i // 512).to_bytes(16, 'little')
    dec.extend(AES.new(key, AES.MODE_CBC, iv).decrypt(data[i:i+512]))
with open('$TMPDIR/$img_name', 'wb') as f:
    f.write(dec)
"
    sudo cp "$TMPDIR/$img_name" "$src"
    echo "  ✓ $img_name ($(du -h "$src" | cut -f1))"
done

# Extract OA.ko from decrypted Mod.img
mkdir -p local/firmware
MODMNT="$TMPDIR/mod_mount"
sudo mkdir -p "$MODMNT"
sudo mount -o loop,ro "$ROOT/korg/ro/Mod.img" "$MODMNT"
cp "$MODMNT/OA.ko" local/firmware/
cp "$MODMNT/KorgUsbAudioDriver.ko" local/firmware/
sudo umount "$MODMNT"

sudo mkdir -p "$ROOT/korg/Mod"
sudo cp local/firmware/OA.ko "$ROOT/korg/Mod/"
sudo cp local/firmware/KorgUsbAudioDriver.ko "$ROOT/korg/Mod/"

# --- Step 6: Apply patches ---
echo "[6/7] Applying patches..."

# loadmod.ko: 4 anti-tamper NOPs (see Appendix F)
LOADMOD="$ROOT/sbin/loadmod.ko"
INIT_OFF=$(objdump -h "$LOADMOD" 2>/dev/null | awk '/.init.text/{print "0x"$6}')
printf '\x90\x90\x90\x90\x90\x90' | sudo dd of="$LOADMOD" bs=1 seek=$(($INIT_OFF + 0x3b)) conv=notrunc 2>/dev/null
printf '\x90\x90\x90\x90\x90\x90' | sudo dd of="$LOADMOD" bs=1 seek=$(($INIT_OFF + 0x48)) conv=notrunc 2>/dev/null
printf '\x90\x90\x90\x90\x90\x90' | sudo dd of="$LOADMOD" bs=1 seek=$(($INIT_OFF + 0x5b)) conv=notrunc 2>/dev/null
printf '\x90\x90' | sudo dd of="$LOADMOD" bs=1 seek=$(($INIT_OFF + 0xbd)) conv=notrunc 2>/dev/null
echo "  ✓ loadmod.ko (4 NOP patches)"

# OA.ko: Atmel auth skip (see Appendix F)
OA="$ROOT/korg/Mod/OA.ko"
OA_INIT_OFF=$(objdump -h "$OA" 2>/dev/null | awk '/.init.text/{print "0x"$6}')
printf '\xeb' | sudo dd of="$OA" bs=1 seek=$(($OA_INIT_OFF + 0x19f)) conv=notrunc 2>/dev/null
echo "  ✓ OA.ko (Atmel auth skip)"

# OA.ko: Keybed COM port bypass (optional, for D525 without ESP32 UART)
if [ "${PATCH_KEYBED:-}" = "1" ]; then
    # Offset varies by version: 0x244 (3.0.1/3.1.3) or 0x2a2 (3.2.x)
    KEYBED_OFF=0x2a2
    printf '\xeb' | sudo dd of="$OA" bs=1 seek=$(($OA_INIT_OFF + $KEYBED_OFF)) conv=notrunc 2>/dev/null
    echo "  ✓ OA.ko (keybed bypass at +$KEYBED_OFF)"
fi

# patch_at FILE OFFSET OLD NEW (hex): refuses to touch bytes it does not know
patch_at() {
    local have
    have=$(sudo dd if="$1" bs=1 skip=$(($2)) count=$((${#3} / 2)) 2>/dev/null | od -An -v -tx1 | tr -d ' \n')
    [ "$have" = "$4" ] && return 0
    [ "$have" = "$3" ] || { echo "ERROR: $1+$2 is $have, expected $3" >&2; return 1; }
    printf "$(sed 's/../\\x&/g' <<<"$4")" | sudo dd of="$1" bs=1 seek=$(($2)) conv=notrunc 2>/dev/null
}

# OA.ko: voice admission on a single emulated CPU. The engine takes the time its
# threads wait for each other on other CPUs as free time; with one CPU that is
# always 0 and every note is refused. Report 1,000,000 free cycles per tick, and
# do not cut voices when the host stalls for a moment (3.2.2 offsets).
# Limitation: fixed budget; too many voices crackle instead of being stolen.
OA_TEXT_OFF=$(objdump -h "$OA" | awk '$2 == ".text" {print "0x"$6}')
patch_at "$OA" $(($OA_TEXT_OFF + 0x5ea20)) 5589e583e4f0 b840420f00c3  # GetAvailableIdleCycles
patch_at "$OA" $(($OA_TEXT_OFF + 0x5d710)) 5589e5 31c0c3              # AssessSubRateTick
echo "  ✓ OA.ko (single-CPU voice budget)"

# Eva: its loader threads lose a SIGUSR1 that arrives just before sigwait(), and
# the GUI then hangs at "Loading bank data...". Block the signal
# (pthread_sigmask) instead of installing the empty handler (sigaction).
EVAMNT="$TMPDIR/eva_mount"
sudo mkdir -p "$EVAMNT"
sudo mount -o loop "$ROOT/korg/ro/Eva.img" "$EVAMNT"
patch_at "$EVAMNT/Eva" 0x9e0d94 \
    89542404c704240a0000008db424ac010000e8b132 \
    896c2404c70424000000008db424ac010000e8213a
sudo umount "$EVAMNT"
echo "  ✓ Eva (loader thread signal race)"

# The GUI opens /dev/fb1; there is only one framebuffer here
sudo ln -sf fb0 "$ROOT/dev/fb1"

# Install .pairFact3
if [ -f "$REAUTH" ]; then
    sudo cp "$REAUTH" "$ROOT/.pairFact3"
fi

# --- Step 7: Create boot script ---
echo "[7/7] Creating boot configuration..."
sudo mkdir -p "$ROOT/korg/Eva" "$ROOT/korg/Mod" "$ROOT/korg/rw/PCM/WaveMotion"

# Serial shell on ttyS0 (the image ships no ttyS0 node and no getty).
# Must precede the l3 "wait" entry, or init only starts it after OA.rc returns.
[ -e "$ROOT/dev/ttyS0" ] || sudo mknod -m 666 "$ROOT/dev/ttyS0" c 4 64
sudo sed -i '/^l3:/i s0:3:respawn:/bin/bash -c "exec /bin/bash -i </dev/ttyS0 >/dev/ttyS0 2>&1"' "$ROOT/etc/inittab"

sudo tee "$ROOT/sbin/loadoa.sh" >/dev/null <<'BOOT'
#!/bin/bash
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
# "loadoa -u" is called on shutdown; nothing to unload here
[ "$1" = "-u" ] && exit 0
exec >/tmp/loadoa.log 2>&1
set -x
# Mod.img is deliberately not mounted: it would hide the patched OA.ko in /korg/Mod
mount -n -o loop,ro /korg/ro/Eva.img /korg/Eva
mount -n -o loop,ro /korg/ro/WaveMotion.img /korg/rw/PCM/WaveMotion
insmod /usr/realtime/modules/rtai_hal.ko rtai_cpufreq_arg=2496000000 rtai_apicfreq_arg=1000000000
insmod /usr/realtime/modules/rtai_sched.ko
insmod /usr/realtime/modules/rtai_sem.ko
insmod /usr/realtime/modules/rtai_fifos.ko
insmod /usr/realtime/modules/rtai_ndbg.ko
insmod /sbin/STGEnabler.ko
insmod /sbin/OmapNKS4Module.ko
insmod /sbin/OmapVideoModule.ko
insmod /korg/Mod/KorgUsbAudioDriver.ko
insmod /sbin/STGGmp.ko
insmod /sbin/USBMidiAccessory.ko
insmod /sbin/loadmod.ko
insmod /korg/Mod/OA.ko
echo "OA: $?" > /dev/ttyS0
(/korg/Eva/Eva >/tmp/eva.log 2>&1; echo "Eva exited: $?" > /dev/ttyS0) &
echo "=== DONE ===" > /dev/ttyS0
exit 0
BOOT
sudo chmod +x "$ROOT/sbin/loadoa.sh"

# Symlink loadoa → loadoa.sh
if [ -f "$ROOT/sbin/loadoa" ]; then
    sudo mv "$ROOT/sbin/loadoa" "$ROOT/sbin/loadoa.bin.orig"
fi
sudo ln -sf /sbin/loadoa.sh "$ROOT/sbin/loadoa"

# Cleanup
sudo umount "$ROOT/korg/ro" "$ROOT/korg/rw"
sudo umount "$ROOT"
sudo losetup -d "$LOOP"
sudo rmdir "$ROOT"

echo ""
echo "=== Done: $DISK ==="
echo "Run with: make run"
