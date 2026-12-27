/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Korg Kronos NKS4 USB Device Emulation — QEMU Prototype
 *
 * Copyright (C) 2026 metaneutrons
 *
 * This module emulates the Korg Kronos NKS4 coprocessor board as a QEMU USB
 * device. The NKS4 is an OMAP-based custom board that provides display, touch,
 * audio I/O, and DRM services to the Kronos synthesizer's Intel Atom host CPU.
 *
 * This implementation serves as the functional prototype for the ESP32-P4
 * firmware. All protocol logic validated here will be ported directly to the
 * ESP32 USB device stack.
 *
 * Emulated subsystems:
 *   - USB composite device (VID 0x0944, PID 0x1005)
 *   - 800×600 8-bit palettized framebuffer with region-based pixel transfer
 *   - Touch panel, front panel buttons and dial from the host mouse/keyboard
 *   - Keybed notes from the host keyboard or a MIDI chardev
 *   - USB audio (6-channel out, silent in) played on the host audio backend
 *   - Atmel AT88SC0204CA CryptoMemory DRM (10-step authentication)
 *   - NV2AC codec command routing (write-only, ACK on reads)
 *   - Panel configure sequence (CommunicationCheck, GetVersion, PortConfig)
 *
 * Usage: qemu-system-i386 ... -device usb-ehci -device usb-nks4
 *          [,midi=CHARDEV][,audiodev=ID][,debug=on]
 *
 * Must sit on a high-speed (EHCI) bus: the audio streams do not fit in USB 1.1.
 * debug=on logs all DRM transactions, commands and responses to stderr.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/audio.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/fifo8.h"
#include "chardev/char-fe.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/usb.h"
#include "hw/usb/desc.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/pixel_ops.h"

/* kronos-keybed.c: velocity 0 releases the key */
void kronos_keybed_note(uint8_t note, uint8_t velocity);

/* ═══════════════════════════════════════════════════════════════════════════
 * USB Device Identity
 * ═══════════════════════════════════════════════════════════════════════════ */

#define NKS4_VENDOR_ID          0x0944      /* Korg Inc. */
#define NKS4_PRODUCT_ID         0x1005      /* Kronos NKS4 */

/* ═══════════════════════════════════════════════════════════════════════════
 * Display Configuration
 * ═══════════════════════════════════════════════════════════════════════════ */

#define NKS4_FB_WIDTH           800         /* Horizontal resolution (pixels) */
#define NKS4_FB_HEIGHT          600         /* Vertical resolution (pixels) */
#define NKS4_FB_STRIDE          NKS4_FB_WIDTH   /* 8 bpp, palette indexed */
#define NKS4_FB_SIZE            (NKS4_FB_STRIDE * NKS4_FB_HEIGHT)

/* ═══════════════════════════════════════════════════════════════════════════
 * USB Endpoint Configuration
 * ═══════════════════════════════════════════════════════════════════════════ */

#define NKS4_INT_IN_SIZE        32          /* Interrupt IN max packet (bytes) */
#define NKS4_BULK_MAX_PACKET    512         /* Bulk OUT max packet (bytes) */

/*
 * High-speed bInterval 4 = 2^3 microframes = 1 ms per packet. The driver
 * shifts the feedback value right by 3 on high speed and then by 14 to get
 * the frames to put in each packet.
 */
#define AUDIO_INTERVAL          4
#define AUDIO_FRAMES            48          /* 48 kHz × 1 ms */
#define AUDIO_FEEDBACK          (AUDIO_FRAMES << 17)
#define AUDIO_FRAME_BYTES       18          /* 6 channels × 24 bit */
#define AUDIO_MAX_PACKET        1008        /* 56 frames, headroom over 48 */
#define AUDIO_FIFO_BYTES        (4096 * 8)  /* 85 ms of 32-bit stereo */

/*
 * Analog controller ids (byte[2] of a type 0x03 event), from OA.ko's
 * CSTGControllerInfo::AnalogControllerHandler. Not listed: 3/4 ribbon X/Z,
 * 5/6 vector X/Y, 25 value slider, 26 tempo, 27 foot pedal, 28 foot switch.
 */
#define ANALOG_JOYSTICK_X       1
#define ANALOG_JOYSTICK_Y       2
#define ANALOG_AFTERTOUCH       7
#define ANALOG_KNOB_1           8           /* 8 knobs, then 8 sliders */
#define ANALOG_SLIDER_1         16
#define ANALOG_MASTER_VOLUME    24
#define ANALOG_DAMPER           29
#define ANALOG_COUNT            32
#define ANALOG_MAX              1023
#define ANALOG_CENTER           512
#define PANEL_REG_GET_ANALOG    0xA0        /* [0, id, 0xA0, 0x01]: report it */

/* ═══════════════════════════════════════════════════════════════════════════
 * NKS4 Command Type Identifiers (byte[3] of 4-byte command frame)
 *
 * Commands arrive on Bulk OUT. The type byte determines dispatch:
 *   - 0x00/0x01: Panel configure commands (require INT IN response)
 *   - 0xE0: NV2AC codec write (fire-and-forget)
 *   - 0xE1: NV2AC codec read / Atmel DRM read (requires INT IN response)
 *   - 0xC2/0xC4/0xC6/0x83: Video transfer commands (byte-swapped on wire)
 *   - 0x87: End-of-transfer marker
 * ═══════════════════════════════════════════════════════════════════════════ */

#define CMD_TYPE_PANEL_KEY      0x00        /* Panel key/button/configure */
#define CMD_TYPE_PANEL_PORT     0x01        /* Panel port/encoder events */
#define CMD_TYPE_END_MARKER     0x87        /* Transfer terminator */
#define CMD_TYPE_NV2AC_WRITE    0xE0        /* Codec write (no response) */
#define CMD_TYPE_NV2AC_READ     0xE1        /* Codec/Atmel read (response required) */
#define CMD_TYPE_VIDEO_REGION   0xC2        /* Define pixel transfer region */
#define CMD_TYPE_VIDEO_FILL     0xC4        /* Solid-color rectangle fill */
#define CMD_TYPE_VIDEO_PALETTE  0xC5        /* Set one palette entry */
#define CMD_TYPE_VIDEO_PIXELS   0xC6        /* Pixel data payload */
#define CMD_TYPE_VIDEO_END      0x83        /* End pixel transfer */

/* ═══════════════════════════════════════════════════════════════════════════
 * Panel Configure Command Registers (byte[2] of command frame)
 * ═══════════════════════════════════════════════════════════════════════════ */

#define PANEL_REG_COMM_CHECK    0xEE        /* CommunicationCheck → responds 0x0066 */
#define PANEL_REG_GET_VERSION   0xF0        /* GetVersion → responds 0x0070 */
#define PANEL_REG_PORT_CONFIG   0xF1        /* ReadPortConfiguration → responds 0x0171 */

