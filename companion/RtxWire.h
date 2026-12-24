#pragma once
#include <stdint.h>
#include <stddef.h>

#define RTX_MAGIC 0x55585452u
#define RTX_VERSION 5u
#define RTX_SUBPX 4.0f

#define RTX_MAX_CMDS 16384
#define RTX_MAX_CLIPS 256
#define RTX_MAX_HITS 1024
#define RTX_MAX_WINDOWS 64
#define RTX_INPUT_RING 512
#define RTX_GLYPH_ATLAS 1024
#define RTX_ICON_ATLAS 512
#define RTX_CANVAS 1024
#define RTX_ATLAS_LOG 256

enum { RTX_KIND_RECT = 1, RTX_KIND_SHADOW = 2, RTX_KIND_GLYPH = 3, RTX_KIND_IMAGE = 4, RTX_KIND_CANVAS = 5 };
enum { RTX_FLAG_HOVER = 1, RTX_FLAG_PRESS = 2 };
enum { RTX_HIT_TRACK = 1 };
enum { RTX_LAYER_UNDER_GAME_UI = 0, RTX_LAYER_OVER_GAME_UI = 1 };
enum { RTX_WFLAG_TAKES_INPUT = 1, RTX_WFLAG_MODAL = 2 };
enum { RTX_CAPTURE_KEYBOARD = 1 };
enum { RTX_MOD_SHIFT = 1, RTX_MOD_CTRL = 2, RTX_MOD_ALT = 4 };
enum { RTX_BUTTON_LEFT = 1, RTX_BUTTON_RIGHT = 2, RTX_BUTTON_MIDDLE = 3 };
enum { RTX_CURSOR_ARROW = 0, RTX_CURSOR_HAND = 1, RTX_CURSOR_TEXT = 2, RTX_CURSOR_MOVE = 3, RTX_CURSOR_RESIZE_NWSE = 4,
       RTX_CURSOR_RESIZE_EW = 5, RTX_CURSOR_RESIZE_NS = 6, RTX_CURSOR_RESIZE_NESW = 7 };
enum { RTX_INPUT_MOVE = 1, RTX_INPUT_DOWN = 2, RTX_INPUT_UP = 3, RTX_INPUT_WHEEL = 4,
       RTX_INPUT_KEY_DOWN = 5, RTX_INPUT_KEY_UP = 6, RTX_INPUT_CHAR = 7, RTX_INPUT_LEAVE = 8 };

typedef struct RtxCmd {
    int16_t rect[4];
    uint32_t color;
    uint8_t kind;
    uint8_t flags;
    uint16_t clip;
    uint16_t a[4];
    uint32_t b;
    uint32_t hit;
} RtxCmd;

typedef struct RtxClip { int16_t rect[4]; } RtxClip;

typedef struct RtxHit {
    int16_t rect[4];
    uint32_t id;
    uint16_t window;
    uint8_t cursor;
    uint8_t flags;
} RtxHit;

typedef struct RtxWindow {
    int16_t rect[4];
    uint32_t id;
    uint32_t first;
    uint32_t count;
    uint8_t layer;
    uint8_t opacity;
    uint16_t flags;
} RtxWindow;

typedef struct RtxSlotHead {
    uint64_t frame;
    uint32_t cmds, clips, hits, windows;
    uint32_t glyph_seq, icon_seq;
    uint16_t width, height;
    uint32_t canvas_seq;
} RtxSlotHead;

typedef struct RtxSlot {
    RtxSlotHead head;
    RtxClip clips[RTX_MAX_CLIPS];
    RtxHit hits[RTX_MAX_HITS];
    RtxWindow windows[RTX_MAX_WINDOWS];
    RtxCmd cmds[RTX_MAX_CMDS];
} RtxSlot;

typedef struct RtxInputEvent {
    uint8_t kind;
    uint8_t button;
    uint16_t mods;
    int16_t x, y;
    uint32_t hit;
    uint32_t window;
    uint32_t key;
    int16_t wheel;
    uint16_t _pad;
    uint32_t time_ms;
} RtxInputEvent;

typedef struct RtxInputRing {
    volatile uint32_t head;
    volatile uint32_t tail;
    RtxInputEvent items[RTX_INPUT_RING];
} RtxInputRing;

