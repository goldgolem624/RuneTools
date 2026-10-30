#include "EngineMarkers.h"
#include "Signatures.h"
#include "MainDataOffsets.h"
#include "PacketIds.h"
#include "EngineComponents.h"
#include "EngineOps.h"
#include "EngineIface.h"
#include "ScenePlayer.h"

#include <windows.h>
#include <detours.h>
#include "CodeFind.h"
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace rtx::enginemark {
namespace {

constexpr int kAny = -1;

// The routine that carries out the server's "arrow" message. It starts by splitting the first
// byte into a slot (top three bits) and a kind, and then names the arrow manager:
//   movzx ebx, byte ptr [r8+rax] ; mov rax,[rcx] ; mov r14d,ebx ; shr r14d,5 ; and ebx,1Fh
//   mov rdi, [rax+disp]                                   <- the manager, inside the client's root
// The match is inside the routine; the routine is the function holding it.
constexpr const auto& kArrowSig = rtx::sig::kArrowMessage;
constexpr std::size_t kArrowLen = sizeof(kArrowSig) / sizeof(kArrowSig[0]);

// The routine for the server's "trail" message: a slot byte, then a model that is either two
// bytes or, with the top bit set, four.
constexpr const auto& kTrailSig = rtx::sig::kTrailMessage;
constexpr std::size_t kTrailLen = sizeof(kTrailSig) / sizeof(kTrailSig[0]);
// further in: add rcx, disp ; mov rcx,[rcx] ; call   <- the trail manager, inside the root
constexpr const auto& kTrailMgrSig = rtx::sig::kTrailManager;
constexpr std::size_t kTrailMgrLen = sizeof(kTrailMgrSig) / sizeof(kTrailMgrSig[0]);

// The arrow manager's turn in every frame of the game's own thread. This is what gets hooked:
// the two routines above touch the scene, and this is a moment the game itself touches it. Found
// where the game calls it, which also names both managers and the size of their slots.
constexpr const auto& kFrameSig = rtx::sig::kArrowFrame;
constexpr std::size_t kFrameLen = sizeof(kFrameSig) / sizeof(kFrameSig[0]);

// Both managers: the root at +8, eight object slots from +0x10. The arrow manager also keeps one
// request per slot whose first field is the slot, or -1 when there is none waiting.
constexpr std::size_t kMgrRoot = 0x08, kMgrSlots = 0x10;
// Each manager keeps eight slots from kMgrSlots, then (the arrow manager) eight for the arrows at the
// player's feet, then the request records. A slot is the object (8 bytes) or a {control block,
// object} pair (16); the slot size comes from the frame site, the records from the arrow routine.
std::size_t g_slotSize = 8, g_slotObject = 0, g_pointerSlots = 0x50;
std::size_t g_requests = 0x90, g_requestSize = 0x2C;
constexpr int kSlot = 7;                       // the last one; the server fills from the first
constexpr int kPathSlot = 6;                   // a second trail, for the way to the target
constexpr std::int32_t kPathReach = 120;       // a trail's points travel as signed bytes from its first
constexpr std::int32_t kTileReach = 48;        // tiles from the player within which anything is asked of the game
// The arrow styles the game has loaded: root -> settings (the field before the arrow manager)
// -> a table whose count sits at +8. Null until the first arrow of a session.
constexpr std::size_t kStyleTable = 0x1A8 + 0x10, kStyleCount = 0x08;
constexpr int kMaxTries = 5;

// What each marker draws with. A render object carries the game's outline: colour and alpha as
// four floats, the width, and a flag that is 1 when the width is 0.
constexpr std::size_t kPointerRender = 0x80;
constexpr std::size_t kTrailTiles = 0x80, kTrailTileSize = 0x28, kTrailTileEntity = 0x20;
constexpr std::size_t kTrailMaxTiles = 640;
// Each tile of a trail is an entity of its own: what it draws with at +0x70, and at +0x80 where
// to read its height above the ground from. All of them read one number in the trail manager
// that the game swings up and down, which takes a flat model under the ground half the time.
constexpr std::size_t kTileRender = 0x70, kTileLift = 0x80;
constexpr std::size_t kMgrSpan = 0x200;        // a trail manager's own fields: its swinging number is one of them
constexpr std::size_t kEntityNode = 0x18, kNodePosition = 0xD0, kNodeTurn = 0xE0, kNodeScale = 0x100;
constexpr std::uint32_t kMaxReach = 1024;
constexpr std::uint32_t kMaxRange = 90;        // the game squares range * 512 in 32 bits
constexpr std::size_t kOutlineColour = 0x100, kOutlineWidth = 0x110, kOutlineThin = 0x114, kOutlineOn = 0x134;
constexpr float kOutlineAlpha = 0.85f;
constexpr std::uint32_t kMaxWidth = 4;          // the game spreads an outline to one side: a wider one reads as a second copy beside the shape
constexpr unsigned kKindNone = 0, kKindNpc = 1, kKindTile = 2;
constexpr std::uint16_t kTrailNone = 0x7FFF;
// The models the launcher offers, and nothing else: the game loads a marker's model later in its
// own frame, where a bad one is not caught. The planes are the four the game keeps loaded.
constexpr std::uint32_t kTileModels[] = { 140133 };     // the one frame that marks a tile
constexpr std::uint32_t kPathModels[] = { 49207 };      // what the game itself lays along a path
constexpr std::int32_t kPointerModels[] = { 92026 };    // the chevrons the game lays at the player's feet
constexpr std::int32_t kPlanes = 4;

template <typename T, std::size_t N>
bool Offered(const T (&known)[N], T model) {
    for (T k : known) if (k == model) return true;
    return false;
}

// A trail tile's own draw method. It hands its render object to the renderer only in the pass
// that carries bit 0x20, where characters and the arrow at the player's feet take part in every
// pass but the ones marked 1, 2 and 4. The game's outline is made in one of those other passes,
// so a tile never gets one:
//   call [rax+110h] ; test al,al ; je       (is it shown at all)
//   mov r9,[rsp+60h] ; mov eax,[r9+flags]   (the pass)
//   test al,3 ; jne ; test al,4 ; jne ; test al,20h ; je
constexpr const auto& kTileDrawSig = rtx::sig::kTileDraw;
constexpr std::size_t kTileDrawLen = sizeof(kTileDrawSig) / sizeof(kTileDrawSig[0]);
constexpr std::size_t kTileDrawFlagsAt = 45;
// and, a little further, the hand-over itself: mov [rsp+20h],rax ; call rel32
constexpr const auto& kTileSubmitSig = rtx::sig::kTileSubmit;
constexpr std::size_t kTileSubmitLen = sizeof(kTileSubmitSig) / sizeof(kTileSubmitSig[0]);
constexpr std::size_t kShownMethod = 0x110;
constexpr std::uint32_t kPassSkipped = 0x07, kPassTile = 0x20;

// Every frame the game turns the feet arrow and has its node take the change in:
//   mov r8d, 45h ; movss [rbx+ECh],xmm0 ; mov rdx,rbx ; mov rcx,rbx ; call rel32
// The routine called ORs the mask into the node's flag word and passes it to the node's listeners
// and children. Bit 2 of the word is what has the node recompute its place from its own position
// the next time it is asked, so a position written from here is followed by this call with it set.
// 950-1 turns the feet arrows inside the frame routine, 951-1 in a routine the frame routine
// calls; Signatures.h finds the call in either.
constexpr std::uint32_t kRefreshMoved = 0x07;

using Message = void* (*)(void* self, void* stream);
using Refresh = void (*)(void* from, void* node, std::uint32_t what);
using TileDraw = void (*)(void* self, void* a2, void* a3, void* a4, void* pass, void* a6);
using Submit = void (*)(void* render, void* a2, void* a3, void* pass, void* a6, void* none);
using Shown = bool (*)(void* self);
using Frame = void (*)(void* manager);

Message g_arrow = nullptr, g_trail = nullptr;
Frame   g_frame = nullptr;
TileDraw g_tileDraw = nullptr;
Submit  g_submit = nullptr;
Refresh g_refresh = nullptr;
std::uint32_t g_passFlags = 0;
bool    g_tileDrawHooked = false;
std::uint32_t g_arrowDisp = 0, g_trailDisp = 0;
bool    g_installed = false;
bool    g_markersOn = false;                   // the managers' slots have the layout this file knows

std::mutex g_mu;
Want    g_want;                                // under g_mu
std::atomic<std::uint32_t> g_wantSeq{ 0 };

// game thread only
std::uint32_t g_seenSeq = 0;
void*   g_manager = nullptr;
Want    g_done;
bool    g_ownArrow = false, g_ownTrail = false, g_ownPath = false;
ULONGLONG g_retryAt = 0;
int     g_tries = 0;
float   g_lift = 24.0f;                        // a steady height for our tiles; nearer the ground its outline is cut by it
const std::uint8_t* g_imageLo = nullptr;
const std::uint8_t* g_imageHi = nullptr;

std::mutex g_logMu;
char    g_log[400] = {};
char    g_check[600] = {};                     // the markers check line, taken before the log (under g_logMu)
const char* g_checkKind = "";                  // "moved" when a hit named another displacement than compiled, or a routine came from its descriptor
const char* g_movedWhy = "";                   // what "moved" stands for, said again with the round trip
bool    g_selfChecked = false;                 // the managers read as the layout this file knows (game thread)
bool    g_roundTripSaid = false;

void Say(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(g_logMu);
    std::size_t used = std::strlen(g_log);
    if (used && used + 4 < sizeof(g_log)) { std::memcpy(g_log + used, " | ", 4); used += 3; }
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(g_log + used, sizeof(g_log) - used, fmt, ap);
    va_end(ap);
}
// Boot record check line (grammar in Signatures.h): what the managers and routines read as.
void SayCheck(const char* status, const char* kind, const char* exp, const char* got, const char* need, const char* detail) {
    std::lock_guard<std::mutex> lk(g_logMu);
    std::snprintf(g_check, sizeof(g_check), "check: markers %s kind=%s exp=%s got=%s features=%s need=%s ; %s", status,
                  kind && kind[0] ? kind : "-", exp && exp[0] ? exp : "-", got && got[0] ? got : "-",
                  "Engine markers|Engine markers: hint arrows|Engine markers: tile trail|Engine markers: tile outline",
                  need && need[0] ? need : "-", detail);
}
char g_exp[40] = {}, g_got[40] = {};           // compiled and found manager displacements and slot size, for the check line

// What the two routines read from: the bytes at +0x10, how far along at +0x18.
struct Stream {
    std::uint64_t head[2] = {};
    const std::uint8_t* bytes = nullptr;
    std::uint64_t at = 0;
    std::uint64_t tail[8] = {};
};

bool Send(Message fn, void* self, const std::uint8_t* bytes) {
    Stream s;
    s.bytes = bytes;
    __try {
        fn(self, &s);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SendArrow(void* root, unsigned kind, const Want& w) {
    std::uint8_t m[16] = {};
    m[0] = (std::uint8_t)((kSlot << 5) | kind);
    if (kind == kKindNpc) {
        // style, the NPC, how fast it blinks (0 = steady), four spare bytes, then the feet arrow's model
        m[1] = (std::uint8_t)w.arrow_style;
        m[2] = (std::uint8_t)(w.arrow_npc >> 8); m[3] = (std::uint8_t)w.arrow_npc;
        const std::uint32_t p = (std::uint32_t)w.arrow_pointer;
        m[10] = (std::uint8_t)(p >> 24); m[11] = (std::uint8_t)(p >> 16); m[12] = (std::uint8_t)(p >> 8); m[13] = (std::uint8_t)p;
    } else if (kind != kKindNone) {
        m[1] = (std::uint8_t)w.arrow_style;
        m[2] = (std::uint8_t)w.arrow_plane;
        m[3] = (std::uint8_t)(w.arrow_x >> 8); m[4] = (std::uint8_t)w.arrow_x;
        m[5] = (std::uint8_t)(w.arrow_y >> 8); m[6] = (std::uint8_t)w.arrow_y;
        m[7] = (std::uint8_t)w.arrow_height;
        const std::uint32_t range = w.arrow_range == 0 ? kMaxRange : w.arrow_range > kMaxRange ? kMaxRange : w.arrow_range;
        m[8] = (std::uint8_t)(range >> 8); m[9] = (std::uint8_t)range;
        const std::uint32_t p = (std::uint32_t)w.arrow_pointer;
        m[10] = (std::uint8_t)(p >> 24); m[11] = (std::uint8_t)(p >> 16); m[12] = (std::uint8_t)(p >> 8); m[13] = (std::uint8_t)p;
    }
    void* self = root;                          // the routine reads the root through its first argument
    return Send(g_arrow, &self, m);
}

// The way to the target: two points, and the game lays the model on every tile between them,
// slanting first and then straight, the way a character walks it.
bool SendPath(void* root, bool on, const Want& w) {
    std::uint8_t m[24] = {};
    std::size_t n = 0;
    m[n++] = (std::uint8_t)kPathSlot;
    if (!on) {
        m[n++] = (std::uint8_t)(kTrailNone >> 8); m[n++] = (std::uint8_t)kTrailNone;
    } else {
        const std::uint32_t id = (w.path_model & 0x7FFFFFFFu) | 0x80000000u;
        m[n++] = (std::uint8_t)(id >> 24); m[n++] = (std::uint8_t)(id >> 16); m[n++] = (std::uint8_t)(id >> 8); m[n++] = (std::uint8_t)id;
        std::int32_t dx = w.path_x1 - w.path_x0, dy = w.path_y1 - w.path_y0;
        dx = dx > kPathReach ? kPathReach : dx < -kPathReach ? -kPathReach : dx;   // further than that: as far as it goes
        dy = dy > kPathReach ? kPathReach : dy < -kPathReach ? -kPathReach : dy;
        m[n++] = (std::uint8_t)(2 + 0x40);
        m[n++] = (std::uint8_t)(w.path_x0 >> 8); m[n++] = (std::uint8_t)w.path_x0;
        m[n++] = (std::uint8_t)(w.path_y0 >> 8); m[n++] = (std::uint8_t)w.path_y0;
        m[n++] = 0; m[n++] = 0;
        m[n++] = (std::uint8_t)(std::int8_t)dx; m[n++] = (std::uint8_t)(std::int8_t)dy;
    }
    // the trail routine reads the root through its context: the second field on 950-1, the first
    // on 951-1; both hold it
    void* self[2] = { root, root };
    return Send(g_trail, self, m);
}

bool SendTrail(void* root, bool on, const Want& w) {
    std::uint8_t m[24] = {};
    std::size_t n = 0;
    m[n++] = (std::uint8_t)kSlot;
    if (!on) {
        m[n++] = (std::uint8_t)(kTrailNone >> 8); m[n++] = (std::uint8_t)kTrailNone;
    } else {
        const std::uint32_t id = (w.tile_model & 0x7FFFFFFFu) | 0x80000000u;
        m[n++] = (std::uint8_t)(id >> 24); m[n++] = (std::uint8_t)(id >> 16); m[n++] = (std::uint8_t)(id >> 8); m[n++] = (std::uint8_t)id;
        // A trail marks the tiles it steps onto, never the one it starts from: start next door.
        const std::int32_t from = w.tile_x - 1;
        m[n++] = (std::uint8_t)(2 + 0x40);      // two points; counts up to 63 travel as one byte, offset by 64
        m[n++] = (std::uint8_t)(from >> 8); m[n++] = (std::uint8_t)from;
        m[n++] = (std::uint8_t)(w.tile_y >> 8); m[n++] = (std::uint8_t)w.tile_y;
        m[n++] = 0; m[n++] = 0;                 // each point as an offset from that base
        m[n++] = 1; m[n++] = 0;
    }
    // the trail routine reads the root through its context: the second field on 950-1, the first
    // on 951-1; both hold it
    void* self[2] = { root, root };
    return Send(g_trail, self, m);
}

bool SameArrow(const Want& a, const Want& b) {
    return a.arrow_on == b.arrow_on && a.arrow_x == b.arrow_x && a.arrow_y == b.arrow_y && a.arrow_plane == b.arrow_plane &&
           a.arrow_style == b.arrow_style && a.arrow_height == b.arrow_height && a.arrow_pointer == b.arrow_pointer &&
           a.arrow_range == b.arrow_range && a.arrow_npc == b.arrow_npc;
}
bool SameTile(const Want& a, const Want& b) {
    return a.tile_on == b.tile_on && a.tile_x == b.tile_x && a.tile_y == b.tile_y && a.tile_model == b.tile_model &&
           a.tile_steady == b.tile_steady;
}

bool SamePath(const Want& a, const Want& b) {
    return a.path_on == b.path_on && a.path_x0 == b.path_x0 && a.path_y0 == b.path_y0 && a.path_x1 == b.path_x1 &&
           a.path_y1 == b.path_y1 && a.path_model == b.path_model;
}

void* SlotObject(const std::uint8_t* manager, int slot = kSlot, std::size_t first = kMgrSlots) {
    return *reinterpret_cast<void* const*>(manager + first + (std::size_t)slot * g_slotSize + g_slotObject);
}

// Gives one render object the game's outline, or takes it away. Anything that does not look like
// a render object is left alone.
void Outline(std::uint8_t* render, std::uint32_t rgb, std::uint32_t width) {
    if (!render) return;
    const std::uint8_t* table = *reinterpret_cast<const std::uint8_t* const*>(render);
    if (table < g_imageLo || table >= g_imageHi) return;
    float was[6];
    std::memcpy(was, render + kOutlineColour, sizeof(was));
    if (!(was[3] >= 0.0f && was[3] <= 1.0f) || !(was[4] >= 0.0f && was[4] <= 64.0f) || (was[5] != 0.0f && was[5] != 1.0f)) return;
    if (width > kMaxWidth) width = kMaxWidth;
    float now[6] = {};
    if (rgb != 0 && width != 0) {
        now[0] = (float)((rgb >> 16) & 0xFF) / 255.0f;
        now[1] = (float)((rgb >> 8) & 0xFF) / 255.0f;
        now[2] = (float)(rgb & 0xFF) / 255.0f;
        now[3] = kOutlineAlpha;
        now[4] = (float)width;
    } else if (was[3] == 0.0f && was[4] == 0.0f) {
        return;                                 // none wanted, none there
    }
    if (std::memcmp(was, now, sizeof(now)) == 0) return;
    std::memcpy(render + kOutlineColour, now, sizeof(now));
    render[kOutlineOn] = 1;
}

std::uint8_t* At(const std::uint8_t* from, std::size_t offset) {
    return from ? *reinterpret_cast<std::uint8_t* const*>(from + offset) : nullptr;
}

bool InImage(const std::uint8_t* object) {
    if (!object) return false;
    const std::uint8_t* table = *reinterpret_cast<const std::uint8_t* const*>(object);
    return table >= g_imageLo && table < g_imageHi;
}

void Scale(std::uint8_t* node, std::uint32_t percent) {
    if (!node) return;
    float was[3];
    std::memcpy(was, node + kNodeScale, sizeof(was));
    for (float v : was) if (!(v > 0.01f && v < 100.0f)) return;      // not a scale: not the node this knows
    const float f = (float)(percent < 100 ? 100 : percent > 400 ? 400 : percent) / 100.0f;
    const float now[3] = { f, f, f };
    if (std::memcmp(was, now, sizeof(now)) != 0) std::memcpy(node + kNodeScale, now, sizeof(now));
}

// The arrow at the player's feet hangs from the player and the game only ever turns it, so on
// its own it spins on the spot, half under the character. Moved out along the way it points it
// circles the player instead. The turn is about the upright axis alone: (0, sin a/2, 0, cos a/2).
void Reach(std::uint8_t* node, std::uint32_t reach) {
    if (!node) return;
    float turn[4], was[3];
    std::memcpy(turn, node + kNodeTurn, sizeof(turn));
    std::memcpy(was, node + kNodePosition, sizeof(was));
    const float len = turn[1] * turn[1] + turn[3] * turn[3];
    if (!(turn[0] > -0.01f && turn[0] < 0.01f && turn[2] > -0.01f && turn[2] < 0.01f && len > 0.98f && len < 1.02f)) return;
    for (float v : was) if (!(v > -2048.0f && v < 2048.0f)) return;  // not a place next to the player
    const float r = (float)(reach > kMaxReach ? kMaxReach : reach);
    const float now[3] = { 2.0f * turn[1] * turn[3] * r, was[1], (1.0f - 2.0f * turn[1] * turn[1]) * r };
    if (std::memcmp(was, now, sizeof(now)) != 0) std::memcpy(node + kNodePosition, now, sizeof(now));
}

// An arrow over an NPC hangs from the NPC and the game puts it at the top of the NPC's model,
// on the head rather than over it. Its own place under the NPC is ours to set: straight up.
void Raise(std::uint8_t* node, std::uint32_t height) {
    if (!node || !g_refresh) return;
    float was[3];
    std::memcpy(was, node + kNodePosition, sizeof(was));
    for (float v : was) if (!(v > -4096.0f && v < 4096.0f)) return;  // not a place relative to the NPC
    const float now[3] = { 0.0f, (float)((height > 255 ? 255 : height) * 8), 0.0f };
    if (std::memcmp(was, now, sizeof(now)) == 0) return;
    std::memcpy(node + kNodePosition, now, sizeof(now));
    g_refresh(node, node, kRefreshMoved);
}

// Every frame: the game only writes the outline of what it outlines itself, so ours stays put,
// but a model arrives some frames after its marker and each new one starts without.
void TendOurs(std::uint8_t* manager, std::uint8_t* trails) {
    if (g_ownArrow && g_done.arrow_npc >= 0) {
        std::uint8_t* arrow = static_cast<std::uint8_t*>(SlotObject(manager));
        if (InImage(arrow)) Raise(At(arrow, kEntityNode), g_done.arrow_height);
    }
    if (g_ownArrow) {
        std::uint8_t* pointer = static_cast<std::uint8_t*>(SlotObject(manager, kSlot, g_pointerSlots));
        if (InImage(pointer)) {
            Outline(At(pointer, kPointerRender), g_done.arrow_rgb, g_done.arrow_width);
            Scale(At(pointer, kEntityNode), g_done.pointer_scale);   // the game refreshes this node every frame
            Reach(At(pointer, kEntityNode), g_done.pointer_reach);
        }
    }
    if (g_ownTrail) {
        const std::uint8_t* trail = static_cast<const std::uint8_t*>(SlotObject(trails));
        if (!trail) return;
        const std::uint8_t* tile = At(trail, kTrailTiles);
        const std::uint8_t* end = At(trail, kTrailTiles + sizeof(void*));
        if (!tile || end < tile || (std::size_t)(end - tile) > kTrailMaxTiles * kTrailTileSize) return;
        for (; tile + kTrailTileSize <= end; tile += kTrailTileSize) {
            std::uint8_t* entity = At(tile, kTrailTileEntity);
            if (!InImage(entity)) continue;
            // only an entity that reads the manager's swinging number is one of these: a float the
            // manager itself holds, wherever the build keeps it among its fields
            float** lift = reinterpret_cast<float**>(entity + kTileLift);
            const std::uint8_t* reads = reinterpret_cast<const std::uint8_t*>(*lift);
            if (g_done.tile_steady && reads >= trails + kMgrSlots + 8 * g_slotSize && reads < trails + kMgrSpan) *lift = &g_lift;
            if (*lift != &g_lift) continue;
            Outline(At(entity, kTileRender), g_done.tile_rgb, g_done.tile_width);
        }
    }
}

// Before anything is written into the managers: every request record carries a slot (-1 none, or
// 0..7), every filled slot holds an object of the game's, and the style table, once loaded, counts
// 1..64 styles. A layout that reads otherwise turns the markers off and says so.
bool SelfCheck(std::uint8_t* manager, std::uint8_t* root, std::uint8_t* trails) {
    char why[240];
    for (int s = 0; s < 8; ++s) {
        std::int32_t waiting;
        std::memcpy(&waiting, manager + g_requests + (std::size_t)s * g_requestSize, sizeof(waiting));
        if (waiting != -1 && (waiting < 0 || waiting > 7)) {
            std::snprintf(why, sizeof(why), "FORMAT: arrow request record %d at +0x%zx reads slot %d (expected -1 or 0..7); markers off", s, g_requests + (std::size_t)s * g_requestSize, waiting);
            SayCheck("FAIL", "format", g_exp, g_got, "", why);
            return false;
        }
        std::uint8_t* a = static_cast<std::uint8_t*>(SlotObject(manager, s));
        std::uint8_t* t = static_cast<std::uint8_t*>(SlotObject(trails, s));
        if ((a && !InImage(a)) || (t && !InImage(t))) {
            std::snprintf(why, sizeof(why), "FORMAT: %s slot %d holds something without a vtable in the image; markers off", a && !InImage(a) ? "arrow" : "trail", s);
            SayCheck("FAIL", "format", g_exp, g_got, "", why);
            return false;
        }
    }
    if (const std::uint8_t* table = At(At(root, g_arrowDisp - sizeof(void*)), kStyleTable)) {
        std::int32_t count = 0;
        std::memcpy(&count, table + kStyleCount, sizeof(count));
        if (count <= 0 || count > 64) {
            std::snprintf(why, sizeof(why), "FORMAT: arrow style table count %d (expected 1..64); markers off", count);
            SayCheck("FAIL", "format", g_exp, g_got, "", why);
            return false;
        }
    }
    return true;
}

void ApplyUnguarded(std::uint8_t* manager) {
    std::uint8_t* root = *reinterpret_cast<std::uint8_t**>(manager + kMgrRoot);
    if (!root || *reinterpret_cast<std::uint8_t**>(root + g_arrowDisp) != manager) return;
    std::uint8_t* trails = *reinterpret_cast<std::uint8_t**>(root + g_trailDisp);
    if (!trails || *reinterpret_cast<std::uint8_t**>(trails + kMgrRoot) != root) return;
    if (!g_selfChecked) {
        g_selfChecked = true;
        if (!SelfCheck(manager, root, trails)) { g_markersOn = false; return; }
    }

    if (manager != g_manager) {             // a new session: nothing of ours is in it
        g_manager = manager;
        g_done = Want{};
        g_ownArrow = g_ownTrail = g_ownPath = false;
    }
    const std::uint32_t seq = g_wantSeq.load();
    const ULONGLONG now = GetTickCount64();
    // the game drops its markers when it rebuilds the scene: ask again, but not every frame
    std::int32_t waiting;
    std::memcpy(&waiting, manager + g_requests + kSlot * g_requestSize, sizeof(waiting));
    const bool lostArrow = g_ownArrow && !SlotObject(manager) && waiting == -1;
    const bool lostTrail = g_ownTrail && !SlotObject(trails);
    const bool lostPath = g_ownPath && !SlotObject(trails, kPathSlot);
    // the first request that the game answered with an object of its own closes the self-check
    if (!g_roundTripSaid && ((g_ownArrow && SlotObject(manager)) || (g_ownTrail && SlotObject(trails)) || (g_ownPath && SlotObject(trails, kPathSlot)))) {
        g_roundTripSaid = true;
        char d[200];
        std::snprintf(d, sizeof(d), "%s request round-tripped: the game filled slot %d with its own object%s",
                      g_ownArrow && SlotObject(manager) ? "arrow" : g_ownTrail && SlotObject(trails) ? "tile" : "path",
                      g_ownArrow && SlotObject(manager) ? kSlot : g_ownTrail && SlotObject(trails) ? kSlot : kPathSlot,
                      g_movedWhy);
        SayCheck("OK", g_checkKind, g_exp, g_got, "", d);
    }
    if (seq == g_seenSeq) {
        TendOurs(manager, trails);
        if (!(lostArrow || lostTrail || lostPath) || now < g_retryAt || g_tries >= kMaxTries) return;
        ++g_tries;
    } else {
        g_tries = 0;
    }
    g_seenSeq = seq;
    g_retryAt = now + 2000;

    Want w;
    { std::lock_guard<std::mutex> lk(g_mu); w = g_want; }
    // The game puts these on ground it has loaded and crashes on a tile it has not. Reach is measured
    // from the player's tile as read from the game itself, never from the request (whose path starts at
    // the tile the launcher believes the player is on), so a far tile is dropped whatever asked for it.
    int px = 0, py = 0;
    const bool havePlayer = rtx::sceneplayer::Tile(px, py);
    const auto inReach = [&](std::int32_t x, std::int32_t y) {
        const std::int32_t dx = x - px, dy = y - py;
        return havePlayer && x > 0 && y > 0 && dx >= -kTileReach && dx <= kTileReach && dy >= -kTileReach && dy <= kTileReach;
    };
    if (w.arrow_on && (w.arrow_npc < 0 ? !inReach(w.arrow_x, w.arrow_y) : w.arrow_npc > 0xFFFF)) w.arrow_on = false;
    if (w.tile_on && !inReach(w.tile_x, w.tile_y)) w.tile_on = false;
    if (w.path_on && (!inReach(w.path_x0, w.path_y0) || !inReach(w.path_x1, w.path_y1))) w.path_on = false;
    // the same limits the launcher sets, held here too whatever wrote the request
    if (w.arrow_on && w.arrow_npc < 0 && (w.arrow_plane < 0 || w.arrow_plane >= kPlanes)) w.arrow_on = false;
    if (w.arrow_pointer != -1 && !Offered(kPointerModels, w.arrow_pointer)) w.arrow_pointer = -1;
    if (w.tile_on && !Offered(kTileModels, w.tile_model)) w.tile_on = false;
    if (w.path_on && !Offered(kPathModels, w.path_model)) w.path_on = false;
    // a style the game does not have is refused outright: hold it to the ones there are
    if (const std::uint8_t* table = At(At(root, g_arrowDisp - sizeof(void*)), kStyleTable)) {
        std::int32_t count = 0;
        std::memcpy(&count, table + kStyleCount, sizeof(count));
        if (count > 0 && count < 256 && w.arrow_style >= (std::uint32_t)count) w.arrow_style = (std::uint32_t)count - 1;
    }

    // a request that faults inside the game's routine is a layout the routine does not expect
    auto faulted = [&](const char* which) {
        g_markersOn = false;
        char d[160];
        std::snprintf(d, sizeof(d), "FORMAT: the %s request faulted inside the game's message routine; markers off", which);
        SayCheck("FAIL", "format", g_exp, g_got, "", d);
    };
    if (!SameArrow(w, g_done) || lostArrow) {
        // a slot the game filled by itself is the game's: leave it alone
        if (g_ownArrow || (!SlotObject(manager) && waiting == -1)) {
            const bool ok = SendArrow(root, !w.arrow_on ? kKindNone : w.arrow_npc >= 0 ? kKindNpc : kKindTile, w);
            g_ownArrow = ok && w.arrow_on;
            Say(ok ? "markers: arrow %s at %d,%d style %u height %u range %u feet %d"
                   : "markers: arrow request failed (%s %d,%d style %u height %u range %u feet %d)",
                w.arrow_on ? (w.arrow_npc >= 0 ? "set on npc" : "set") : "cleared", w.arrow_x, w.arrow_y, w.arrow_style, w.arrow_height, w.arrow_range, w.arrow_pointer);
            if (!ok) { faulted("arrow"); return; }
        } else {
            Say("markers: arrow slot is in use by the game");
        }
    }
    if (!SameTile(w, g_done) || lostTrail) {
        if (g_ownTrail || !SlotObject(trails)) {
            const bool ok = SendTrail(root, w.tile_on, w);
            g_ownTrail = ok && w.tile_on;
            Say(ok ? "markers: tile %s at %d,%d model %u" : "markers: tile request failed (%s %d,%d model %u)",
                w.tile_on ? "set" : "cleared", w.tile_x, w.tile_y, w.tile_model);
            if (!ok) { faulted("tile"); return; }
        } else {
            Say("markers: tile slot is in use by the game");
        }
    }
    if (!SamePath(w, g_done) || lostPath) {
        // re-laid every time the player takes a step: only a refusal is worth a line in the log
        if (g_ownPath || !SlotObject(trails, kPathSlot)) {
            const bool lay = w.path_on && w.path_model != 0;
            const bool ok = SendPath(root, lay, w);
            g_ownPath = ok && lay;
            if (!ok) { Say("markers: path request failed (%d,%d to %d,%d model %u)", w.path_x0, w.path_y0, w.path_x1, w.path_y1, w.path_model); faulted("path"); return; }
        }
    }
    g_done = w;
}

void Apply(std::uint8_t* manager) {
    if (!g_markersOn) return;
    __try {
        ApplyUnguarded(manager);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// One of our tiles, in a pass its own method sat out: hand it over the way a character is.
void TileExtraPass(void* self, void* a2, void* a3, void* pass, void* a6) {
    __try {
        std::uint8_t* tile = static_cast<std::uint8_t*>(self);
        if (!tile || !pass) return;
        std::uint32_t flags;
        std::memcpy(&flags, static_cast<std::uint8_t*>(pass) + g_passFlags, sizeof(flags));
        if ((flags & kPassSkipped) || (flags & kPassTile)) return;       // not for models, or drawn already
        void* render = *reinterpret_cast<void**>(tile + kTileRender);
        if (!render) return;
        const Shown shown = *reinterpret_cast<Shown*>(*reinterpret_cast<std::uint8_t**>(tile) + kShownMethod);
        if (!shown(self)) return;
        g_submit(render, a2, a3, pass, a6, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool OurTile(void* self) {
    __try {
        return self && *reinterpret_cast<float**>(static_cast<std::uint8_t*>(self) + kTileLift) == &g_lift;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void TileDrawHook(void* self, void* a2, void* a3, void* a4, void* pass, void* a6) {
    g_tileDraw(self, a2, a3, a4, pass, a6);
    // only the outline needs the other passes
    if (g_done.tile_rgb != 0 && g_done.tile_width != 0 && OurTile(self)) TileExtraPass(self, a2, a3, pass, a6);
}

// The root the manager keeps at +8, when that root names this manager back; the pump calls into the
// game with it, so a manager laid out otherwise gets nothing.
std::uint8_t* RootOf(std::uint8_t* manager) {
    __try {
        std::uint8_t* root = *reinterpret_cast<std::uint8_t**>(manager + kMgrRoot);
        if (root && *reinterpret_cast<std::uint8_t**>(root + g_arrowDisp) == manager) return root;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

void FrameHook(void* manager) {
    if (manager) Apply(static_cast<std::uint8_t*>(manager));
    if (std::uint8_t* root = manager ? RootOf(static_cast<std::uint8_t*>(manager)) : nullptr) {
        rtx::enginecc::Apply(root);
        rtx::enginecc::ApplyText(root);
        rtx::engineops::Pump(root);
        rtx::engineops::PumpAnchors(root);
        rtx::engineops::PumpAsks(root);
    }
    g_frame(manager);
}

struct Image {
    const std::uint8_t* base = nullptr;
    const IMAGE_NT_HEADERS64* nt = nullptr;
};

bool OpenImage(Image& im) {
    im.base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
    if (!im.base) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(im.base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    im.nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(im.base + dos->e_lfanew);
    return im.nt->Signature == IMAGE_NT_SIGNATURE;
}

bool Matches(const std::uint8_t* p, const int* sig, std::size_t len) {
    for (std::size_t k = 0; k < len; ++k)
        if (sig[k] != kAny && p[k] != (std::uint8_t)sig[k]) return false;
    return true;
}

// The single place in the code that matches, or null when there is none or more than one.
const std::uint8_t* FindUnique(const Image& im, const int* sig, std::size_t len) {
    const std::uint8_t* found = nullptr;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(im.nt);
    for (unsigned i = 0; i < im.nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const std::uint8_t* p = im.base + sec->VirtualAddress;
        const std::size_t n = sec->Misc.VirtualSize;
        if (n < len) continue;
        for (std::size_t o = 0; o + len <= n; ++o) {
            if (p[o] != (std::uint8_t)sig[0] || !Matches(p + o, sig, len)) continue;
            if (found) return nullptr;
            found = p + o;
        }
    }
    return found;
}

}  // namespace

bool Install() {
    if (g_installed) return true;
    Image im;
    if (!OpenImage(im)) return false;
    const std::uint8_t* arrowAt = FindUnique(im, kArrowSig, kArrowLen);
    const std::uint8_t* trailAt = FindUnique(im, kTrailSig, kTrailLen);
    const std::uint8_t* site = FindUnique(im, kFrameSig, kFrameLen);
    // the anchors behind the two message routines: the handlers the server packet descriptors name
    const std::uint8_t* arrowAnchor = nullptr;
    const std::uint8_t* trailAnchor = nullptr;
    bool tableOk = false;
    {
        rtx::codefind::Image cim;
        rtx::codefind::ProtTable pt;
        if (rtx::codefind::OpenImage(reinterpret_cast<std::uint64_t>(im.base), reinterpret_cast<std::uint64_t>(im.base), cim) &&
            rtx::codefind::FindProtTable(cim, pt) && pt.count > 0) {
            tableOk = true;
            arrowAnchor = reinterpret_cast<const std::uint8_t*>(rtx::codefind::ProtHandler(cim, pt, rtx::pktid::LiveOf(rtx::sops::kHintArrow)));
            trailAnchor = reinterpret_cast<const std::uint8_t*>(rtx::codefind::ProtHandler(cim, pt, rtx::pktid::LiveOf(rtx::sops::kTileTrail)));
        }
    }
    std::snprintf(g_exp, sizeof(g_exp), "0x%x/0x%x", rtx::md::kArrowMgr, rtx::md::kTrailMgr);
    if (!site) {
        SayCheck("FAIL", "gone", g_exp, "-", "", "GONE: the arrow manager's frame call site was not recognised; engine markers, in-frame panels, sounds and asks off");
        return false;
    }
    const std::uint8_t* arrow = arrowAt ? reinterpret_cast<const std::uint8_t*>(
        rtx::codefind::FunctionStart(reinterpret_cast<std::uint64_t>(im.base), reinterpret_cast<std::uint64_t>(arrowAt))) : arrowAnchor;
    const std::uint8_t* trail = trailAt ? trailAt : trailAnchor;
    std::int32_t frameRel;
    std::memcpy(&frameRel, site + rtx::sig::kArrowFrameCall + 1, 4);
    const std::uint8_t* frame = site + rtx::sig::kArrowFrameCall + 5 + frameRel;
    if (frame <= im.base || frame >= im.base + im.nt->OptionalHeader.SizeOfImage) {
        SayCheck("FAIL", "format", g_exp, "-", "", "FORMAT: the frame call site does not name a routine in the image; engine markers, in-frame panels, sounds and asks off");
        return false;
    }
    // how the game has a moved node show it: the refresh the feet arrow turn calls
    const std::uint64_t imLo = reinterpret_cast<std::uint64_t>(im.base), imHi = imLo + im.nt->OptionalHeader.SizeOfImage;
    const rtx::sig::ArrowRefresh refresh = rtx::sig::ArrowRefreshRoutine(
        [&](std::uint64_t a, int n) { return a >= imLo && a + (std::uint64_t)n <= imHi ? reinterpret_cast<const std::uint8_t*>(a) : nullptr; },
        reinterpret_cast<std::uint64_t>(frame));
    g_refresh = reinterpret_cast<Refresh>(refresh.routine);

    // the frame's call site names both managers; the two message routines, when their signatures
    // hit, must name the same ones. Markers write into the managers' slots: only with the slot size
    // this file knows. The frame hook itself also serves the panels, sounds and asks, and stays.
    std::memcpy(&g_arrowDisp, site + rtx::sig::kArrowFrameArrow, 4);
    std::memcpy(&g_trailDisp, site + rtx::sig::kArrowFrameTrail, 4);
    // The slot size is the code's own (the leas that bound the trail slots), so it is the expected
    // one as well: 8 on 950-1, 16 since 951-1. Only the displacements have a compiled value.
    const std::uint32_t slotSize = rtx::sig::ArrowSlotSize(site);
    std::snprintf(g_exp, sizeof(g_exp), "0x%x/0x%x/%u", rtx::md::kArrowMgr, rtx::md::kTrailMgr, slotSize);
    std::snprintf(g_got, sizeof(g_got), "0x%x/0x%x/%u", g_arrowDisp, g_trailDisp, slotSize);
    char why[300] = {};
    const char* kind = "";
    bool on = true;
    if (g_arrowDisp == 0 || g_arrowDisp > 0x100000 || g_trailDisp == 0 || g_trailDisp > 0x100000) {
        on = false; kind = "format";
        std::snprintf(why, sizeof(why), "FORMAT: the frame site names managers at 0x%x and 0x%x, not root fields; markers off", g_arrowDisp, g_trailDisp);
    } else if (!arrow || !trail) {
        on = false; kind = "gone";
        std::snprintf(why, sizeof(why), "GONE: the %s message routine was not recognised (signature%s); markers off", !arrow ? "arrow" : "trail", tableOk ? " and descriptor" : ", no descriptor vector");
    } else {
        if (arrowAt) {
            const std::uint32_t arrowNamed = rtx::sig::RootFieldLoad(arrowAt + kArrowLen, rtx::sig::kArrowLoadSpan);
            if (arrowNamed != g_arrowDisp) { on = false; kind = "moved"; std::snprintf(why, sizeof(why), "MOVED: the arrow routine reads the manager at 0x%x, the frame site 0x%x; markers off", arrowNamed, g_arrowDisp); }
        }
        if (on && trailAt) {
            const std::uint8_t* named = nullptr;
            for (std::size_t o = kTrailLen; o < 0xA0 && !named; ++o)
                if (Matches(trailAt + o, kTrailMgrSig, kTrailMgrLen)) named = trailAt + o;
            std::uint32_t trailNamed = 0;
            if (named) std::memcpy(&trailNamed, named + 3, 4);
            if (!named) { on = false; kind = "format"; std::snprintf(why, sizeof(why), "FORMAT: the trail routine does not name its manager where expected; markers off"); }
            else if (trailNamed != g_trailDisp) { on = false; kind = "moved"; std::snprintf(why, sizeof(why), "MOVED: the trail routine reads the manager at 0x%x, the frame site 0x%x; markers off", trailNamed, g_trailDisp); }
        }
        // the slots: the object alone (8 bytes) or after its control block (16); the request records
        // from the arrow routine, after both sets of slots
        std::uint32_t reqBase = 0, reqSize = 0;
        const bool reqs = rtx::sig::ArrowRequests(arrow, 0x640, reqBase, reqSize);
        if (on && slotSize != 8 && slotSize != 16) {
            on = false; kind = "format";
            std::snprintf(why, sizeof(why), "FORMAT: manager slots are %u bytes on this client, the markers know 8 and 16; markers off", slotSize);
            Say("markers: manager slots are %u bytes on this client, markers off", slotSize);
        } else if (on && (!reqs || reqBase < kMgrSlots + 16 * slotSize || reqSize < 0x2C)) {
            on = false; kind = "format";
            std::snprintf(why, sizeof(why), "FORMAT: the arrow routine does not say where its request records sit (read 0x%x, %u bytes); markers off", reqBase, reqSize);
        } else if (on) {
            g_slotSize = slotSize; g_slotObject = slotSize - 8; g_pointerSlots = kMgrSlots + 8 * slotSize;
            g_requests = reqBase; g_requestSize = reqSize;
        }
    }
    g_markersOn = on;
    if (on && (g_arrowDisp != rtx::md::kArrowMgr || g_trailDisp != rtx::md::kTrailMgr)) {
        g_checkKind = "moved"; g_movedWhy = "; the managers sit at displacements other than compiled (adopted from the frame site)";
    } else if (on && (!arrowAt || !trailAt)) {
        g_checkKind = "moved"; g_movedWhy = "; a message routine was found by its packet descriptor, its signature missed";
    }

    g_arrow = reinterpret_cast<Message>(const_cast<std::uint8_t*>(arrow));
    g_trail = reinterpret_cast<Message>(const_cast<std::uint8_t*>(trail));
    g_frame = reinterpret_cast<Frame>(const_cast<std::uint8_t*>(frame));
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(&reinterpret_cast<PVOID&>(g_frame), reinterpret_cast<PVOID>(FrameHook));
    g_installed = DetourTransactionCommit() == NO_ERROR;
    if (!g_installed) SayCheck("FAIL", "gone", g_exp, g_got, "", "GONE: the frame hook did not attach; engine markers, in-frame panels, sounds and asks off");
    else if (!on) SayCheck("FAIL", kind, g_exp, g_got, "", why);
    else {
        char d[480], rf[80];
        if (!refresh.routine) std::snprintf(rf, sizeof(rf), "node refresh not found (NPC arrow height off)");
        else if (refresh.holder == reinterpret_cast<std::uint64_t>(frame)) std::snprintf(rf, sizeof(rf), "node refresh 0x%llx called in the frame routine", (unsigned long long)(refresh.routine - imLo));
        else std::snprintf(rf, sizeof(rf), "node refresh 0x%llx called in the turn routine 0x%llx", (unsigned long long)(refresh.routine - imLo), (unsigned long long)(refresh.holder - imLo));
        std::snprintf(d, sizeof(d), "%sarrow routine 0x%llx (%s), trail routine 0x%llx (%s), managers at 0x%x/0x%x%s, %u-byte slots, requests +0x%zx by 0x%zx, %s; the round trip is reported on the first request",
                      g_checkKind[0] ? "MOVED: " : "",
                      (unsigned long long)(arrow - im.base), arrowAt ? (arrowAnchor == arrow ? "signature, descriptor 0x62 agrees" : arrowAnchor ? "signature, descriptor 0x62 differs" : "signature") : "descriptor 0x62, signature missed",
                      (unsigned long long)(trail - im.base), trailAt ? (trailAnchor == trail ? "signature, descriptor 0x3a agrees" : trailAnchor ? "signature, descriptor 0x3a differs" : "signature") : "descriptor 0x3a, signature missed",
                      g_arrowDisp, g_trailDisp, (g_arrowDisp != rtx::md::kArrowMgr || g_trailDisp != rtx::md::kTrailMgr) ? " (compiled 0x198f8/0x19908, the frame site's in use)" : "", slotSize, g_requests, g_requestSize, rf);
        SayCheck("SKIP", g_checkKind, g_exp, g_got, "a marker request from the launcher", d);
    }
    // the outline of a tile is an extra: without this the tile still shows, plain
    if (g_installed) {
        const std::uint8_t* draw = FindUnique(im, kTileDrawSig, kTileDrawLen);
        const std::uint8_t* call = nullptr;
        for (std::size_t o = kTileDrawLen; draw && o < 0x90 && !call; ++o)
            if (Matches(draw + o, kTileSubmitSig, kTileSubmitLen)) call = draw + o + kTileSubmitLen;
        if (call) {
            std::int32_t rel;
            std::memcpy(&rel, call, 4);
            std::memcpy(&g_passFlags, draw + kTileDrawFlagsAt, 4);
            g_submit = reinterpret_cast<Submit>(const_cast<std::uint8_t*>(call) + 4 + rel);
            g_tileDraw = reinterpret_cast<TileDraw>(const_cast<std::uint8_t*>(draw));
            DetourTransactionBegin();
            DetourUpdateThread(GetCurrentThread());
            DetourAttach(&reinterpret_cast<PVOID&>(g_tileDraw), reinterpret_cast<PVOID>(TileDrawHook));
            g_tileDrawHooked = DetourTransactionCommit() == NO_ERROR;
        }
    }
    g_imageLo = im.base;
    g_imageHi = im.base + im.nt->OptionalHeader.SizeOfImage;
    return g_installed;
}

void Uninstall() {
    if (!g_installed) return;
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourDetach(&reinterpret_cast<PVOID&>(g_frame), reinterpret_cast<PVOID>(FrameHook));
    if (g_tileDrawHooked) DetourDetach(&reinterpret_cast<PVOID&>(g_tileDraw), reinterpret_cast<PVOID>(TileDrawHook));
    DetourTransactionCommit();
    g_installed = false;
}

void Update(const Want& want) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (SameArrow(want, g_want) && SameTile(want, g_want) && SamePath(want, g_want) && want.arrow_rgb == g_want.arrow_rgb &&
        want.arrow_width == g_want.arrow_width && want.tile_rgb == g_want.tile_rgb && want.tile_width == g_want.tile_width &&
        want.pointer_scale == g_want.pointer_scale && want.pointer_reach == g_want.pointer_reach) return;
    g_want = want;
    g_wantSeq.fetch_add(1);
}

bool TakeLog(char* out, std::size_t cap) {
    std::lock_guard<std::mutex> lk(g_logMu);
    if (cap == 0) return false;
    if (g_check[0]) { std::snprintf(out, cap, "%s", g_check); g_check[0] = 0; return true; }   // one check line per take
    if (!g_log[0]) return false;
    std::snprintf(out, cap, "%s", g_log);
    g_log[0] = 0;
    return true;
}

}  // namespace rtx::enginemark
