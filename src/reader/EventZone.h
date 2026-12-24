// Zone-relative server packets, decoded from the 950-1 handlers (docs/fieldmap-950-1.md "Zone
// packets"). The server first sets a zone base (0x60, or the header of a 0x31 zone update, or
// 0x02 which also clears the zone), then sends items whose position byte is (localX << 4 | localY)
// inside that 8x8 zone. The base is given as an offset in zones from the loaded map's origin, which
// the client keeps at [MainData+0x198A0]+0x6C8 (x) / +0x6CC (y); EventsJson reads it before decoding.
// Field names marked "raw" below carry the byte the client reads without a meaning its handler
// shows; everything else is what the handler does with the byte.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include "../../companion/PacketReads.h"   // zone item bodies through the live build's layouts

namespace rtx::evzone {

struct Zone { int plane = 0, x = 0, y = 0; bool set = false; };
inline Zone g_zone;                 // last zone base seen in the record stream (records decode in order)
inline int g_mapBaseX = 0, g_mapBaseY = 0;   // [MainData+0x198A0]+0x6C8 / +0x6CC, refreshed per EventsJson call

inline std::uint16_t u16be(const std::uint8_t* b) { return (std::uint16_t)((b[0] << 8) | b[1]); }
inline std::uint32_t u32be(const std::uint8_t* b) { return ((std::uint32_t)b[0] << 24) | ((std::uint32_t)b[1] << 16) | ((std::uint32_t)b[2] << 8) | b[3]; }
inline std::uint32_t u24be(const std::uint8_t* b) { return ((std::uint32_t)b[0] << 16) | ((std::uint32_t)b[1] << 8) | b[2]; }

// World tile of a zone-local position byte on the current zone. false when no zone base was seen yet.
inline bool tile(std::uint8_t pos, int& wx, int& wy, int& plane) {
    if (!g_zone.set) return false;
    wx = g_zone.x + ((pos >> 4) & 7); wy = g_zone.y + (pos & 7); plane = g_zone.plane; return true;
}
inline void tileJson(std::string& o, std::uint8_t pos) {
    int wx, wy, pl; char t[96];
    if (tile(pos, wx, wy, pl)) std::snprintf(t, sizeof(t), "\"x\":%d,\"y\":%d,\"plane\":%d", wx, wy, pl);
    else std::snprintf(t, sizeof(t), "\"x\":null,\"y\":null,\"plane\":null,\"pos\":%u", pos);
    o += t;
}
// Packed world coordinate: plane bits 28-29, x bits 14-27, y bits 0-13; 0xFFFFFFFF = none.
inline void packedJson(std::string& o, std::uint32_t v) {
    char t[96];
    if (v == 0xFFFFFFFFu) std::snprintf(t, sizeof(t), "\"x\":null,\"y\":null,\"plane\":null");
    else std::snprintf(t, sizeof(t), "\"x\":%u,\"y\":%u,\"plane\":%u", (v >> 14) & 0x3FFF, v & 0x3FFF, (v >> 28) & 3);
    o += t;
}
// Entity reference used by the on-actor graphic packets: player index below 0x20000000, NPC
// index below 0x40000000 (both & 0xFFFF into the registries at MainData+0x19968 / +0x19940),
// otherwise a packed world tile.
inline void refJson(std::string& o, std::uint32_t v) {
    char t[96];
    if (v < 0x20000000u) std::snprintf(t, sizeof(t), "\"target\":\"player\",\"index\":%u", v & 0xFFFF);
    else if (v < 0x40000000u) std::snprintf(t, sizeof(t), "\"target\":\"npc\",\"index\":%u", v & 0xFFFF);
    else { o += "\"target\":\"tile\","; packedJson(o, v); return; }
    o += t;
}

// Zone sub-packet ids (the table at exe+0xD96B08) and the top-level opcodes that carry the same body.
// The table pointer at exe+0xD96B08 points at exe+0xD96B30; entry k is sub id k (descriptor: id, length, handler).
// Ids 18..20 are subs added after the reference build (PacketIds.h kZoneAdded): the ground item
// subs with smart quantities (u16 BE, or u32 BE with bit 31 clear when the first byte is above 0x7f).
enum Sub { kObjAdd = 0x00, kAreaSound2 = 0x01, kSpotAnim2 = 0x02, kSub03 = 0x03, kAreaSound = 0x04,
           kProjectile = 0x05, kObjCount = 0x06, kLocVar1 = 0x07, kLocVar2 = 0x08, kObjAddOwned = 0x09,
           kObjDel = 0x0A, kSpotAnim = 0x0B, kLocDel = 0x0C, kLocAnim = 0x0D, kSub0E = 0x0E,
           kProjectile20 = 0x0F, kProjectile28 = 0x10, kProjectile29 = 0x11,
           kObjAddBig = 0x12, kObjAddOwnedBig = 0x13, kObjCountBig = 0x14 };
// The descriptor lengths of the zone table (-1 for subs 7, 8, 0xE and the added subs). The table is
// matched against these; walking a zone update uses itemLen below, since a descriptor of -1 carries
// no length byte.
inline int subLen(int sub) {
    switch (sub) { case 0x00: return 6; case 0x01: return 11; case 0x02: return 14; case 0x03: return 5; case 0x04: return 10;
                   case 0x05: return 21; case 0x06: return 8; case 0x07: return -1; case 0x08: return -1; case 0x09: return 8;
                   case 0x0A: return 4; case 0x0B: return 11; case 0x0C: return 2; case 0x0D: return 7; case 0x0E: return -1;
                   case 0x0F: return 20; case 0x10: return 28; case 0x11: return 29;
                   case 0x12: case 0x13: case 0x14: return -1;
                   default: return -2; }
}
inline constexpr int kSubCount = 0x15;   // the reference build's 18 subs and the 3 added
inline bool subKnown(int sub) { return sub >= 0 && sub < kSubCount; }
// A smart quantity: 2 bytes, or 4 when the first byte is above 0x7f (bit 31 then dropped). Bytes it
// takes (-1 when the body is short) and its value.
inline int smartLen(const std::uint8_t* b, std::uint32_t n) { if (n < 1) return -1; const int w = b[0] > 0x7F ? 4 : 2; return (std::uint32_t)w <= n ? w : -1; }
inline std::uint32_t smart(const std::uint8_t* b) { return b[0] > 0x7F ? (u32be(b) & 0x7FFFFFFFu) : u16be(b); }

// Bytes of the transform that follows a loc change whose type byte has bit 7 set (exe+0x10D0A0): a flag
// byte, four i16 for bit 0, one i16 each for bits 1..3, then one i16 for bit 4 (uniform scale) or one
// i16 each for bits 5..7. -1 when the body is short.
inline int locTransformLen(const std::uint8_t* b, std::uint32_t n) {
    if (n < 1) return -1;
    const unsigned f = b[0];
    int len = 1 + ((f & 1) ? 8 : 0) + ((f & 2) ? 2 : 0) + ((f & 4) ? 2 : 0) + ((f & 8) ? 2 : 0);
    if (f & 0x10) len += 2;
    else len += ((f & 0x20) ? 2 : 0) + ((f & 0x40) ? 2 : 0) + ((f & 0x80) ? 2 : 0);
    return (std::uint32_t)len <= n ? len : -1;
}

// Bytes one item body takes, read the way the game's handler reads it: every handler consumes its own
// bytes, so loc adds and removals with a transform run past their descriptor length, subs 7 and 8 (descriptor -1)
// parse fields and counted lists, sub 0xE runs the 5-byte handler of sub 3, and the added ground item
// subs read smart quantities after the position byte and 24-bit item id. -1: short body, -2:
// unknown sub id.
inline int itemLen(int sub, const std::uint8_t* b, std::uint32_t n) {
    int len = 0; bool transform = false;
    switch (sub) {
    case kLocVar1:   // exe+0x1136A0: -b0 type (bit 7 = transform), position b1, id b2..b5, flags b6
        if (n < 7) return -1;
        len = 7; transform = ((std::uint8_t)(0 - b[0]) >> 7) != 0; break;
    case kLocVar2:   // exe+0x113170: position b0, id b1..b4, b5+0x80 type (bit 7 = transform)
        if (n < 6) return -1;
        len = 6; transform = ((std::uint8_t)(b[5] + 0x80) >> 7) != 0; break;
    case kLocAnim:   // -b0 type (bit 7 = transform), then 6 more bytes
        if (n < 7) return -1;
        len = 7; transform = ((std::uint8_t)(0 - b[0]) >> 7) != 0; break;
    case kLocDel:    // position 0x80-b0, b1+0x80 type (bit 7 = transform)
        if (n < 2) return -1;
        len = 2; transform = ((std::uint8_t)(b[1] + 0x80) >> 7) != 0; break;
    case kSub0E: return n >= 5 ? 5 : -1;
    case kObjAddBig: case kObjAddOwnedBig: case kObjCountBig: {   // position b0, item id u24 BE, then the smart quantities (and the owner u16 BE)
        if (n < 4) return -1;
        len = 4;
        const int q = smartLen(b + 4, n - 4); if (q < 0) return -1;
        len += q;
        if (sub == kObjCountBig) { const int q2 = smartLen(b + len, n - (std::uint32_t)len); if (q2 < 0) return -1; len += q2; }
        if (sub == kObjAddOwnedBig) len += 2;
        return (std::uint32_t)len <= n ? len : -1;
    }
    default: { const int need = subLen(sub); if (need < 0) return -2; return (std::uint32_t)need <= n ? need : -1; }
    }
    if (transform) { const int t = locTransformLen(b + len, n - (std::uint32_t)len); if (t < 0) return -1; len += t; }
    if (sub == kLocVar1 && !(b[6] & 1)) {   // unless flags bit 0: counted lists for bits 1 (u32), 2 and 3 (u16)
        static const int kEntry[3] = {4, 2, 2};
        for (int i = 0; i < 3; ++i) {
            if (!(b[6] & (2u << i))) continue;
            if ((std::uint32_t)len >= n) return -1;
            len += 1 + b[len] * kEntry[i];
            if ((std::uint32_t)len > n) return -1;
        }
    }
    return len;
}

// Decode one zone item body (standalone opcode or 0x31 sub-packet). Emits `"kind":...,fields` without
// braces. Returns false when the body is unknown or short.
// A zone update's head in the reference build's form: [0x80 - plane][-x offset][y offset] in
// eighths of the map base. The running build's head is read from the update's handler (PacketReads
// kHeads); false when it was not, and the update is left raw.
inline bool zoneHead(const std::uint8_t* b, std::uint32_t n, std::uint8_t out[3]) {
    if (n < 3) return false;
    const int prog = rtx::pktid::kHead + 0x31;
    switch (rtx::preads::StateOf(prog)) {
    case rtx::preads::kPaired: return rtx::preads::Translate(prog, b, 3, out, 3);
    case rtx::preads::kOff: return false;
    default: std::memcpy(out, b, 3); return true;   // the reference build's own form
    }
}

// One item of a zone update at b[p]: [live sub id][body]. sub is the reference build's id and body
// the item in its wire form (translated into tb when the build re-encoded it; what follows the
// fixed part, a loc change's transform, is copied as it is), len the bytes it takes after the id.
// False ends the walk: a sub the reference build has none for (liveSub says which), a layout not
// read (its length is not known either), or a short body.
struct ZoneItem { int sub = -1, liveSub = -1; const std::uint8_t* body = nullptr; std::uint32_t len = 0; };
inline bool zoneItem(const std::uint8_t* b, std::uint32_t n, std::uint32_t p, ZoneItem& it, std::uint8_t* tb, std::uint32_t tbCap) {
    if (p >= n) return false;
    it.liveSub = b[p];
    it.sub = rtx::pktid::ZoneRefOf(it.liveSub);
    if (it.sub < 0) return false;
    const std::uint8_t* q = b + p + 1; std::uint32_t avail = n - p - 1;
    const int twin = rtx::pktid::ZoneTwinRef(it.sub);
    int prog = twin >= 0 ? twin : rtx::pktid::kZoneOwn + it.sub;
    if (twin >= 0 && rtx::preads::StateOf(rtx::pktid::kHead + twin) != rtx::preads::kUnknown) prog = rtx::pktid::kHead + twin;   // a variable-length twin: its fixed head
    const rtx::preads::State st = rtx::preads::StateOf(prog);
    if (st == rtx::preads::kOff) return false;
    if (st == rtx::preads::kPaired) {
        const rtx::preads::Layout* L = rtx::preads::Of(prog);
        const std::uint32_t fixed = L && !L->forms.empty() ? (std::uint32_t)L->forms[0].prog.len : 0;
        if (!fixed || fixed > avail || fixed > tbCap) return false;
        const std::uint32_t copy = avail < tbCap ? avail : tbCap;
        std::memcpy(tb, q, copy);
        if (!rtx::preads::Translate(prog, q, fixed, tb, tbCap)) return false;
        q = tb; avail = copy;
    }
    const int len = itemLen(it.sub, q, avail);
    if (len < 0) return false;
    it.body = q; it.len = (std::uint32_t)len;
    return true;
}

inline bool subJson(std::string& o, int sub, const std::uint8_t* b, std::uint32_t n) {
    char t[200];
    const int need = itemLen(sub, b, n);
    if (need < 0) return false;
    switch (sub) {
    case kObjAdd: {          // exe+0x140C60: item id 24-bit (b0 low), position 0x80-b3, quantity u16 BE
        const int id = (b[2] << 16) | (b[1] << 8) | b[0];
        o += "\"kind\":\"obj_add\","; tileJson(o, (std::uint8_t)(0x80 - b[3]));
        std::snprintf(t, sizeof(t), ",\"item\":%d,\"qty\":%u", id, u16be(b + 4)); o += t; return true;
    }
    case kObjAddOwned: {     // exe+0x140A10: id 24-bit (b1 hi, b0 mid, b2 low), owner player index u16 LE, qty u16 BE, position b7
        const int id = (b[1] << 16) | (b[0] << 8) | b[2];
        o += "\"kind\":\"obj_add\","; tileJson(o, b[7]);
        std::snprintf(t, sizeof(t), ",\"item\":%d,\"qty\":%u,\"owner\":%u", id, u16be(b + 5), (unsigned)(b[3] | (b[4] << 8))); o += t; return true;
    }
    case kObjDel: {          // exe+0x140B90: position 0x80-b0, id 24-bit (b3 hi, b2 mid, b1 low)
        const int id = (b[3] << 16) | (b[2] << 8) | b[1];
        o += "\"kind\":\"obj_del\","; tileJson(o, (std::uint8_t)(0x80 - b[0]));
        std::snprintf(t, sizeof(t), ",\"item\":%d", id); o += t; return true;
    }
    case kObjCount: {        // exe+0x1409D0: position b0, id 24-bit BE, old qty u16 BE, new qty u16 BE (matched against the tile's stack)
        const int id = (b[1] << 16) | (b[2] << 8) | b[3];
        o += "\"kind\":\"obj_count\","; tileJson(o, b[0]);
        std::snprintf(t, sizeof(t), ",\"item\":%d,\"qty\":%u,\"from\":%u", id, u16be(b + 6), u16be(b + 4)); o += t; return true;
    }
    case kObjAddBig: {       // 951-1 exe+0x420050 (OpenGL +0x420330): position b0 (bit 7 a flag the add takes), item id u24 BE, quantity smart; the same add routine as obj_add
        o += "\"kind\":\"obj_add\","; tileJson(o, b[0]);
        std::snprintf(t, sizeof(t), ",\"item\":%u,\"qty\":%u,\"flag\":%u", u24be(b + 1), smart(b + 4), b[0] >> 7); o += t; return true;
    }
    case kObjAddOwnedBig: {  // 951-1 exe+0x41FD60 (OpenGL +0x420040): position b0, item id u24 BE, quantity smart, owner player index u16 BE (skipped when it is the local index); the same routine as obj_add with owner
        const int q = smartLen(b + 4, n - 4);
        o += "\"kind\":\"obj_add\","; tileJson(o, b[0]);
        std::snprintf(t, sizeof(t), ",\"item\":%u,\"qty\":%u,\"owner\":%u", u24be(b + 1), smart(b + 4), u16be(b + 4 + q)); o += t; return true;
    }
    case kObjCountBig: {     // 951-1 exe+0x41FB70 (OpenGL +0x41FE50): position b0 (bit 7 a flag), item id u24 BE, old quantity smart, new quantity smart; the same routine as obj_count
        const int q = smartLen(b + 4, n - 4);
        o += "\"kind\":\"obj_count\","; tileJson(o, b[0]);
        std::snprintf(t, sizeof(t), ",\"item\":%u,\"qty\":%u,\"from\":%u,\"flag\":%u", u24be(b + 1), smart(b + 4 + q), smart(b + 4), b[0] >> 7); o += t; return true;
    }
    case kSpotAnim:
    case kSpotAnim2: {       // exe+0x114E00 / exe+0x116250: position b0, graphic u16 BE (0xFFFF removes), height i16 BE, delay u16 BE (bit 15 flag), rotation b7; 14-byte form adds a 24-bit offset pair
        const int gfx = u16be(b + 1) == 0xFFFF ? -1 : u16be(b + 1);
        o += "\"kind\":\"spotanim\","; tileJson(o, b[0]);
        std::snprintf(t, sizeof(t), ",\"gfx\":%d,\"height\":%d,\"delay\":%u,\"flag\":%u,\"rot\":%u", gfx, (std::int16_t)u16be(b + 3), u16be(b + 5) & 0x7FFF, u16be(b + 5) >> 15, b[7] & 7); o += t;
        if (sub == kSpotAnim2) {
            const std::uint32_t v = ((std::uint32_t)b[11] << 16) | ((std::uint32_t)b[12] << 8) | b[13];
            std::snprintf(t, sizeof(t), ",\"ox\":%d,\"oy\":%d,\"oflag\":%u", (int)(v & 0x7FF) - 0x3FF, (int)((v >> 11) & 0x7FF) - 0x3FF, (v & 0xFFC00000u) == 0x400000u ? 1u : 0u); o += t;
        }
        return true;
    }
    case kProjectile: {      // exe+0x140E00 -> exe+0x127940: flags b1, two 24-bit values (b4 b5 b6 and b8 b7 b9), graphic u16 BE at 10 (0xFFFF = none), heights b12 (x4, or x1 when flag bit 1) and b13 (x16), two u16 BE at 14 and 16; bytes 0, 2, 3, 18-20 consumed unread
        const unsigned flags = b[1];
        const std::uint32_t a = ((std::uint32_t)b[4] << 16) | ((std::uint32_t)b[5] << 8) | b[6];
        const std::uint32_t c = ((std::uint32_t)b[8] << 16) | ((std::uint32_t)b[7] << 8) | b[9];
        const int gfx = u16be(b + 10) == 0xFFFF ? -1 : u16be(b + 10);
        const unsigned h0 = (flags & 2) ? (unsigned)b[12] * 4u : (unsigned)b[12] * 16u;
        std::snprintf(t, sizeof(t), "\"kind\":\"projectile\",\"gfx\":%d,\"flags\":%u,\"a\":%u,\"b\":%u,\"h0\":%u,\"h1\":%u,\"t0\":%u,\"t1\":%u,\"raw\":\"%02x%02x%02x%02x%02x%02x\"",
                      gfx, flags, a, c, h0, (unsigned)b[13] * 16u, u16be(b + 14), u16be(b + 16), b[0], b[2], b[3], b[18], b[19], b[20]);
        o += t;
        if (g_zone.set) { std::snprintf(t, sizeof(t), ",\"zx\":%d,\"zy\":%d,\"zplane\":%d", g_zone.x, g_zone.y, g_zone.plane); o += t; }
        return true;
    }
    case kAreaSound:
    case kAreaSound2: {      // exe+0x140990 / exe+0x140950: position b0, sound id u32 BE, b5 (loops & 7, radius >> 4), b6 (raw), b7 (raw), u16 BE at 8; the 11-byte form adds b10 (mode)
        o += "\"kind\":\"area_sound\","; tileJson(o, b[0]);
        std::snprintf(t, sizeof(t), ",\"id\":%u,\"loops\":%u,\"radius\":%u,\"a\":%u,\"b\":%u,\"c\":%u", u32be(b + 1), b[5] & 7, b[5] >> 4, b[6], b[7], u16be(b + 8)); o += t;
        if (sub == kAreaSound2) { std::snprintf(t, sizeof(t), ",\"mode\":%u", b[10]); o += t; }
        return true;
    }
    case kLocVar1: {         // exe+0x1136A0: loc add with recolour lists. -b0: type bits 2-6, rotation bits 0-1, bit 7 = transform; position b1; id = b4 b5 b2 b3; flags b6 (bit 0: no lists)
        const std::uint8_t k = (std::uint8_t)(0 - b[0]);
        const std::uint32_t id = ((std::uint32_t)b[4] << 24) | ((std::uint32_t)b[5] << 16) | ((std::uint32_t)b[2] << 8) | b[3];
        o += "\"kind\":\"loc_add\",\"form\":7,"; tileJson(o, b[1]);
        std::snprintf(t, sizeof(t), ",\"loc\":%u,\"type\":%u,\"rot\":%u,\"extra\":%u,\"flags\":%u", id, (k >> 2) & 0x1F, k & 3, k >> 7, b[6]); o += t; return true;
    }
    case kLocVar2: {         // exe+0x113170: position b0; id = b2 b1 b4 b3; b5+0x80: type bits 2-6, rotation bits 0-1, bit 7 = transform
        const std::uint8_t k = (std::uint8_t)(b[5] + 0x80);
        const std::uint32_t id = ((std::uint32_t)b[2] << 24) | ((std::uint32_t)b[1] << 16) | ((std::uint32_t)b[4] << 8) | b[3];
        o += "\"kind\":\"loc_add\",\"form\":8,"; tileJson(o, b[0]);
        std::snprintf(t, sizeof(t), ",\"loc\":%u,\"type\":%u,\"rot\":%u,\"extra\":%u", id, (k >> 2) & 0x1F, k & 3, k >> 7); o += t; return true;
    }
    case kLocAnim: {         // the map object already in the slot plays an animation. -b0: shape bits 2-6, rotation bits 0-1, bit 7 = transform follows (itemLen counts it); animation = b3 b4 b1 b2; delay -b5; position -b6
        const std::uint8_t k = (std::uint8_t)(0 - b[0]);
        const std::uint32_t id = ((std::uint32_t)b[3] << 24) | ((std::uint32_t)b[4] << 16) | ((std::uint32_t)b[1] << 8) | b[2];
        o += "\"kind\":\"loc_anim\","; tileJson(o, (std::uint8_t)(0 - b[6]));
        std::snprintf(t, sizeof(t), ",\"anim\":%d,\"type\":%u,\"rot\":%u,\"extra\":%u,\"delay\":%u", (int)id, (k >> 2) & 0x1F, k & 3, k >> 7, (unsigned)(std::uint8_t)(0 - b[5])); o += t; return true;
    }
    case kSub03:
    case kSub0E: {           // map object type u32 BE and a slot of its lists; the object's models take every value of that list
        if (n < 5) return false;
        std::snprintf(t, sizeof(t), "\"kind\":\"zone_sub\",\"sub\":%d,\"loc\":%u,\"slot\":%u", sub, u32be(b), (unsigned)b[4]); o += t; return true;
    }
    case kProjectile29: {    // real handler 0x140115E70 (instruction listing): position b0, flags b1, i8 b2, i8 b3, 24-bit offset pairs at 4 and 7 (11-bit x/y, flag), graphic u16 BE at 10, start height i16 BE at 12 (x4), end height i16 BE at 14 (x4), start u16 at 16, end u16 at 18, b20, u16 at 21 (x4), 24-bit at 23 and 26 (passed shifted left 8; meaning not pinned)
        const auto off = [](const std::uint8_t* q) { const std::uint32_t v = ((std::uint32_t)q[0] << 16) | ((std::uint32_t)q[1] << 8) | q[2]; return std::make_pair((int)(v & 0x7FF) - 0x3FF, (int)((v >> 11) & 0x7FF) - 0x3FF); };
        const auto oa = off(b + 4), ob = off(b + 7);
        const int gfx = u16be(b + 10) == 0xFFFF ? -1 : u16be(b + 10);
        const std::uint32_t e1 = ((std::uint32_t)b[23] << 16) | ((std::uint32_t)b[24] << 8) | b[25], e2 = ((std::uint32_t)b[26] << 16) | ((std::uint32_t)b[27] << 8) | b[28];
        o += "\"kind\":\"projectile\",\"form\":29,"; tileJson(o, b[0]);
        std::snprintf(t, sizeof(t), ",\"gfx\":%d,\"flags\":%u,\"c2\":%d,\"c3\":%d,\"ax\":%d,\"ay\":%d,\"bx\":%d,\"by\":%d,\"h0\":%d,\"h1\":%d,\"t0\":%u,\"t1\":%u,\"r20\":%u,\"r21\":%u,\"e1\":%u,\"e2\":%u",
                      gfx, b[1], (int)(std::int8_t)b[2], (int)(std::int8_t)b[3], oa.first, oa.second, ob.first, ob.second, (int)(std::int16_t)u16be(b + 12) * 4, (int)(std::int16_t)u16be(b + 14) * 4, u16be(b + 16), u16be(b + 18), b[20], u16be(b + 21), e1, e2);
        o += t; return true;
    }
    case kProjectile20:
    case kProjectile28: {    // exe+0x1147E0 / exe+0x115AD0 (thunks 0x140140E40 / 0x140140740): graphic u16 BE at 6; the rest is kept raw until seen live
        const int gfx = u16be(b + 6) == 0xFFFF ? -1 : u16be(b + 6);
        std::snprintf(t, sizeof(t), "\"kind\":\"projectile\",\"form\":%d,\"gfx\":%d,\"hex\":\"", need, gfx); o += t;
        for (int i = 0; i < need; ++i) { std::snprintf(t, sizeof(t), "%02x", b[i]); o += t; }
        o += "\"";
        if (g_zone.set) { std::snprintf(t, sizeof(t), ",\"zx\":%d,\"zy\":%d,\"zplane\":%d", g_zone.x, g_zone.y, g_zone.plane); o += t; }
        return true;
    }
    case kLocDel: {          // exe+0x140EC0: position 0x80-b0, then b1+0x80: type bits 2-6, rotation bits 0-1
        const std::uint8_t k = (std::uint8_t)(b[1] + 0x80);
        o += "\"kind\":\"loc_del\","; tileJson(o, (std::uint8_t)(0x80 - b[0]));
        std::snprintf(t, sizeof(t), ",\"type\":%u,\"rot\":%u", (k >> 2) & 0x1F, k & 3); o += t; return true;
    }
    default: return false;
    }
}

// Top-level opcodes that carry a zone item body: opcode -> sub id (0 = none).
inline int subForOpcode(int op) {   // -1 = not a zone item opcode
    // Subs 1 and 9 have no top-level opcode; 0xB5 (5 bytes) and 0x90 (var-byte) carry subs 3 and 14, whose bodies are not decoded.
    switch (op) { case 0x33: return kObjAdd; case 0x6D: return kObjDel; case 0x46: return kObjCount; case 0x0E: return kSpotAnim;
                  case 0xBC: return kSpotAnim2; case 0x9A: return kProjectile; case 0xA4: return kAreaSound; case 0x1A: return kLocDel;
                  case 0x4B: return kLocAnim; case 0x72: return kProjectile20; case 0xA9: return kProjectile28; case 0xC4: return kProjectile29;
                  case 0xB5: return kSub03; case 0x90: return kSub0E;
                  case 0xE0: return kObjAddBig; case 0xE1: return kObjCountBig;   // added in 951 (PacketIds.h kTopAdded)
                  default: return -1; }
}

// Standalone packets with their own layouts.
inline bool topJson(std::string& o, int op, const std::uint8_t* b, std::uint32_t n) {
    char t[220];
    switch (op) {
    case 0x60: {   // exe+0x141120: zone base. y = mapBase + b0*8, x = mapBase - b1*8, plane = b2 + 0x80
        if (n < 3) return false;
        g_zone.y = g_mapBaseY + (int)(std::int8_t)b[0] * 8; g_zone.x = g_mapBaseX - (int)(std::int8_t)b[1] * 8; g_zone.plane = (b[2] + 0x80) & 0xFF; g_zone.set = true;
        std::snprintf(t, sizeof(t), "\"kind\":\"zone_base\",\"x\":%d,\"y\":%d,\"plane\":%d", g_zone.x, g_zone.y, g_zone.plane); o += t; return true;
    }
    case 0x02: {   // exe+0x1410E0: zone clear (drops the zone's ground items). plane = b0 + 0x80, x = mapBase + b1*8, y = mapBase + b2*8
        if (n < 3) return false;
        g_zone.plane = (b[0] + 0x80) & 0xFF; g_zone.x = g_mapBaseX + (int)(std::int8_t)b[1] * 8; g_zone.y = g_mapBaseY + (int)(std::int8_t)b[2] * 8; g_zone.set = true;
        std::snprintf(t, sizeof(t), "\"kind\":\"zone_clear\",\"x\":%d,\"y\":%d,\"plane\":%d", g_zone.x, g_zone.y, g_zone.plane); o += t; return true;
    }
    case 0x31: {   // zone update: plane, x and y offsets from the map base, then [sub id][body]... (zoneHead, zoneItem)
        std::uint8_t h[3];
        if (!zoneHead(b, n, h)) return false;
        g_zone.plane = (0x80 - h[0]) & 0xFF; g_zone.x = g_mapBaseX - (int)(std::int8_t)h[1] * 8; g_zone.y = g_mapBaseY + (int)(std::int8_t)h[2] * 8; g_zone.set = true;
        std::snprintf(t, sizeof(t), "\"kind\":\"zone_update\",\"x\":%d,\"y\":%d,\"plane\":%d,\"items\":[", g_zone.x, g_zone.y, g_zone.plane); o += t;
        std::uint32_t p = 3; bool first = true, partial = false;
        while (p < n) {
            ZoneItem it; std::uint8_t tb[96];
            if (!zoneItem(b, n, p, it, tb, sizeof(tb))) {
                partial = true;
                if (it.sub < 0 && it.liveSub >= 0) {   // tagged with its live id, the bytes after it as they came
                    std::snprintf(t, sizeof(t), "%s{\"kind\":\"zone_sub\",\"sub\":-1,\"liveSub\":%d,\"hex\":\"", first ? "" : ",", it.liveSub); o += t;
                    for (std::uint32_t i = p + 1; i < n && i < p + 65; ++i) { std::snprintf(t, sizeof(t), "%02x", b[i]); o += t; }
                    o += "\"}"; first = false;
                }
                break;
            }
            o += first ? "{" : ",{"; first = false;
            if (!subJson(o, it.sub, it.body, it.len)) { std::snprintf(t, sizeof(t), "\"kind\":\"zone_sub\",\"sub\":%d,\"hex\":\"", it.sub); o += t; for (std::uint32_t i = 0; i < it.len; ++i) { std::snprintf(t, sizeof(t), "%02x", it.body[i]); o += t; } o += "\""; }
            o += "}"; p += 1 + it.len;
        }
        o += "],\"partial\":"; o += partial ? "true" : "false"; return true;
    }
    case 0x75: {   // exe+0x10B2C0: graphic on an entity or tile. height i16 (b0-0x80 low, b1 high), delay u16 (b3 high, b2 low; bit 15 flag), -b4: rotation & 7, bit 7 flag, ref u32 BE at 5, graphic (b9-0x80 low, b10 high; 0xFFFF removes), slot b11-0x80
        if (n < 12) return false;
        const int height = (std::int16_t)(((b[0] - 0x80) & 0xFF) | (b[1] << 8));
        const unsigned d = (unsigned)((b[3] << 8) | b[2]);
        const std::uint8_t r = (std::uint8_t)(0 - b[4]);
        const unsigned g = (unsigned)(((b[9] - 0x80) & 0xFF) | (b[10] << 8));
        o += "\"kind\":\"spotanim_actor\","; refJson(o, u32be(b + 5));
        std::snprintf(t, sizeof(t), ",\"gfx\":%d,\"height\":%d,\"delay\":%u,\"flag\":%u,\"rot\":%u,\"rflag\":%u,\"slot\":%d", g == 0xFFFF ? -1 : (int)g, height, d & 0x7FFF, d >> 15, r & 7, r >> 7, (int)(std::uint8_t)(b[11] - 0x80)); o += t; return true;
    }
    case 0xC5: {   // exe+0x10AE50: graphic on an entity or tile with offsets. ref = b2 b3 b0 b1; b4: rotation & 7, bit 7 flag; offsets 24-bit (b6 b5 b7); slot b8+0x80; height (b10-0x80 low, b9 high); graphic (b11-0x80 low, b12 high); delay (b13-0x80 low, b14 high; bit 15 flag)
        if (n < 15) return false;
        const std::uint32_t ref = ((std::uint32_t)b[2] << 24) | ((std::uint32_t)b[3] << 16) | ((std::uint32_t)b[0] << 8) | b[1];
        const std::uint32_t v = ((std::uint32_t)b[6] << 16) | ((std::uint32_t)b[5] << 8) | b[7];
        const int height = (std::int16_t)(((b[10] - 0x80) & 0xFF) | (b[9] << 8));
        const unsigned g = (unsigned)(((b[11] - 0x80) & 0xFF) | (b[12] << 8));
        const unsigned d = (unsigned)(((b[13] - 0x80) & 0xFF) | (b[14] << 8));
        o += "\"kind\":\"spotanim_actor\","; refJson(o, ref);
        std::snprintf(t, sizeof(t), ",\"gfx\":%d,\"height\":%d,\"delay\":%u,\"flag\":%u,\"rot\":%u,\"rflag\":%u,\"slot\":%d,\"ox\":%d,\"oy\":%d,\"oflag\":%u",
                      g == 0xFFFF ? -1 : (int)g, height, d & 0x7FFF, d >> 15, b[4] & 7, b[4] >> 7, (int)(std::uint8_t)(b[8] + 0x80), (int)(v & 0x7FF) - 0x3FF, (int)((v >> 11) & 0x7FF) - 0x3FF, (v & 0xFFC00000u) == 0x400000u ? 1u : 0u); o += t; return true;
    }
    case 0x2C: {   // exe+0x10AC80: sound. id u32 BE, b4 raw, u16 BE at 5 (stored at +0xB4 when nonzero: a countdown), b7 raw
        if (n < 8) return false;
        std::snprintf(t, sizeof(t), "\"kind\":\"sound\",\"id\":%u,\"a\":%u,\"b\":%u,\"c\":%u", u32be(b), b[4], u16be(b + 5), b[7]); o += t; return true;
    }
    case 0x5F: {   // sound at a world tile. id u32 LE, b4 raw, packed tile = b7 b8 b5 b6, volume = -128 - (int8)b9, b10 raw
        if (n < 11) return false;
        const std::uint32_t id = ((std::uint32_t)b[3] << 24) | ((std::uint32_t)b[2] << 16) | ((std::uint32_t)b[1] << 8) | b[0];
        const std::uint32_t pk = ((std::uint32_t)b[7] << 24) | ((std::uint32_t)b[8] << 16) | ((std::uint32_t)b[5] << 8) | b[6];
        o += "\"kind\":\"area_sound\","; packedJson(o, pk);
        std::snprintf(t, sizeof(t), ",\"id\":%u,\"a\":%u,\"volume\":%d,\"b\":%u", id, b[4], (int)(-128 - (int)(std::int8_t)b[9]), b[10]); o += t; return true;
    }
    default: return false;
    }
}

}  // namespace rtx::evzone