/* ═══════════════════════════════════════════════════════════════════════════
 * Panel Configure Response Codes (byte[2] of INT IN response)
 * ═══════════════════════════════════════════════════════════════════════════ */

#define RESP_COMM_CHECK         0x66        /* CommunicationCheck ACK */
#define RESP_GET_VERSION        0x70        /* GetVersion ACK */
#define RESP_PORT_CONFIG        0x71        /* ReadPortConfiguration ACK */

/* ═══════════════════════════════════════════════════════════════════════════
 * Atmel CryptoMemory Register Addresses (byte[2] of E1/E0 command)
 *
 * The DRM subsystem in loadmod.ko communicates with the Atmel AT88SC0204CA
 * chip via these register addresses, tunneled through NV2AC codec commands.
 * ═══════════════════════════════════════════════════════════════════════════ */

#define ATMEL_REG_READ          0xB6        /* Read from Atmel channel */
#define ATMEL_REG_KEY_READ      0xB2        /* Read symmetric key bytes */
#define ATMEL_REG_WRITE_B8      0xB8        /* Write to Atmel (no response) */
#define ATMEL_REG_WRITE_B4      0xB4        /* Write to Atmel (no response) */

/* ═══════════════════════════════════════════════════════════════════════════
 * Atmel Channel Identifiers (byte[0] of E1 command)
 * ═══════════════════════════════════════════════════════════════════════════ */

#define ATMEL_CH_PUBLIC_ID      0x19        /* Public ID (7 bytes, device-unique) */
#define ATMEL_CH_ZONE           0x50        /* Zone data (integrity verification) */

/* ═══════════════════════════════════════════════════════════════════════════
 * Firmware Version Constants
 * ═══════════════════════════════════════════════════════════════════════════ */

#define NKS4_FW_VERSION         0x21        /* Firmware version 2.1 */
#define NKS4_HW_VERSION         0x21        /* Hardware version 2.1 */
#define NKS4_HW_CONFIG          0x04        /* Hardware config (hw_ver=4) */

/* ═══════════════════════════════════════════════════════════════════════════
 * Device-Specific Atmel CryptoMemory Data
 *
 * On real hardware, these values are burned into the AT88SC0204CA chip and
 * cannot be read without the correct authentication sequence. For emulation,
 * we use known values recovered from a specific Kronos unit.
 *
 * The Public ID is device-unique. The .pairFact3 file downloaded from Korg's
 * server is encrypted specifically for this Public ID. Without the matching
 * 24-byte symmetric key, the .pairFact3 cannot be decrypted.
 * ═══════════════════════════════════════════════════════════════════════════ */

/* Public ID: 7 bytes uniquely identifying this Atmel chip instance */
static const uint8_t atmel_public_id[7] = {
    0x74, 0xFF, 0x31, 0xB4, 0xA6, 0xA7, 0xD8
};

/*
 * Zone verification data: 8 bytes used by loadmod.ko to verify that the
 * Atmel chip's .data section has not been tampered with. These are universal
 * constants (same on every Kronos unit).
 */
static const uint8_t atmel_zone_data[8] = {
    0xD7, 0xFC, 0x94, 0xF5, 0x71, 0x11, 0xFA, 0xE1
};

/*
 * Symmetric key material (24 bytes, device-specific):
 *   Bytes  0–15: Blowfish-CFB encryption key
 *   Bytes 16–23: Blowfish-CFB initialization vector
 *
 * loadmod.ko reads these in 3 sequential 8-byte reads (DRM steps 8–10).
 * The key is used to decrypt .pairFact3 → 48 bytes → 3 AES partition keys.
 *
 * WARNING: These are placeholder values ("KronosHacking!!!"). A real
 * deployment requires the actual 24 bytes from the target Atmel chip.
 * With placeholder keys, .pairFact3 decryption will produce garbage,
 * but this is irrelevant when using pre-decrypted filesystem images.
 */
static const uint8_t atmel_symmetric_key[24] = {
    0x4B, 0x72, 0x6F, 0x6E, 0x6F, 0x73, 0x48, 0x61,  /* "KronosHa" */
    0x63, 0x6B, 0x69, 0x6E, 0x67, 0x21, 0x21, 0x21,  /* "cking!!!" */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  /* IV (zeros) */
};

/* ═══════════════════════════════════════════════════════════════════════════
 * Device State
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef struct KronosNks4State {
    USBDevice dev;

    /* --- Display subsystem --- */
    QemuConsole *console;
    uint8_t     framebuffer[NKS4_FB_SIZE];  /* Palette indices */
    uint32_t    palette[256];               /* Host pixel per index */
    bool        fb_dirty;

    /* --- Video transfer state (set by 0xC2, consumed by 0xC6) --- */
    uint32_t    vid_left;                   /* Bytes still expected */
    uint32_t    vid_offset;                 /* Framebuffer offset of this row */
    uint32_t    vid_row_bytes;
    uint32_t    vid_col;                    /* Position in this row */

    /* --- Panel input --- */
    Fifo8       events;                     /* 4-byte frames for EP1 IN */
    int         touch_x, touch_y;           /* 0..INPUT_EVENT_ABS_MAX */
    bool        touch_down, touch_moved, touch_reported;
    DECLARE_BITMAP(keys_down, Q_KEY_CODE__MAX);
    int         octave;                     /* MIDI octave of the A key */
    uint16_t    analog[ANALOG_COUNT];       /* Positions, 0–1023 */
    uint8_t     piano_note[32];             /* Note each held key started */

    /* --- Host MIDI --- */
    CharFrontend midi;
    uint8_t     midi_status, midi_data[2];
    int         midi_len;

    /* --- Audio --- */
    AudioBackend *audio_be;
    SWVoiceOut  *voice;
    Fifo8       audio;                      /* 32-bit stereo */

    /* --- INT IN response queue --- */
    uint8_t     response[64];               /* Pending response payload */
    int         response_len;               /* 0 = no pending response */

    /* --- DRM state --- */
    int         key_read_count;             /* Tracks sequential key reads (0–2) */
    bool        drm_active;                 /* Suppresses 0x71 during DRM */

    /* --- Protocol bookkeeping --- */
    int         bulk_command_count;         /* Total bulk OUT commands received */
    bool        debug;
} KronosNks4State;

#define TYPE_KRONOS_NKS4 "usb-nks4"
#define KRONOS_NKS4(obj) OBJECT_CHECK(KronosNks4State, (obj), TYPE_KRONOS_NKS4)

#define NKS4_LOG(s, ...) \
    do { if ((s)->debug) { fprintf(stderr, __VA_ARGS__); } } while (0)