typedef struct RtxAtlasLog {
    volatile uint32_t seq;
    volatile uint32_t reset;
    uint16_t rects[RTX_ATLAS_LOG][4];
} RtxAtlasLog;

typedef struct RtxRegion {
    volatile uint32_t magic;
    volatile uint32_t version;
    volatile uint32_t latest;
    volatile uint32_t writer_slot;
    volatile uint32_t reader_slot;
    volatile uint32_t writer_pid;
    volatile uint32_t reader_pid;
    volatile uint32_t target;
    volatile uint64_t drawn;
    volatile uint32_t capture;
    volatile uint32_t hotkey;
    RtxInputRing input;
    RtxAtlasLog glyph_log;
    uint8_t glyph_px[RTX_GLYPH_ATLAS * RTX_GLYPH_ATLAS];
    RtxSlot slots[3];
    RtxAtlasLog icon_log;
    uint8_t icon_px[RTX_ICON_ATLAS * RTX_ICON_ATLAS * 4];
    RtxAtlasLog canvas_log;
    uint8_t canvas_px[RTX_CANVAS * RTX_CANVAS * 4];
} RtxRegion;

#define RTX_FRESH 4u

#ifdef __cplusplus
#define RTX_ASSERT(c) static_assert(c, "rtx_wire.h is out of step with rtx-wire")
#else
#define RTX_ASSERT(c) _Static_assert(c, "rtx_wire.h is out of step with rtx-wire")
#endif
RTX_ASSERT(sizeof(RtxCmd) == 32);
RTX_ASSERT(offsetof(RtxCmd, color) == 8);
RTX_ASSERT(offsetof(RtxCmd, kind) == 12);
RTX_ASSERT(offsetof(RtxCmd, clip) == 14);
RTX_ASSERT(offsetof(RtxCmd, a) == 16);
RTX_ASSERT(offsetof(RtxCmd, b) == 24);
RTX_ASSERT(offsetof(RtxCmd, hit) == 28);
RTX_ASSERT(sizeof(RtxHit) == 16);
RTX_ASSERT(offsetof(RtxHit, window) == 12);
RTX_ASSERT(sizeof(RtxWindow) == 24);
RTX_ASSERT(offsetof(RtxWindow, first) == 12);
RTX_ASSERT(offsetof(RtxWindow, layer) == 20);
RTX_ASSERT(sizeof(RtxSlotHead) == 40);
RTX_ASSERT(offsetof(RtxSlotHead, glyph_seq) == 24);
RTX_ASSERT(offsetof(RtxSlotHead, width) == 32);
RTX_ASSERT(sizeof(RtxSlot) == 544296);
RTX_ASSERT(offsetof(RtxSlot, hits) == 2088);
RTX_ASSERT(offsetof(RtxSlot, windows) == 18472);
RTX_ASSERT(offsetof(RtxSlot, cmds) == 20008);
RTX_ASSERT(sizeof(RtxInputEvent) == 28);
RTX_ASSERT(offsetof(RtxInputEvent, hit) == 8);
RTX_ASSERT(offsetof(RtxInputEvent, time_ms) == 24);
RTX_ASSERT(sizeof(RtxInputRing) == 14344);
RTX_ASSERT(sizeof(RtxAtlasLog) == 2056);
RTX_ASSERT(offsetof(RtxRegion, target) == 28);
RTX_ASSERT(offsetof(RtxRegion, drawn) == 32);
RTX_ASSERT(offsetof(RtxRegion, capture) == 40);
RTX_ASSERT(offsetof(RtxRegion, hotkey) == 44);
RTX_ASSERT(offsetof(RtxRegion, input) == 48);
RTX_ASSERT(offsetof(RtxRegion, glyph_log) == 14392);
RTX_ASSERT(offsetof(RtxRegion, glyph_px) == 16448);
RTX_ASSERT(offsetof(RtxRegion, slots) == 1065024);
RTX_ASSERT(offsetof(RtxRegion, icon_log) == 2697912);
RTX_ASSERT(offsetof(RtxRegion, canvas_log) == 3748544);
RTX_ASSERT(sizeof(RtxRegion) == 7944904);