static void nks4_trace(KronosNks4State *s, const char *what,
                       const uint8_t *buf, int len)
{
    NKS4_LOG(s, "NKS4-%s:", what);
    for (int i = 0; i < len; i++) {
        NKS4_LOG(s, "%s%02x", i % 4 ? "" : " ", buf[i]);
    }
    NKS4_LOG(s, "\n");
}

/* ═══════════════════════════════════════════════════════════════════════════
 * USB Descriptors
 *
 * Interface 0 (vendor), driven by OmapNKS4Module.ko:
 *   EP1 IN  (Interrupt) — Responses and panel events, polled every 1ms
 *   EP2 OUT (Bulk)      — Commands, video data, DRM transactions
 *   EP3 IN  (Bulk)      — Reserved (NV2AC read responses, currently NAK'd)
 *
 * It matches on VID:PID + bInterfaceSubClass=0xFF.
 *
 * Interfaces 1–3 (audio class), driven by KorgUsbAudioDriver.ko:
 *   IF1 audio control; its header lists the other two
 *   IF2 audio streaming: EP4 OUT playback, EP4 IN feedback, EP5 IN capture
 *   IF3 MIDI streaming:  EP6/EP7 OUT, EP7 IN
 * The driver only accepts endpoints with 9-byte descriptors (is_audio), and
 * tells them apart by their synchronisation type.
 * ═══════════════════════════════════════════════════════════════════════════ */

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIAL };

static const USBDescStrings nks4_desc_strings = {
    [STR_MANUFACTURER] = "KORG INC.",
    [STR_PRODUCT]      = "KRONOS NKS4",
    [STR_SERIAL]       = "000000000001",
};

static const USBDescIface nks4_desc_ifaces[] = {
    {
        .bInterfaceNumber   = 0,
        .bNumEndpoints      = 3,
        .bInterfaceClass    = USB_CLASS_VENDOR_SPEC,
        .bInterfaceSubClass = 0xFF,     /* Required for driver matching */
        .bInterfaceProtocol = 0x00,
        .eps = (USBDescEndpoint[]) {
            {   /* EP1 IN: Interrupt — responses + panel events, every 1 ms */
                .bEndpointAddress = USB_DIR_IN | 0x01,
                .bmAttributes     = USB_ENDPOINT_XFER_INT,
                .wMaxPacketSize   = NKS4_INT_IN_SIZE,
                .bInterval        = 4,
            },
            {   /* EP2 OUT: Bulk — commands + video pixel data */
                .bEndpointAddress = USB_DIR_OUT | 0x02,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = NKS4_BULK_MAX_PACKET,
            },
            {   /* EP3 IN: Bulk — NV2AC read responses (reserved) */
                .bEndpointAddress = USB_DIR_IN | 0x03,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = NKS4_BULK_MAX_PACKET,
            },
        },
    }, {
        .bInterfaceNumber   = 1,
        .bInterfaceClass    = USB_CLASS_AUDIO,
        .bInterfaceSubClass = 0x01,     /* audio control */
        .ndesc = 1,
        .descs = (USBDescOther[]) {
            {   /* header: ADC 1.0, 10 bytes, 2 interfaces: 2 and 3 */
                .data = (uint8_t[]) { 10, 0x24, 0x01, 0x00, 0x01, 10, 0,
                                      2, 2, 3 },
            },
        },
    }, {
        .bInterfaceNumber   = 2,
        .bNumEndpoints      = 3,
        .bInterfaceClass    = USB_CLASS_AUDIO,
        .bInterfaceSubClass = 0x02,     /* audio streaming */
        .ndesc = 2,
        .descs = (USBDescOther[]) {
            {   /* general: PCM */
                .data = (uint8_t[]) { 7, 0x24, 0x01, 1, 0, 0x01, 0x00 },
            },
            {   /* format type I: 6 channels, 3 bytes, 24 bits, 48000 Hz */
                .data = (uint8_t[]) { 11, 0x24, 0x02, 1, 6, 3, 24, 1,
                                      0x80, 0xBB, 0x00 },
            },
        },
        .eps = (USBDescEndpoint[]) {
            {   /* playback, asynchronous */
                .bEndpointAddress = USB_DIR_OUT | 0x04,
                .bmAttributes     = USB_ENDPOINT_XFER_ISOC | 0x04,
                .wMaxPacketSize   = AUDIO_MAX_PACKET,
                .bInterval        = AUDIO_INTERVAL,
                .bSynchAddress    = USB_DIR_IN | 0x04,
                .is_audio         = 1,
            },
            {   /* rate feedback for playback */
                .bEndpointAddress = USB_DIR_IN | 0x04,
                .bmAttributes     = USB_ENDPOINT_XFER_ISOC,
                .wMaxPacketSize   = 4,
                .bInterval        = AUDIO_INTERVAL,
                .is_audio         = 1,
            },
            {   /* capture, asynchronous */
                .bEndpointAddress = USB_DIR_IN | 0x05,
                .bmAttributes     = USB_ENDPOINT_XFER_ISOC | 0x04,
                .wMaxPacketSize   = AUDIO_MAX_PACKET,
                .bInterval        = AUDIO_INTERVAL,
                .is_audio         = 1,
            },
        },
    }, {
        .bInterfaceNumber   = 3,
        .bNumEndpoints      = 3,
        .bInterfaceClass    = USB_CLASS_AUDIO,
        .bInterfaceSubClass = 0x03,     /* MIDI streaming */
        .eps = (USBDescEndpoint[]) {
            {
                .bEndpointAddress = USB_DIR_OUT | 0x06,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = NKS4_BULK_MAX_PACKET,
                .is_audio         = 1,
            },
            {
                .bEndpointAddress = USB_DIR_OUT | 0x07,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = NKS4_BULK_MAX_PACKET,
                .is_audio         = 1,
            },
            {
                .bEndpointAddress = USB_DIR_IN | 0x07,
                .bmAttributes     = USB_ENDPOINT_XFER_BULK,
                .wMaxPacketSize   = NKS4_BULK_MAX_PACKET,
                .is_audio         = 1,
            },
        },
    },
};

static const USBDescDevice nks4_desc_device = {
    .bcdUSB            = 0x0200,
    .bDeviceClass      = USB_CLASS_VENDOR_SPEC,
    .bMaxPacketSize0   = 64,
    .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) {{
        .bNumInterfaces        = ARRAY_SIZE(nks4_desc_ifaces),
        .bConfigurationValue   = 1,
        .bmAttributes          = USB_CFG_ATT_ONE,
        .bMaxPower             = 250,   /* 500mA */
        .nif = ARRAY_SIZE(nks4_desc_ifaces),
        .ifs = nks4_desc_ifaces,
    }},
};

static const USBDesc nks4_usb_desc = {
    .id = {
        .idVendor      = NKS4_VENDOR_ID,
        .idProduct     = NKS4_PRODUCT_ID,
        .bcdDevice     = 0x0100,
        .iManufacturer = STR_MANUFACTURER,
        .iProduct      = STR_PRODUCT,
        .iSerialNumber = STR_SERIAL,
    },
    .high = &nks4_desc_device,
    .str  = nks4_desc_strings,
};

/* ═══════════════════════════════════════════════════════════════════════════
 * INT IN Response Wire Format Builder
 *
 * OmapNKS4Module.ko expects multi-byte responses in a specific wire format
 * with per-32-bit-word byte reversal. The format is:
 *
 *   Word 0: [0x00, 0x00, 0x00, 0xE1]           — Header (type at byte 3)
 *   Word 1: [data[2], data[1], data[0], LEN]   — First data + length
 *   Word 2: [data[6], data[5], data[4], data[3]] — Subsequent data
 *   ...
 *   Final:  [0x00, 0x00, 0x00, 0x87]           — End marker
 *
 * This byte-swap matches the bswap32 applied by ContinueProcessingEvent
 * in OmapNKS4Module.ko before USB transmission.
 * ═══════════════════════════════════════════════════════════════════════════ */
static int build_drm_response(uint8_t *out, const uint8_t *data, int data_len)
{
    int pos = 0;

    /* Header word: type 0xE1 at byte position 3 */
    out[pos++] = 0x00;
    out[pos++] = 0x00;
    out[pos++] = 0x00;
    out[pos++] = CMD_TYPE_NV2AC_READ;

    /* First data word: [data[2], data[1], data[0], LENGTH] */
    out[pos++] = (data_len > 2) ? data[2] : 0x00;
    out[pos++] = (data_len > 1) ? data[1] : 0x00;
    out[pos++] = data[0];
    out[pos++] = (uint8_t)data_len;

    /* Subsequent data words: 4 bytes each, reversed */
    for (int base = 3; base < data_len; base += 4) {
        out[pos++] = (base + 3 < data_len) ? data[base + 3] : 0x00;
        out[pos++] = (base + 2 < data_len) ? data[base + 2] : 0x00;
        out[pos++] = (base + 1 < data_len) ? data[base + 1] : 0x00;
        out[pos++] = data[base];
    }

    /* End marker */
    out[pos++] = 0x00;
    out[pos++] = 0x00;
    out[pos++] = 0x00;
    out[pos++] = CMD_TYPE_END_MARKER;

    return pos;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * DRM Command Handler
 *
 * Implements the 10-step Atmel authentication sequence expected by
 * loadmod.ko. This is the core protocol that the ESP32 firmware must
 * replicate exactly.
 *
 * Sequence:
 *   Steps 1,3,5,7: Channel reads via register 0xB6
 *   Steps 2,4,6:   Channel writes via registers 0xB8/0xB4 (no response)
 *   Steps 8,9,10:  Key reads via register 0xB2 (returns 24 bytes total)
 * ═══════════════════════════════════════════════════════════════════════════ */
static void handle_drm_read(KronosNks4State *s, uint8_t *cmd, int len)
{
    uint8_t channel = cmd[0];
    uint8_t reg     = cmd[2];
    uint8_t resp[16] = {0};
    int resp_len = 0;

    NKS4_LOG(s, "NKS4-DRM: Read reg=0x%02X ch=0x%02X cmd=[",
            reg, channel);
    for (int i = 0; i < len; i++) NKS4_LOG(s, "%02x", cmd[i]);
    NKS4_LOG(s, "]\n");

    if (reg == ATMEL_REG_READ) {
        /*
         * Register 0xB6: Atmel channel read.
         * Channel determines what data is returned.
         */
        if (channel == ATMEL_CH_PUBLIC_ID) {
            /* Step 1: Return 7-byte device-unique Public ID */
            memcpy(resp, atmel_public_id, 7);
            resp_len = 7;
            NKS4_LOG(s, "NKS4-DRM: [1/10] Public ID read\n");

        } else if (channel == ATMEL_CH_ZONE) {
            /*
             * Steps 3/5/7: Zone read. Length determines which step:
             *   1 byte  → zone status check (must be != 0xFF)
             *   8 bytes → full zone verification data
             */
            int read_len = (len >= 8) ? cmd[7] : 1;
            if (read_len == 1) {
                resp[0] = atmel_zone_data[0];   /* 0xD7 (!= 0xFF → pass) */
                resp_len = 1;
                NKS4_LOG(s, "NKS4-DRM: [3or7/10] Zone check (1 byte)\n");
            } else {
                memcpy(resp, atmel_zone_data, 8);
                resp_len = 8;
                NKS4_LOG(s, "NKS4-DRM: [5/10] Zone data (8 bytes)\n");
            }

        } else {
            /* Unknown channel — return single zero byte as ACK */
            resp[0] = 0x00;
            resp_len = 1;
            NKS4_LOG(s, "NKS4-DRM: Unknown channel 0x%02X\n", channel);
        }

    } else if (reg == ATMEL_REG_KEY_READ) {
        /*
         * Register 0xB2: Symmetric key read (steps 8, 9, 10).
         * Returns 8 bytes per read, 3 reads total = 24 bytes.
         * These 24 bytes form the Blowfish key+IV for .pairFact3 decryption.
         */
        int part = s->key_read_count;
        if (part < 3) {
            memcpy(resp, &atmel_symmetric_key[part * 8], 8);
            resp_len = 8;
            s->key_read_count++;
            NKS4_LOG(s, "NKS4-DRM: [%d/10] Key part %d\n", 8 + part, part + 1);
        } else {
            /* Extra reads beyond the expected 3 — return zeros */
            memset(resp, 0, 8);
            resp_len = 8;
            NKS4_LOG(s, "NKS4-DRM: Extra key read #%d (returning zeros)\n", part);
            s->key_read_count++;
        }

    } else {
        /* Unknown register — generic single-byte ACK */
        resp[0] = 0x00;
        resp_len = 1;
        NKS4_LOG(s, "NKS4-DRM: Unknown register 0x%02X\n", reg);
    }

    /* Encode response in wire format and queue for next INT IN poll */
    s->response_len = build_drm_response(s->response, resp, resp_len);
}

static void handle_drm_write(KronosNks4State *s, uint8_t *cmd, int len)
{
    /* DRM writes (0xB8, 0xB4) are fire-and-forget — no response needed */
    NKS4_LOG(s, "NKS4-DRM: Write reg=0x%02X ch=0x%02X len=%d data=[",
            cmd[2], cmd[0], len);
    for (int i = 0; i < len; i++) NKS4_LOG(s, "%02x", cmd[i]);
    NKS4_LOG(s, "]\n");
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Panel Configure Command Handler
 *
 * During OmapNKS4Module.ko initialization, the host sends a sequence of
 * configure commands and blocks until the response arrives on INT IN.
 * The response must arrive on a SUBSEQUENT INT IN poll (not the same one).
 * ═══════════════════════════════════════════════════════════════════════════ */
static void handle_panel_configure(KronosNks4State *s, uint8_t *cmd)
{
    uint8_t reg  = cmd[2];
    uint8_t type = cmd[3];

    if (type == CMD_TYPE_PANEL_KEY && reg == PANEL_REG_COMM_CHECK) {
        /*
         * CommunicationCheck (0xEE): First command after USB enumeration.
         * Host sends [xx, xx, 0xEE, 0x00], expects [xx, xx, 0x66, 0x00].
         */
        s->response[0] = cmd[0];
        s->response[1] = cmd[1];
        s->response[2] = RESP_COMM_CHECK;
        s->response[3] = CMD_TYPE_PANEL_KEY;
        memset(&s->response[4], 0, 4);
        s->response[7] = CMD_TYPE_END_MARKER;
        s->response_len = 8;
        NKS4_LOG(s, "NKS4: CommunicationCheck → 0x%04X\n",
                (RESP_COMM_CHECK << 8) | CMD_TYPE_PANEL_KEY);

    } else if (type == CMD_TYPE_PANEL_KEY && reg == PANEL_REG_GET_VERSION) {
        /*
         * GetVersion (0xF0): Returns firmware and hardware version.
         * Response byte[2]=0x70 signals version data in byte[0:1].
         */
        s->response[0] = NKS4_FW_VERSION;
        s->response[1] = NKS4_HW_VERSION;
        s->response[2] = RESP_GET_VERSION;
        s->response[3] = CMD_TYPE_PANEL_KEY;
        memset(&s->response[4], 0, 4);
        s->response[7] = CMD_TYPE_END_MARKER;
        s->response_len = 8;
        NKS4_LOG(s, "NKS4: GetVersion → fw=%d.%d hw=%d.%d\n",
                NKS4_FW_VERSION >> 4, NKS4_FW_VERSION & 0xF,
                NKS4_HW_VERSION >> 4, NKS4_HW_VERSION & 0xF);

    } else if (type == CMD_TYPE_PANEL_PORT && reg == PANEL_REG_PORT_CONFIG) {
        /*
         * ReadPortConfiguration (0xF1): Returns hardware config byte.
         * Response type=0x01, byte[2]=0x71, byte[0]=hw_config.
         */
        s->response[0] = NKS4_HW_CONFIG;
        s->response[1] = 0x00;
        s->response[2] = RESP_PORT_CONFIG;
        s->response[3] = CMD_TYPE_PANEL_PORT;
        memset(&s->response[4], 0, 4);
        s->response[7] = CMD_TYPE_END_MARKER;
        s->response_len = 8;
        NKS4_LOG(s, "NKS4: ReadPortConfiguration → hw_config=0x%02X\n",
                NKS4_HW_CONFIG);
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Video Command Handler
 *
 * The panel is 800×600, 8 bits per pixel, palette indexed (OmapVideoModule
 * registers a 480000-byte fb with a stride of 800). Commands arrive with each
 * 32-bit word byte-swapped, which puts the type in cmd[3]:
 *
 *   0xC2 region: [0..2] total bytes, [4..6] fb offset, [8..10] bytes per row
 *   0xC6 pixels: 0xC6 then up to 511 palette indices (after undoing the swap)
 *   0xC4 fill:   as 0xC2, with the palette index in [7]
 *   0xC5 palette: [2] index, [1] red, [0] green, [7] blue
 *   0x83 end of pixel transfer
 *
 * Rows wrap to the next scanline (offset + 800) after "bytes per row".
 * ═══════════════════════════════════════════════════════════════════════════ */
static uint32_t video_u19(const uint8_t *b)
{
    return ((b[0] & 0x07) << 16) | (b[1] << 8) | b[2];
}

static void video_set_region(KronosNks4State *s, const uint8_t *cmd)
{
    s->vid_left      = video_u19(cmd);
    s->vid_offset    = video_u19(cmd + 4);
    s->vid_row_bytes = video_u19(cmd + 8);
    s->vid_col       = 0;
}

static void video_put(KronosNks4State *s, uint8_t index)
{
    if (s->vid_left == 0) {
        return;                 /* zero padding after the last pixel */
    }
    s->vid_left--;
    if (s->vid_offset + s->vid_col < NKS4_FB_SIZE) {
        s->framebuffer[s->vid_offset + s->vid_col] = index;
    }
    if (++s->vid_col == s->vid_row_bytes) {
        s->vid_col = 0;
        s->vid_offset += NKS4_FB_STRIDE;
    }
}

static void handle_video_command(KronosNks4State *s, uint8_t *cmd, int len)
{
    switch (cmd[3]) {
    case CMD_TYPE_VIDEO_REGION:
        if (len >= 12) {
            video_set_region(s, cmd);
        }
        break;
    case CMD_TYPE_VIDEO_PIXELS:
        for (int i = 1; i < (len & ~3); i++) {
            video_put(s, cmd[i ^ 3]);
        }
        s->fb_dirty = true;
        break;
    case CMD_TYPE_VIDEO_FILL:
        if (len >= 12) {
            video_set_region(s, cmd);
            while (s->vid_left) {
                video_put(s, cmd[7]);
            }
            s->fb_dirty = true;
        }
        break;
    case CMD_TYPE_VIDEO_PALETTE:
        if (len >= 8) {
            s->palette[cmd[2]] = rgb_to_pixel32(cmd[1], cmd[0], cmd[7]);
            s->fb_dirty = true;
        }
        break;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Main Bulk OUT Command Dispatcher
 *
 * All host-to-device communication arrives here. Commands are dispatched
 * by type byte (cmd[3]) to the appropriate subsystem handler.
 * ═══════════════════════════════════════════════════════════════════════════ */
static void panel_analog(KronosNks4State *s, uint8_t id, int value);

static void nks4_dispatch_command(KronosNks4State *s, uint8_t *cmd, int len)
{
    if (len < 4) return;

    uint8_t type = cmd[3];

    /* DRM/Atmel commands (highest priority) */
    if (type == CMD_TYPE_NV2AC_READ) {
        handle_drm_read(s, cmd, len);
        s->drm_active = true;
        return;
    }
    if (type == CMD_TYPE_NV2AC_WRITE) {
        handle_drm_write(s, cmd, len);
        s->drm_active = true;
        return;
    }

    /* Video commands (byte-swapped on wire) */
    if (type == CMD_TYPE_VIDEO_REGION || type == CMD_TYPE_VIDEO_PIXELS ||
        type == CMD_TYPE_VIDEO_FILL   || type == CMD_TYPE_VIDEO_END ||
        type == CMD_TYPE_VIDEO_PALETTE) {
        handle_video_command(s, cmd, len);
        return;
    }

    /* Panel configure commands */
    uint8_t reg = cmd[2];
    if ((type == CMD_TYPE_PANEL_KEY && (reg == PANEL_REG_COMM_CHECK ||
                                        reg == PANEL_REG_GET_VERSION)) ||
        (type == CMD_TYPE_PANEL_PORT && reg == PANEL_REG_PORT_CONFIG)) {
        handle_panel_configure(s, cmd);
        return;
    }

    /*
     * One packet may batch many commands. The synth asks for the position of
     * every control at startup and stays silent without a master volume.
     */
    for (int i = 0; i + 4 <= len; i += 4) {
        if (cmd[i + 3] == CMD_TYPE_PANEL_PORT &&
            cmd[i + 2] == PANEL_REG_GET_ANALOG && cmd[i + 1] < ANALOG_COUNT) {
            panel_analog(s, cmd[i + 1], s->analog[cmd[i + 1]]);
        }
    }

    /*
     * All other commands: no explicit response. After the configure phase,
     * OmapNKS4Module polls for 0x71 (port config) events. We auto-generate
     * these unless a DRM transaction is in progress.
     */
    if (s->bulk_command_count > 3 && s->response_len == 0 && !s->drm_active) {
        s->response[0] = NKS4_HW_CONFIG;
        s->response[1] = 0x00;
        s->response[2] = RESP_PORT_CONFIG;
        s->response[3] = CMD_TYPE_PANEL_PORT;
        memset(&s->response[4], 0, 4);
        s->response[7] = CMD_TYPE_END_MARKER;
        s->response_len = 8;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Display Subsystem
 * ═══════════════════════════════════════════════════════════════════════════ */

static void nks4_display_update(void *opaque)
{
    KronosNks4State *s = opaque;
    if (!s->fb_dirty) return;

    uint32_t *dest = surface_data(qemu_console_surface(s->console));

    /* Limitation: redraws the whole screen, track a dirty rect if it shows up in profiles */
    for (int i = 0; i < NKS4_FB_SIZE; i++) {
        dest[i] = s->palette[s->framebuffer[i]];
    }
    dpy_gfx_update_full(s->console);
    s->fb_dirty = false;
}

static const GraphicHwOps nks4_display_ops = {
    .gfx_update = nks4_display_update,
};

/* ═══════════════════════════════════════════════════════════════════════════
 * Panel Input (touch, buttons, dial, controllers)
 *
 * Every input is one 4-byte frame [b0, b1, b2, type] on EP1 IN; a transfer
 * holds several frames followed by a 0x87 end marker.
 * ═══════════════════════════════════════════════════════════════════════════ */

static void panel_event(KronosNks4State *s, uint8_t b0, uint8_t b1,
                        uint8_t b2, uint8_t type)
{
    uint8_t frame[4] = { b0, b1, b2, type };

    if (fifo8_num_free(&s->events) >= 4) {
        fifo8_push_all(&s->events, frame, 4);
    }
}

static void panel_button(KronosNks4State *s, uint8_t code, bool down)
{
    panel_event(s, 0, code, down ? 0x30 : 0x40, CMD_TYPE_PANEL_KEY);
}

/*
 * value is 10 bits; the driver rebuilds it as (b0 << 2) | (b1 >> 6). The
 * wire value runs backwards except for the exact centre (OA.ko's
 * ShortInvertNkS4AnalogValue undoes it).
 */
static void panel_analog(KronosNks4State *s, uint8_t id, int value)
{
    int raw = value == ANALOG_CENTER ? value : ANALOG_MAX - value;

    s->analog[id] = value;
    panel_event(s, raw >> 2, (raw & 3) << 6, id, 0x03);
}

enum { TOUCH_DOWN = 1, TOUCH_UP = 2, TOUCH_DRAG = 3 };

static void panel_touch(KronosNks4State *s, uint8_t type)
{
    /*
     * The touch digitizer is 8 bits per axis. Eva maps it back to pixels with
     * the margins from SCalibrationData::InitTouchScreen: left 8, right 7,
     * top 4, bottom 10.
     */
    uint8_t x = 8 + s->touch_x * (256 - 8 - 7) / (INPUT_EVENT_ABS_MAX + 1);
    uint8_t y = 4 + s->touch_y * (256 - 4 - 10) / (INPUT_EVENT_ABS_MAX + 1);

    panel_event(s, y, x, 0x10 | type, CMD_TYPE_PANEL_KEY);
}

/* Host key → front panel button code (codes from Eva's CSwitch constructors) */
static const struct { QKeyCode key; uint8_t button; } panel_keys[] = {
    { Q_KEY_CODE_F1, 0x01 }, { Q_KEY_CODE_F2, 0x02 }, { Q_KEY_CODE_F3, 0x03 },
    { Q_KEY_CODE_F4, 0x04 }, { Q_KEY_CODE_F5, 0x05 }, { Q_KEY_CODE_F6, 0x06 },
    { Q_KEY_CODE_F7, 0x07 },                            /* mode buttons */
    { Q_KEY_CODE_F8, 0x0A },                            /* COMPARE */
    { Q_KEY_CODE_F9, 0x09 },                            /* HELP */
    { Q_KEY_CODE_ESC, 0x08 },                           /* EXIT */
    { Q_KEY_CODE_RET, 0x17 },                           /* ENTER */
    { Q_KEY_CODE_0, 0x0B }, { Q_KEY_CODE_1, 0x0C }, { Q_KEY_CODE_2, 0x0D },
    { Q_KEY_CODE_3, 0x0E }, { Q_KEY_CODE_4, 0x0F }, { Q_KEY_CODE_5, 0x10 },
    { Q_KEY_CODE_6, 0x11 }, { Q_KEY_CODE_7, 0x12 }, { Q_KEY_CODE_8, 0x13 },
    { Q_KEY_CODE_9, 0x14 }, { Q_KEY_CODE_MINUS, 0x15 }, { Q_KEY_CODE_DOT, 0x16 },
    { Q_KEY_CODE_UP, 0x33 }, { Q_KEY_CODE_DOWN, 0x34 }, /* INC, DEC */
    { Q_KEY_CODE_SPC, 0x2B },                           /* SEQ START/STOP */
};

/* Host key → semitone above the current octave's C (GarageBand layout) */
static const QKeyCode piano_keys[] = {
    Q_KEY_CODE_A, Q_KEY_CODE_W, Q_KEY_CODE_S, Q_KEY_CODE_E, Q_KEY_CODE_D,
    Q_KEY_CODE_F, Q_KEY_CODE_T, Q_KEY_CODE_G, Q_KEY_CODE_Y, Q_KEY_CODE_H,
    Q_KEY_CODE_U, Q_KEY_CODE_J, Q_KEY_CODE_K, Q_KEY_CODE_O, Q_KEY_CODE_L,
    Q_KEY_CODE_P, Q_KEY_CODE_SEMICOLON,
};

static void panel_key(KronosNks4State *s, QKeyCode key, bool down)
{
    if (test_bit(key, s->keys_down) == down) {
        return;                                         /* host key repeat */
    }
    change_bit(key, s->keys_down);

    for (int i = 0; i < ARRAY_SIZE(panel_keys); i++) {
        if (panel_keys[i].key == key) {
            panel_button(s, panel_keys[i].button, down);
            return;
        }
    }
    for (int i = 0; i < ARRAY_SIZE(piano_keys); i++) {
        if (piano_keys[i] == key) {
            if (down) {
                s->piano_note[i] = s->octave * 12 + i;
            }
            kronos_keybed_note(s->piano_note[i], down ? 100 : 0);
            return;
        }
    }
    if (down && key == Q_KEY_CODE_Z && s->octave > 2) {
        s->octave--;
    } else if (down && key == Q_KEY_CODE_X && s->octave < 8) {
        s->octave++;
    }
}

static void nks4_input_event(DeviceState *dev, QemuConsole *src, InputEvent *evt)
{
    KronosNks4State *s = KRONOS_NKS4(dev);
    InputMoveEvent *move;
    InputBtnEvent *btn;

    switch (evt->type) {
    case INPUT_EVENT_KIND_KEY:
        panel_key(s, qemu_input_key_value_to_qcode(evt->u.key.data->key),
                  evt->u.key.data->down);
        break;
    case INPUT_EVENT_KIND_ABS:
        move = evt->u.abs.data;
        if (move->axis == INPUT_AXIS_X) {
            s->touch_x = move->value;
        } else {
            s->touch_y = move->value;
        }
        s->touch_moved = true;
        break;
    case INPUT_EVENT_KIND_BTN:
        btn = evt->u.btn.data;
        if (btn->button == INPUT_BUTTON_LEFT) {
            s->touch_down = btn->down;
        } else if (btn->down && btn->button == INPUT_BUTTON_WHEEL_UP) {
            panel_event(s, 0x01, 0x00, 0x50, 0x01);     /* dial +1 */
        } else if (btn->down && btn->button == INPUT_BUTTON_WHEEL_DOWN) {
            panel_event(s, 0xFF, 0xFF, 0x50, 0x01);     /* dial -1 */
        }
        break;
    default:
        break;
    }
}

/* Position and button arrive as separate events, so report on sync */
static void nks4_input_sync(DeviceState *dev)
{
    KronosNks4State *s = KRONOS_NKS4(dev);

    if (s->touch_down != s->touch_reported) {
        panel_touch(s, s->touch_down ? TOUCH_DOWN : TOUCH_UP);
        s->touch_reported = s->touch_down;
    } else if (s->touch_down && s->touch_moved) {
        panel_touch(s, TOUCH_DRAG);
    }
    s->touch_moved = false;
}

static const QemuInputHandler nks4_input_handler = {
    .name  = "Kronos panel",
    .mask  = INPUT_EVENT_MASK_KEY | INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = nks4_input_event,
    .sync  = nks4_input_sync,
};

/* ═══════════════════════════════════════════════════════════════════════════
 * Host MIDI (optional "midi" chardev carrying a raw MIDI byte stream)
 *
 * Plays the emulated keybed and moves the joystick/damper; it is not the
 * Kronos MIDI IN port. Channel is ignored.
 * ═══════════════════════════════════════════════════════════════════════════ */

static int nks4_midi_can_receive(void *opaque)
{
    return 64;
}

static void nks4_midi_receive(void *opaque, const uint8_t *buf, int size)
{
    KronosNks4State *s = opaque;

    for (int i = 0; i < size; i++) {
        uint8_t b = buf[i];

        if (b >= 0xF8) {
            continue;                                   /* realtime */
        }
        if (b & 0x80) {
            s->midi_status = b < 0xF0 ? b & 0xF0 : 0;   /* skip SysEx/common */
            s->midi_len = 0;
            continue;
        }
        if (s->midi_status == 0 || s->midi_status == 0xC0 ||
            s->midi_status == 0xD0) {
            continue;
        }
        s->midi_data[s->midi_len++] = b;
        if (s->midi_len < 2) {
            continue;
        }
        s->midi_len = 0;                                /* running status */

        uint8_t d0 = s->midi_data[0], d1 = s->midi_data[1];
        if (s->midi_status == 0x90) {
            kronos_keybed_note(d0, d1);
        } else if (s->midi_status == 0x80) {
            kronos_keybed_note(d0, 0);
        } else if (s->midi_status == 0xE0) {
            panel_analog(s, ANALOG_JOYSTICK_X, (d1 << 3) | (d0 >> 4));
        } else if (s->midi_status == 0xB0 && d0 == 1) {
            panel_analog(s, ANALOG_JOYSTICK_Y, ANALOG_CENTER + d1 * 4);
        } else if (s->midi_status == 0xB0 && d0 == 64) {
            panel_analog(s, ANALOG_DAMPER, d1 * 8);
        }
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Audio
 *
 * KorgUsbAudioDriver streams 6 × 24-bit LE at 48 kHz and derives the synth's
 * audio interrupt from isochronous OUT completions, so the stream must run
 * for anything in OA.ko to advance. Only the main L/R pair is played.
 * ═══════════════════════════════════════════════════════════════════════════ */

static void nks4_audio_out(KronosNks4State *s, USBPacket *p)
{
    uint8_t buf[AUDIO_MAX_PACKET];
    int len = MIN(p->iov.size, sizeof(buf));

    usb_packet_copy(p, buf, len);
    for (int i = 0; i + AUDIO_FRAME_BYTES <= len; i += AUDIO_FRAME_BYTES) {
        uint8_t out[8] = { 0, buf[i],     buf[i + 1], buf[i + 2],
                           0, buf[i + 3], buf[i + 4], buf[i + 5] };
        if (fifo8_num_free(&s->audio) < sizeof(out)) {
            break;                                      /* host is behind */
        }
        fifo8_push_all(&s->audio, out, sizeof(out));
    }
}

static void nks4_audio_callback(void *opaque, int avail)
{
    KronosNks4State *s = opaque;

    while (avail > 0 && !fifo8_is_empty(&s->audio)) {
        uint32_t n;
        const uint8_t *data = fifo8_peek_bufptr(
            &s->audio, MIN(avail, fifo8_num_used(&s->audio)), &n);
        size_t done = AUD_write(s->voice, (void *)data, n);

        if (done == 0) {
            break;
        }
        fifo8_drop(&s->audio, done);
        avail -= done;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * USB Transfer Handlers
 * ═══════════════════════════════════════════════════════════════════════════ */

static void nks4_usb_handle_reset(USBDevice *dev)
{
    KronosNks4State *s = KRONOS_NKS4(dev);

    s->response_len = 0;
    s->key_read_count = 0;
    s->bulk_command_count = 0;
    s->drm_active = false;
    s->vid_left = 0;
    fifo8_reset(&s->events);
    fifo8_reset(&s->audio);
    memset(s->framebuffer, 0, NKS4_FB_SIZE);
    /* Grey ramp until Eva loads its own palette */
    for (int i = 0; i < 256; i++) {
        s->palette[i] = rgb_to_pixel32(i, i, i);
    }
    s->fb_dirty = true;
}

static void nks4_usb_handle_control(USBDevice *dev, USBPacket *p,
                                    int request, int value, int index,
                                    int length, uint8_t *data)
{
    if (usb_desc_handle_control(dev, p, request, value, index,
                                length, data) >= 0) {
        return;
    }
    p->status = USB_RET_STALL;
}

static void nks4_usb_handle_data(USBDevice *dev, USBPacket *p)
{
    KronosNks4State *s = KRONOS_NKS4(dev);
    uint8_t buf[AUDIO_MAX_PACKET] = {0};
    int len;

    switch (p->pid) {
    case USB_TOKEN_IN:
        switch (p->ep->nr) {
        case 1:
            /* Interrupt IN: a pending response first, then queued input */
            if (s->response_len > 0) {
                memcpy(buf, s->response, s->response_len);
                s->response_len = 0;
            } else if (!fifo8_is_empty(&s->events)) {
                len = MIN(fifo8_num_used(&s->events), NKS4_INT_IN_SIZE - 4);
                fifo8_pop_buf(&s->events, buf, len);
                buf[len + 3] = CMD_TYPE_END_MARKER;
            } else {
                p->status = USB_RET_NAK;
                break;
            }
            nks4_trace(s, "INT-IN", buf, NKS4_INT_IN_SIZE);
            usb_packet_copy(p, buf, NKS4_INT_IN_SIZE);
            break;
        case 4: {
            /* Isochronous feedback: samples per interval, see AUDIO_FEEDBACK */
            uint32_t fb = cpu_to_le32(AUDIO_FEEDBACK);
            usb_packet_copy(p, &fb, sizeof(fb));
            break;
        }
        case 5:
            /* Isochronous capture: silence, one interval's worth */
            usb_packet_copy(p, buf, MIN(p->iov.size,
                                        AUDIO_FRAMES * AUDIO_FRAME_BYTES));
            break;
        default:
            p->status = USB_RET_NAK;    /* EP3 (reserved), EP7 (MIDI IN) */
            break;
        }
        break;

    case USB_TOKEN_OUT:
        switch (p->ep->nr) {
        case 2:
            /* One command per packet, 4 bytes up to 512 (pixel data) */
            len = MIN(p->iov.size, NKS4_BULK_MAX_PACKET);
            usb_packet_copy(p, buf, len);
            nks4_trace(s, "BULK-OUT", buf, MIN(len, 16));
            nks4_dispatch_command(s, buf, len);
            s->bulk_command_count++;
            break;
        case 4:
            nks4_audio_out(s, p);
            break;
        default:
            usb_packet_skip(p, p->iov.size);    /* MIDI OUT goes nowhere */
            break;
        }
        break;

    default:
        p->status = USB_RET_STALL;
        break;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Device Lifecycle
 * ═══════════════════════════════════════════════════════════════════════════ */

static void nks4_realize(USBDevice *dev, Error **errp)
{
    KronosNks4State *s = KRONOS_NKS4(dev);
    struct audsettings as = {
        .freq = 48000, .nchannels = 2, .fmt = AUDIO_FORMAT_S32,
    };

    if (!AUD_backend_check(&s->audio_be, errp)) {
        return;
    }
    usb_desc_init(dev);

    fifo8_create(&s->events, 256 * 4);
    for (int i = 0; i < ANALOG_COUNT; i++) {
        s->analog[i] = i >= ANALOG_SLIDER_1 && i <= ANALOG_MASTER_VOLUME ?
                       ANALOG_MAX : ANALOG_CENTER;
    }
    s->analog[ANALOG_AFTERTOUCH] = 0;
    fifo8_create(&s->audio, AUDIO_FIFO_BYTES);
    s->octave = 5;                              /* A key = middle C (60) */

    s->console = graphic_console_init(DEVICE(dev), 0, &nks4_display_ops, s);
    qemu_console_resize(s->console, NKS4_FB_WIDTH, NKS4_FB_HEIGHT);
    qemu_input_handler_activate(
        qemu_input_handler_register(DEVICE(dev), &nks4_input_handler));

    qemu_chr_fe_set_handlers(&s->midi, nks4_midi_can_receive,
                             nks4_midi_receive, NULL, NULL, s, NULL, true);

    s->voice = AUD_open_out(s->audio_be, NULL, TYPE_KRONOS_NKS4, s,
                            nks4_audio_callback, &as);
    AUD_set_active_out(s->voice, true);
}

static const Property nks4_properties[] = {
    DEFINE_AUDIO_PROPERTIES(KronosNks4State, audio_be),
    DEFINE_PROP_CHR("midi", KronosNks4State, midi),
    DEFINE_PROP_BOOL("debug", KronosNks4State, debug, false),
};

/* ═══════════════════════════════════════════════════════════════════════════
 * QOM Type Registration
 * ═══════════════════════════════════════════════════════════════════════════ */

static void nks4_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc     = DEVICE_CLASS(klass);
    USBDeviceClass *uc  = USB_DEVICE_CLASS(klass);

    uc->realize         = nks4_realize;
    uc->handle_attach   = usb_desc_attach;     /* selects high speed */
    uc->handle_reset    = nks4_usb_handle_reset;
    uc->handle_control  = nks4_usb_handle_control;
    uc->handle_data     = nks4_usb_handle_data;
    uc->usb_desc        = &nks4_usb_desc;
    uc->product_desc    = "Korg Kronos NKS4 Panel Interface";

    device_class_set_props(dc, nks4_properties);
    dc->hotpluggable = false;
    dc->desc = "Korg Kronos NKS4 coprocessor emulation (USB)";
    set_bit(DEVICE_CATEGORY_INPUT, dc->categories);
}

static const TypeInfo nks4_type_info = {
    .name          = TYPE_KRONOS_NKS4,
    .parent        = TYPE_USB_DEVICE,
    .instance_size = sizeof(KronosNks4State),
    .class_init    = nks4_class_init,
};

static void nks4_register_types(void)
{
    type_register_static(&nks4_type_info);
}

type_init(nks4_register_types)
