#include "CacheReader.h"
#include "Probe.h"
#include "GameFormat.h"

#include "Achievements.h"
#include "Constants.h"
#include "IdSplit.h"
#include "CachePath.h"   // Jagex / Steam / moved-cache resolution
#include "ItemType.h"
#include "JagexContainer.h"   // Decompress (NXT "ZL" wrapper) for the raw audio archives
#include "LocationType.h"
#include "MapLocations.h"
#include "MapTiles.h"
#include "NpcType.h"
#include "Sprite.h"
#include "Utils.h"
#include "Store.h"
#include "../shared/Log.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <array>
#include <fstream>
#include <mutex>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <Windows.h>
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")

namespace rtx::cache {

static const std::vector<LocPlacement>& RegionLocationsLocked(int region_x, int region_y);   // memoised placements (g_mu held)

namespace {

// Per-region memo entry (key = rx<<8 | ry). `used` is the call that last handed it out (the LRU
// clock); `retry` marks a result built from a read that came back empty although the reference
// table lists the file, which is dropped and read again a few seconds later.
template <class T> struct RegionMemo { T value; std::uint64_t used = 0; bool retry = false; };

std::mutex                            g_mu;
// Shared so that a reader working outside g_mu (the skill-guide sweep, audio) keeps the Store and
// its indexes alive through a cache reset, which only drops g_mu's reference.
std::shared_ptr<Store>                g_store;
std::unordered_map<int, ItemInfo>     g_item_cache;
std::unordered_map<int, std::string>  g_sprite_cache;   // id -> data URL
std::unordered_map<long long, std::string> g_sprite_scaled_cache;   // (id<<16|px) -> data URL
std::unordered_map<int, NpcMeta>      g_npc_cache;
std::unordered_map<int, LocMeta>      g_loc_cache;
std::unordered_map<int, RegionMemo<std::vector<LocPlacement>>> g_region_cache;  // key = rx<<8 | ry
std::unordered_map<int, std::string>  g_perk_names;     // DBRows perk id -> name
std::unordered_map<int, std::string>  g_perk_descs;     // DBRows perk id -> effect description (col 4)
std::unordered_map<int, int>          g_perk_ranks;     // DBRows perk id -> rank count (rows of col 7)
bool                                  g_perks_loaded   = false;
std::unordered_map<int, std::string>  g_buff_names;     // buff-bar sprite/item id -> name
std::unordered_map<int, std::string>  g_debuff_names;   // debuff-bar sprite/item id -> name
std::unordered_map<int, int>          g_buff_kind;      // buff id -> kind bits (timer/count/pct/custom)
std::unordered_map<int, bool>         g_buff_icon_item; // buff-bar icon id -> true if it's an item id (else a sprite id)
bool                                  g_buffs_loaded   = false;
bool                                  g_init_attempted = false;

struct LocClip { bool no_clip = false; int dim_x = 1, dim_y = 1; bool retry = false; };   // retry: see LocClipLocked
std::unordered_map<int, LocClip>      g_locclip_cache;
std::unordered_map<int, RegionMemo<std::vector<std::uint8_t>>> g_blocked_cache;  // key = rx<<8 | ry
std::unordered_map<int, RegionMemo<MapTileData>> g_tiles_cache;      // key = rx<<8 | ry; no arrays = no tile file

// mapscene id -> sprite via the MAPSCENES config (index 2, archive 34, opcode 1 = sprite_id). Memoized.
struct MapsceneIcon { int w = 0, h = 0; bool tried = false; std::vector<std::uint8_t> rgba; };
std::unordered_map<int, int>          g_mapscene_sprite;   // mapscene id -> sprite id
std::unordered_map<int, MapsceneIcon> g_mapscene_px;       // mapscene id -> decoded RGBA icon
std::unordered_map<int, int>          g_loc_mapscene;      // loc id -> mapscene id (-1 = none)
bool                                  g_mapscenes_loaded = false;

// World-map labels: loc opcode 107 mapFunction -> MAPLABELS config (index 2, archive 36, opcode 1 = sprite).
// Many elements carry no sprite of their own and draw an op-0x1a switch child (0 = 23x23 HD, 1 = 15x15 legacy).
struct MaplabelSwitch { int varbit = -1, varp = -1; std::vector<int> kids; };
struct MaplabelDef {
    int sprite = -1; int category = -1; std::string text;
    int bg_sprite = -1;                        // op 0x19: backing plate behind the icon
    MaplabelSwitch sw;                         // op 0x1a, or 0xFC with a 3 byte varbit
    std::unordered_map<int, int>         pi;   // op 0xF9 int params (4147 db row, 4148 coord, ...)
    std::unordered_map<int, std::string> ps;   // op 0xF9 string params (4149 = tooltip body)
};
std::unordered_map<int, MaplabelDef>  g_maplabel_def;       // maplabel id -> {sprite, category, text}
std::unordered_map<int, MapsceneIcon> g_maplabel_px;        // maplabel id -> decoded RGBA icon
std::unordered_map<int, int>          g_loc_mapfunc;        // loc id -> mapFunction (maplabel) id (-1 = none)
std::unordered_map<int, std::string>  g_loc_name;
bool                                  g_maplabels_loaded = false;

// Every index the cache view opens, with its default file count per archive (0 = from the ref table).
// CheckCacheUpdate walks the same list to open one that was not there yet.
struct CacheIndexSpec { int id; int files_per_archive; };
constexpr CacheIndexSpec kCacheIndexes[] = {
    { kIndexItems,        kDefaultFilesPerArchive_Items },
    { kIndexNpcs,         kDefaultFilesPerArchive_Npcs },
    { kIndexLocations,    kDefaultFilesPerArchive_Locations },
    { kIndexMaps,         0 },   // region archives; file count from ref table
    { kIndexSprites,      0 },   // one file per archive
    { kIndexConfigs,      0 },   // DBRows (archive 41) for augment perk names
    { kIndexStructs,      0 },   // structs (buff/debuff names)
    { kIndexWorldMap,     0 },   // world-map area defs + the game's own composited map images
    { kIndexEnums,        0 },   // enums (id->name rosters: slayer creatures, reaper bosses)
    { kIndexAchievements, 0 },   // achievement defs (varbit-driven completion)
    { kIndexInterfaces,   0 },   // static interface-component defs
    { kIndexClientScript, 0 },   // CS2 scripts (script 6506 = ability cooldown varc pairs)
    { kIndexSoundEffects, 0 },   // JAGA-wrapped Ogg Vorbis, archive id = sound id
    { kIndexMusic,        0 },   // ditto, music streams
};

void EnsureInit() {
    if (g_init_attempted) return;
    g_init_attempted = true;
    // Every public call lands here, many from script callbacks: a path the file system rejects
    // leaves that index (or the whole cache) closed instead of throwing out of the caller.
    try {
        g_store = std::make_shared<Store>(ResolveCacheRoot());
    } catch (...) {
        return;
    }
    for (const auto& ix : kCacheIndexes) {
        try { g_store->Add(ix.id, ix.files_per_archive); } catch (...) {}
    }
}

// Audio (js5-14 effects, js5-40 music): JAGA header, big-endian: +0 'JAGA', +4 u32 0, +8 u32 total samples,
// +12 u32 rate, +16 u32 channels, +20 u32 chunk count N, +24 N x (u32 length, u32 offset), then the Ogg stream(s).
namespace {

struct JagaInfo {
    bool ok = false;
    std::uint32_t samples = 0, rate = 0, channels = 0, chunks = 0;
    std::size_t   ogg_off = 0;               // where the Ogg data starts
    std::vector<std::uint32_t> lens;         // per-chunk byte length, in order
};

std::uint32_t be32(const std::uint8_t* p) {
    return ((std::uint32_t)p[0] << 24) | ((std::uint32_t)p[1] << 16) |
           ((std::uint32_t)p[2] << 8) | p[3];
}

JagaInfo ParseJaga(const std::vector<std::uint8_t>& raw) {
    JagaInfo j;
    if (raw.size() < 24 || raw[0] != 'J' || raw[1] != 'A' || raw[2] != 'G' || raw[3] != 'A')
        return j;
    j.samples  = be32(&raw[8]);
    j.rate     = be32(&raw[12]);
    j.channels = be32(&raw[16]);
    j.chunks   = be32(&raw[20]);
    if (j.chunks > 4096) return j;                       // implausible: treat as corrupt
    j.ogg_off = 24 + (std::size_t)j.chunks * 8;
    if (j.ogg_off + 4 > raw.size()) return j;
    j.lens.reserve(j.chunks);
    for (std::uint32_t c = 0; c < j.chunks; ++c)
        j.lens.push_back(be32(&raw[24 + (std::size_t)c * 8]));   // (length, offset) pairs
    if (std::memcmp(&raw[j.ogg_off], "OggS", 4) != 0) return j;
    j.ok = true;
    return j;
}

}  // namespace


std::string base64(const std::vector<std::uint8_t>& bytes) {
    DWORD n = 0;
    if (!CryptBinaryToStringA(bytes.data(), (DWORD)bytes.size(),
        CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n)) return {};
    std::string out((std::size_t)n, '\0');
    if (!CryptBinaryToStringA(bytes.data(), (DWORD)bytes.size(),
        CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &n)) return {};
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

ItemInfo ResolveLocked(int item_id) {
    auto hit = g_item_cache.find(item_id);
    if (hit != g_item_cache.end()) return hit->second;

    ItemInfo info;
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (index) {
        auto bytes = index->ReadFile(item_id >> 8, item_id & 0xff);
        if (!bytes.empty()) {
            ItemDef def = DecodeItem(item_id, std::move(bytes));
            info.name      = def.name;
            info.ge_limit  = def.ge_limit;
            info.value     = def.value;
            info.augmented = def.augmented;
            info.desc      = def.desc;
            info.category  = def.category;
            info.wearpos   = def.wearpos;
            info.wearpos2  = def.wearpos2;
            info.members   = def.members;
            info.unnoted   = def.noted ? def.noted_unnoted : -1;
            info.varobjs   = def.varobjs;

            if (def.noted && def.noted_unnoted > 0) {
                auto pb = index->ReadFile(def.noted_unnoted >> 8,
                                          def.noted_unnoted & 0xff);
                if (!pb.empty()) {
                    ItemDef parent = DecodeItem(def.noted_unnoted, std::move(pb));
                    if (!parent.name.empty()) info.name = parent.name + " (noted)";
                    if (info.ge_limit < 0) info.ge_limit = parent.ge_limit;
                    if (info.value    < 0) info.value    = parent.value;
                }
            }
        }
    }
    g_item_cache[item_id] = info;
    return info;
}

void EnsureMapscenesLocked() {
    if (g_mapscenes_loaded) return;
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return;                 // cache not up yet -> retry on the next render
    g_mapscenes_loaded = true;
    constexpr int kMapscenesArchive = 34;
    const auto& entries = cfg->ref().entries();
    if ((int)entries.size() <= kMapscenesArchive) return;
    for (int fid : entries[kMapscenesArchive].valid_file_ids) {
        auto bytes = cfg->ReadFile(kMapscenesArchive, fid);
        if (bytes.empty()) continue;
        InputStream s(std::move(bytes));
        int sprite = -1;
        while (s.remaining() > 0) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            if (op == 1) sprite = (int)s.ReadBigSmart();   // sprite_id (variable unsigned int)
            else if (op == 2) s.Read24BitInt();            // colour
            else if (op >= 3 && op <= 5) { /* bool flag, no payload */ }
            else { probe::unknown(probe::kUnkMapscene, op); break; }   // unknown opcode -> stop (alignment lost)
        }
        if (sprite >= 0) g_mapscene_sprite[fid] = sprite;
    }
}

const MapsceneIcon& MapsceneIconLocked(int mapscene_id) {
    auto& ic = g_mapscene_px[mapscene_id];
    if (ic.tried) return ic;
    ic.tried = true;
    EnsureMapscenesLocked();
    auto it = g_mapscene_sprite.find(mapscene_id);
    if (it == g_mapscene_sprite.end()) return ic;
    auto* sidx = g_store ? g_store->Get(kIndexSprites) : nullptr;
    if (!sidx) return ic;
    int w = 0, h = 0;
    auto rgba = SpriteRawRgba(*sidx, it->second, w, h);
    if (!rgba.empty() && w > 0 && h > 0) { ic.w = w; ic.h = h; ic.rgba = std::move(rgba); }
    return ic;
}

int LocMapsceneLocked(int loc_id) {
    auto hit = g_loc_mapscene.find(loc_id);
    if (hit != g_loc_mapscene.end()) return hit->second;
    int ms = -1, mf = -1;
    std::string nm;
    auto* index = g_store ? g_store->Get(kIndexLocations) : nullptr;
    if (index) {
        auto bytes = index->ReadFile(loc_id >> 8, loc_id & 0xff);
        if (!bytes.empty()) {
            LocDef def = DecodeLoc(loc_id, std::move(bytes));
            ms = def.mapscene; mf = def.mapFunction; nm = def.name;
        }
    }
    g_loc_mapscene[loc_id] = ms;
    g_loc_mapfunc[loc_id] = mf;
    if (!nm.empty()) g_loc_name[loc_id] = nm;   // absent == no name; saves an entry per nameless loc
    return ms;
}
int LocMapFunctionLocked(int loc_id) {
    auto hit = g_loc_mapfunc.find(loc_id);
    if (hit != g_loc_mapfunc.end()) return hit->second;
    LocMapsceneLocked(loc_id);                               // populates both g_loc_mapscene + g_loc_mapfunc
    auto it = g_loc_mapfunc.find(loc_id);
    return it != g_loc_mapfunc.end() ? it->second : -1;
}
// One map element record. Returns 0 on a clean end, the opcode it could not read, or a kStop* code
// (InputStream.h); `last_op` receives the last opcode read.
int DecodeMaplabel(std::vector<std::uint8_t> bytes, MaplabelDef& def, int* last_op = nullptr) {
    InputStream s(std::move(bytes));
    int last = -1;
    const int st = WalkOps(s, last, [&](int op) {
        probe::note(op);
        switch (op) {
            case 0x01: def.sprite = s.ReadBigSmart(); break;             // icon sprite
            case 0x02: s.ReadBigSmart(); break;                          // sprite_hover
            case 0x03: def.text = s.ReadString(); break;                 // label text
            case 0x04: case 0x05: s.skip(3); break;                      // colour tuples
            case 0x06: case 0x07: case 0x08: case 0x1c: case 0x1e: s.skip(1); break;
            case 0x09: case 0x14: s.skip(12); break;                     // toggle struct (ushort+ushort+uint+uint)
            case 0xFA: case 0xFB: s.skip(13); break;                     // the same toggles with a 3 byte varbit
            case 0x0a: case 0x0b: case 0x11: s.ReadString(); break;      // rightclick / unktext
            case 0x0f: { int pc = s.ReadUnsignedByte(); s.skip(pc * 4); s.skip(4); s.skip(1); s.skip(4); s.skip(pc); break; }  // polygon
            case 0x13: def.category = s.ReadUnsignedShort(); break;      // category
            case 0x15: case 0x16: s.skip(4); break;
            case 0x19: def.bg_sprite = s.ReadBigSmart(); break;          // backing plate behind the icon
            case 0x1a: {                             // icon switch, see MaplabelDef
                def.sw.varbit = s.ReadUnsignedShort();
                def.sw.varp   = s.ReadUnsignedShort();
                int n = s.ReadUnsignedByte();        // children = n + 1
                def.sw.kids.reserve((std::size_t)n + 1);
                for (int i = 0; i <= n; ++i) def.sw.kids.push_back(s.ReadUnsignedShort());
                break;                               // n is 1 in every record today, which is
            }                                        // the only reason a flat skip(9) stayed aligned.
            case 0xFC: {                             // the same switch with a 3 byte varbit
                def.sw.varbit = s.Read24BitInt();
                def.sw.varp   = s.ReadUnsignedShort();
                int n = s.ReadUnsignedByte();
                def.sw.kids.reserve((std::size_t)n + 1);
                for (int i = 0; i <= n; ++i) def.sw.kids.push_back(s.ReadUnsignedShort());
                break;
            }
            case 0xF9: { int n = s.ReadUnsignedByte(); for (int i = 0; i < n; ++i) { bool str = s.ReadUnsignedByte() == 1; int k = s.Read24BitInt(); if (str) def.ps[k] = s.ReadString(); else def.pi[k] = s.ReadInt(); } break; }
            default: return false;                                       // unknown -> stop (alignment lost)
        }
        return true;
    });
    if (last_op) *last_op = last;
    return st;
}

void EnsureMaplabelsLocked() {
    if (g_maplabels_loaded) return;
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return;                       // cache not up yet -> retry next render
    g_maplabels_loaded = true;
    constexpr int kMaplabelsArchive = 36;
    const auto& entries = cfg->ref().entries();
    if ((int)entries.size() <= kMaplabelsArchive) return;
    for (int fid : entries[kMaplabelsArchive].valid_file_ids) {
        auto bytes = cfg->ReadFile(kMaplabelsArchive, fid);
        if (bytes.empty()) continue;
        MaplabelDef def;
        DecodeMaplabel(std::move(bytes), def);
        if (def.sprite >= 0 || !def.text.empty() || !def.sw.kids.empty()
            || def.category >= 0 || !def.pi.empty() || !def.ps.empty())
            g_maplabel_def[fid] = std::move(def);
    }
}
void MaplabelSpritesLocked(int id, std::vector<int>& out) {
    out.clear();
    EnsureMaplabelsLocked();
    auto it = g_maplabel_def.find(id);
    if (it == g_maplabel_def.end()) return;
    auto add = [&out](int s) {
        if (s < 0) return;
        for (int v : out) if (v == s) return;
        out.push_back(s);
    };
    add(it->second.sprite);
    for (int kid : it->second.sw.kids) {
        auto ch = g_maplabel_def.find(kid);
        if (ch != g_maplabel_def.end()) add(ch->second.sprite);
    }
}
int MaplabelSpriteLocked(int id, bool /*prefer_hd*/) {
    std::vector<int> s;
    MaplabelSpritesLocked(id, s);
    return s.empty() ? -1 : s.front();
}
const MapsceneIcon& MaplabelIconLocked(int maplabel_id) {
    auto& ic = g_maplabel_px[maplabel_id];
    if (ic.tried) return ic;
    ic.tried = true;
    EnsureMaplabelsLocked();
    auto it = g_maplabel_def.find(maplabel_id);
    if (it == g_maplabel_def.end() || it->second.sprite < 0) return ic;
    auto* sidx = g_store ? g_store->Get(kIndexSprites) : nullptr;
    if (!sidx) return ic;
    int w = 0, h = 0;
    auto rgba = SpriteRawRgba(*sidx, it->second.sprite, w, h);
    if (!rgba.empty() && w > 0 && h > 0) { ic.w = w; ic.h = h; ic.rgba = std::move(rgba); }
    return ic;
}

// ReadFile answers empty both for a file that does not exist and for a jcache it could not read
// just then (the game client holds it while it writes a download). A file the reference table
// lists that still reads empty is the second kind, or a damaged archive: not an answer to keep.
bool FileListed(SqliteIndexFile* idx, int archive, int file) {
    if (!idx || !idx->ready() || archive < 0) return false;
    const auto& entries = idx->ref().entries();
    if ((std::size_t)archive >= entries.size()) return false;
    const auto& ids = entries[archive].valid_file_ids;
    return std::find(ids.begin(), ids.end(), file) != ids.end();
}

// The region memos are capped, since a zoomed-out world map walks thousands of regions, and are
// trimmed only by RegionMemoBeginLocked at the start of a public call, so every reference the
// Locked helpers hand out stays valid until that call returns. One call may run past the cap.
constexpr std::size_t kRegionMemoCap  = 512;
constexpr auto        kReadRetryDelay = std::chrono::seconds(5);   // also the panel-mount rebuild delay
std::uint64_t                         g_region_call = 0;
bool                                  g_region_retry_seen    = false;   // this call handed out an entry marked retry
bool                                  g_region_retry_pending = false;   // some entry is marked retry
std::chrono::steady_clock::time_point g_region_retry_at{};

void RegionRetryLocked() {
    g_region_retry_seen = true;
    if (g_region_retry_pending) return;
    g_region_retry_pending = true;
    g_region_retry_at = std::chrono::steady_clock::now() + kReadRetryDelay;
}

template <class T>
void RegionMemoTrimLocked(std::unordered_map<int, RegionMemo<T>>& memo, bool drop_retry) {
    if (drop_retry)
        for (auto it = memo.begin(); it != memo.end();) it = it->second.retry ? memo.erase(it) : std::next(it);
    if (memo.size() <= kRegionMemoCap) return;
    std::vector<std::pair<std::uint64_t, int>> age;   // (last use, key)
    age.reserve(memo.size());
    for (const auto& kv : memo) age.emplace_back(kv.second.used, kv.first);
    const std::size_t drop = memo.size() - kRegionMemoCap * 3 / 4;   // leave room so this is not every call
    std::nth_element(age.begin(), age.begin() + (std::ptrdiff_t)drop, age.end());
    for (std::size_t i = 0; i < drop; ++i) memo.erase(age[i].second);
}

void RegionMemoBeginLocked() {
    ++g_region_call;
    g_region_retry_seen = false;
    const bool retry_due = g_region_retry_pending && std::chrono::steady_clock::now() >= g_region_retry_at;
    if (retry_due) g_region_retry_pending = false;
    RegionMemoTrimLocked(g_tiles_cache, retry_due);
    RegionMemoTrimLocked(g_region_cache, retry_due);
    RegionMemoTrimLocked(g_blocked_cache, retry_due);
    if (retry_due)
        for (auto it = g_locclip_cache.begin(); it != g_locclip_cache.end();)
            it = it->second.retry ? g_locclip_cache.erase(it) : std::next(it);
}

// Regions without a tile file (most of the 256x256 grid) share one blank grid instead of 128 KB each.
const MapTileData& NoTilesLocked() {
    static const MapTileData kNone = DecodeMapTiles({});
    return kNone;
}

const MapTileData& RegionTilesLocked(int rx, int ry) {
    int key = (rx << 8) | ry;
    auto hit = g_tiles_cache.find(key);
    if (hit == g_tiles_cache.end()) {
        auto* index = g_store ? g_store->Get(kIndexMaps) : nullptr;
        const int archive = rx | (ry << 7);
        auto bytes = index ? index->ReadFile(archive, 3) : std::vector<std::uint8_t>{};
        RegionMemo<MapTileData> e;
        if (!bytes.empty()) e.value = DecodeMapTiles(std::move(bytes));
        else if (FileListed(index, archive, 3)) { e.retry = true; RegionRetryLocked(); }
        hit = g_tiles_cache.emplace(key, std::move(e)).first;
    }
    hit->second.used = g_region_call;
    if (hit->second.retry) g_region_retry_seen = true;
    return hit->second.value.settings.empty() ? NoTilesLocked() : hit->second.value;
}

// A loc def the reference table lists that reads empty gets the default clip only until the region
// retry, so a blocked grid or map window built with it is marked retry and rebuilt then too.
LocClip LocClipLocked(int loc_id) {
    auto hit = g_locclip_cache.find(loc_id);
    if (hit != g_locclip_cache.end()) {
        if (hit->second.retry) g_region_retry_seen = true;
        return hit->second;
    }
    LocClip clip;
    auto* index = g_store ? g_store->Get(kIndexLocations) : nullptr;
    if (index) {
        auto bytes = index->ReadFile(loc_id >> 8, loc_id & 0xff);
        if (!bytes.empty()) {
            LocDef def = DecodeLoc(loc_id, std::move(bytes));
            clip.no_clip = def.no_clip;
            clip.dim_x = def.dim_x;
            clip.dim_y = def.dim_y;
        } else if (FileListed(index, loc_id >> 8, loc_id & 0xff)) {
            clip.retry = true;
            RegionRetryLocked();
        }
    }
    g_locclip_cache[loc_id] = clip;
    return clip;
}

const std::vector<std::uint8_t>& RegionBlockedGridLocked(int rx, int ry) {
    int key = (rx << 8) | ry;
    auto hit = g_blocked_cache.find(key);
    if (hit != g_blocked_cache.end()) {
        hit->second.used = g_region_call;
        if (hit->second.retry) g_region_retry_seen = true;
        return hit->second.value;
    }
    // The grid is built from the tiles and placements of this region and its neighbours and from
    // their loc defs, so it is kept only as long as they are: marked retry when any of them was.
    const bool seen_before = g_region_retry_seen;
    g_region_retry_seen = false;
    auto keep = [&](std::vector<std::uint8_t> grid) -> const std::vector<std::uint8_t>& {
        auto& e = g_blocked_cache[key];
        e.value = std::move(grid);
        e.used  = g_region_call;
        e.retry = g_region_retry_seen;
        g_region_retry_seen = seen_before || e.retry;
        return e.value;
    };

    std::vector<std::uint8_t> blk(4 * 64 * 64, 0);
    auto* index = g_store ? g_store->Get(kIndexMaps) : nullptr;
    if (!index) return keep(std::move(blk));

    auto orFlag = [&](int plane, int x, int y, std::uint8_t bits) {
        if (x >= 0 && x < 64 && y >= 0 && y < 64 && plane >= 0 && plane < 4)
            blk[(plane * 64 + x) * 64 + y] |= bits;
    };

    // Bridge: settings bit 0x2 on plane 1. Plane z content collides at z-1; the void flag under the deck is dropped.
    const auto& settings = RegionTilesLocked(rx, ry).settings;
    auto isBridge = [&](int x, int y) {
        return (settings[(std::size_t)(64 + x) * 64 + y] & 0x2) != 0;
    };
    for (int z = 0; z < 4; ++z)
        for (int x = 0; x < 64; ++x)
            for (int y = 0; y < 64; ++y) {
                if (!(settings[(std::size_t)(z * 64 + x) * 64 + y] & 0x1)) continue;
                orFlag(isBridge(x, y) ? z - 1 : z, x, y, kTileBlockFull);
            }
    // Placements are keyed by their south-west anchor tile, so a multi-tile loc anchored in the
    // region to the west, south or south-west can extend into this one. The client clips the
    // whole footprint on the loaded scene; per-region building must pull those neighbours in.
    for (int nrx = rx - 1; nrx <= rx; ++nrx) {
        for (int nry = ry - 1; nry <= ry; ++nry) {
            if (nrx < 0 || nry < 0) continue;
            const int ox = (nrx - rx) * 64, oy = (nry - ry) * 64;   // anchor offset into this region
            const bool neighbour = ox != 0 || oy != 0;
            const auto& nsettings = neighbour ? RegionTilesLocked(nrx, nry).settings : settings;
            auto anchorBridge = [&](int x, int y) {
                return (nsettings[(std::size_t)(64 + x) * 64 + y] & 0x2) != 0;
            };
            for (const auto& p : RegionLocationsLocked(nrx, nry)) {
                const int pl = anchorBridge(p.x, p.y) ? p.plane - 1 : p.plane;
                if (pl < 0) continue;
                const int ax = p.x + ox, ay = p.y + oy;           // anchor in this region's frame
                if (neighbour && p.type != 9 && p.type != 10 && p.type != 11) continue;   // walls are one tile
                if (p.type == 9) {                                // diagonal wall: full block
                    if (!LocClipLocked(p.id).no_clip) orFlag(pl, ax, ay, kTileBlockFull);
                } else if (p.type == 0) {                         // straight wall: one blocked edge
                    if (LocClipLocked(p.id).no_clip) continue;
                    std::uint8_t e = p.rotation == 0 ? kTileBlockW : p.rotation == 1 ? kTileBlockN
                                   : p.rotation == 2 ? kTileBlockE : kTileBlockS;
                    orFlag(pl, ax, ay, e | kTileHasWall);
                } else if (p.type == 2) {                         // corner wall: two blocked edges
                    if (LocClipLocked(p.id).no_clip) continue;
                    std::uint8_t e = p.rotation == 0 ? (kTileBlockN | kTileBlockW)
                                   : p.rotation == 1 ? (kTileBlockN | kTileBlockE)
                                   : p.rotation == 2 ? (kTileBlockS | kTileBlockE)
                                                     : (kTileBlockS | kTileBlockW);
                    orFlag(pl, ax, ay, e | kTileHasWall);
                } else if (p.type == 10 || p.type == 11) {        // scenery: full-block footprint if it clips
                    LocClip c = LocClipLocked(p.id);
                    if (c.no_clip) continue;
                    int dx = c.dim_x, dy = c.dim_y;
                    if (p.rotation == 1 || p.rotation == 3) { int t = dx; dx = dy; dy = t; }
                    if (neighbour && (ax + dx <= 0 || ay + dy <= 0)) continue;   // never reaches this region
                    for (int oxx = 0; oxx < dx; ++oxx)
                        for (int oyy = 0; oyy < dy; ++oyy)
                            orFlag(pl, ax + oxx, ay + oyy, kTileBlockFull);
                }
            }
        }
    }
    return keep(std::move(blk));
}

}  // namespace

// Shared Store/init/lock for sibling decoders (Achievements.cpp). EnsureCacheInit requires AchievementsMutex held.
Store* CacheStore() { return g_store.get(); }
std::mutex& AchievementsMutex() { return g_mu; }
void EnsureCacheInit() { EnsureInit(); }

ItemInfo GetItem(int item_id) {
    if (item_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    return ResolveLocked(item_id);
}

std::string ItemName(int item_id) {
    return GetItem(item_id).name;
}

bool ItemIsAugmented(int item_id) {
    if (item_id < 0) return false;
    return GetItem(item_id).augmented;
}

int ItemLinkedForms(int item_id, int out[6]) {
    for (int i = 0; i < 6; ++i) out[i] = -1;
    if (item_id < 0) return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (!index) return 0;
    auto bytes = index->ReadFile(item_id >> 8, item_id & 0xff);
    if (bytes.empty()) return 0;
    ItemDef def = DecodeItem(item_id, std::move(bytes));
    int n = 0;
    for (int i = 0; i < 6; ++i) if (def.linked[i] > 0) out[n++] = def.linked[i];
    return n;
}

// Definition parameters that name another form of the same item:
//   5525  an augmented item -> the item it was made from
//   5200  a worn or charged form -> the form that is traded
//   5527  an uncharged augmented item -> its charged twin (followed first, then 5525)
//   3382  on a broken form, the form it is repaired back to (on a whole item this points the other
//         way, at the worn form, so it is only followed when 3793 marks this one broken)
constexpr int kParamAugmentedFrom = 5525, kParamTradedForm = 5200, kParamChargedTwin = 5527;
//   4338  a dyed or ornamented form -> the plain item it was made from. Last resort: a dyed item is
//         not traded itself, so the plain one is the nearest thing to a price it has.
constexpr int kParamOtherState = 3382, kParamIsBroken = 3793, kParamPlainForm = 4338;

namespace {   // defined further down with the name index
void BuildNameIndexLocked(int kind);
extern std::map<std::string, std::vector<int>> g_name_index[3];
extern std::unordered_map<int, int> g_item_linked_from;
}  // namespace

namespace {
bool item_tradeable_locked(int id) {
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (!index || id < 0) return false;
    auto bytes = index->ReadFile(id >> 8, id & 0xff);
    return !bytes.empty() && DecodeItem(id, std::move(bytes)).tradeable;
}
std::string item_name_locked(int id) {
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (!index || id < 0) return {};
    auto bytes = index->ReadFile(id >> 8, id & 0xff);
    return bytes.empty() ? std::string() : DecodeItem(id, std::move(bytes)).name;
}
// When the links run out on a form the market never lists: the item whose link points at this one (a charged
// or worn form is named by the plain item it came from), then the same name with its add-ons taken off or the
// state the market lists it in put on ("Augmented X (or)" -> "X", "X" -> "X (unattuned)"). Only a tradeable
// item counts. -1 when nothing fits.
int tradeable_by_relation_locked(int at) {
    BuildNameIndexLocked(0);
    int cur = at;
    for (int step = 0; step < 4; ++step) {
        auto b = g_item_linked_from.find(cur);
        if (b == g_item_linked_from.end()) break;
        cur = b->second;
        if (item_tradeable_locked(cur)) return cur;
    }
    std::string own = item_name_locked(at);
    if (own.empty()) return -1;
    std::string plain = own;
    const std::string aug = "Augmented ";
    if (plain.compare(0, aug.size(), aug) == 0) plain.erase(0, aug.size());
    static const char* const kTags[] = { " (or)", " (sp)", " (augmented)", " (shadow)", " (barrows)", " (third age)", " (blood)",
                                         " (ice)", " (soul)", " (aurora)", " (sun)", " (jungle)", " (charged)", " (broken)",
                                         " (damaged)", " (degraded)", " (used)", " (new)" };
    for (bool cut = true; cut;) {
        cut = false;
        for (const char* t : kTags) {
            const std::size_t n = std::strlen(t);
            if (plain.size() > n && plain.compare(plain.size() - n, n, t) == 0) { plain.resize(plain.size() - n); cut = true; }
        }
    }
    const std::string cands[] = { own, plain, plain + " (unattuned)", plain + " (uncharged)", plain + " (inactive)",
                                  plain + " (empty)", plain + " (unpowered)" };
    for (const auto& c : cands) {
        auto hit = g_name_index[0].find(c);
        if (hit == g_name_index[0].end()) continue;
        for (int id : hit->second) if (id != at && item_tradeable_locked(id)) return id;
    }
    return -1;
}
}  // namespace

int ItemTradeableForm(int item_id) {
    if (item_id < 0) return item_id;
    int at = item_id;
    // Each step moves strictly closer to the traded form; the cap is only so a cache that links an
    // item back to itself cannot spin here.
    for (int step = 0; step < 6; ++step) {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureInit();
        auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
        if (!index) return at;
        auto bytes = index->ReadFile(at >> 8, at & 0xff);
        if (bytes.empty()) return at;
        ItemDef def = DecodeItem(at, std::move(bytes));
        if (def.tradeable) return at;
        int next = -1;
        if (def.noted && def.noted_unnoted > 0) next = def.noted_unnoted;
        if (next < 0) { auto p = def.params_i.find(kParamChargedTwin); if (p != def.params_i.end()) next = p->second; }
        if (next < 0) { auto p = def.params_i.find(kParamAugmentedFrom); if (p != def.params_i.end()) next = p->second; }
        if (next < 0) { auto p = def.params_i.find(kParamTradedForm); if (p != def.params_i.end()) next = p->second; }
        if (next < 0 && def.params_i.count(kParamIsBroken)) {
            auto p = def.params_i.find(kParamOtherState); if (p != def.params_i.end()) next = p->second;
        }
        if (next < 0) { auto p = def.params_i.find(kParamPlainForm); if (p != def.params_i.end()) next = p->second; }
        if (next <= 0 || next == at) {
            const int other = tradeable_by_relation_locked(at);
            return other >= 0 ? other : at;
        }
        at = next;
    }
    return at;
}

std::string ItemRelationsText(int item_id) {
    if (item_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (!index) return {};
    auto bytes = index->ReadFile(item_id >> 8, item_id & 0xff);
    if (bytes.empty()) return {};
    ItemDef def = DecodeItem(item_id, std::move(bytes));
    std::string s;
    if (def.noted) s += " noted";
    if (def.noted_unnoted > 0) s += " unnoted=" + std::to_string(def.noted_unnoted);
    if (def.noted_template > 0) s += " template=" + std::to_string(def.noted_template);
    if (def.tradeable) s += " tradeable";
    for (int i = 0; i < 6; ++i)
        if (def.linked[i] > 0) s += " op" + std::to_string(203 + i) + "=" + std::to_string(def.linked[i]);
    for (const auto& kv : def.params_i)
        if (kv.second > 0 && kv.second < 70000) s += " p" + std::to_string(kv.first) + "=" + std::to_string(kv.second);
    return s;
}

int ItemsByName(const char* needle, int* ids, int cap) {
    if (!needle || !ids || cap <= 0) return 0;
    std::string want(needle);
    for (char& c : want) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    int n = 0;
    for (int id = 0; id < 70000 && n < cap; ++id) {
        std::string nm = ItemName(id);
        if (nm.empty()) continue;
        for (char& c : nm) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (nm.find(want) != std::string::npos) ids[n++] = id;
    }
    return n;
}

std::string ItemInfoJson(int item_id) {
    ItemInfo info = GetItem(item_id);
    auto jstr = [](const std::string& v) {
        std::string r = "\"";
        for (char c : v) { if (c == '"' || c == '\\') r += '\\';
                           if ((unsigned char)c >= 0x20) r += c; }
        r += '"'; return r;
    };
    std::string out = "{\"name\":" + jstr(info.name) +
        ",\"ge_limit\":" + std::to_string(info.ge_limit) +
        ",\"value\":" + std::to_string(info.value) +
        ",\"desc\":" + jstr(info.desc) +
        ",\"category\":" + std::to_string(info.category) +
        ",\"wearpos\":" + std::to_string(info.wearpos) +
        ",\"wearpos2\":" + std::to_string(info.wearpos2) +
        ",\"members\":" + (info.members ? "true" : "false") +
        ",\"unnoted\":" + std::to_string(info.unnoted) +
        ",\"varobjs\":[";
    for (std::size_t i = 0; i < info.varobjs.size(); ++i) { if (i) out += ','; out += std::to_string(info.varobjs[i]); }
    out += "]}";
    return out;
}

static const std::unordered_map<int, std::string> g_npc_name_overrides = {
    { 30265, "Skeleton Warrior" },
    { 30266, "Putrid Zombie" },
    { 30267, "Vengeful Ghost" },
    { 31142, "Phantom Guardian" },
};

static bool name_looks_internal(const std::string& s) {
    return !s.empty() && s.find('_') != std::string::npos && s.find(' ') == std::string::npos;
}

static std::string prettify_internal_name(std::string s) {
    for (char& ch : s) if (ch == '_') ch = ' ';
    const std::string mk = "combatv2 ";
    if (s.rfind(mk, 0) == 0) s.erase(0, mk.size());
    bool start = true;
    for (char& ch : s) {
        if (ch == ' ') start = true;
        else if (start) { ch = (char)std::toupper((unsigned char)ch); start = false; }
    }
    return s;
}

NpcMeta GetNpc(int npc_id) {
    if (npc_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto hit = g_npc_cache.find(npc_id);
    if (hit != g_npc_cache.end()) return hit->second;

    NpcMeta meta;
    auto* index = g_store ? g_store->Get(kIndexNpcs) : nullptr;
    if (index) {
        // Nameless/actionless morph base: take the first valid morph child as an approximation. 128 files per archive.
        int cur = npc_id;
        meta.id = npc_id;                    // resolved model id (updated as we follow morph children)
        for (int guard = 0; guard < 6; ++guard) {
            auto bytes = index->ReadFile(cur >> 7, cur & 0x7f);
            if (bytes.empty()) break;
            NpcDef def = DecodeNpc(cur, std::move(bytes));
            if (cur == npc_id) meta.pet = def.pet_struct >= 0;
            if (meta.name.empty() && !def.name.empty()) meta.id = cur;   // this def supplies the name/model
            if (meta.name.empty())     meta.name = def.name;
            if (meta.combat_level < 0) meta.combat_level = def.combat_level;
            if (meta.size <= 1 && def.size > 1) meta.size = def.size;   // tile footprint
            if (meta.actions.empty()) {
                // Members option (150..154) overrides base option (30..34) per slot.
                for (std::size_t i = 0; i < def.options.size(); ++i) {
                    const std::string& opt = !def.members_options[i].empty()
                                                 ? def.members_options[i] : def.options[i];
                    if (opt.empty() || opt == "Hidden" || opt == "null") continue;
                    meta.actions.push_back(opt);
                }
            }
            if ((!meta.actions.empty() && !meta.name.empty()) || def.transform_to.empty()) break;
            int next = -1;
            for (int c : def.transform_to) if (c >= 0 && c != cur) { next = c; break; }
            if (next < 0) break;
            cur = next;   // follow the morph
        }
    }
    auto ov = g_npc_name_overrides.find(npc_id);
    if (ov != g_npc_name_overrides.end()) meta.name = ov->second;
    else if (name_looks_internal(meta.name)) meta.name = prettify_internal_name(meta.name);

    g_npc_cache[npc_id] = meta;
    return meta;
}

namespace {

void JsonEscTo(std::string& out, const std::string& in) {
    for (char c : in) {
        if (c == '"' || c == '\\') out.push_back('\\');
        if ((unsigned char)c < 0x20) { out.push_back(' '); continue; }
        out.push_back(c);
    }
}

std::map<std::string, std::vector<int>> g_name_index[3];
bool g_name_index_built[3] = { false, false, false };
std::unordered_map<int, int> g_item_linked_from;   // item -> the item whose 3382 names it (built with the item name index)

void BuildNameIndexLocked(int kind) {
    if (kind < 0 || kind > 2 || g_name_index_built[kind]) return;
    g_name_index_built[kind] = true;                 // one attempt: a failed sweep must not loop
    const int idx = kind == 0 ? kIndexItems : kind == 1 ? kIndexLocations : kIndexNpcs;
    auto* index = g_store ? g_store->Get(idx) : nullptr;
    if (!index) return;
    int emptyRun = 0;
    const int arcs = index->ready() ? (int)index->ref().entries().size() : 512;
    for (int archive = 0; archive < arcs && emptyRun < 8; ++archive) {
        bool any = false;
        for (int file = 0; file < 256; ++file) {
            auto bytes = index->ReadFile(archive, file);
            if (bytes.empty()) continue;
            any = true;
            const int id = (archive << IdSplitBits(idx)) | file;   // npcs hold 128 per archive
            std::string nm;
            if (kind == 0) {
                ItemDef d = DecodeItem(id, std::move(bytes));
                nm = std::move(d.name);
                auto o = d.params_i.find(3382);
                if (o != d.params_i.end() && o->second > 0 && o->second != id) g_item_linked_from.emplace(o->second, id);
            }
            else if (kind == 1) nm = DecodeLoc(id, std::move(bytes)).name;
            else                nm = DecodeNpc(id, std::move(bytes)).name;
            if (!nm.empty()) g_name_index[kind][nm].push_back(id);
        }
        emptyRun = any ? 0 : emptyRun + 1;
    }
}

}  // namespace

std::string MenuDefJson(int kind, int id) {
    if (id < 0 || kind < 0 || kind > 2) return "{}";
    std::string name;
    std::vector<std::string> opts;
    if (kind == 1) {
        LocMeta m = GetLoc(id);
        name = m.name;
        opts = m.actions;
    } else if (kind == 2) {
        NpcMeta m = GetNpc(id);
        name = m.name;
        opts = m.actions;
    } else {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureInit();
        auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
        if (index) {
            auto bytes = index->ReadFile(id >> 8, id & 0xff);
            if (!bytes.empty()) {
                ItemDef d = DecodeItem(id, std::move(bytes));
                name = d.name;
                for (const auto& o : d.worn_options) if (!o.empty()) opts.push_back(o);
                if (opts.empty())
                    for (const auto& o : d.options) if (!o.empty()) opts.push_back(o);
            }
        }
    }
    {
        auto addTail = [&opts](const char* v) {
            for (const auto& o : opts) if (o == v) return;
            opts.push_back(v);
        };
        if (kind == 0) {
            addTail("Use");
            bool destroyable = false;
            for (const auto& o : opts) if (o == "Destroy") destroyable = true;
            if (!destroyable) addTail("Drop");
        }
        addTail("Examine");
    }
    if (name.empty()) return "{}";
    std::string out = "{\"id\":" + std::to_string(id) + ",\"name\":\"";
    JsonEscTo(out, name);
    out += "\",\"options\":[";
    for (std::size_t i = 0; i < opts.size(); ++i) {
        if (i) out += ',';
        out += '"';
        JsonEscTo(out, opts[i]);
        out += '"';
    }
    out += "]}";
    return out;
}

std::string MenuFindJson(int kind, const std::string& name) {
    if (kind < 0 || kind > 2 || name.empty()) return "{\"ids\":[]}";
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    BuildNameIndexLocked(kind);
    std::string out = "{\"ids\":[";
    auto hit = g_name_index[kind].find(name);
    if (hit != g_name_index[kind].end())
        for (std::size_t i = 0; i < hit->second.size(); ++i) {
            if (i) out += ',';
            out += std::to_string(hit->second[i]);
        }
    out += "]}";
    return out;
}

std::string MenuSearchJson(int kind, const std::string& query, int limit) {
    if (kind < 0 || kind > 2 || query.empty()) return "{\"hits\":[]}";
    if (limit <= 0 || limit > 200) limit = 60;
    std::string needle;
    for (char c : query) needle.push_back((char)std::tolower((unsigned char)c));

    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    BuildNameIndexLocked(kind);

    struct Hit { int id; const std::string* name; int rank; };
    std::vector<Hit> hits;
    for (const auto& kv : g_name_index[kind]) {
        std::string low;
        low.reserve(kv.first.size());
        for (char c : kv.first) low.push_back((char)std::tolower((unsigned char)c));
        const std::size_t at = low.find(needle);
        if (at == std::string::npos) continue;
        const int rank = (low == needle) ? 0 : (at == 0 ? 1 : 2);
        for (int id : kv.second) hits.push_back({ id, &kv.first, rank });
        if ((int)hits.size() > limit * 4) break;      // enough to rank from; the cap applies below
    }
    std::stable_sort(hits.begin(), hits.end(),
                     [](const Hit& a, const Hit& b) { return a.rank < b.rank; });

    std::string out = "{\"hits\":[";
    int n = 0;
    for (const Hit& h : hits) {
        if (n >= limit) break;
        if (n) out += ',';
        out += "{\"id\":" + std::to_string(h.id) + ",\"name\":\"";
        JsonEscTo(out, *h.name);
        out += "\"}";
        ++n;
    }
    out += "]}";
    return out;
}

LocMeta GetLoc(int loc_id) {
    if (loc_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto hit = g_loc_cache.find(loc_id);
    if (hit != g_loc_cache.end()) return hit->second;

    LocMeta meta;
    auto* index = g_store ? g_store->Get(kIndexLocations) : nullptr;
    if (index) {
        // Nameless morph base (opcodes 77/92): take the first named morph child. 256 files per archive.
        int cur = loc_id;
        for (int guard = 0; guard < 6; ++guard) {
            auto bytes = index->ReadFile(cur >> 8, cur & 0xff);
            if (bytes.empty()) break;
            LocDef def = DecodeLoc(cur, std::move(bytes));
            if (guard == 0) { meta.dim_x = def.dim_x; meta.dim_y = def.dim_y; }  // placed loc's footprint
            if (meta.name.empty()) meta.name = def.name;
            if (meta.actions.empty()) {
                for (std::size_t i = 0; i < def.options.size(); ++i) {
                    const std::string& opt = !def.members_options[i].empty()
                                                 ? def.members_options[i]
                                                 : def.options[i];
                    if (opt.empty() || opt == "Hidden" || opt == "null") continue;
                    meta.actions.push_back(opt);
                }
            }
            if (!meta.name.empty() || def.morph_children.empty()) break;
            int next = -1;
            for (int c : def.morph_children) if (c >= 0 && c != cur) { next = c; break; }
            if (next < 0) break;
            cur = next;   // follow the morph to a named variant
        }
    }
    g_loc_cache[loc_id] = meta;
    return meta;
}

namespace {
struct LocMorphInfo { bool has = false; int varbit = -1, varp = -1, def_child = -1; std::vector<int> variants; };
std::unordered_map<int, LocMorphInfo> g_loc_morph_cache;
std::unordered_map<int, LocMorphInfo> g_npc_morph_cache;   // same shape, NPC index
}  // namespace

bool GetLocMorph(int loc_id, int& varbit, int& varp, int& def_child, std::vector<int>& variants) {
    if (loc_id < 0) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto hit = g_loc_morph_cache.find(loc_id);
    if (hit == g_loc_morph_cache.end()) {
        LocMorphInfo info;
        auto* index = g_store ? g_store->Get(kIndexLocations) : nullptr;
        if (index) {
            auto bytes = index->ReadFile(loc_id >> 8, loc_id & 0xff);
            if (!bytes.empty()) {
                LocDef def = DecodeLoc(loc_id, std::move(bytes));
                if (!def.morph_variants.empty() && (def.morph_varbit >= 0 || def.morph_varp >= 0)) {
                    info.has = true;
                    info.varbit = def.morph_varbit;
                    info.varp = def.morph_varp;
                    info.def_child = def.morph_default;
                    info.variants = std::move(def.morph_variants);
                }
            }
        }
        hit = g_loc_morph_cache.emplace(loc_id, std::move(info)).first;
    }
    const LocMorphInfo& info = hit->second;
    if (!info.has) return false;
    varbit = info.varbit; varp = info.varp; def_child = info.def_child; variants = info.variants;
    return true;
}

bool GetNpcMorph(int npc_id, int& varbit, int& varp, int& def_child, std::vector<int>& variants) {
    if (npc_id < 0) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto hit = g_npc_morph_cache.find(npc_id);
    if (hit == g_npc_morph_cache.end()) {
        LocMorphInfo info;
        auto* index = g_store ? g_store->Get(kIndexNpcs) : nullptr;
        if (index) {
            auto bytes = index->ReadFile(npc_id >> 7, npc_id & 0x7f);   // 128 NPC files per archive
            if (!bytes.empty()) {
                NpcDef def = DecodeNpc(npc_id, std::move(bytes));
                // op106/118 store the value-indexed variants followed by a trailing default.
                if ((def.varbit >= 0 || def.varp >= 0) && def.transform_to.size() >= 2) {
                    info.has = true;
                    info.varbit = def.varbit;
                    info.varp = def.varp;
                    info.def_child = def.transform_to.back();
                    info.variants.assign(def.transform_to.begin(), def.transform_to.end() - 1);
                }
            }
        }
        hit = g_npc_morph_cache.emplace(npc_id, std::move(info)).first;
    }
    const LocMorphInfo& info = hit->second;
    if (!info.has) return false;
    varbit = info.varbit; varp = info.varp; def_child = info.def_child; variants = info.variants;
    return true;
}

namespace {
// DBRow decode: op4 = tableId; op3 = column block: totalCols, then per group: id byte (col = b&0x3F, 0xFF ends),
// sub count, per-sub usmart type (0x24 = string), usmart row count, values as row-major tuples. Perk rows: tableId 8. Caller holds g_mu.
void LoadPerkNamesLocked() {
    if (g_perks_loaded) return;
    g_perks_loaded = true;
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return;
    constexpr int kDbRowsArchive = 41;
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kDbRowsArchive) return;
    for (int fid : entries[kDbRowsArchive].valid_file_ids) {
        auto bytes = index->ReadFile(kDbRowsArchive, fid);
        if (bytes.size() < 2) continue;
        InputStream s(std::move(bytes));
        int tableId = -1;
        int idCol = 1 << 30, idVal = 0;            bool haveId = false;
        int nameCol = 1 << 30; std::string nameVal; bool haveName = false;
        int descCol = 1 << 30; std::string descVal;   // 2nd string col = effect description (col 4)
        int ranksVal = 0;                             // rows of col 7 (per-rank tuples) = rank count
        bool bad = false;
        while (s.remaining() > 0 && !bad) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            if (op == 4) { tableId = s.ReadUnsignedSmart(); continue; }
            if (op != 3) { probe::unknown(probe::kUnkDbrow, op); break; }   // unknown opcode -> stop this row
            s.ReadUnsignedByte();                  // totalCols (unused)
            while (s.remaining() > 0) {
                int b = s.ReadUnsignedByte();
                if (b == 0xFF) break;
                int columnId = b & 0x3F;
                int subN = s.ReadUnsignedByte();
                if (subN <= 0) continue;
                std::vector<int> types((std::size_t)subN);
                for (int i = 0; i < subN; ++i) types[i] = s.ReadUnsignedSmart();
                int rowCount = s.ReadUnsignedSmart();
                if (columnId == 7) ranksVal = rowCount;
                for (int r = 0; r < rowCount && !bad; ++r) {
                    for (int sub = 0; sub < subN; ++sub) {
                        if (s.remaining() <= 0) { bad = true; break; }
                        int col = columnId + sub;
                        if (types[sub] == 0x24) {
                            std::string v = s.ReadString();
                            if (r == 0 && col < nameCol) {
                                if (haveName && nameCol < descCol) { descCol = nameCol; descVal = nameVal; }
                                nameCol = col; nameVal = v; haveName = true;
                            } else if (r == 0 && col < descCol) { descCol = col; descVal = v; }
                        } else {
                            int v = s.ReadInt();
                            if (r == 0 && col < idCol) { idCol = col; idVal = v; haveId = true; }
                        }
                    }
                }
            }
        }
        if (tableId == 8 && haveId && haveName && idVal >= 0 && !nameVal.empty()) {
            g_perk_names[idVal] = nameVal;
            if (!descVal.empty()) g_perk_descs[idVal] = descVal;
            if (ranksVal > 0) g_perk_ranks[idVal] = ranksVal;
        }
    }
}

// Archaeology mysteries: table-92 rows keep name + column-4/5 row-id lists; referenced rows give (col0, col3) =
// (bit index, item id); table 81 = journal pages, table 31 = collectibles (varp 11733 bits).
std::string g_myst_pages_json;

void LoadMystPagesLocked() {
    if (!g_myst_pages_json.empty()) return;
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return;
    constexpr int kDbRowsArchive = 41;
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kDbRowsArchive) return;
    struct Row {
        int master = -1;
        std::string name;                    // first string column (mystery name on table 92)
        std::vector<int> c0, c3, c4, c5;     // the only columns this mapping needs
    };
    std::unordered_map<int, Row> rows;
    for (int fid : entries[kDbRowsArchive].valid_file_ids) {
        auto bytes = index->ReadFile(kDbRowsArchive, fid);
        if (bytes.size() < 2) continue;
        InputStream s(std::move(bytes));
        Row row; int nameCol = 1 << 30; bool bad = false;
        while (s.remaining() > 0 && !bad) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            if (op == 4) {                       // table tag: (master<<8)|subtable when >= 256
                int t = s.ReadUnsignedSmart();
                row.master = t >= 256 ? (t >> 8) : t;
                continue;
            }
            if (op != 3) { probe::unknown(probe::kUnkDbrow, op); break; }
            s.ReadUnsignedByte();                // totalCols (unused)
            while (s.remaining() > 0) {
                int b = s.ReadUnsignedByte();
                if (b == 0xFF) break;
                int columnId = b & 0x3F;
                int subN = s.ReadUnsignedByte();
                if (subN <= 0) continue;
                std::vector<int> types((std::size_t)subN);
                for (int i = 0; i < subN; ++i) types[i] = s.ReadUnsignedSmart();
                int rowCount = s.ReadUnsignedSmart();
                for (int r = 0; r < rowCount && !bad; ++r) {
                    for (int sub = 0; sub < subN; ++sub) {
                        if (s.remaining() <= 0) { bad = true; break; }
                        int col = columnId + sub;
                        if (types[sub] == 0x24) {
                            std::string v = s.ReadString();
                            if (col < nameCol) { nameCol = col; row.name = std::move(v); }
                        } else {
                            int v = s.ReadInt();
                            if      (col == 0) row.c0.push_back(v);
                            else if (col == 3) row.c3.push_back(v);
                            else if (col == 4) row.c4.push_back(v);
                            else if (col == 5) row.c5.push_back(v);
                        }
                    }
                }
            }
        }
        if (row.master == 92 || row.master == 81 || row.master == 31)
            rows[fid] = std::move(row);
    }
    if (rows.empty()) return;                    // cache not fully readable yet -> retry later
    auto emit_refs = [&rows](const std::vector<int>& refs, int wantMaster) {
        std::string s2 = "["; bool f2 = true;
        for (int rid : refs) {
            auto it = rows.find(rid);
            if (it == rows.end() || it->second.master != wantMaster || it->second.c0.empty()) continue;
            s2 += f2 ? "" : ","; f2 = false;
            s2 += "[" + std::to_string(it->second.c0[0]) + "," +
                  std::to_string(it->second.c3.empty() ? -1 : it->second.c3[0]) + "]";
        }
        return s2 + "]";
    };
    std::string out = "{\"myst\":{";
    bool first = true;
    for (auto& [fid, row] : rows) {
        if (row.master != 92 || row.name.empty()) continue;
        if (row.c4.empty() && row.c5.empty()) continue;
        std::string pg = emit_refs(row.c4, 81), c31 = emit_refs(row.c5, 31);
        if (pg == "[]" && c31 == "[]") continue;
        out += first ? "\"" : ",\""; first = false;
        for (char c : row.name) { if (c == '"' || c == '\\') out += '\\'; if ((unsigned char)c >= 0x20) out += c; }
        out += "\":{\"pg\":" + pg + ",\"c31\":" + c31 + "}";
    }
    out += "}}";
    g_myst_pages_json = std::move(out);
}

}  // namespace

std::string PerkName(int perk_id) {
    if (perk_id <= 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadPerkNamesLocked();
    auto it = g_perk_names.find(perk_id);
    return it != g_perk_names.end() ? it->second : std::string();
}

// Perk description: 2nd string column (col 4) of the perk row. May carry <col=..> markup.
std::string PerkDesc(int perk_id) {
    if (perk_id <= 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadPerkNamesLocked();
    auto it = g_perk_descs.find(perk_id);
    return it != g_perk_descs.end() ? it->second : std::string();
}

int PerkRankCount(int perk_id) {
    if (perk_id <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadPerkNamesLocked();
    auto it = g_perk_ranks.find(perk_id);
    return it != g_perk_ranks.end() ? it->second : 0;
}

// ---- Archaeology research (DBTable 90): col 0 bit, col 3 name, col 6 field study, col 7 report ----
namespace {
std::string g_arch_research_json;

void LoadArchResearchLocked() {
    if (!g_arch_research_json.empty()) return;
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return;
    constexpr int kDbRowsArchive = 41;
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kDbRowsArchive) return;

    // `row` = DBRow file id (the per-culture book enums under enum 14082 list research by row id).
    // `kind` = column 1: 1 = site-wide entry, 2 = named discovery.
    struct Res { int bit = -1, row = -1, kind = 0; std::string name, field, report; };
    std::vector<Res> out;
    for (int fid : entries[kDbRowsArchive].valid_file_ids) {
        auto bytes = index->ReadFile(kDbRowsArchive, fid);
        if (bytes.size() < 2) continue;
        InputStream s(std::move(bytes));
        int master = -1;
        std::map<int, std::string> strs;      // column -> first string value
        std::map<int, int> ints;              // column -> first int value
        bool bad = false;
        while (s.remaining() > 0 && !bad) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            if (op == 4) {                      // table tag: (master<<8)|subtable when >= 256
                int t = s.ReadUnsignedSmart();
                master = t >= 256 ? (t >> 8) : t;
                continue;
            }
            if (op != 3) { probe::unknown(probe::kUnkDbrow, op); break; }
            s.ReadUnsignedByte();               // total column count (unused)
            while (s.remaining() > 0) {
                int b = s.ReadUnsignedByte();
                if (b == 0xFF) break;
                int columnId = b & 0x3F;
                int subN = s.ReadUnsignedByte();
                if (subN <= 0) continue;
                std::vector<int> types((std::size_t)subN);
                for (int i = 0; i < subN; ++i) types[i] = s.ReadUnsignedSmart();
                int rowCount = s.ReadUnsignedSmart();
                for (int r = 0; r < rowCount && !bad; ++r) {
                    for (int sub = 0; sub < subN; ++sub) {
                        if (s.remaining() <= 0) { bad = true; break; }
                        int col = columnId + sub;
                        if (types[sub] == 0x24) {
                            std::string v = s.ReadString();
                            if (!strs.count(col)) strs[col] = std::move(v);
                        } else {
                            int v = s.ReadInt();
                            if (!ints.count(col)) ints[col] = v;
                        }
                    }
                }
            }
        }
        if (bad || master != 90) continue;
        Res e;
        e.bit    = ints.count(0) ? ints[0] : -1;
        e.kind   = ints.count(1) ? ints[1] : 0;
        e.row    = fid;
        e.name   = strs.count(3) ? strs[3] : std::string();
        e.field  = strs.count(6) ? strs[6] : std::string();
        e.report = strs.count(7) ? strs[7] : std::string();
        if (e.name.empty()) continue;
        out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const Res& a, const Res& b) { return a.bit < b.bit; });

    std::string j = "[";
    auto jstr = [&j](const char* k, const std::string& v) {
        j += ",\""; j += k; j += "\":\"";
        for (char c : v) { if (c == '"' || c == '\\') j += '\\'; if ((unsigned char)c >= 0x20) j += c; }
        j += '"';
    };
    bool first = true;
    for (const auto& e : out) {
        if (!first) j += ',';
        first = false;
        j += "{\"b\":" + std::to_string(e.bit);
        j += ",\"d\":" + std::to_string(e.row);
        j += ",\"t\":" + std::to_string(e.kind);
        jstr("n", e.name);
        jstr("f", e.field);
        jstr("r", e.report);
        j += "}";
    }
    j += "]";
    g_arch_research_json = std::move(j);
}
}  // namespace

std::string ArchResearchJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadArchResearchLocked();
    return g_arch_research_json.empty() ? std::string("[]") : g_arch_research_json;
}

std::string MystPagesJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadMystPagesLocked();
    return g_myst_pages_json.empty() ? std::string("{\"myst\":{}}") : g_myst_pages_json;
}

namespace {
// DBTABLE schemas: CONFIGS index 2, archive 40; the health sweep checks DBRows against them. Row op4 tag = (master << 8) | subtable (plain master when < 256); schema file = subtable*128 + master.
// op 2: u32, u8 column count, per column: id byte (0xFF ends; id = b & 0x3F), u8, u8 sub count, per-sub usmart type, u8 flags (& 2 -> defaults: u8, first value, u8, remaining values; string when type 0x24, else i32). op 1: id byte's 0x80 bit marks defaults (single u8 before the values). Bare 0x00 file = no declared columns.
constexpr int kDbTablesArchive = 40;
std::unordered_map<int, std::map<int, std::vector<int>>> g_dbtable_cols;  // file -> col -> sub types
bool g_dbtables_loaded = false;

// Decode one table file (cols = null validates only). Returns 0 on a clean end, else the breaking opcode or a
// kStop* code (InputStream.h); `last_op` receives the last opcode read.
int DecodeDbTableFile(std::vector<std::uint8_t> bytes,
                      std::map<int, std::vector<int>>* cols, int* last_op = nullptr) {
    InputStream s(std::move(bytes));
    int last = -1;
    const int st = WalkOps(s, last, [&](int op) {
        probe::note(op);
        if (op != 1 && op != 2) return false;
        if (op == 2) s.ReadInt();                     // unknown u32 (op 2 only)
        s.ReadUnsignedByte();                         // total column count
        while (!s.overran()) {
            int cb = s.ReadUnsignedByte();
            if (cb == 0xFF) break;
            int colid = cb & 0x3F;
            if (op == 2) s.ReadUnsignedByte();        // unknown u8 (op 2 only)
            int subn = s.ReadUnsignedByte();
            std::vector<int> types((std::size_t)subn);
            for (int i = 0; i < subn; ++i) types[i] = s.ReadUnsignedSmart();
            bool defs = (op == 2) ? (s.ReadUnsignedByte() & 0x02) != 0
                                  : (cb & 0x80) != 0;
            if (defs) {
                for (int i = 0; i < subn && !s.overran(); ++i) {
                    if (i == 0) s.ReadUnsignedByte();
                    if (types[i] == 0x24) s.ReadString(); else s.ReadInt();
                    if (i == 0 && op == 2) s.ReadUnsignedByte();
                }
            }
            if (cols) (*cols)[colid] = std::move(types);
        }
        return true;
    });
    if (last_op) *last_op = last;
    return st;
}

void LoadDbTablesLocked() {
    if (g_dbtables_loaded) return;
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return;            // cache not open yet -> retry next call
    g_dbtables_loaded = true;
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kDbTablesArchive) return;
    for (int fid : entries[kDbTablesArchive].valid_file_ids) {
        std::map<int, std::vector<int>> cols;
        const int st = DecodeDbTableFile(index->ReadFile(kDbTablesArchive, fid), &cols);
        if (st == 0 || st == kStopTrailing) g_dbtable_cols[fid] = std::move(cols);   // trailing bytes: the columns read are whole
    }
}

// Check one DBRow against the table schemas: 0 = match, kStopSchema = linkage/type mismatch, else the
// breaking opcode or kStop* code; `last` receives the last opcode read.
int DbRowSchemaCheck(std::vector<std::uint8_t> bytes, const std::unordered_map<int, std::map<int, std::vector<int>>>& schemas, int& last) {
    InputStream s(std::move(bytes));
    int tag = -1;
    std::vector<std::pair<int, std::vector<int>>> rcols;
    const int st = WalkOps(s, last, [&](int op) {
        if (op == 4) { tag = s.ReadUnsignedSmart(); return true; }
        if (op != 3) return false;
        s.ReadUnsignedByte();                         // total cols
        while (!s.overran()) {
            int cb = s.ReadUnsignedByte();
            if (cb == 0xFF) break;
            int colid = cb & 0x3F;
            int subN = s.ReadUnsignedByte();
            if (subN <= 0) continue;
            std::vector<int> types((std::size_t)subN);
            for (int i = 0; i < subN; ++i) types[i] = s.ReadUnsignedSmart();
            int rowCount = s.ReadUnsignedSmart();
            for (int r = 0; r < rowCount && !s.overran(); ++r)
                for (int sub = 0; sub < subN; ++sub) {
                    if (types[sub] == 0x24) s.ReadString(); else s.ReadInt();
                }
            rcols.emplace_back(colid, std::move(types));
        }
        return true;
    });
    if (st) return st;
    if (tag < 0) return kStopSchema;                  // no table tag -> unverifiable
    const int master = tag < 256 ? tag : (tag >> 8);
    const int sub    = tag < 256 ? 0   : (tag & 0xFF);
    auto it = schemas.find(sub * 128 + master);
    if (it == schemas.end()) return kStopSchema;      // schema file missing
    if (it->second.empty()) return 0;                 // declaration-less table
    for (const auto& [colid, types] : rcols) {
        auto ct = it->second.find(colid);
        if (ct == it->second.end() || ct->second != types) return kStopSchema;
    }
    return 0;
}

// PARAM defs: CONFIGS index 2, archive 11 (file = param id). op1 = vartype char, op101 = vartype id
// (1 or 2 bytes), op2 = default int, op5 = default string, op4 = payload-less flag.
constexpr int kParamsArchive = 11;
struct ParamDef {
    int  type = 0;                    // vartype from op1/101 (0 when absent)
    int  def_int = 0;   bool has_int = false;
    std::string def_str; bool has_str = false;
};
std::unordered_map<int, ParamDef> g_param_defs;
bool g_params_loaded = false;

// Returns 0 on a clean end, else the breaking opcode or a kStop* code (InputStream.h); `last_op` receives the last opcode read.
int DecodeParamFile(std::vector<std::uint8_t> bytes, ParamDef* out, int* last_op = nullptr) {
    InputStream s(std::move(bytes));
    int last = -1;
    const int st = WalkOps(s, last, [&](int op) {
        probe::note(op);
        if (op == 1 || op == 101) { int t = op == 1 ? s.ReadUnsignedByte() : s.ReadUnsignedSmart(); if (out) out->type = t; }
        else if (op == 2) { int v = s.ReadInt(); if (out) { out->def_int = v; out->has_int = true; } }
        else if (op == 4) { /* flag, no payload */ }
        else if (op == 5) { std::string v = s.ReadString(); if (out) { out->def_str = std::move(v); out->has_str = true; } }
        else return false;                            // unknown opcode -> length unknown, stop
        return true;
    });
    if (last_op) *last_op = last;
    return st;
}

void LoadParamsLocked() {
    if (g_params_loaded) return;
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return;            // cache not open yet -> retry next call
    g_params_loaded = true;
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kParamsArchive) return;
    for (int fid : entries[kParamsArchive].valid_file_ids) {
        auto bytes = index->ReadFile(kParamsArchive, fid);
        if (bytes.empty()) continue;
        ParamDef p;
        const int st = DecodeParamFile(std::move(bytes), &p);
        if (st == 0 || st == kStopTrailing) g_param_defs[fid] = std::move(p);   // trailing bytes: the fields read are whole
    }
}
}  // namespace

std::string ParamDefJson(int param_id) {
    if (param_id < 0) return "{}";
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadParamsLocked();
    auto it = g_param_defs.find(param_id);
    if (it == g_param_defs.end()) return "{}";
    const ParamDef& p = it->second;
    std::string out = "{\"type\":" + std::to_string(p.type);
    if (p.has_int) out += ",\"int\":" + std::to_string(p.def_int);
    if (p.has_str) {
        out += ",\"str\":\"";
        for (char c : p.def_str) {
            if (c == '"' || c == '\\') out += '\\';
            if ((unsigned char)c >= 0x20) out += c;
        }
        out += "\"";
    }
    out += "}";
    return out;
}

namespace {
// Varbit defs: CONFIGS index 2, archive 69 (file = varbit id). opcode 1 = u8 domain + var id as a big smart (2 bytes, or 4
// when the first byte is >= 0x80; 0x7FFF = none), opcode 2 = u8 lsb + u8 msb, opcode 16 = flag (no payload), 0 ends. Only
// domain 0 (player) goes in the varp map; other domains are separate id spaces.
constexpr int kVarbitArchive = 69;
std::string g_varbit_map_json;
bool        g_varbit_map_loaded = false;
std::unordered_map<int, std::array<int, 3>> g_varbit_defs;   // varbit id -> {varp,lsb,msb}
// Domain-5 (item instance) varbits, read by scripts via INV_GETVAR: 30215 = var 1 bits 0..14 = gizmo-1 perk-1 id.
std::unordered_map<int, std::array<int, 3>> g_objvarbit_defs;   // varbit id -> {var,lsb,msb}
// Non-player domains: domain -> base var -> [{varbit, lsb, msb}]. Domains: 0 player, 1 npc, 2 client, 3 world, 4 region,
// 5 object, 6 clan, 7 clan settings, 8 campaign, 9 player group.
std::map<int, std::map<int, std::vector<std::array<int, 3>>>> g_dombit_defs;

void LoadVarbitMapLocked() {
    if (g_varbit_map_loaded) return;
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return;          // cache not open yet -> retry next call
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kVarbitArchive) return;
    const auto& vb_files = entries[kVarbitArchive].valid_file_ids;
    if (vb_files.empty()) return;

    // Retrying a locked jcache must stay cheap: the archive holds ~62k files and QuestsJson() polls
    // at 4 Hz, so probe one file first and back off rather than re-querying every id.
    static std::chrono::steady_clock::time_point s_vb_retry_at{};
    auto now = std::chrono::steady_clock::now();
    if (now < s_vb_retry_at) return;
    if (index->ReadFile(kVarbitArchive, vb_files.front()).empty()) {
        s_vb_retry_at = now + std::chrono::seconds(3);
        return;
    }

    std::unordered_map<int, std::string> per_varp;  // varp id -> "[id,lsb,msb],.."
    char buf[64];
    for (int fid : vb_files) {
        auto bytes = index->ReadFile(kVarbitArchive, fid);
        if (bytes.empty()) continue;
        InputStream s(std::move(bytes));
        int domain = -1, varp = -1, lsb = -1, msb = -1;
        while (s.remaining() > 0) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            if (op == 1)      { domain = s.ReadUnsignedByte(); varp = s.ReadBigSmart(); }
            else if (op == 2) { lsb = s.ReadUnsignedByte(); msb = s.ReadUnsignedByte(); }
            else if (op == 16) { /* boolean flag, no data */ }
            else { probe::unknown(probe::kUnkVarbit, op); break; }   // unknown opcode -> length unknown, stop
        }
        if (varp < 0 || lsb < 0 || msb < 0) continue;
        if (domain == 5) g_objvarbit_defs[fid] = { varp, lsb, msb };
        if (domain != 0) { g_dombit_defs[domain][varp].push_back({ fid, lsb, msb }); continue; }
        g_varbit_defs[fid] = { varp, lsb, msb };
        std::snprintf(buf, sizeof(buf), "%s[%d,%d,%d]",
                      per_varp[varp].empty() ? "" : ",", fid, lsb, msb);
        per_varp[varp] += buf;
    }
    // A locked/busy jcache yields an empty archive read, not a decode failure. Latching that would
    // leave every varbit unresolvable for the life of the process: quest trackers resolve through
    // this map, so the Quests panel would show ~300 quests "Untracked" until the app restarts.
    if (g_varbit_defs.empty()) {
        g_dombit_defs.clear();
        g_objvarbit_defs.clear();
        return;                                     // stay unloaded -> the next call retries
    }
    g_varbit_map_loaded = true;

    std::string out = "{"; bool first = true;
    for (auto& kv : per_varp) {
        std::snprintf(buf, sizeof(buf), "%s\"%d\":[", first ? "" : ",", kv.first);
        out += buf; out += kv.second; out += "]";
        first = false;
    }
    out += "}";
    g_varbit_map_json = std::move(out);
}
}  // namespace

std::string VarbitMapJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadVarbitMapLocked();
    return g_varbit_map_json.empty() ? std::string("{}") : g_varbit_map_json;
}

bool GetVarbit(int varbit_id, int& varp, int& lsb, int& msb) {
    if (varbit_id < 0) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadVarbitMapLocked();
    auto it = g_varbit_defs.find(varbit_id);
    if (it == g_varbit_defs.end()) return false;
    varp = it->second[0]; lsb = it->second[1]; msb = it->second[2];
    return true;
}

std::uint64_t VarpFieldMask(int varp) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadVarbitMapLocked();
    std::uint64_t m = 0;
    for (const auto& kv : g_varbit_defs) {
        if (kv.second[0] != varp) continue;
        for (int b = kv.second[1]; b <= kv.second[2] && b < 64; ++b) if (b >= 0) m |= 1ull << b;
    }
    return m;
}

bool GetObjVarbit(int varbit_id, int& var, int& lsb, int& msb) {
    if (varbit_id < 0) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadVarbitMapLocked();
    auto it = g_objvarbit_defs.find(varbit_id);
    if (it == g_objvarbit_defs.end()) return false;
    var = it->second[0]; lsb = it->second[1]; msb = it->second[2];
    return true;
}

namespace {
// Quest configs: CONFIGS index 2, archive 35 (file = quest id). Opcodes 1 name / 2 list name (version byte + cstring), 3 progress varps / 4 progress varbits (u8 n x {u16 var, i32 start, i32 end}), 5 parent, 6 category, 7 difficulty, 8 members, 9 QP reward, 10 start path (n x i32), 12 i32.
// 13 required quests (n x u16), 14 required skills (n x {u8 skill, u8 level}), 15 QP required (u16), 17 graphic (big smart), 18/19 requirement blocks (n x {i32,i32,i32,cstring}), 249 params. Re-released quests leave stub configs: dropped, links remapped.
// 22 progress trackers as of 950-1 (n x {u8 domain, u16 varbit, i32 start, i32 end}); it superseded 3/4, which no live quest config still uses.
constexpr int kQuestArchive = 35;
std::string g_quests_json;
bool        g_quests_loaded = false;

struct QuestDef {
    int id = -1;
    std::string name;
    bool members = false, has_diff = false;
    int difficulty = 0, points = 0, pointsreq = 0, parent = -1, graphic = -1;
    int vp = -1, vp_start = 0, vp_end = 0;          // first progress varp triple
    int vb = -1, vb_start = 0, vb_end = 0;          // first progress varbit triple
    std::vector<int> questreqs;
    std::vector<std::pair<int, int>> statreqs;      // {skill id, level}
    int icon = -1;                                   // param 7829 (journal icon sprite)
    int year = 0;                                    // param 7834 (release year)
    int journal = -1;                                // param 1345 (quest-journal id; absent = not in the in-game list)
    // Label enums: 7855 via enum 13354, 7831 via enum 13275, 9393 via enum 9686 (the panel fetches those).
    std::string desc;                                // param 5968 (journal description)
    std::string start;                               // param 7814 (start point; 9392 = seasonal phrasing)
    std::string items;                               // param 7815 (required items)
    std::string combat;                              // param 7816 (combat advisory)
    std::string rewards;                             // param 7823 (non-XP rewards, <br>-separated)
    std::string replaced;                            // param 7888 ("In <year> this quest replaced ...")
    std::vector<std::pair<int, std::string>> xp;     // params 7818-7822 (XP reward lines)
    int length = -1;                                 // param 7855 (label enum 13354)
    int age = -1;                                    // param 7831 (label enum 13275)
    int area = -1;                                   // param 9393 (start-location area, names enum 9686)
    std::vector<int> startxy;                        // op10 packed start coords (plane<<28 | x<<14 | y)
};

// stop_op: 0 clean, 1..255 that opcode is unknown, kStop* (InputStream.h) the record did not end the way a
// clean one does; last_op: the last opcode read before the stop. Returns whether a name was decoded.
bool DecodeQuestFile(std::vector<std::uint8_t> bytes, QuestDef& q, int* stop_op = nullptr, int* last_op = nullptr) {
    if (stop_op) *stop_op = 0;
    if (last_op) *last_op = -1;
    if (bytes.empty()) return false;
    InputStream s(std::move(bytes));
    int last = -1;
    const int st = WalkOps(s, last, [&](int op) {
        probe::note(op);
        switch (op) {
        case 1:  s.ReadUnsignedByte(); q.name = s.ReadString(); break;
        case 2:  s.ReadUnsignedByte(); s.ReadString(); break;   // list name (op1 is canonical)
        case 3:  { int n = s.ReadUnsignedByte();
                   for (int i = 0; i < n; ++i) { int v = s.ReadUnsignedShort();
                       int a = s.ReadInt(), b = s.ReadInt();
                       if (i == 0) { q.vp = v; q.vp_start = a; q.vp_end = b; } } } break;
        case 4:  { int n = s.ReadUnsignedByte();
                   for (int i = 0; i < n; ++i) { int v = s.ReadUnsignedShort();
                       int a = s.ReadInt(), b = s.ReadInt();
                       if (i == 0) { q.vb = v; q.vb_start = a; q.vb_end = b; } } } break;
        case 5:  q.parent = s.ReadUnsignedShort(); break;
        case 6:  s.ReadUnsignedByte(); break;
        case 7:  q.difficulty = s.ReadUnsignedByte(); q.has_diff = true; break;
        case 8:  q.members = true; break;
        case 9:  q.points = s.ReadUnsignedByte(); break;
        case 10: { int n = s.ReadUnsignedByte();
                   for (int i = 0; i < n; ++i) q.startxy.push_back(s.ReadInt()); } break;
        case 12: s.ReadInt(); break;
        case 13: { int n = s.ReadUnsignedByte();
                   for (int i = 0; i < n; ++i) q.questreqs.push_back(s.ReadUnsignedShort()); } break;
        case 14: { int n = s.ReadUnsignedByte();
                   for (int i = 0; i < n; ++i) { int sk = s.ReadUnsignedByte();
                       int lv = s.ReadUnsignedByte(); q.statreqs.push_back({sk, lv}); } } break;
        case 15: q.pointsreq = s.ReadUnsignedShort(); break;
        case 17: q.graphic = s.ReadBigSmart(); break;
        case 18: case 19:
                 { int n = s.ReadUnsignedByte();
                   for (int i = 0; i < n; ++i) { s.ReadInt(); s.ReadInt(); s.ReadInt(); s.ReadString(); } } break;
        case 249: { int n = s.ReadUnsignedByte();
                    for (int i = 0; i < n; ++i) {
                        bool is_str = s.ReadUnsignedByte() == 1;
                        int key = s.Read24BitInt();
                        if (is_str) {
                            std::string v = s.ReadString();
                            if      (key == 5968) q.desc = std::move(v);
                            else if (key == 7814) q.start = std::move(v);
                            else if (key == 9392) { if (q.start.empty()) q.start = std::move(v); }
                            else if (key == 7815) q.items = std::move(v);
                            else if (key == 7816) q.combat = std::move(v);
                            else if (key == 7823) q.rewards = std::move(v);
                            else if (key == 7888) q.replaced = std::move(v);
                            else if (key >= 7818 && key <= 7822) q.xp.push_back({key, std::move(v)});
                        }
                        else { int v = s.ReadInt();
                               if (key == 7829) q.icon = v;
                               else if (key == 7834) q.year = v;
                               else if (key == 1345) q.journal = v;
                               else if (key == 7855) q.length = v;
                               else if (key == 7831) q.age = v;
                               else if (key == 9393) q.area = v; } } } break;
        case 22: {   // 950-1 moved the progress tracker here and domain-tagged it:
                     // n x { u8 var domain, u16 varbit, i32 start, i32 end }. Domain 0 = player
                     // varps (all 308 tracked quests); other domains are not ours to read.
                   int n = s.ReadUnsignedByte();
                   for (int i = 0; i < n; ++i) {
                       int dom = s.ReadUnsignedByte();
                       int v = s.ReadUnsignedShort();
                       int a = s.ReadInt(), b = s.ReadInt();
                       if (dom == 0 && q.vb < 0) { q.vb = v; q.vb_start = a; q.vb_end = b; }
                   } } break;
        default:
            if (op == probe::g_op && probe::g_len <= s.remaining()) { s.skip(probe::g_len); break; }   // unknown-opcode probe (Probe.h)
            return false;                  // unknown opcode -> keep what decoded
        }
        return true;
    });
    if (st) probe::g_stop = s.offset();
    probe::g_tail = s.remaining();
    if (stop_op) *stop_op = st;
    if (last_op) *last_op = last;
    return !q.name.empty();
}

std::string QuestNameKey(const std::string& name) {
    static const std::unordered_map<std::string, const char*> kAlias = {
        { "Mournings Ends Part 1",      "Mourning's End Part I" },
        { "Mournings Ends Part II",     "Mourning's End Part II" },
        { "The Great Brain Roberry",    "The Great Brain Robbery" },
        { "The Quiet Before the Swarm", "Quiet Before the Swarm" },
    };
    auto it = kAlias.find(name);
    const std::string src = it != kAlias.end() ? std::string(it->second) : name;
    std::string out;
    for (char c : src) {
        if (c >= 'A' && c <= 'Z') out += (char)(c | 0x20);
        else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out += c;
    }
    return out;
}

void LoadQuestsLocked() {
    if (g_quests_loaded) return;
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return;          // cache not open yet -> retry next call
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kQuestArchive) return;
    LoadVarbitMapLocked();                           // varbit trackers resolve below
    if (!g_varbit_map_loaded) return;                // no varbit map -> every "b" tracker would be
                                                     // dropped and baked in; retry on the next call

    std::map<int, QuestDef> defs;
    for (int fid : entries[kQuestArchive].valid_file_ids) {
        QuestDef q; q.id = fid;
        if (DecodeQuestFile(index->ReadFile(kQuestArchive, fid), q)) defs[fid] = std::move(q);
    }
    if (defs.empty()) return;                        // quest archive unreadable: retry, do not bake
    g_quests_loaded = true;
    auto tracked = [](const QuestDef& q) { return q.vp >= 0 || q.vb >= 0; };
    std::unordered_map<std::string, int> canon;      // name key -> config id
    for (auto& [fid, q] : defs) {
        auto key = QuestNameKey(q.name);
        auto it = canon.find(key);
        if (it == canon.end()) { canon[key] = fid; continue; }
        QuestDef& cur = defs[it->second];
        // Param 1345 (journal id) is the game's own quest-list marker and outranks the id tiebreak:
        // picking a journal-less duplicate as canonical drops the sibling, then the journal pass
        // below drops the winner too, and the quest vanishes from the list entirely.
        const bool jq = q.journal >= 0, jc = cur.journal >= 0;
        const bool take = (jq != jc)                   ? jq
                        : (tracked(q) != tracked(cur)) ? tracked(q)
                                                       : fid > it->second;
        if (take) it->second = fid;
    }
    std::unordered_map<int, int> remap;              // stub id -> canonical id
    std::set<int> drop;
    for (auto& [fid, q] : defs) {
        int c = canon[QuestNameKey(q.name)];
        if (c != fid) { remap[fid] = c; drop.insert(fid); }
    }
    auto canon_id = [&](int id) { auto it = remap.find(id); return it != remap.end() ? it->second : id; };
    // Generic quest icon = param 7829's default value.
    int default_icon = -1;
    {
        LoadParamsLocked();
        auto it = g_param_defs.find(7829);
        if (it != g_param_defs.end() && it->second.has_int) default_icon = it->second.def_int;
    }
    auto icon_of = [&](const QuestDef& q) {
        const QuestDef* cur = &q;
        for (int hop = 0; cur && hop < 8; ++hop) {
            if (cur->icon > 0) return cur->icon;
            if (cur->graphic > 0) return cur->graphic;
            auto it = defs.find(canon_id(cur->parent));
            cur = (it != defs.end() && it->second.id != cur->id) ? &it->second : nullptr;
        }
        return default_icon;
    };

    std::string out = "{\"vb\":{";
    {   // the varbits CS2 script2193's special-case status rules read (UI-side port)
        bool first = true;
        for (int vbid : { 12894, 10848, 13366, 12349, 12334 }) {
            auto it = g_varbit_defs.find(vbid);
            if (it == g_varbit_defs.end()) continue;
            out += first ? "" : ","; first = false;
            out += "\"" + std::to_string(vbid) + "\":[" + std::to_string(it->second[0]) + "," +
                   std::to_string(it->second[1]) + "," + std::to_string(it->second[2]) + "]";
        }
    }
    out += "},\"quests\":[";
    bool first = true;
    auto lower_has = [](const std::string& s, const char* needle) {
        std::string t; for (char c : s) t += (char)((c >= 'A' && c <= 'Z') ? (c | 0x20) : c);
        return t.find(needle) != std::string::npos;
    };
    // Param 1345 (journal id) marks every entry the in-game list shows; delisted quests lack it.
    int journalN = 0;
    for (auto& [fid, q] : defs) if (q.journal >= 0) ++journalN;
    int droppedLegacy = 0;
    if (journalN >= 100) {
        for (auto& [fid, q] : defs) {
            if (q.journal < 0 && !drop.count(fid)) { drop.insert(fid); ++droppedLegacy; }
        }
    }
    for (auto& [fid, q] : defs) {
        if (drop.count(fid)) continue;
        out += first ? "{" : ",{"; first = false;
        out += "\"id\":" + std::to_string(fid) + ",\"n\":\"";
        for (char c : q.name) { if (c == '"' || c == '\\') out += '\\'; if ((unsigned char)c >= 0x20) out += c; }
        out += "\"";
        if (lower_has(q.name, "(miniquest)")) out += ",\"mq\":1";
        if (q.members) out += ",\"m\":1";
        if (q.has_diff) out += ",\"d\":" + std::to_string(q.difficulty);
        out += ",\"p\":" + std::to_string(q.points);
        if (q.journal >= 0) out += ",\"j\":" + std::to_string(q.journal);
        if (q.vp >= 0) {
            out += ",\"v\":[" + std::to_string(q.vp) + "," + std::to_string(q.vp_start) + "," +
                   std::to_string(q.vp_end) + "]";
        } else if (q.vb >= 0) {
            auto it = g_varbit_defs.find(q.vb);
            if (it != g_varbit_defs.end())
                out += ",\"b\":[" + std::to_string(it->second[0]) + "," + std::to_string(it->second[1]) + "," +
                       std::to_string(it->second[2]) + "," + std::to_string(q.vb_start) + "," +
                       std::to_string(q.vb_end) + "]";
        }
        if (!q.questreqs.empty()) {
            std::set<int> rq;
            for (int r : q.questreqs) { int c = canon_id(r); if (c != fid && defs.count(c) && !drop.count(c)) rq.insert(c); }
            if (!rq.empty()) {
                out += ",\"rq\":["; bool f2 = true;
                for (int r : rq) { out += f2 ? "" : ","; f2 = false; out += std::to_string(r); }
                out += "]";
            }
        }
        if (!q.statreqs.empty()) {
            out += ",\"rs\":["; bool f2 = true;
            for (auto& [sk, lv] : q.statreqs) {
                out += f2 ? "" : ","; f2 = false;
                out += "[" + std::to_string(sk) + "," + std::to_string(lv) + "]";
            }
            out += "]";
        }
        if (q.pointsreq > 0) out += ",\"rqp\":" + std::to_string(q.pointsreq);
        int par = canon_id(q.parent);
        if (par >= 0 && par != fid && defs.count(par) && !drop.count(par))
            out += ",\"par\":" + std::to_string(par);
        int ic = icon_of(q);
        if (ic > 0) out += ",\"ic\":" + std::to_string(ic);
        if (q.year > 0) out += ",\"yr\":" + std::to_string(q.year);
        auto jstr = [&out](const char* k, const std::string& v) {
            if (v.empty()) return;
            out += ",\""; out += k; out += "\":\"";
            for (char c : v) { if (c == '"' || c == '\\') out += '\\'; if ((unsigned char)c >= 0x20) out += c; }
            out += '"';
        };
        jstr("ds", q.desc);
        jstr("sp", q.start);
        jstr("it", q.items);
        jstr("cb", q.combat);
        {   // XP reward lines joined in param order (7818 main, 7819-7822 extra skill lamps)
            std::string all;
            for (int k = 7818; k <= 7822; ++k)
                for (auto& [pk, pv] : q.xp)
                    if (pk == k) { if (!all.empty()) all += "<br>"; all += pv; }
            jstr("rx", all);
        }
        jstr("rw", q.rewards);
        jstr("rp", q.replaced);
        if (q.length >= 0) out += ",\"ln\":" + std::to_string(q.length);
        if (q.age >= 0)    out += ",\"ag\":" + std::to_string(q.age);
        if (q.area >= 0)   out += ",\"ar\":" + std::to_string(q.area);
        if (!q.startxy.empty()) {
            out += ",\"xy\":[";
            bool f2 = true;
            for (int v : q.startxy) { out += f2 ? "" : ","; f2 = false; out += std::to_string(v); }
            out += "]";
        }
        out += "}";
    }
    out += "],\"journalN\":" + std::to_string(journalN) +
           ",\"dropped\":" + std::to_string(droppedLegacy) + "}";
    g_quests_json = std::move(out);
}
}  // namespace

std::string QuestsJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadQuestsLocked();
    return g_quests_json.empty() ? std::string("{\"vb\":{},\"quests\":[]}") : g_quests_json;
}

// Counts what the Quests panel would actually be able to track. A quest with neither "v" nor "b"
// renders as Untracked, so a low count here is the single number that tells the difference between
// "this account has not done much" and "the cache read or the config format broke".
std::string QuestHealthJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadQuestsLocked();
    int total = 0, tracked = 0;
    for (std::size_t i = 0; (i = g_quests_json.find("{\"id\":", i)) != std::string::npos; ++i) {
        std::size_t end = g_quests_json.find("{\"id\":", i + 1);
        const std::string one = g_quests_json.substr(i, end == std::string::npos ? std::string::npos : end - i);
        ++total;
        if (one.find(",\"v\":[") != std::string::npos || one.find(",\"b\":[") != std::string::npos) ++tracked;
    }
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    const int failed = index ? index->FailedArchives() : -1;
    return "{\"quests\":" + std::to_string(total) + ",\"tracked\":" + std::to_string(tracked) +
           ",\"failedArchives\":" + std::to_string(failed) +
           ",\"varbits\":" + std::to_string((int)g_varbit_defs.size()) + "}";
}

std::string EnumJson(int enum_id) {
    if (enum_id < 0) return "{}";
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexEnums) : nullptr;
    if (!index || !index->ready()) return "{}";          // cache not open yet
    auto bytes = index->ReadFile(enum_id >> 8, enum_id & 0xff);
    if (bytes.empty()) return "{}";
    InputStream s(std::move(bytes));
    std::string out = "{"; bool first = true;
    auto sep = [&] { if (!first) out += ","; first = false; };
    auto key = [&](int k) { out += '"'; out += std::to_string(k); out += "\":"; };
    auto str = [&](int k, const std::string& v) {
        sep(); key(k); out += '"';
        for (char c : v) { if (c == '"' || c == '\\') out += '\\';
                           if ((unsigned char)c >= 0x20) out += c; }
        out += '"';
    };
    auto num = [&](int k, int v) { sep(); key(k); out += std::to_string(v); };
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if      (op == 1 || op == 2) s.ReadUnsignedByte();       // key / value type char
        else if (op == 101 || op == 102) s.ReadUnsignedSmart();  // key / value type id, 1 or 2 bytes
        else if (op == 3) s.ReadString();                    // default (string)
        else if (op == 4) s.ReadInt();                       // default (int)
        else if (op == 5) { int n = s.ReadUnsignedShort();   // string map, i32 keys
                            for (int i = 0; i < n; ++i) { int k = s.ReadInt(); str(k, s.ReadString()); } }
        else if (op == 6) { int n = s.ReadUnsignedShort();   // int map, i32 keys
                            for (int i = 0; i < n; ++i) { int k = s.ReadInt(); num(k, s.ReadInt()); } }
        else if (op == 7) { s.ReadUnsignedShort();           // string map, u16 keys
                            int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { int k = s.ReadUnsignedShort(); str(k, s.ReadString()); } }
        else if (op == 8) { s.ReadUnsignedShort();           // int map, u16 keys
                            int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { int k = s.ReadUnsignedShort(); num(k, s.ReadInt()); } }
        else { probe::unknown(probe::kUnkEnum, op); break; }   // unknown opcode -> length unknown
    }
    out += "}";
    return out;
}

std::string NpcJson(int npc_id) {
    NpcMeta m = GetNpc(npc_id);
    std::string out = "{\"id\":" + std::to_string(m.id) + ",\"name\":\"";
    for (char c : m.name) {
        if (c == '"' || c == '\\') out += '\\';
        if ((unsigned char)c >= 0x20) out += c;
    }
    out += "\"}";
    return out;
}

namespace {
struct IfaceCompDef {
    int  ver = -1;                    // header version byte (signed); -1 in old groups
    int  type = -1, contenttype = 0, parent = -1;
    int  x = 0, y = 0, w = 0, h = 0;
    bool hidden = false;
    std::string text;                 // type 4: default text
    int  sprite = -1;                 // type 5
    int  model  = -1;                 // type 6
    int  scrollw = 0, scrollh = 0;    // type 0: scrollable content size
    int  colour = -1;                 // types 3/4/5
    // the part every type shares after its own block: read only when it ends exactly at the record's end
    struct Hook { int slot = 0; int script = -1; std::string args; };   // args: JSON values after the script id
    bool tail = false;
    int  left = 0;                    // bytes not read when the shared part did not fit
    unsigned optMask = 0;             // event mask: which options reach the server, what a target verb may be used on
    int  stylesheet = -1;
    struct Key { int op = 0, code = 0, held = 0; };
    std::vector<Key> keys;            // keyboard bindings of the options
    std::string opBase, pauseText, targetVerb;   // the name the options act on, the dialog button text, the verb of a use-on-target component
    std::vector<std::pair<int, int>> intParams;
    std::vector<std::pair<int, std::string>> strParams;
    std::vector<std::string> ops;     // right-click options, in slot order ("" = empty slot)
    std::vector<Hook> hooks;          // script hooks by slot (kIfaceHookNames)
    std::vector<int> watch[5];        // what the transmit hooks listen for: varps, inventories, stats, varcs, string varcs
};

// The script hooks in file order, named as the IF_SETON... operations that set the same hook at
// run time. The null entry: the text input hook, whose setters carry no name.
const char* IfaceHookName(int slot) {
    static const char* const kNames[] = {
        "onLoad", "onMouseOver", "onMouseLeave", "onTargetLeave", "onTargetEnter",
        "onVarTransmit", "onInvTransmit", "onStatTransmit", "onTimer", "onOp", "onOpT",
        "onMouseRepeat", "onClick", "onClickRepeat", "onRelease", "onHold",
        "onDrag", "onDragComplete", "onScrollWheel", "onVarcTransmit", "onVarcstrTransmit",
        "onButtonClick", nullptr, "onSelectionChanged", "onCrmViewUpdated",
    };
    return slot >= 0 && slot < (int)(sizeof(kNames) / sizeof(kNames[0])) ? kNames[slot] : nullptr;
}

// The widget types of the interface files, as the client's component operations call them.
const char* IfaceTypeName(int type) {
    switch (type) {
    case 0:  return "layer";         case 3:  return "rectangle";     case 4:  return "text";
    case 5:  return "graphic";       case 6:  return "model";         case 9:  return "line";
    case 10: return "button";        case 11: return "panel";         case 12: return "check";
    case 13: return "input";         case 14: return "slider";        case 15: return "grid";
    case 16: return "list";          case 17: return "combo";         case 18: return "pagedlayer";
    case 20: return "carousel";      case 21: return "pagedcarousel"; case 22: return "radiogroup";
    case 23: return "groupbox";      case 24: return "radialprogressoverlay";
    case 26: return "crmview";       case 27: return "cutscenelayer"; case 28: return "modelgroup";
    default: return nullptr;
    }
}

void JsonText(std::string& out, const std::string& v) {
    out += '"';
    for (char ch : v) {
        if (ch == '"' || ch == '\\') out += '\\';
        if ((unsigned char)ch >= 0x20) out += ch;
    }
    out += '"';
}

// The shared part of a component, in the order the client reads it: stylesheet, event mask, option
// keys, options, dragging, target verb, parameters, script hooks and the watch lists.
void DecodeIfaceTail(InputStream& s, int ver, IfaceCompDef& c) {
    if (ver >= 6) { c.stylesheet = s.ReadInt() & 0xFFFF; if (c.stylesheet == 0xFFFF) c.stylesheet = -1; }
    if (ver >= 9) s.ReadUnsignedByte();
    if (ver >= 6) c.optMask = (unsigned)s.ReadInt();
    else { const int hi = s.ReadUnsignedShort(); c.optMask = (unsigned)((hi << 8) | s.ReadUnsignedByte()); }
    for (int b = s.ReadUnsignedByte(); b != 0 && !s.overran(); b = s.ReadUnsignedByte()) {
        IfaceCompDef::Key k;
        k.op = (b >> 4) - 1;
        k.code = ((b << 8) | s.ReadUnsignedByte()) & 0xFFF;
        if (k.code == 0xFFF) k.code = -1;
        k.held = s.ReadUnsignedByte();
        s.ReadUnsignedByte();
        c.keys.push_back(k);
    }
    c.opBase = s.ReadString();
    const int counts = s.ReadUnsignedByte();
    for (int i = 0; i < (counts & 15) && !s.overran(); ++i) c.ops.push_back(s.ReadString());
    for (int i = 0; i < (counts >> 4) && i < 2; ++i) s.skip(3);       // option slot + cursor
    c.pauseText = s.ReadString();
    s.skip(3);                                                        // drag dead zone, dead time, render behaviour
    c.targetVerb = s.ReadString();
    if (c.optMask & 0x3F800) s.skip(6);                               // the target verb's three cursors
    if (ver >= 0) {
        s.ReadUnsignedShort();
        const int ints = s.ReadUnsignedByte();
        for (int i = 0; i < ints && !s.overran(); ++i) {
            const int hi = s.ReadUnsignedShort(), id = (hi << 8) | s.ReadUnsignedByte();
            c.intParams.emplace_back(id, s.ReadInt());
        }
        const int strs = s.ReadUnsignedByte();
        for (int i = 0; i < strs && !s.overran(); ++i) {
            const int hi = s.ReadUnsignedShort(), id = (hi << 8) | s.ReadUnsignedByte();
            c.strParams.emplace_back(id, s.ReadUnsignedByte() == 0 ? s.ReadString() : std::string());
        }
    }
    const int slots = 10 + (ver >= 0 ? 1 : 0) + 10 + (ver >= 6 ? 3 : 0) + (ver >= 8 ? 1 : 0);
    // a version without a slot keeps the numbering of the newest layout
    for (int i = 0, slot = 0; i < slots && !s.overran(); ++i, ++slot) {
        if (slot == 10 && ver < 0) ++slot;
        const int n = s.ReadUnsignedByte();
        IfaceCompDef::Hook h; h.slot = slot;
        for (int k = 0; k < n && !s.overran(); ++k) {
            const int kind = s.ReadUnsignedByte();
            if (kind > 1) { s.skip(1 << 30); break; }                 // not a value list: the layout does not fit
            if (kind == 0) {
                const int v = s.ReadInt();
                if (k == 0) h.script = v; else h.args += (h.args.empty() ? "" : ",") + std::to_string(v);
            } else {
                const std::string v = s.ReadString();
                if (k == 0) { s.skip(1 << 30); break; }               // a hook starts with its script id
                if (!h.args.empty()) h.args += ',';
                JsonText(h.args, v);
            }
        }
        if (n > 0) c.hooks.push_back(std::move(h));
    }
    for (auto& w : c.watch) {
        const int n = s.ReadUnsignedByte();
        for (int k = 0; k < n && !s.overran(); ++k) w.push_back(s.ReadInt());
    }
    c.tail = !s.overran() && s.remaining() == 0;
    c.left = s.remaining();
    if (!c.tail) { c.ops.clear(); c.hooks.clear(); c.opBase.clear(); c.pauseText.clear(); c.targetVerb.clear(); c.keys.clear(); c.intParams.clear(); c.strParams.clear(); c.optMask = 0; c.stylesheet = -1; for (auto& w : c.watch) w.clear(); }
}

// The options, hooks and watch lists of a decoded component, as JSON members (leading comma each).
std::string IfaceTailJson(const IfaceCompDef& c) {
    std::string out;
    if (!c.tail) return out;
    bool any = false;
    for (const std::string& o : c.ops) if (!o.empty()) any = true;
    if (any) {
        out += ",\"ops\":[";
        for (std::size_t i = 0; i < c.ops.size(); ++i) { if (i) out += ','; JsonText(out, c.ops[i]); }
        out += "]";
    }
    if (!c.opBase.empty()) { out += ",\"opBase\":"; JsonText(out, c.opBase); }
    if (!c.targetVerb.empty()) { out += ",\"targetVerb\":"; JsonText(out, c.targetVerb); }
    if (!c.pauseText.empty()) { out += ",\"pauseText\":"; JsonText(out, c.pauseText); }
    if (c.optMask) out += ",\"events\":" + std::to_string(c.optMask);
    if (c.stylesheet >= 0) out += ",\"stylesheet\":" + std::to_string(c.stylesheet);
    if (!c.keys.empty()) {
        out += ",\"keys\":[";
        for (std::size_t i = 0; i < c.keys.size(); ++i)
            out += std::string(i ? "," : "") + "{\"op\":" + std::to_string(c.keys[i].op) + ",\"code\":" + std::to_string(c.keys[i].code) + ",\"held\":" + std::to_string(c.keys[i].held) + "}";
        out += "]";
    }
    if (!c.intParams.empty() || !c.strParams.empty()) {
        out += ",\"params\":{";
        bool f = true;
        for (const auto& p : c.intParams) { out += std::string(f ? "\"" : ",\"") + std::to_string(p.first) + "\":" + std::to_string(p.second); f = false; }
        for (const auto& p : c.strParams) { out += std::string(f ? "\"" : ",\"") + std::to_string(p.first) + "\":"; JsonText(out, p.second); f = false; }
        out += "}";
    }
    if (!c.hooks.empty()) {
        out += ",\"hooks\":[";
        for (std::size_t i = 0; i < c.hooks.size(); ++i) {
            const auto& h = c.hooks[i];
            out += std::string(i ? "," : "") + "{\"slot\":" + std::to_string(h.slot);
            if (const char* nm = IfaceHookName(h.slot)) out += std::string(",\"on\":\"") + nm + "\"";
            out += ",\"script\":" + std::to_string(h.script) + ",\"args\":[" + h.args + "]}";
        }
        out += "]";
    }
    static const char* kWatch[5] = { "varps", "invs", "stats", "varcs", "varcstrs" };
    bool w = false;
    for (int i = 0; i < 5; ++i) {
        if (c.watch[i].empty()) continue;
        out += std::string(w ? "," : ",\"watch\":{") + "\"" + kWatch[i] + "\":[";
        for (std::size_t k = 0; k < c.watch[i].size(); ++k) out += (k ? "," : "") + std::to_string(c.watch[i][k]);
        out += "]"; w = true;
    }
    if (w) out += "}";
    return out;
}

// Returns 0 on success, the type value for an unknown type block (header still valid), 256 on overrun.
int DecodeIfaceComp(std::vector<std::uint8_t> bytes, IfaceCompDef& c) {
    InputStream s(std::move(bytes));
    int ver = s.ReadUnsignedByte(); if (ver >= 0x80) ver -= 0x100;   // signed; -1 in old groups
    c.ver = ver;
    int tb  = s.ReadUnsignedByte();
    c.type = tb & 0x7F;
    if (tb & 0x80) s.ReadString();                    // optional dev name (unused live)
    c.contenttype = s.ReadUnsignedShort();
    c.x = s.ReadShort(); c.y = s.ReadShort();
    c.w = s.ReadShort(); c.h = s.ReadShort();
    int aw = s.ReadUnsignedByte(); if (aw >= 0x80) aw -= 0x100;      // aspect type bytes
    int ah = s.ReadUnsignedByte(); if (ah >= 0x80) ah -= 0x100;
    s.ReadByte(); s.ReadByte();
    if (aw == 4 || ah == 4) { s.ReadUnsignedShort(); s.ReadUnsignedShort(); }   // ratio sizing: the ratio, ahead of the parent
    int par = s.ReadUnsignedShort();
    c.parent = (par == 0xFFFF) ? -1 : par;
    c.hidden = (s.ReadUnsignedByte() & 1) != 0;       // bit 1 is another flag, set on shown components
    switch (c.type) {
    case 0:                                           // container
        c.scrollw = s.ReadUnsignedShort();
        { int sh = s.ReadUnsignedShort(); c.scrollh = sh & 0x7FFF; if (sh & 0x8000) s.ReadInt(); }
        if (ver == -1) s.ReadUnsignedByte();          // disable-hover bool
        if (ver >= 6)  s.ReadInt();
        if (ver == 6)  s.ReadInt();
        break;
    case 3:                                           // filled figure
        c.colour = s.ReadInt(); s.ReadUnsignedByte(); s.ReadByte();
        break;
    case 4:                                           // text
        s.ReadBigSmart();                             // font id
        if (ver >= 0) s.ReadUnsignedByte();
        c.text = s.ReadString();
        s.ReadUnsignedByte();                                        // unknown u8
        s.ReadUnsignedByte(); s.ReadUnsignedByte();                  // align h/v
        s.ReadUnsignedByte();                                        // shadow
        c.colour = s.ReadInt();                                      // colour
        s.ReadUnsignedByte();                                        // transparency
        if (ver >= 0) s.ReadUnsignedByte();                          // multiline
        break;
    case 5:                                           // sprite
        c.sprite = s.ReadInt();
        s.ReadUnsignedShort(); s.ReadUnsignedByte();                 // rotation, tiling
        s.ReadUnsignedByte(); s.ReadUnsignedByte();                  // transparency, border
        s.ReadInt(); s.ReadUnsignedByte(); s.ReadUnsignedByte();     // unknown, vflip, hflip
        c.colour = s.ReadInt();                                      // colour
        if (ver >= 0) s.ReadUnsignedByte();                          // clickmask
        if (ver >= 6) s.ReadInt();
        break;
    case 6: {                                         // model
        c.model = s.ReadBigSmart();
        int mode = s.ReadUnsignedByte();
        if (mode != 0) {
            s.ReadShort(); s.ReadShort();                            // translate x/y
            if (mode == 2) s.ReadShort();
            s.ReadUnsignedShort(); s.ReadUnsignedShort();            // rotate x/y
            s.ReadUnsignedShort(); s.ReadUnsignedShort();            // rotate z, zoom
        }
        s.ReadBigSmart();                                            // anim id
        if (aw != 0) s.ReadUnsignedShort();
        if (ah != 0) s.ReadUnsignedShort();
        break;
    }
    case 9:                                           // line
        s.ReadUnsignedByte(); s.ReadInt(); s.ReadUnsignedByte();
        break;
    // The newer widget types: the size of each block, measured against every component of the
    // type (the shared part then ends exactly at the record's end). A block with a text carries
    // it after a font and a flag byte.
    case 10: s.skip(41); c.text = s.ReadString(); s.skip(10); break;   // button
    case 11: s.skip(6); break;                                         // panel
    case 12: s.skip(36); c.text = s.ReadString(); s.skip(10); break;   // check: its label
    case 13: s.skip(42); c.text = s.ReadString(); s.skip(86); break;   // input: its empty text
    case 15: s.skip(10); break;                                        // grid
    case 16: s.skip(s.peek(s.offset() + 2) == 0 ? 238 : 188); break;   // list
    case 23: s.skip(22); c.text = s.ReadString(); s.skip(58); break;   // group box: its title
    case 14: case 17: case 18: case 19: case 20: case 21: case 22: case 24: case 26: case 27: case 28: case 29:
        return s.remaining() > 0 ? 0 : 256;           // types the client defines and no interface uses: block size not measured
    default:
        return s.remaining() > 0 ? c.type : 256;      // unknown type -> flag it
    }
    if (s.overran() || s.remaining() <= 0) return 256;
    DecodeIfaceTail(s, ver, c);
    return 0;
}

std::unordered_map<int, std::string> g_iface_defs_json;   // group id -> JSON (memoized)
}  // namespace

std::string IfaceGroupDefsJson(int group_id) {
    if (group_id < 0) return "{}";
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto hit = g_iface_defs_json.find(group_id);
    if (hit != g_iface_defs_json.end()) return hit->second;
    auto* index = g_store ? g_store->Get(kIndexInterfaces) : nullptr;
    if (!index || !index->ready()) return "{}";       // cache not open yet -> retry next call
    const auto& entries = index->ref().entries();
    std::string out = "{\"group\":" + std::to_string(group_id) + ",\"comps\":[";
    bool first = true;
    if (group_id < (int)entries.size()) {
        for (int fid : entries[group_id].valid_file_ids) {
            auto bytes = index->ReadFile(group_id, fid);
            if (bytes.empty()) continue;
            IfaceCompDef c;
            if (DecodeIfaceComp(std::move(bytes), c) == 256) continue;   // undecodable header
            out += first ? "{" : ",{"; first = false;
            out += "\"id\":" + std::to_string(fid) + ",\"t\":" + std::to_string(c.type) +
                   (IfaceTypeName(c.type) ? std::string(",\"tn\":\"") + IfaceTypeName(c.type) + "\"" : std::string()) +
                   ",\"par\":" + std::to_string(c.parent) +
                   ",\"x\":" + std::to_string(c.x) + ",\"y\":" + std::to_string(c.y) +
                   ",\"w\":" + std::to_string(c.w) + ",\"h\":" + std::to_string(c.h);
            if (c.contenttype) out += ",\"ct\":" + std::to_string(c.contenttype);
            if (c.hidden) out += ",\"hid\":1";
            if (!c.text.empty()) {
                out += ",\"text\":\"";
                for (char ch : c.text) {
                    if (ch == '"' || ch == '\\') out += '\\';
                    if ((unsigned char)ch >= 0x20) out += ch;
                }
                out += "\"";
            }
            if (c.sprite >= 0) out += ",\"sprite\":" + std::to_string(c.sprite);
            if (c.model  >= 0) out += ",\"model\":"  + std::to_string(c.model);
            if (c.scrollw || c.scrollh) out += ",\"sw\":" + std::to_string(c.scrollw) + ",\"sh\":" + std::to_string(c.scrollh);
            if (c.colour != -1) out += ",\"col\":" + std::to_string(c.colour);
            out += IfaceTailJson(c);
            out += "}";
        }
    }
    out += "]}";
    g_iface_defs_json[group_id] = out;
    return out;
}

namespace {
std::unordered_map<int, std::unordered_map<int, IfaceCompDefLite>> g_iface_defs_lite;   // group -> comp -> def
}
bool IfaceCompDefLookup(int group_id, int comp_id, IfaceCompDefLite& out) {
    if (group_id < 0 || comp_id < 0) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto git = g_iface_defs_lite.find(group_id);
    if (git == g_iface_defs_lite.end()) {
        auto* index = g_store ? g_store->Get(kIndexInterfaces) : nullptr;
        if (!index || !index->ready()) return false;      // cache not open yet -> retry next call
        std::unordered_map<int, IfaceCompDefLite> m;
        const auto& entries = index->ref().entries();
        if (group_id < (int)entries.size()) {
            for (int fid : entries[group_id].valid_file_ids) {
                auto bytes = index->ReadFile(group_id, fid);
                if (bytes.empty()) continue;
                IfaceCompDef d;
                if (DecodeIfaceComp(std::move(bytes), d) == 256) continue;
                IfaceCompDefLite l; l.type = d.type; l.hidden = d.hidden; l.parent = d.parent; l.sprite = d.sprite; l.colour = d.colour;
                m[fid] = l;
            }
        }
        git = g_iface_defs_lite.emplace(group_id, std::move(m)).first;
    }
    auto it = git->second.find(comp_id);
    if (it == git->second.end()) return false;
    out = it->second;
    return true;
}

#include "OverlayTexColours.h"

// Underlay (archive 1) / overlay (archive 4) colour from CONFIGS -> 0xRRGGBB or -1. opcode 1 = primary RGB,
// 7 = secondary, 13 = ternary; fall through in that order. Caller holds g_mu. Cached.
std::unordered_map<int, int> g_config_colour_cache;   // under g_mu; cleared on cache update
static int ConfigColourLocked(int archive, int id) {
    if (id < 0) return -1;
    auto& cache = g_config_colour_cache;
    int key = (archive << 24) | id;
    auto hit = cache.find(key);
    if (hit != cache.end()) return hit->second;
    int col = -1, col2 = -1, col3 = -1;
    int material = -1;                                                            // overlay op 3 = material id
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (index && index->ready()) {
        auto bytes = index->ReadFile(archive, id);
        if (!bytes.empty()) {
            InputStream s(std::move(bytes));
            while (s.remaining() > 0) {
                int op = s.ReadUnsignedByte();
                if (op == 0) break;
                else if (op == 1)  { int r = s.ReadUnsignedByte(), g = s.ReadUnsignedByte(), b = s.ReadUnsignedByte(); col  = (r << 16) | (g << 8) | b; }
                else if (op == 7)  { int r = s.ReadUnsignedByte(), g = s.ReadUnsignedByte(), b = s.ReadUnsignedByte(); col2 = (r << 16) | (g << 8) | b; }   // secondary RGB
                else if (op == 13) { int r = s.ReadUnsignedByte(), g = s.ReadUnsignedByte(), b = s.ReadUnsignedByte(); col3 = (r << 16) | (g << 8) | b; }   // ternary RGB
                // Material opcode differs per archive: overlays (4) material at 3, scale at 9; underlays (1) material at 2, scale at 3.
                else if (op == 3)  { int v = s.ReadUnsignedShort(); if (archive == 4) material = v; }
                else if (op == 2)  { int v = s.ReadUnsignedShort(); if (archive == 1) material = v; }
                else if (op == 9)  s.ReadUnsignedShort();                          // texture scale
                else if (op == 11 || op == 14 || op == 16) s.ReadUnsignedByte();  // u8 fields
                else if (op == 4 || op == 5 || op == 8 || op == 10 || op == 12) { /* bool flag, no payload */ }
                else { probe::unknown(probe::kUnkColour, op); break; }           // unknown opcode -> length unknown, stop
            }
        }
    }
    if (archive == 4 && material >= 0) {
        int flat = (col2 >= 0) ? col2 : (col >= 0) ? col : col3;
        if (flat == 0xFF00FF) flat = -1;
        bool neutral = false;
        if (flat >= 0) {
            int r = (flat >> 16) & 0xff, g = (flat >> 8) & 0xff, b = flat & 0xff;
            int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
            int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
            neutral = (mx - mn) <= 12;
        }
        if (flat < 0 || neutral) {
            int lo = 0, hi = kOverlayMatCount - 1, found = -1;
            while (lo <= hi) { int mid = (lo + hi) / 2;
                if (kOverlayMatIds[mid] == material) { found = mid; break; }
                if (kOverlayMatIds[mid] < material) lo = mid + 1; else hi = mid - 1; }
            if (found >= 0 && kOverlayMatCols[found] != 0) { cache[key] = kOverlayMatCols[found]; return kOverlayMatCols[found]; }
        }
    }
    int out = (archive == 4) ? ((col2 >= 0) ? col2 : (col >= 0) ? col : col3)
                             : ((col >= 0) ? col : (col2 >= 0) ? col2 : col3);
    cache[key] = out;
    return out;
}

static std::string Base64Std(const std::vector<unsigned char>& d) {
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out; out.reserve((d.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 3 <= d.size(); i += 3) {
        unsigned v = (d[i] << 16) | (d[i + 1] << 8) | d[i + 2];
        out += T[(v >> 18) & 63]; out += T[(v >> 12) & 63]; out += T[(v >> 6) & 63]; out += T[v & 63];
    }
    if (i < d.size()) {
        bool two = (i + 1 < d.size());
        unsigned v = (d[i] << 16) | (two ? (d[i + 1] << 8) : 0);
        out += T[(v >> 18) & 63]; out += T[(v >> 12) & 63];
        out += two ? T[(v >> 6) & 63] : '='; out += '=';
    }
    return out;
}

static void OverlayMaskLocal(int shape, int size, std::vector<unsigned char>& m) {
    for (auto& v : m) v = 0;
    auto set = [&](int x, int y0, int y1) {
        if (x < 0 || x >= size) return;
        if (y0 < 0) y0 = 0; if (y1 > size) y1 = size;
        for (int y = y0; y < y1; ++y) m[x * size + y] = 1;
    };
    int h = size / 2;
    switch (shape) {
        case 0: for (int x=0;x<size;++x) set(x,0,size); break;
        case 4: case 39: case 41: for (int x=0;x<size;++x) set(x,x,size); break;
        case 5: case 36: case 42: for (int x=0;x<size;++x) set(x,0,size-x); break;
        case 6: case 37: case 43: for (int x=0;x<size;++x) set(x,0,x); break;
        case 7: case 38: case 40: for (int x=0;x<size;++x) set(x,size-x,size); break;
        case 8:  for (int x=0;x<h;++x) set(x,0,size-2*x); break;
        case 9:  for (int x=0;x<size;++x) set(x,0,x/2); break;
        case 10: for (int x=h;x<size;++x) set(x,size-2*(x-h),size); break;
        case 11: for (int x=0;x<size;++x) set(x,(x+size)/2,size); break;
        case 12: for (int x=h;x<size;++x) set(x,0,2*x-size); break;
        case 13: for (int x=0;x<size;++x) set(x,size-1-(x/2),size); break;
        case 14: for (int x=0;x<h;++x) set(x,2*x,size); break;
        case 15: for (int x=0;x<size;++x) set(x,0,(size-x)/2); break;
        case 16: for (int x=0;x<size;++x) set(x,size-2*x,size); break;
        case 17: for (int x=0;x<size;++x) set(x,x/2,size); break;
        case 18: for (int x=0;x<size;++x) set(x,0,2*(size-x)); break;
        case 19: for (int x=0;x<size;++x) set(x,0,(x+size)/2); break;
        case 20: for (int x=0;x<size;++x) set(x,2*x-size,size); break;
        case 21: for (int x=0;x<size;++x) set(x,0,size-1-(x/2)); break;
        case 22: for (int x=0;x<size;++x) set(x,0,2*x); break;
        case 23: for (int x=0;x<size;++x) set(x,(size-x)/2,size); break;
        case 24: for (int x=0;x<h;++x) set(x,0,size); break;
        case 25: for (int x=0;x<size;++x) set(x,0,h); break;
        case 26: for (int x=h;x<size;++x) set(x,0,size); break;
        case 27: for (int x=0;x<size;++x) set(x,h,size); break;
        case 28: for (int x=0;x<h;++x) set(x,h+x,size); break;
        case 29: for (int x=0;x<h;++x) set(x,0,h-x); break;
        case 30: for (int x=h;x<size;++x) set(x,0,x-h); break;
        case 31: for (int x=h;x<size;++x) set(x,size+h-x,size); break;
        case 32: case 45: for (int x=0;x<size;++x) set(x,0,h+x); break;
        case 33: case 46: for (int x=0;x<size;++x) set(x,h-x,size); break;
        case 34: case 47: for (int x=0;x<size;++x) set(x,x-h,size); break;
        case 35: case 44: for (int x=0;x<size;++x) set(x,0,size+h-x); break;
        default: for (int x=0;x<size;++x) set(x,0,size); break;   // unknown -> full overlay
    }
}

static const std::vector<LocPlacement>& RegionLocationsLocked(int region_x, int region_y);

// Wall pixels for loc type 0 (one edge), 2 (L of two edges), 9 (diagonal) at a rotation; tile-local (a,b) into out.
static void WallLine(int ty, int rot, int size, std::vector<std::pair<int, int>>& out) {
    out.clear();
    int q = size / 4; if (q < 1) q = 1;
    int q3 = size - q;
    int e = size / 8; if (e < 1) e = 1;
    auto add = [&](int x, int y0, int y1) {
        if (x < 0 || x >= size) return;
        if (y0 < 0) y0 = 0; if (y1 > size) y1 = size;
        for (int y = y0; y < y1; ++y) out.push_back({ x, y });
    };
    if (ty == 0) {
        if (rot == 0)      for (int x = 0;  x < q;    ++x) add(x, 0, size);
        else if (rot == 1) for (int x = 0;  x < size; ++x) add(x, 0, q);
        else if (rot == 2) for (int x = q3; x < size; ++x) add(x, 0, size);
        else               for (int x = 0;  x < size; ++x) add(x, q3, size);
    } else if (ty == 2) {
        if (rot == 0)      for (int x = 0; x < size; ++x) add(x, 0, x < q  ? size : q);
        else if (rot == 1) for (int x = 0; x < size; ++x) add(x, 0, x < q3 ? q : size);
        else if (rot == 2) for (int x = 0; x < size; ++x) add(x, x < q3 ? q3 : 0, size);
        else               for (int x = 0; x < size; ++x) add(x, x < q  ? 0 : q3, size);
    } else if (ty == 9) {
        if (rot == 0 || rot == 2) for (int x = 0; x < size; ++x) { int base = size - x; add(x, base - e, base + e); }
        else                      for (int x = 0; x < size; ++x) {                       add(x, x - e,    x + e); }
    }
}

std::vector<std::vector<std::uint8_t>> SoundOggChunks(int index_id, int sound_id) {
    std::shared_ptr<Store> store;           // keeps idx alive if a cache reset lands mid-read
    SqliteIndexFile* idx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureInit();
        store = g_store;
        idx = store ? store->Get(index_id) : nullptr;
    }
    if (!idx) return {};
    auto raw = idx->ReadRawArchive(sound_id);
    if (raw.empty()) return {};
    auto bytes = Decompress(raw);
    if (bytes.empty()) return {};
    JagaInfo j = ParseJaga(bytes);
    if (!j.ok) return {};

    std::vector<std::vector<std::uint8_t>> out;
    std::size_t pos = j.ogg_off;
    for (std::uint32_t c = 0; c < j.chunks && c < j.lens.size() && pos < bytes.size(); ++c) {
        const std::size_t len = j.lens[c];
        if (!len || pos + len > bytes.size()) break;
        out.emplace_back(bytes.begin() + (std::ptrdiff_t)pos,
                         bytes.begin() + (std::ptrdiff_t)(pos + len));
        pos += len;
    }
    if (out.empty() && j.ogg_off < bytes.size())
        out.emplace_back(bytes.begin() + (std::ptrdiff_t)j.ogg_off, bytes.end());
    return out;
}

std::vector<std::uint8_t> SoundOgg(int index_id, int sound_id) {
    std::shared_ptr<Store> store;           // keeps idx alive if a cache reset lands mid-read
    SqliteIndexFile* idx = nullptr;          // same reasoning as SoundListJson: do not hold
    {                                        // g_mu across the read + inflate
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureInit();
        store = g_store;
        idx = store ? store->Get(index_id) : nullptr;
    }
    if (!idx) return {};
    auto raw = idx->ReadRawArchive(sound_id);
    if (raw.empty()) return {};
    auto bytes = Decompress(raw);   // audio indexes use the NXT "ZL" wrapper, not the
    if (bytes.empty()) return {};
    JagaInfo j = ParseJaga(bytes);
    if (!j.ok) return {};
    return std::vector<std::uint8_t>(bytes.begin() + (std::ptrdiff_t)j.ogg_off, bytes.end());
}

std::string SoundListJson(int index_id, int start_id, int limit) {
    if (limit < 1) limit = 1;
    if (limit > 512) limit = 512;
    // Hold g_mu only to resolve the index: the scan inflates many archives and g_mu is shared with per-frame lookups.
    // The Store reference keeps idx alive if a cache reset lands during the scan.
    std::shared_ptr<Store> store;
    SqliteIndexFile* idx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureInit();
        store = g_store;
        idx = store ? store->Get(index_id) : nullptr;
    }
    if (!idx) return "[]";
    const auto ids = idx->ArchiveIdsFrom(start_id, limit);
    std::string out = "[";
    int emitted = 0;
    for (int id : ids) {
        auto raw = idx->ReadRawArchive(id);
        if (raw.empty()) continue;
        auto bytes = Decompress(raw);   // audio indexes use the NXT "ZL" wrapper, not the
        JagaInfo j2 = ParseJaga(bytes);
        if (!j2.ok) continue;
        char buf[192];
        std::snprintf(buf, sizeof(buf),
                      "%s{\"id\":%d,\"rate\":%u,\"ch\":%u,\"ms\":%u,\"bytes\":%u}",
                      emitted ? "," : "", id, j2.rate, j2.channels,
                      j2.rate ? (unsigned)((std::uint64_t)j2.samples * 1000ull / j2.rate) : 0u,
                      (unsigned)(bytes.size() - j2.ogg_off));
        out += buf;
        ++emitted;
    }
    out += "]";
    return out;
}

namespace {
struct MapWinCacheEntry { int cx, cy, plane, half, ts, want; std::string json; };
std::deque<MapWinCacheEntry> g_mapWinCache;      // most-recent first; guarded by g_mu
constexpr std::size_t kMapWinCacheMax = 48;   // a zoomed-out viewport spans dozens of chunks; 3 never hit
}  // namespace

std::string ClueSearchTargetJson(int x, int y, int plane) {
    if (x <= 0 || y <= 0 || plane < 0 || plane > 3) return "{}";
    struct Best { int id = -1; std::string name, action; int dx = 1, dy = 1; int rank = 99; };
    Best best;
    for (int rgx = (x - 4) >> 6; rgx <= ((x + 4) >> 6); ++rgx) {
        for (int rgy = (y - 4) >> 6; rgy <= ((y + 4) >> 6); ++rgy) {
            for (const auto& p : RegionLocations(rgx, rgy)) {
                if (p.plane != plane || p.id < 0) continue;
                LocMeta m = GetLoc(p.id);
                if (m.name.empty()) continue;
                int dx = m.dim_x < 1 ? 1 : m.dim_x, dy = m.dim_y < 1 ? 1 : m.dim_y;
                if (p.rotation == 1 || p.rotation == 3) { int t = dx; dx = dy; dy = t; }
                const int gx = rgx * 64 + p.x, gy = rgy * 64 + p.y;
                if (x < gx || x >= gx + dx || y < gy || y >= gy + dy) continue;
                for (std::size_t a = 0; a < m.actions.size(); ++a) {
                    const std::string& act = m.actions[a];
                    int rank = (act == "Search") ? 0 : (act == "Open") ? 1 : 99;
                    if (rank >= best.rank) continue;
                    best.rank = rank; best.id = p.id; best.name = m.name;
                    best.action = act; best.dx = dx; best.dy = dy;
                }
            }
        }
    }
    if (best.id < 0) return "{}";
    auto esc = [](const std::string& in) {          // same inline escaping the other producers use
        std::string o;
        o.reserve(in.size() + 8);
        for (char c : in) {
            if (c == '"' || c == '\\') o.push_back('\\');
            o.push_back(c);
        }
        return o;
    };
    std::string out = "{\"id\":" + std::to_string(best.id);
    out += ",\"name\":\"" + esc(best.name) + "\"";
    out += ",\"action\":\"" + esc(best.action) + "\"";
    out += ",\"dx\":" + std::to_string(best.dx) + ",\"dy\":" + std::to_string(best.dy) + "}";
    return out;
}

std::string MapWindowJson(int cx, int cy, int plane, int half, int ts, int want) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    if (want <= 0) want = 15;
    if (plane < 0 || plane > 3) plane = 0;
    if (half < 8 || half > 384) half = 40;       // tiles each side of the centre (panel-controlled zoom)
    if (ts < 2 || ts > 32) ts = 6;               // px per tile (32 = ~3x zoom before upscaling)
    if (ts & 1) ++ts;                            // even keeps the tile-shape split exact
    constexpr int kMaxW = 4096;
    while (2 * half * ts > kMaxW && ts > 2) ts -= 2;
    while (2 * half * ts > kMaxW && half > 8) --half;
    if (2 * half * ts > kMaxW) return "{}";
    for (std::size_t i = 0; i < g_mapWinCache.size(); ++i) {
        const auto& e = g_mapWinCache[i];
        if (e.cx == cx && e.cy == cy && e.plane == plane && e.half == half && e.ts == ts && e.want == want) {
            if (i == 0) return e.json;
            MapWinCacheEntry tmp = e;
            g_mapWinCache.erase(g_mapWinCache.begin() + (std::ptrdiff_t)i);
            g_mapWinCache.push_front(tmp);
            return g_mapWinCache.front().json;
        }
    }
    const int HALF = half, TS = ts;
    const int WT = 2 * HALF, W = WT * TS;
    constexpr int kMapVoidCol = 0x0B0D12;
    std::vector<unsigned char> rgba((size_t)W * W * 4);
    for (std::size_t p = 0; p < rgba.size(); p += 4) {
        rgba[p]     = (kMapVoidCol >> 16) & 0xff;
        rgba[p + 1] = (kMapVoidCol >> 8) & 0xff;
        rgba[p + 2] = kMapVoidCol & 0xff;
        rgba[p + 3] = 255;
    }

    // Bridge flag (settings bit 0x2 on plane 1) lifts the column: the tile seen on plane p is stored at p+1.
    auto effPlaneAt = [&](int gx, int gy) -> int {
        if (plane >= 3 || gx < 0 || gy < 0 || gx > 16383 || gy > 16383) return plane;
        const auto& s = RegionTilesLocked(gx >> 6, gy >> 6).settings;
        if (s.empty()) return plane;
        return (s[(std::size_t)(64 + (gx & 63)) * 64 + (gy & 63)] & 0x2) ? plane + 1 : plane;
    };
    // Underlay always draws; an overlay only if it resolves to a colour (42/43 are the 0xFF00FF "no ground" markers).
    auto drawableTile = [&](int u, int o) -> bool {
        if (u >= 1) return true;
        if (o < 1)  return false;
        const int c = ConfigColourLocked(4, o - 1);
        if (c == 0xFF00FF) return false;                  // transparent overlay = a hole
        if (o == 112 && c == 0xFFFFFF) return true;       // ocean is remapped to blue, not dropped
        return c >= 0;
    };
    auto groundHoleAt = [&](const MapTileData& td, int gx, int gy) -> bool {
        const std::size_t b0 = (std::size_t)(gx & 63) * 64 + (gy & 63);
        return (td.underlay[b0] >= 1 || td.overlay[b0] >= 1) &&
               !drawableTile(td.underlay[b0], td.overlay[b0]);
    };
    // Highest plane 1..3 flagged "ground map" (settings bit 0x8) with real ground, 0 if none. Locs on any plane
    auto promoPlaneAt = [&](int gx, int gy) -> int {
        if (plane != 0 || gx < 0 || gy < 0 || gx > 16383 || gy > 16383) return 0;
        const MapTileData& td = RegionTilesLocked(gx >> 6, gy >> 6);
        if (td.settings.empty() || td.underlay.empty()) return 0;
        if (groundHoleAt(td, gx, gy)) return 0;      // terrain won't promote here, so nor may locs
        for (int p = 3; p >= 1; --p) {
            std::size_t i2 = (std::size_t)(p * 64 + (gx & 63)) * 64 + (gy & 63);
            if (!(td.settings[i2] & 0x8)) continue;
            if (!drawableTile(td.underlay[i2], td.overlay[i2])) continue;
            return p;
        }
        return 0;
    };
    auto tileAt = [&](int gx, int gy, int& ul, int& ov, int& sh) {
        ul = ov = sh = -1;
        if (gx < 0 || gy < 0 || gx > 16383 || gy > 16383) return;
        const MapTileData& td = RegionTilesLocked(gx >> 6, gy >> 6);
        if (td.underlay.empty()) return;
        int ep = effPlaneAt(gx, gy);
        int idx = (ep * 64 + (gx & 63)) * 64 + (gy & 63);
        ul = td.underlay[idx]; ov = td.overlay[idx]; sh = td.shape[idx];
        if (ep != plane && ul < 1 && ov < 1) {
            int b = (plane * 64 + (gx & 63)) * 64 + (gy & 63);
            ul = td.underlay[b]; ov = td.overlay[b]; sh = td.shape[b];
        }
        if (plane == 0 && !td.settings.empty() && !groundHoleAt(td, gx, gy)) {
            for (int p = 3; p >= 1; --p) {
                std::size_t i2 = (std::size_t)(p * 64 + (gx & 63)) * 64 + (gy & 63);
                if (!(td.settings[i2] & 0x8)) continue;
                if (!drawableTile(td.underlay[i2], td.overlay[i2])) continue;
                ul = td.underlay[i2]; ov = td.overlay[i2]; sh = td.shape[i2];
                break;
            }
        }
    };
    const int kNoH = -32768;                        // INT16_MIN sentinel = tile carried no height
    auto heightAt = [&](int gx, int gy) -> int {
        if (gx < 0 || gy < 0 || gx > 16383 || gy > 16383) return kNoH;
        const MapTileData& td = RegionTilesLocked(gx >> 6, gy >> 6);
        if (td.heights.empty()) return kNoH;
        return td.heights[(plane * 64 + (gx & 63)) * 64 + (gy & 63)];
    };
    auto shade = [](int col, double f) -> int {     // multiply the tile RGB by a light factor, clamped 0..255
        if (col < 0) return col;
        auto cl = [](double v){ int i = (int)(v + 0.5); return i < 0 ? 0 : (i > 255 ? 255 : i); };
        return (cl(((col >> 16) & 0xff) * f) << 16) | (cl(((col >> 8) & 0xff) * f) << 8) | cl((col & 0xff) * f);
    };
    const int UBR  = (TS >= 24) ? 1 : (TS >= 16) ? 2 : (TS >= 10) ? 3 : 4;
    const int UBLO = -UBR, UBHI = UBR + 1;
    const int PAD = 5, PW = WT + 2 * PAD;   // padding sized for the widest kernel; over-pad is free
    std::vector<int> rawR((size_t)PW * PW, 0), rawG((size_t)PW * PW, 0), rawB((size_t)PW * PW, 0);
    std::vector<unsigned char> rawM((size_t)PW * PW, 0);
    for (int px = 0; px < PW; ++px) for (int py = 0; py < PW; ++py) {
        int u, o, s; tileAt(cx - HALF - PAD + px, cy - HALF - PAD + py, u, o, s);
        if (u < 1) continue;
        int c = ConfigColourLocked(1, u - 1);
        if (c < 0 || c == 0xFF00FF) continue;      // magenta = not a real ground colour
        size_t i = (size_t)px * PW + py;
        rawR[i] = (c >> 16) & 0xff; rawG[i] = (c >> 8) & 0xff; rawB[i] = c & 0xff; rawM[i] = 1;
    }
    std::vector<int> hR((size_t)PW * PW, 0), hG((size_t)PW * PW, 0), hB((size_t)PW * PW, 0), hC((size_t)PW * PW, 0);
    for (int py = 0; py < PW; ++py) for (int px = 0; px < PW; ++px) {
        int sR = 0, sG = 0, sB = 0, sC = 0;
        for (int dx = UBLO; dx <= UBHI; ++dx) { int qx = px + dx; if (qx < 0 || qx >= PW) continue;
            size_t j = (size_t)qx * PW + py; if (!rawM[j]) continue; sR += rawR[j]; sG += rawG[j]; sB += rawB[j]; ++sC; }
        size_t i = (size_t)px * PW + py; hR[i] = sR; hG[i] = sG; hB[i] = sB; hC[i] = sC;
    }
    const int BW = WT + 2;
    std::vector<int> blendUl((size_t)BW * BW, -1);
    for (int wx = -1; wx <= WT; ++wx) for (int wy = -1; wy <= WT; ++wy) {
        int px = wx + PAD, py = wy + PAD, sR = 0, sG = 0, sB = 0, sC = 0;
        for (int dz = UBLO; dz <= UBHI; ++dz) { int qy = py + dz; if (qy < 0 || qy >= PW) continue;
            size_t j = (size_t)px * PW + qy; sR += hR[j]; sG += hG[j]; sB += hB[j]; sC += hC[j]; }
        if (sC > 0) blendUl[(size_t)(wx + 1) * BW + (wy + 1)] = ((sR / sC) << 16) | ((sG / sC) << 8) | (sB / sC);
    }
    std::vector<float> shadeF((size_t)BW * BW, 1.0f);
    for (int wx = -1; wx <= WT; ++wx) for (int wy = -1; wy <= WT; ++wy) {
        int gx = cx - HALF + wx, gy = cy - HALF + wy;
        int hc = heightAt(gx, gy);
        if (hc == kNoH) continue;
        int hE = heightAt(gx + 1, gy), hW = heightAt(gx - 1, gy), hN = heightAt(gx, gy + 1), hS = heightAt(gx, gy - 1);
        int dxh = (hE != kNoH && hW != kNoH) ? (hE - hW) : 0;
        int dyh = (hN != kNoH && hS != kNoH) ? (hN - hS) : 0;
        double d = 0.014 * (double)(dxh - dyh);
        if (d < -0.18) d = -0.18; else if (d > 0.18) d = 0.18;
        shadeF[(size_t)(wx + 1) * BW + (wy + 1)] = (float)(1.0 + d);
    }
    auto sampleShade = [&](int wx, int wy, int a, int bb, double lo, double hi) -> double {
        double u = wx + (a + 0.5) / (double)TS - 0.5;
        double v = wy + 1.0 - (bb + 0.5) / (double)TS - 0.5;
        int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
        double fx = u - x0, fy = v - y0, acc = 0, wsum = 0;
        for (int dy2 = 0; dy2 < 2; ++dy2) for (int dx2 = 0; dx2 < 2; ++dx2) {
            double wgt = (dx2 ? fx : 1.0 - fx) * (dy2 ? fy : 1.0 - fy);
            if (wgt <= 0.0) continue;
            int tx = x0 + dx2, ty = y0 + dy2;
            if (tx < -1 || tx > WT || ty < -1 || ty > WT) continue;
            acc += wgt * shadeF[(size_t)(tx + 1) * BW + (ty + 1)];
            wsum += wgt;
        }
        if (wsum <= 0.0) return 1.0;
        double f = acc / wsum;
        return f < lo ? lo : (f > hi ? hi : f);
    };
    auto dither = [](int tx, int ty, int a, int bb) -> int {
        unsigned h = (unsigned)tx * 73856093u ^ (unsigned)ty * 19349663u
                   ^ (unsigned)a * 83492791u ^ (unsigned)bb * 2971215073u;
        h ^= h >> 13; h *= 1274126177u; h ^= h >> 16;
        return (int)(h % 5) - 2;                       // -2..+2 per channel
    };
    auto jitter = [](int col, int d) -> int {
        if (col < 0 || !d) return col;
        auto cl = [](int q) { return q < 0 ? 0 : (q > 255 ? 255 : q); };
        return (cl(((col >> 16) & 0xff) + d) << 16) | (cl(((col >> 8) & 0xff) + d) << 8)
             | cl((col & 0xff) + d);
    };
    auto sampleUl = [&](int wx, int wy, int a, int bb) -> int {
        double u = wx + (a + 0.5) / (double)TS - 0.5;
        double v = wy + 1.0 - (bb + 0.5) / (double)TS - 0.5;   // bb runs south; v is in world-y tile units
        int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
        double fx = u - x0, fy = v - y0;
        double r = 0, g = 0, b = 0, wsum = 0;
        for (int dy2 = 0; dy2 < 2; ++dy2) for (int dx2 = 0; dx2 < 2; ++dx2) {
            double wgt = (dx2 ? fx : 1.0 - fx) * (dy2 ? fy : 1.0 - fy);
            if (wgt <= 0.0) continue;
            int tx = x0 + dx2, ty = y0 + dy2;
            if (tx < -1 || tx > WT || ty < -1 || ty > WT) continue;
            int cc = blendUl[(size_t)(tx + 1) * BW + (ty + 1)];
            if (cc < 0) continue;
            double ff = shadeF[(size_t)(tx + 1) * BW + (ty + 1)];
            r += wgt * ((cc >> 16) & 0xff) * ff; g += wgt * ((cc >> 8) & 0xff) * ff; b += wgt * (cc & 0xff) * ff;
            wsum += wgt;
        }
        if (wsum <= 0.0) return -1;
        auto cl = [](double q) { int i = (int)(q + 0.5); return i < 0 ? 0 : (i > 255 ? 255 : i); };
        return (cl(r / wsum) << 16) | (cl(g / wsum) << 8) | cl(b / wsum);
    };
    // Shoreline softening: water pixels bilinear-sample a water/land field. waterCol (1-tile ring) = shaded water colour
    // or -1; water = ocean overlay 112 or a blue-dominant overlay colour (heuristic).
    std::vector<int> waterCol((size_t)BW * BW, -1);
    if (TS >= 4) {
        for (int wx = -1; wx <= WT; ++wx) for (int wy = -1; wy <= WT; ++wy) {
            int gx = cx - HALF + wx, gy = cy - HALF + wy;
            int ul, ov, sh; tileAt(gx, gy, ul, ov, sh);
            if (ov < 1) continue;
            int oc = ConfigColourLocked(4, ov - 1);
            if (oc == 0xFF00FF) oc = -1;
            if (ov == 112 && oc == 0xFFFFFF) oc = 0x3D4E63;
            if (oc < 0) continue;
            int rr = (oc >> 16) & 0xff, gg = (oc >> 8) & 0xff, bb2 = oc & 0xff;
            if (!(ov == 112 || (bb2 > rr + 20 && bb2 > gg + 10))) continue;
            waterCol[(size_t)(wx + 1) * BW + (wy + 1)] = oc;   // flat, like every overlay
        }
    }
    auto surfAt = [&](int tx, int ty) -> int {   // water colour on water tiles, else shaded ground blend
        int wc = waterCol[(size_t)(tx + 1) * BW + (ty + 1)];
        if (wc >= 0) return wc;
        int cc = blendUl[(size_t)(tx + 1) * BW + (ty + 1)];
        if (cc < 0) return -1;
        return shade(cc, shadeF[(size_t)(tx + 1) * BW + (ty + 1)]);
    };
    auto sampleSurf = [&](int wx, int wy, int a, int bb) -> int {
        double u = wx + (a + 0.5) / (double)TS - 0.5;
        double v = wy + 1.0 - (bb + 0.5) / (double)TS - 0.5;
        int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
        double fx = u - x0, fy = v - y0;
        double r = 0, g = 0, b = 0, wsum = 0;
        for (int dy2 = 0; dy2 < 2; ++dy2) for (int dx2 = 0; dx2 < 2; ++dx2) {
            double wgt = (dx2 ? fx : 1.0 - fx) * (dy2 ? fy : 1.0 - fy);
            if (wgt <= 0.0) continue;
            int tx = x0 + dx2, ty = y0 + dy2;
            if (tx < -1 || tx > WT || ty < -1 || ty > WT) continue;
            int cc = surfAt(tx, ty);
            if (cc < 0) continue;
            r += wgt * ((cc >> 16) & 0xff); g += wgt * ((cc >> 8) & 0xff); b += wgt * (cc & 0xff);
            wsum += wgt;
        }
        if (wsum <= 0.0) return -1;
        auto cl = [](double q) { int i = (int)(q + 0.5); return i < 0 ? 0 : (i > 255 ? 255 : i); };
        return (cl(r / wsum) << 16) | (cl(g / wsum) << 8) | cl(b / wsum);
    };

    std::vector<unsigned char> mask((size_t)TS * TS);
    bool any = false;
    for (int wx = 0; wx < WT; ++wx) {
        for (int wy = 0; wy < WT; ++wy) {
            int gx = cx - HALF + wx, gy = cy - HALF + wy;
            int ul, ov, sh; tileAt(gx, gy, ul, ov, sh);            // column-shifted tiles resolve to plane+1 inside tileAt
            bool deck = effPlaneAt(gx, gy) != plane && (ul >= 1 || ov >= 1);
            if (ul < 1 && ov < 1 && !deck) continue;               // no tile data and no shifted column -> genuine void
            int ucol = (ul >= 1) ? blendUl[(size_t)(wx + 1) * BW + (wy + 1)] : -1;
            int ocol = (ov >= 1) ? ConfigColourLocked(4, ov - 1) : -1;
            if (ocol == 0xFF00FF) ocol = -1;                       // magenta = transparent overlay
            if (ov == 112 && ocol == 0xFFFFFF) ocol = 0x3D4E63;    // ocean (white -> blue, per the game map)
            if (deck && ucol < 0 && ocol < 0) ucol = 0x6E5436;     // shifted tile with no colourable floor (plank piers) -> deck wood
            if (ucol < 0 && ocol < 0) continue;                    // authored void -> backdrop
            any = true;
            const double tf = shadeF[(size_t)(wx + 1) * BW + (wy + 1)];
            const bool smoothUl = (TS >= 8) && (ul >= 1);
            const bool tileWater = (TS >= 4) && waterCol[(size_t)(wx + 1) * BW + (wy + 1)] >= 0;
            int ucolFlat = (ucol >= 0) ? shade(ucol, tf) : -1;
            double ovHi = 1.07;
            if (ocol >= 0) {
                int mxc = (ocol >> 16) & 0xff;
                if (((ocol >> 8) & 0xff) > mxc) mxc = (ocol >> 8) & 0xff;
                if ((ocol & 0xff) > mxc) mxc = ocol & 0xff;
                if (mxc > 0) {
                    ovHi = 254.5 / (double)mxc;
                    if (ovHi > 1.07) ovHi = 1.07;
                    if (ovHi < 1.0)  ovHi = 1.0;
                }
            }
            int px0 = wx * TS, py0 = ((WT - 1) - wy) * TS;          // north-up tile origin
            bool useMask = (ocol >= 0);
            if (useMask) OverlayMaskLocal(sh < 0 ? 0 : sh, TS, mask);
            const bool detail = (TS >= 8);
            for (int a = 0; a < TS; ++a) {
                for (int bb = 0; bb < TS; ++bb) {
                    int col;
                    if (useMask && mask[a * TS + bb]) {
                        if (tileWater) { col = sampleSurf(wx, wy, a, bb); if (col < 0) col = ocol; }
                        else if (detail) {
                            col = shade(ocol, sampleShade(wx, wy, a, bb, 0.93, ovHi));
                        }
                        else col = ocol;
                    }
                    else if (smoothUl) { col = sampleUl(wx, wy, a, bb); if (col < 0) col = ucolFlat; }
                    else col = ucolFlat;
                    if (col < 0) col = (ucolFlat >= 0 ? ucolFlat : ocol);  // no holes inside a tile
                    if (col < 0) continue;
                    if (detail) col = jitter(col, dither(cx - HALF + wx, cy - HALF + wy, a, bb));
                    size_t p = ((size_t)(py0 + bb) * W + (px0 + a)) * 4;
                    rgba[p] = (col >> 16) & 0xff; rgba[p + 1] = (col >> 8) & 0xff; rgba[p + 2] = col & 0xff; rgba[p + 3] = 255;
                }
            }
        }
    }
    if (plane < 3) {
        std::vector<unsigned char> umask((size_t)TS * TS);
        for (int up = plane + 1; up <= 3; ++up) {
            for (int wx = 0; wx < WT; ++wx) {
                for (int wy = 0; wy < WT; ++wy) {
                    int gx = cx - HALF + wx, gy = cy - HALF + wy;
                    if (gx < 0 || gy < 0 || gx > 16383 || gy > 16383) continue;
                    const MapTileData& td = RegionTilesLocked(gx >> 6, gy >> 6);
                    if (td.overlay.empty()) continue;
                    int uix = (up * 64 + (gx & 63)) * 64 + (gy & 63);
                    int uo = td.overlay[uix];
                    if (uo < 1) continue;
                    int c = ConfigColourLocked(4, uo - 1);
                    if (c < 0 || c == 0xFF00FF) continue;
                    int ush = td.shape[uix];
                    OverlayMaskLocal(ush < 0 ? 0 : ush, TS, umask);
                    int px0 = wx * TS, py0 = ((WT - 1) - wy) * TS;
                    for (int a = 0; a < TS; ++a) for (int bb = 0; bb < TS; ++bb) {
                        if (!umask[a * TS + bb]) continue;
                        size_t p = ((size_t)(py0 + bb) * W + (px0 + a)) * 4;
                        rgba[p] = (c >> 16) & 0xff; rgba[p + 1] = (c >> 8) & 0xff; rgba[p + 2] = c & 0xff; rgba[p + 3] = 255;
                    }
                    any = true;
                }
            }
        }
    }
    std::vector<unsigned char> objsOut;   // objects layer: scenery footprints (wtx u16, wty u16, dx u8, dy u8, id u32) for the toggleable client overlay
    // Map element pins: (wtx u16, wty u16, maplabel id u16, loc id u32) LE, 10 bytes each. Per-element data
    std::vector<unsigned char> iconsOut;
    {
        EnsureMapscenesLocked();
        std::vector<std::pair<int, int>> wl;
        int rloX = (cx - HALF) >> 6, rhiX = (cx + HALF - 1) >> 6;
        int rloY = (cy - HALF) >> 6, rhiY = (cy + HALF - 1) >> 6;
        for (int rgx = rloX; rgx <= rhiX; ++rgx) {
            for (int rgy = rloY; rgy <= rhiY; ++rgy) {
                const auto& locs = RegionLocationsLocked(rgx, rgy);
                for (const auto& p : locs) {
                    int gx = rgx * 64 + p.x, gy = rgy * 64 + p.y;
                    {
                        int mfAny = LocMapFunctionLocked(p.id);
                        if (mfAny >= 0) {
                            int wtxA = gx - (cx - HALF), wtyA = gy - (cy - HALF);
                            if (wtxA >= 0 && wtxA < WT && wtyA >= 0 && wtyA < WT) {
                                iconsOut.push_back((unsigned char)(wtxA & 0xff)); iconsOut.push_back((unsigned char)((wtxA >> 8) & 0xff));
                                iconsOut.push_back((unsigned char)(wtyA & 0xff)); iconsOut.push_back((unsigned char)((wtyA >> 8) & 0xff));
                                iconsOut.push_back((unsigned char)(mfAny & 0xff)); iconsOut.push_back((unsigned char)((mfAny >> 8) & 0xff));
                                unsigned lid = (unsigned)p.id;
                                iconsOut.push_back((unsigned char)(lid & 0xff)); iconsOut.push_back((unsigned char)((lid >> 8) & 0xff));
                                iconsOut.push_back((unsigned char)((lid >> 16) & 0xff)); iconsOut.push_back((unsigned char)((lid >> 24) & 0xff));
                            }
                            continue;   // an element replaces the wall, on any plane
                        }
                    }
                    if (p.plane != plane
                        && !(p.plane == plane + 1 && effPlaneAt(gx, gy) != plane)
                        && !(plane == 0 && p.plane >= 1 && p.plane <= promoPlaneAt(gx, gy))) continue;
                    int wtx = gx - (cx - HALF), wty = gy - (cy - HALF);
                    if (wtx < 0 || wtx >= WT || wty < 0 || wty >= WT) continue;
                    int px0 = wtx * TS, py0 = ((WT - 1) - wty) * TS;
                    if (p.type == 10 || p.type == 11 || p.type == 22) {   // scenery / ground deco -> objects overlay footprint
                        LocClip lc = LocClipLocked(p.id);
                        int odx = lc.dim_x, ody = lc.dim_y;
                        if (p.rotation == 1 || p.rotation == 3) { int t = odx; odx = ody; ody = t; }
                        objsOut.push_back((unsigned char)(wtx & 0xff)); objsOut.push_back((unsigned char)((wtx >> 8) & 0xff));
                        objsOut.push_back((unsigned char)(wty & 0xff)); objsOut.push_back((unsigned char)((wty >> 8) & 0xff));
                        objsOut.push_back((unsigned char)(odx > 255 ? 255 : odx)); objsOut.push_back((unsigned char)(ody > 255 ? 255 : ody));
                        unsigned oid = (unsigned)p.id;
                        objsOut.push_back((unsigned char)(oid & 0xff)); objsOut.push_back((unsigned char)((oid >> 8) & 0xff));
                        objsOut.push_back((unsigned char)((oid >> 16) & 0xff)); objsOut.push_back((unsigned char)((oid >> 24) & 0xff));
                    }
                    int ms = LocMapsceneLocked(p.id);
                    if (ms >= 0) {                                     // map-scene icon: composite, no wall
                        const MapsceneIcon& ic = MapsceneIconLocked(ms);
                        if (ic.w <= 0 || ic.h <= 0 || ic.rgba.empty()) continue;
                        int dw = ic.w * TS / 4, dh = ic.h * TS / 4;
                        if (dw < TS) dw = TS; if (dh < TS) dh = TS;
                        int maxpx = 5 * TS; if (dw > maxpx) dw = maxpx; if (dh > maxpx) dh = maxpx;
                        int ccx = px0 + TS / 2, ccy = py0 + TS / 2;    // tile centre (north-up)
                        int ix0 = ccx - dw / 2, iy0 = ccy - dh / 2;
                        for (int yy = 0; yy < dh; ++yy) {
                            int iy = iy0 + yy; if (iy < 0 || iy >= W) continue;
                            int sy = yy * ic.h / dh;
                            for (int xx = 0; xx < dw; ++xx) {
                                int ix = ix0 + xx; if (ix < 0 || ix >= W) continue;
                                const std::uint8_t* sp = &ic.rgba[((size_t)sy * ic.w + (xx * ic.w / dw)) * 4];
                                int a = sp[3]; if (a < 8) continue;
                                size_t pp = ((size_t)iy * W + ix) * 4;
                                rgba[pp]     = (std::uint8_t)((sp[0] * a + rgba[pp]     * (255 - a)) / 255);
                                rgba[pp + 1] = (std::uint8_t)((sp[1] * a + rgba[pp + 1] * (255 - a)) / 255);
                                rgba[pp + 2] = (std::uint8_t)((sp[2] * a + rgba[pp + 2] * (255 - a)) / 255);
                                rgba[pp + 3] = 255;
                            }
                        }
                        any = true;
                        continue;
                    }
                    if (p.type != 0 && p.type != 2 && p.type != 9) continue;
                    WallLine(p.type, p.rotation, TS, wl);
                    for (const auto& ab : wl) {
                        int ix = px0 + ab.first, iy = py0 + ab.second;
                        if (ix < 0 || ix >= W || iy < 0 || iy >= W) continue;
                        size_t pp = ((size_t)iy * W + ix) * 4;
                        rgba[pp] = 0xEC; rgba[pp + 1] = 0xEC; rgba[pp + 2] = 0xEC; rgba[pp + 3] = 255;
                    }
                    if (!wl.empty()) any = true;
                }
            }
        }
    }
    if (!any && objsOut.empty() && iconsOut.empty()) return "{}";
    std::vector<unsigned char> blkOut, nomove;
    if (want & 4) {
    blkOut.assign((std::size_t)WT * WT, 0);   // full-block 1/0 for the scan-tile walkability check
    nomove.assign((std::size_t)WT * WT, 0);   // FULL collision flag byte (block + N/E/S/W wall edges) for the walkability OVERLAY (mejrs nomove layer)
    for (int wx = 0; wx < WT; ++wx)
        for (int wy = 0; wy < WT; ++wy) {
            int gx = cx - HALF + wx, gy = cy - HALF + wy;
            if (gx < 0 || gy < 0 || gx > 16383 || gy > 16383) { blkOut[(std::size_t)wx * WT + wy] = 1; nomove[(std::size_t)wx * WT + wy] = kTileBlockFull; continue; }
            const auto& grid = RegionBlockedGridLocked(gx >> 6, gy >> 6);
            std::uint8_t f = grid[(plane * 64 + (gx & 63)) * 64 + (gy & 63)];
            blkOut[(std::size_t)wx * WT + wy] = (f & kTileBlockFull) ? 1 : 0;
            nomove[(std::size_t)wx * WT + wy] = f & (kTileBlockFull | kTileBlockN | kTileBlockS | kTileBlockE | kTileBlockW);
        }
    }
    std::string out = "{\"w\":" + std::to_string(W) + ",\"t\":" + std::to_string(TS) +
           ",\"h\":" + std::to_string(HALF) + ",\"wt\":" + std::to_string(WT) +
           ",\"cx\":" + std::to_string(cx) + ",\"cy\":" + std::to_string(cy) + ",\"p\":" + std::to_string(plane) +
           ",\"png\":\"" + ((any && (want & 1)) ? Base64Std(EncodePngRgb(rgba.data(), W, W)) : std::string()) +
           "\",\"blk\":\"" + ((want & 4) ? Base64Std(blkOut) : std::string()) +
           "\",\"nomove\":\"" + ((want & 4) ? Base64Std(nomove) : std::string()) +
           "\",\"objs\":\"" + ((want & 8) ? Base64Std(objsOut) : std::string()) +
           "\",\"icons\":\"" + ((want & 2) ? Base64Std(iconsOut) : std::string()) + "\"}";
    if (!g_region_retry_seen) {   // a region that could not be read just now is not drawn into the memo
        g_mapWinCache.push_front(MapWinCacheEntry{ cx, cy, plane, half, ts, want, out });
        while (g_mapWinCache.size() > kMapWinCacheMax) g_mapWinCache.pop_back();
    }
    return out;
}


namespace {

struct DecodedStruct {
    std::unordered_map<int, int>         ints;
    std::unordered_map<int, std::string> strs;
};

// opcode 249 = param block (count, then per param: type byte, 24-bit key, int or string). Any other opcode ends the record.
bool DecodeStructFile(std::vector<std::uint8_t> bytes, DecodedStruct& out) {
    if (bytes.empty()) return false;
    InputStream s(std::move(bytes));
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if (op != 249) { probe::unknown(probe::kUnkStruct, op); break; }   // unknown opcode -> stop, keep what we have
        int len = s.ReadUnsignedByte();
        for (int i = 0; i < len && s.remaining() > 0; ++i) {
            bool isStr = s.ReadUnsignedByte() == 1;
            int  key   = s.Read24BitInt();
            if (isStr) out.strs[key] = s.ReadString();
            else       out.ints[key] = s.ReadInt();
        }
    }
    return !out.ints.empty() || !out.strs.empty();
}

int BuffNameScore(const std::string& s) {
    int punct = 0;
    for (char c : s) if (c == '.' || c == ',' || c == '(' || c == ')' || c == '%') ++punct;
    return (int)s.size() + punct + ((int)s.size() > 40 ? 10 : 0);
}

std::string CleanBuffName(std::string name) {
    auto br = name.find("<br>");
    if (br != std::string::npos) name.resize(br);
    for (;;) {
        auto lt = name.find('<'); if (lt == std::string::npos) break;
        auto gt = name.find('>', lt); if (gt == std::string::npos) break;
        name.erase(lt, gt - lt + 1);
    }
    while (!name.empty() && (name.back() == ' ' || name.back() == '\t' ||
                            name.back() == '\r' || name.back() == '\n'))
        name.pop_back();
    static const std::string kActive = " Active";
    if (name.size() >= kActive.size() &&
        name.compare(name.size() - kActive.size(), kActive.size(), kActive) == 0) {
        name.resize(name.size() - kActive.size());
        while (!name.empty() && name.back() == ' ') name.pop_back();
    }
    return name;
}

std::string BuffItemName(int id) {
    if (id <= 0) return {};
    std::string n = ResolveLocked(id).name;
    if (n.empty() || n == "NoName") return {};
    if (n.size() >= 4 && n.back() == ')') {
        auto open = n.rfind(" (");
        if (open != std::string::npos) {
            bool digits = open + 2 < n.size();
            for (std::size_t i = open + 2; i + 1 < n.size(); ++i)
                if (!std::isdigit((unsigned char)n[i])) { digits = false; break; }
            if (digits) n.resize(open);
        }
    }
    static const std::string kActive = " Active";
    if (n.size() >= kActive.size() &&
        n.compare(n.size() - kActive.size(), kActive.size(), kActive) == 0)
        n.resize(n.size() - kActive.size());
    return n;
}

void LoadBuffNamesLocked() {
    if (g_buffs_loaded) return;
    auto* index = g_store ? g_store->Get(kIndexStructs) : nullptr;
    if (!index || !index->ready()) return;          // cache not open yet -> retry next call
    g_buffs_loaded = true;

    std::vector<DecodedStruct> structs;
    const auto& entries = index->ref().entries();
    for (int a = 0; a < (int)entries.size(); ++a) {
        for (int fid : entries[a].valid_file_ids) {
            DecodedStruct ds;
            if (DecodeStructFile(index->ReadFile(a, fid), ds))
                structs.push_back(std::move(ds));
        }
    }
    if (structs.empty()) return;

    struct Probe { const char* name; bool item; int bod; };
    static const Probe PROBES[] = {
        { "Bone Shield", false, 0 }, { "Life Points Boosted", false, 0 },
        { "Perfect Build", false, 0 }, { "Reprisal", false, 0 },
        { "Haunted", false, 1 }, { "Bleeding", false, 1 },
        { "Elder Overload Active", true, 0 }, { "Overload Active", true, 0 },
        { "Supreme Overload Active", true, 0 },
    };

    int nameKey = -1;
    std::unordered_map<int, bool> spriteKeyIsItem;          // key -> value is an item id
    std::vector<const DecodedStruct*> matchStructs;
    std::vector<const Probe*>         matchProbes;
    for (const auto& s : structs) {
        const Probe* hit = nullptr; int candName = -1;
        for (const auto& kv : s.strs) {
            for (const auto& p : PROBES)
                if (kv.second == p.name) { hit = &p; candName = kv.first; break; }
            if (hit) break;
        }
        if (!hit) continue;
        int candSprite = -1, best = 0;
        for (const auto& kv : s.ints)
            if (kv.second > best && kv.second >= 100 && kv.second <= 200000) {
                best = kv.second; candSprite = kv.first;
            }
        if (candSprite < 0) continue;
        if (nameKey < 0) nameKey = candName;
        spriteKeyIsItem[candSprite] = hit->item;
        matchStructs.push_back(&s);
        matchProbes.push_back(hit);
    }
    if (nameKey < 0 || spriteKeyIsItem.empty()) return;

    int bodKey = -1;
    {
        std::unordered_set<int> cand;
        for (const auto& kv : matchStructs.front()->ints)
            if (kv.second == 0 || kv.second == 1) cand.insert(kv.first);
        for (std::size_t i = 0; i < matchStructs.size(); ++i) {
            if (matchProbes[i]->bod < 0) continue;
            for (auto it = cand.begin(); it != cand.end();) {
                auto p = matchStructs[i]->ints.find(*it);
                if (p == matchStructs[i]->ints.end() || p->second != matchProbes[i]->bod)
                    it = cand.erase(it);
                else ++it;
            }
        }
        for (const auto& kv : spriteKeyIsItem) cand.erase(kv.first);
        cand.erase(nameKey);
        if (!cand.empty()) bodKey = *cand.begin();
    }

    for (const auto& s : structs) {
        auto nit = s.strs.find(nameKey);
        if (nit == s.strs.end() || nit->second.empty()) continue;
        std::string fallback = CleanBuffName(nit->second);
        if (fallback.empty()) continue;
        int bod = 0;
        if (bodKey >= 0) { auto b = s.ints.find(bodKey); if (b != s.ints.end()) bod = b->second; }
        auto& target = (bod == 1) ? g_debuff_names : g_buff_names;
        for (const auto& kv : spriteKeyIsItem) {
            auto sp = s.ints.find(kv.first);
            if (sp == s.ints.end() || sp->second <= 0) continue;
            int id = sp->second;
            g_buff_icon_item[id] = kv.second;
            std::string name = kv.second ? BuffItemName(id) : std::string();
            if (name.empty()) name = fallback;
            auto ex = target.find(id);
            if (ex == target.end() || BuffNameScore(name) < BuffNameScore(ex->second))
                target[id] = std::move(name);
            // Kind: text-builder params 8110-8113 say whether the slot shows a
            // countdown timer, a count, a percentage, or a custom string.
            int kind = 0;
            { auto t = s.ints.find(8112); if (t != s.ints.end() && t->second) kind |= 1; }  // timer
            { auto t = s.ints.find(8110); if (t != s.ints.end() && t->second) kind |= 2; }  // count
            { auto t = s.ints.find(8111); if (t != s.ints.end() && t->second) kind |= 4; }  // count is %
            { auto t = s.ints.find(8113); if (t != s.ints.end() && t->second) kind |= 8; }  // custom string
            if (kind) g_buff_kind[id] |= kind;
        }
    }
}

std::string LookupBuffNameAdj(int id, const std::unordered_map<int, std::string>& m) {
    auto it = m.find(id);     if (it != m.end()) return it->second;
    it = m.find(id - 1);      if (it != m.end()) return it->second;
    it = m.find(id + 1);      if (it != m.end()) return it->second;
    return {};
}

}  // namespace

// Ability structs (index 22): param 2794 name, 2795 description, 2796 cooldown (0.6 s ticks), 2799 tier (1 basic, 2 threshold, 3 defensive, 4 ultimate, 5 special, 7 utility; cosmetic overrides carry none), 2802 ability/sprite id, 4650 unlock text.
// Cooldown-clock varc pairs come from CS2 script 6506 bytecode (js5-12), a switch over struct ids. Opcode ids are build-shuffled, so the parse relies on the stable footer ([6x u16 + u32 counts][switch block][u16 switch-block size]; switch block = u8 count, per switch u16 case count then (i32 value, u32 jump)) and on case bodies starting with two 6-byte varc-push ops [opcode u16][0x02 varc u16 BE 0x00]; pairs zip with the distinct jumps ascending, and more than a few excess bodies emits nothing.
// Pure: reads script 6506 through `idx` only, so the parse sweep can call it without g_mu.
std::unordered_map<int, std::pair<int, int>> AbilityCooldownVarcsFrom(SqliteIndexFile* idx) {
    std::unordered_map<int, std::pair<int, int>> out;
    if (!idx || !idx->ready()) return out;
    std::vector<std::uint8_t> d = idx->ReadFile(6506, 0);
    const std::size_t n = d.size();
    if (n < 64) return out;
    auto u16 = [&](std::size_t o) { return (int)((d[o] << 8) | d[o + 1]); };
    auto i32 = [&](std::size_t o) {
        return (int)(((std::uint32_t)d[o] << 24) | ((std::uint32_t)d[o + 1] << 16) |
                     ((std::uint32_t)d[o + 2] << 8) | d[o + 3]);
    };
    const std::size_t tlen = (std::size_t)u16(n - 2);
    if (tlen + 2 + 16 >= n) return out;
    const std::size_t ts = n - 2 - tlen;                 // switch-block start
    std::size_t o = ts;
    const int nsw = d[o++];
    if (nsw < 1 || nsw > 8) return out;
    std::vector<std::pair<int, int>> cases;              // (struct id, jump)
    for (int s = 0; s < nsw; ++s) {
        if (o + 2 > n - 2) return out;
        const int cc = u16(o); o += 2;
        if (cc < 1 || cc > 2048 || o + (std::size_t)cc * 8 > n - 2) return out;
        for (int c = 0; c < cc; ++c) { cases.push_back({ i32(o), i32(o + 4) }); o += 8; }
    }
    if (o != n - 2) return out;                          // must consume EXACTLY
    std::vector<int> jumps;
    for (const auto& cv : cases) jumps.push_back(cv.second);
    std::sort(jumps.begin(), jumps.end());
    jumps.erase(std::unique(jumps.begin(), jumps.end()), jumps.end());
    const std::size_t opend = ts - 16;                   // ops end before the count block
    std::vector<std::pair<int, int>> bodies;             // (varcA, varcB) in byte order
    for (std::size_t i = 1; i + 12 <= opend; ++i) {
        if (d[i + 2] != 0x02 || d[i + 5] != 0x00) continue;
        if (d[i + 8] != 0x02 || d[i + 11] != 0x00) continue;
        if (d[i] != d[i + 6] || d[i + 1] != d[i + 7]) continue;   // same push opcode
        const int a = u16(i + 3), b = u16(i + 9);
        if (!a || !b) continue;
        bodies.push_back({ a, b });
        i += 11;                                         // past this pair (++ makes 12)
    }
    if (bodies.size() < jumps.size()) return out;
    const std::size_t extra = bodies.size() - jumps.size();
    if (extra > 4) return out;                           // shape changed -> fail closed
    std::unordered_map<int, std::pair<int, int>> byJump;
    for (std::size_t k = 0; k < jumps.size(); ++k) byJump[jumps[k]] = bodies[k + extra];
    for (const auto& cv : cases) {
        auto it = byJump.find(cv.second);
        if (it != byJump.end()) out[cv.first] = it->second;
    }
    return out;
}

std::unordered_map<int, std::pair<int, int>> AbilityCooldownVarcsLocked() {
    return AbilityCooldownVarcsFrom(g_store ? g_store->Get(kIndexClientScript) : nullptr);
}

std::unordered_map<int, std::pair<int, int>> AbilityCooldownVarcs() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    return AbilityCooldownVarcsLocked();
}

std::string g_buff_catalog_json;   // under g_mu; cleared on cache update
std::string BuffCatalogJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    std::string& cached = g_buff_catalog_json;
    if (!cached.empty()) return cached;
    LoadBuffNamesLocked();
    if (!g_buffs_loaded) return "{}";
    auto jstr = [](const std::string& v) {
        std::string r = "\"";
        for (char c : v) { if (c == '"' || c == '\\') r += '\\';
                           if ((unsigned char)c >= 0x20) r += c; }
        r += '"'; return r;
    };
    auto emit = [&](const std::unordered_map<int, std::string>& m) {
        std::string out = "["; bool first = true;
        for (const auto& kv : m) {
            if (kv.first <= 0 || kv.second.empty()) continue;
            auto it = g_buff_icon_item.find(kv.first);
            bool item = (it != g_buff_icon_item.end()) && it->second;
            if (!first) out += ','; first = false;
            out += "[" + jstr(kv.second) + "," + std::to_string(kv.first) + "," + (item ? "1" : "0") + "]";
        }
        out += "]"; return out;
    };
    cached = "{\"buffs\":" + emit(g_buff_names) + ",\"debuffs\":" + emit(g_debuff_names) + "}";
    return cached;
}

std::string g_ability_configs_json;   // under g_mu; cleared on cache update
std::string AbilityConfigsJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    std::string& cached = g_ability_configs_json;
    if (!cached.empty()) return cached;
    auto* index = g_store ? g_store->Get(kIndexStructs) : nullptr;
    if (!index || !index->ready()) return "{}";          // cache not open yet -> retry, don't cache
    auto jstr = [](const std::string& v) {
        std::string r = "\"";
        for (char c : v) { if (c == '"' || c == '\\') r += '\\';
                           if ((unsigned char)c >= 0x20) r += c; }
        r += '"'; return r;
    };
    std::string out = "{"; bool first = true;
    std::unordered_map<std::string, char> seen;
    std::map<int, std::string> byId;   // sprite id (param 2802) -> record; every tier incl. 0
    const auto cdPairs = AbilityCooldownVarcsLocked();
    const auto& entries = index->ref().entries();
    for (int a = 0; a < (int)entries.size(); ++a) {
        for (int fid : entries[a].valid_file_ids) {
            DecodedStruct ds;
            if (!DecodeStructFile(index->ReadFile(a, fid), ds)) continue;
            auto itName = ds.strs.find(2794);
            auto itTier = ds.ints.find(2799);
            if (itName == ds.strs.end() || itTier == ds.ints.end()) continue;
            int tier = itTier->second;
            if (tier != 0 && tier != 1 && tier != 2 && tier != 3 && tier != 4 && tier != 5 && tier != 7) continue;
            const std::string& name = itName->second;
            if (name.empty()) continue;
            auto itId0 = ds.ints.find(2802);
            const int sprId = (itId0 != ds.ints.end()) ? itId0->second : 0;
            // Tooltip params (CS2 967): st = style 2806, l = level 2807, ag = adrenaline gain 2800 (tenths of %),
            // ac = adrenaline cost 2798, tg = target type 8170, sh/dw/wp = requirement flags, acc = accuracy 9090 when not 100.
            std::string extra;
            auto addInt = [&](int key, const char* tag) {
                auto it = ds.ints.find(key);
                if (it != ds.ints.end() && it->second != 0) extra += std::string(",\"") + tag + "\":" + std::to_string(it->second);
            };
            addInt(2806, "st"); addInt(2807, "l"); addInt(2800, "ag"); addInt(2798, "ac");
            addInt(8170, "tg"); addInt(2813, "sh"); addInt(2811, "dw"); addInt(5195, "wp"); addInt(9090, "acc");
            if (sprId > 0 && byId.find(sprId) == byId.end()) {
                std::string rec = "{\"t\":" + std::to_string(tier) + ",\"n\":" + jstr(name) + ",\"s\":" + std::to_string(a * 32 + fid) + extra;
                auto itD0 = ds.strs.find(2795);
                if (itD0 != ds.strs.end() && !itD0->second.empty()) rec += ",\"d\":" + jstr(itD0->second);
                auto itCd0 = ds.ints.find(2796);
                if (itCd0 != ds.ints.end() && itCd0->second > 0) rec += ",\"c\":" + std::to_string(itCd0->second);
                rec += "}";
                byId.emplace(sprId, rec);
            }
            if (tier == 0 || !seen.emplace(name, 1).second) continue;   // first canonical per name
            out += first ? "" : ","; first = false;
            out += jstr(name) + ":{\"t\":" + std::to_string(tier) + extra;
            auto itD = ds.strs.find(2795);
            if (itD != ds.strs.end() && !itD->second.empty()) out += ",\"d\":" + jstr(itD->second);
            auto itU = ds.strs.find(4650);
            if (itU != ds.strs.end() && !itU->second.empty()) out += ",\"u\":" + jstr(itU->second);
            // "c" = cooldown in game ticks (param 2796), "i" = ability id at widget+0x188 (param 2802),
            // "s" = struct id (script 6506 switch key), "g" = param 2976 set (an item ability: 6506 gives it the item pair 2215/2216).
            auto itCd = ds.ints.find(2796);
            if (itCd != ds.ints.end() && itCd->second > 0) out += ",\"c\":" + std::to_string(itCd->second);
            auto itId = ds.ints.find(2802);
            if (itId != ds.ints.end() && itId->second > 0) out += ",\"i\":" + std::to_string(itId->second);
            out += ",\"s\":" + std::to_string(a * 32 + fid);
            auto itG = ds.ints.find(2976);
            const bool gcd = itG != ds.ints.end() && itG->second == 1;
            if (gcd) out += ",\"g\":1";
            // "v" = [castClock, readyClock] varc pair (CLIENTCLOCK 50/s) from script 6506; skipped for global-pair abilities.
            if (!gcd) {
                auto pv = cdPairs.find(a * 32 + fid);
                if (pv != cdPairs.end())
                    out += ",\"v\":[" + std::to_string(pv->second.first) + ","
                         + std::to_string(pv->second.second) + "]";
            }
            out += "}";
        }
    }
    out += first ? "" : ","; out += "\"_byId\":{"; bool f2 = true;
    for (const auto& kv : byId) { out += f2 ? "" : ","; f2 = false; out += "\"" + std::to_string(kv.first) + "\":" + kv.second; }
    out += "}}";
    cached = out;
    return cached;
}

// StructType params (js5-22; id = archive*32 + file): {"ints":{"<key>":v},"strs":{"<key>":"v"}}, {} when absent.
namespace {
std::unordered_map<int, DecodedStruct> g_struct_memo;   // under g_mu
const DecodedStruct* struct_memo_locked(int structId) {
    if (structId < 0) return nullptr;
    auto it = g_struct_memo.find(structId);
    if (it != g_struct_memo.end()) return &it->second;
    auto* index = g_store ? g_store->Get(kIndexStructs) : nullptr;
    if (!index || !index->ready()) return nullptr;            // not memoised: retry once the cache is open
    const auto& entries = index->ref().entries();
    int a = structId >> 5, f = structId & 31;
    DecodedStruct ds;
    if (a >= 0 && a < (int)entries.size()) DecodeStructFile(index->ReadFile(a, f), ds);
    return &g_struct_memo.emplace(structId, std::move(ds)).first->second;
}

// Int-valued enums (js5-17; archive = id >> 8, file = id & 0xff), decoded once.
struct EnumInts { bool has_default = false; int def = 0; std::unordered_map<int, int> map; };
std::unordered_map<int, EnumInts> g_enum_int_memo;   // under g_mu
const EnumInts* enum_ints_locked(int enumId) {
    if (enumId < 0) return nullptr;
    auto it = g_enum_int_memo.find(enumId);
    if (it != g_enum_int_memo.end()) return &it->second;
    auto* index = g_store ? g_store->Get(kIndexEnums) : nullptr;
    if (!index || !index->ready()) return nullptr;            // not memoised: retry once the cache is open
    auto bytes = index->ReadFile(enumId >> 8, enumId & 0xff);
    if (bytes.empty()) return nullptr;
    EnumInts e;
    InputStream s(std::move(bytes));
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if      (op == 1 || op == 2) s.ReadUnsignedByte();
        else if (op == 101 || op == 102) s.ReadUnsignedSmart();
        else if (op == 3) s.ReadString();
        else if (op == 4) { e.def = s.ReadInt(); e.has_default = true; }
        else if (op == 5) { int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { s.ReadInt(); s.ReadString(); } }
        else if (op == 6) { int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { int k = s.ReadInt(); e.map[k] = s.ReadInt(); } }
        else if (op == 7) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { s.ReadUnsignedShort(); s.ReadString(); } }
        else if (op == 8) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { int k = s.ReadUnsignedShort(); e.map[k] = s.ReadInt(); } }
        else { probe::unknown(probe::kUnkEnum, op); break; }
    }
    return &g_enum_int_memo.emplace(enumId, std::move(e)).first->second;
}
}  // namespace

bool StructIntParam(int structId, int key, int& out) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    const DecodedStruct* ds = struct_memo_locked(structId);
    if (!ds) return false;
    auto it = ds->ints.find(key);
    if (it == ds->ints.end()) return false;
    out = it->second; return true;
}
bool StructStrParam(int structId, int key, std::string& out) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    const DecodedStruct* ds = struct_memo_locked(structId);
    if (!ds) return false;
    auto it = ds->strs.find(key);
    if (it == ds->strs.end()) return false;
    out = it->second; return true;
}
int StructIntParamOr(int structId, int key, int fallback) {
    if (structId < 0) return fallback;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    const DecodedStruct* ds = struct_memo_locked(structId);
    if (!ds) return fallback;
    auto it = ds->ints.find(key);
    if (it != ds->ints.end()) return it->second;
    LoadParamsLocked();
    auto p = g_param_defs.find(key);
    return (p != g_param_defs.end() && p->second.has_int) ? p->second.def_int : fallback;
}
int EnumIntValue(int enumId, int key, int fallback) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    const EnumInts* e = enum_ints_locked(enumId);
    if (!e) return fallback;
    auto it = e->map.find(key);
    if (it != e->map.end()) return it->second;
    return e->has_default ? e->def : fallback;
}

// The game's own skill guides: one struct per entry, with the level (2212), the skill as the
// guides number them (2215: 1 Attack .. 29 Necromancy, the order of the skills tab), a name
// (2210) and the item that illustrates it (2213). An entry without a name goes by its item's.
// Indexed by that item and by the name, keeping the lowest level per skill.
//
// The item of an entry only illustrates it: yew logs stand for the yew tree under Woodcutting and
// Farming, for pyre ships under Crafting and for themselves under Firemaking. So an item is only
// given the skills of entries that are about the item itself, by name. Under the gathering skills
// an entry without a name is the thing gathered FROM (the ore stands for its rock), so there the
// name has to be spelled out and equal, which leaves the tools: hatchets, pickaxes, nets.
namespace {
struct GuideEntry { int skill; int level; std::string lname; bool named; };
std::unordered_map<int, std::vector<GuideEntry>>       g_guide_by_item;   // under g_mu
std::vector<GuideEntry>                                g_guide_all;       // under g_mu
std::unordered_map<std::string, std::vector<SkillReq>> g_guide_by_name;   // lower case
int g_guide_state = 0;                                                     // 0 not built, 1 building, 2 ready
std::atomic<std::uint64_t> g_guide_gen{ 0 };   // bumped by a cache reset: a sweep started before it is dropped

std::string LowerAscii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

void GuideAdd(std::vector<SkillReq>& list, int skill, int level) {
    for (auto& r : list) if (r.skill == skill) { if (level < r.level) r.level = level; return; }
    list.push_back(SkillReq{ skill, level });
}

// The sweep itself. It reads through its own reference to the Store, so a cache reset meanwhile
// cannot free the index under it, and it needs g_mu only to publish: nothing adds to a Store once
// EnsureInit has filled it, and an index serialises its own reads. A reset bumps g_guide_gen, and
// a sweep that sees that stops and publishes nothing; the next ask starts one on the new cache.
void GuideSweep(const Store& store, std::uint64_t gen) {
    std::unordered_map<int, std::vector<GuideEntry>> byItem;
    std::vector<GuideEntry> all;
    std::unordered_map<std::string, std::vector<SkillReq>> byName;
    SqliteIndexFile* index = store.Get(kIndexStructs);
    std::vector<std::pair<int, int>> ids;
    if (index && index->ready()) {
        const auto& entries = index->ref().entries();
        for (int a = 0; a < (int)entries.size(); ++a)
            for (int fid : entries[a].valid_file_ids) ids.emplace_back(a, fid);
    }
    for (const auto& id : ids) {
        if (g_guide_gen.load() != gen) return;
        DecodedStruct ds;
        if (!DecodeStructFile(index->ReadFile(id.first, id.second), ds)) continue;
        auto lv = ds.ints.find(2212), sk = ds.ints.find(2215);
        if (lv == ds.ints.end() || sk == ds.ints.end()) continue;
        if (sk->second < 1 || sk->second > 29 || lv->second < 1 || lv->second > 200) continue;
        auto it = ds.ints.find(2213);
        const int item = (it != ds.ints.end()) ? it->second : -1;
        auto nm = ds.strs.find(2210);
        GuideEntry e{ sk->second, lv->second, std::string(), nm != ds.strs.end() && !nm->second.empty() };
        e.lname = LowerAscii(e.named ? nm->second : (item >= 0 ? ItemName(item) : std::string()));
        if (item >= 0) byItem[item].push_back(e);
        if (!e.lname.empty()) { GuideAdd(byName[e.lname], e.skill, e.level); all.push_back(e); }
    }
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_guide_gen.load() != gen) return;
    g_guide_by_item = std::move(byItem);
    g_guide_by_name = std::move(byName);
    g_guide_all = std::move(all);
    g_guide_state = 2;
}

// A sweep over every struct takes a second or two, so it runs on its own thread and the
// callers, which ask every frame, get nothing until it is done.
void EnsureGuideIndex() {
    std::shared_ptr<Store> store;
    std::uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_guide_state != 0) return;
        EnsureInit();
        auto* index = g_store ? g_store->Get(kIndexStructs) : nullptr;
        if (!index || !index->ready()) return;       // cache not open yet: ask again later
        store = g_store;
        gen = g_guide_gen.load();
        g_guide_state = 1;
    }
    // Out of memory, or no thread to be had: leave the index unbuilt so a later ask tries again.
    auto unbuilt = [gen]() noexcept {
        try {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_guide_gen.load() == gen) g_guide_state = 0;
        } catch (...) {}
    };
    try {
        std::thread([store, gen, unbuilt] {
            try { GuideSweep(*store, gen); } catch (...) { unbuilt(); }
        }).detach();
    } catch (...) {
        unbuilt();
    }
}
}  // namespace

namespace {
bool GuideGathers(int skill) {   // Mining, Fishing, Woodcutting, Farming, Hunter, Divination
    return skill == 13 || skill == 15 || skill == 18 || skill == 21 || skill == 23 || skill == 26;
}
// `word` inside `text` on word boundaries
bool HoldsWords(const std::string& text, const std::string& word) {
    if (word.empty()) return false;
    for (size_t at = text.find(word); at != std::string::npos; at = text.find(word, at + 1)) {
        const bool l = at == 0 || !std::isalnum((unsigned char)text[at - 1]);
        const size_t end = at + word.size();
        const bool r = end == text.size() || !std::isalnum((unsigned char)text[end]);
        if (l && r) return true;
    }
    return false;
}
}  // namespace

std::vector<SkillReq> SkillGuideForItem(int item_id) {
    EnsureGuideIndex();
    const std::string name = LowerAscii(ItemName(item_id));      // takes the lock itself
    std::vector<SkillReq> out;
    if (name.empty()) return out;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_guide_by_item.find(item_id);
    if (it == g_guide_by_item.end()) return out;
    for (const auto& e : it->second) {
        bool about;
        if (GuideGathers(e.skill)) about = e.named && e.lname == name;
        else about = e.lname == name || HoldsWords(name, e.lname) || HoldsWords(e.lname, name);
        if (about) GuideAdd(out, e.skill, e.level);
    }
    return out;
}

int SkillGuideLevelByPrefix(int skill, const std::string& prefix, const std::vector<std::string>& words) {
    EnsureGuideIndex();
    std::lock_guard<std::mutex> lk(g_mu);
    int best = 0;
    for (const auto& e : g_guide_all) {
        if (e.skill != skill || e.lname.compare(0, prefix.size(), prefix) != 0) continue;
        bool hit = words.empty();
        for (const auto& w : words) if (e.lname.find(w) != std::string::npos) { hit = true; break; }
        if (hit && (best == 0 || e.level < best)) best = e.level;
    }
    return best;
}

std::vector<SkillReq> SkillGuideForName(const std::string& name) {
    EnsureGuideIndex();
    const std::string key = LowerAscii(name);
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_guide_by_name.find(key);
    return it == g_guide_by_name.end() ? std::vector<SkillReq>{} : it->second;
}

bool SkillGuideReady() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_guide_state == 2;
}

const char* SkillGuideSkillName(int skill) {
    static const char* kNames[] = { "", "Attack", "Strength", "Ranged", "Magic", "Defence", "Constitution", "Prayer", "Agility",
        "Herblore", "Thieving", "Crafting", "Runecrafting", "Mining", "Smithing", "Fishing", "Cooking", "Firemaking",
        "Woodcutting", "Fletching", "Slayer", "Farming", "Construction", "Hunter", "Summoning", "Dungeoneering",
        "Divination", "Invention", "Archaeology", "Necromancy" };
    return (skill >= 1 && skill <= 29) ? kNames[skill] : "";
}

// The 25 pixel skill icons the game itself puts inline in text, from the game's own table of them:
// an enum keyed by skill id. Read once the cache is open and kept. Before that there is no guide
// data to draw either, so 0 (no icon) is the right answer and the caller falls back to the name.
namespace {
constexpr int kSkillInlineIconEnum = 371;

// g_mu must be held. The int-valued entries of an enum; empty when the enum is absent or the cache
// is not open yet.
std::map<int, int> EnumIntsLocked(int enum_id) {
    std::map<int, int> out;
    if (enum_id < 0) return out;
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexEnums) : nullptr;
    if (!index || !index->ready()) return out;
    auto bytes = index->ReadFile(enum_id >> 8, enum_id & 0xff);
    if (bytes.empty()) return out;
    InputStream s(std::move(bytes));
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if      (op == 1 || op == 2) s.ReadUnsignedByte();
        else if (op == 101 || op == 102) s.ReadUnsignedSmart();
        else if (op == 3) s.ReadString();
        else if (op == 4) s.ReadInt();
        else if (op == 5) { int n = s.ReadUnsignedShort(); for (int i = 0; i < n; ++i) { s.ReadInt(); s.ReadString(); } }
        else if (op == 6) { int n = s.ReadUnsignedShort(); for (int i = 0; i < n; ++i) { int k = s.ReadInt(); out[k] = s.ReadInt(); } }
        else if (op == 7) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort(); for (int i = 0; i < n; ++i) { s.ReadUnsignedShort(); s.ReadString(); } }
        else if (op == 8) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort(); for (int i = 0; i < n; ++i) { int k = s.ReadUnsignedShort(); out[k] = s.ReadInt(); } }
        else { probe::unknown(probe::kUnkEnum, op); break; }
    }
    return out;
}
}  // namespace

int SkillGuideSkillSprite(int skill) {
    static std::map<int, int> s_icons;
    static bool s_loaded = false;
    std::lock_guard<std::mutex> lk(g_mu);
    if (!s_loaded) {
        s_icons = EnumIntsLocked(kSkillInlineIconEnum);
        s_loaded = !s_icons.empty();
    }
    auto it = s_icons.find(skill);
    return (it != s_icons.end() && it->second > 0) ? it->second : 0;
}

std::string StructParamsJson(int structId) {
    if (structId < 0) return "{}";
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexStructs) : nullptr;
    if (!index || !index->ready()) return "{}";
    const auto& entries = index->ref().entries();
    int a = structId >> 5, f = structId & 31;
    if (a < 0 || a >= (int)entries.size()) return "{}";
    DecodedStruct ds;
    if (!DecodeStructFile(index->ReadFile(a, f), ds)) return "{}";
    auto jstr = [](const std::string& v) {
        std::string r = "\"";
        for (char c : v) { if (c == '"' || c == '\\') r += '\\';
                           if ((unsigned char)c >= 0x20) r += c; }
        r += '"'; return r;
    };
    std::string out = "{\"ints\":{"; bool first = true;
    for (const auto& kv : ds.ints) {
        out += first ? "" : ","; first = false;
        out += "\"" + std::to_string(kv.first) + "\":" + std::to_string(kv.second);
    }
    out += "},\"strs\":{"; first = true;
    for (const auto& kv : ds.strs) {
        out += first ? "" : ","; first = false;
        out += "\"" + std::to_string(kv.first) + "\":" + jstr(kv.second);
    }
    out += "}}";
    return out;
}

namespace {
std::string JStr(const std::string& v) {
    std::string r = "\"";
    for (char c : v) {
        if (c == '"' || c == '\\') r += '\\';
        if ((unsigned char)c >= 0x20) r += c;
    }
    r += '"';
    return r;
}
}  // namespace

// Every world-map element: id -> {s sprite, c category, t op-3 text, n param 4149 tooltip body}.
std::string MapLabelsJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    EnsureMaplabelsLocked();
    std::string out = "{";
    bool first = true;
    std::vector<int> sprites;
    for (const auto& kv : g_maplabel_def) {
        MaplabelSpritesLocked(kv.first, sprites);
        int sp = sprites.empty() ? -1 : sprites.front();
        const auto& d = kv.second;
        auto n4149 = d.ps.find(4149);
        if (sp < 0 && d.text.empty() && d.category < 0 && n4149 == d.ps.end()) continue;
        out += first ? "" : ","; first = false;
        out += "\"" + std::to_string(kv.first) + "\":{\"s\":" + std::to_string(sp) +
               ",\"c\":" + std::to_string(d.category);
        if (sprites.size() > 1) out += ",\"s2\":" + std::to_string(sprites[1]);
        if (!d.text.empty())      out += ",\"t\":" + JStr(d.text);
        if (n4149 != d.ps.end())  out += ",\"n\":" + JStr(n4149->second);
        // Int params verbatim: 4147 = DB key for per-category tooltip layouts, 4148 = packed coordgrid for dungeon links.
        if (!d.pi.empty()) {
            out += ",\"p\":{";
            bool pf = true;
            for (const auto& p : d.pi) {
                out += pf ? "" : ","; pf = false;
                out += "\"" + std::to_string(p.first) + "\":" + std::to_string(p.second);
            }
            out += "}";
        }
        out += "}";
    }
    out += "}";
    return out;
}

// Every map-symbol placement: 7 bytes LE each (element u16, x u16, y u16, plane u8) as {"n":count,"b":"<base64>"}.
std::string g_map_symbols_json;   // under g_mu; cleared on cache update
std::string MapSymbolsJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    std::string& cached = g_map_symbols_json;
    if (!cached.empty()) return cached;
    EnsureMaplabelsLocked();
    auto* index = g_store ? g_store->Get(kIndexMaps) : nullptr;
    if (!index || !index->ready()) return "{\"n\":0,\"b\":\"\"}";
    const auto& entries = index->ref().entries();
    std::string raw;
    int n = 0;
    for (int archive = 0; archive < (int)entries.size(); ++archive) {
        if (entries[archive].valid_file_ids.empty()) continue;
        const int rx = archive & 127, ry = archive >> 7;
        if (rx < 0 || rx > 127 || ry < 0 || ry > 255) continue;
        for (int file : {0, 1}) {                       // 0 = land, 1 = water
            auto bytes = index->ReadFile(archive, file);
            if (bytes.empty()) continue;
            auto part = DecodeMapLocations(std::move(bytes));
            for (const auto& p : part) {
                int ml = LocMapFunctionLocked(p.id);
                if (ml < 0) continue;
                const int gx = rx * 64 + p.x, gy = ry * 64 + p.y;
                if (gx < 0 || gy < 0 || gx > 65535 || gy > 65535) continue;
                raw.push_back((char)(ml & 0xff));  raw.push_back((char)((ml >> 8) & 0xff));
                raw.push_back((char)(gx & 0xff));  raw.push_back((char)((gx >> 8) & 0xff));
                raw.push_back((char)(gy & 0xff));  raw.push_back((char)((gy >> 8) & 0xff));
                raw.push_back((char)(p.plane & 0xff));
                ++n;
            }
        }
    }
    std::vector<unsigned char> bytes(raw.begin(), raw.end());
    cached = "{\"n\":" + std::to_string(n) + ",\"b\":\"" + Base64Std(bytes) + "\"}";
    return cached;
}

// World tiles where a loc id is placed, from the live map cache (index 5 LOCATIONS, all regions).
// Follows the loc's morph group so a multiloc parent or any variant resolves to the same spots.
// Result cached per id. { "tiles": [ [x,y,plane], ... ] }  (up to 64).
std::string LocTilesJson(int loc_id) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    static std::unordered_map<int, std::string> s_cache;
    auto it = s_cache.find(loc_id);
    if (it != s_cache.end()) return it->second;

    // Match the id plus its forward morph variants, so a multiloc parent resolves to its spots.
    // Inlined (no GetLocMorph: it re-locks g_mu, which we already hold).
    std::set<int> want;
    want.insert(loc_id);
    if (auto* locIndex = g_store ? g_store->Get(kIndexLocations) : nullptr) {
        auto db = locIndex->ReadFile(loc_id >> 8, loc_id & 0xff);
        if (!db.empty()) {
            LocDef def = DecodeLoc(loc_id, std::move(db));
            for (int v : def.morph_variants) if (v >= 0) want.insert(v);
        }
    }

    std::string out = "{\"tiles\":[";
    int n = 0;
    auto* index = g_store ? g_store->Get(kIndexMaps) : nullptr;
    if (index && index->ready()) {
        const auto& entries = index->ref().entries();
        for (int archive = 0; archive < (int)entries.size() && n < 64; ++archive) {
            if (entries[archive].valid_file_ids.empty()) continue;
            const int rx = archive & 127, ry = archive >> 7;
            if (rx < 0 || rx > 127 || ry < 0 || ry > 255) continue;
            for (int file : {0, 1}) {
                auto bytes = index->ReadFile(archive, file);
                if (bytes.empty()) continue;
                for (const auto& p : DecodeMapLocations(std::move(bytes))) {
                    if (!want.count(p.id)) continue;
                    const int gx = rx * 64 + p.x, gy = ry * 64 + p.y;
                    if (gx < 0 || gy < 0 || gx > 65535 || gy > 65535) continue;
                    out += (n ? "," : "");
                    out += "[" + std::to_string(gx) + "," + std::to_string(gy) + "," + std::to_string(p.plane) + "]";
                    if (++n >= 64) break;
                }
                if (n >= 64) break;
            }
        }
    }
    out += "]}";
    s_cache[loc_id] = out;
    return out;
}

std::string MapLocNamesJson() {
    MapSymbolsJson();
    std::lock_guard<std::mutex> lk(g_mu);
    std::string out = "{";
    bool first = true;
    for (const auto& kv : g_loc_name) {
        if (kv.second.empty()) continue;
        auto mf = g_loc_mapfunc.find(kv.first);
        if (mf == g_loc_mapfunc.end() || mf->second < 0) continue;
        out += first ? "" : ","; first = false;
        out += "\"" + std::to_string(kv.first) + "\":" + JStr(kv.second);
    }
    out += "}";
    return out;
}

// Element category names: enum 8586 category id -> StructType id, struct param 596 = display name.
std::string MapCategoriesJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* enums   = g_store ? g_store->Get(kIndexEnums)   : nullptr;
    auto* structs = g_store ? g_store->Get(kIndexStructs) : nullptr;
    if (!enums || !enums->ready() || !structs || !structs->ready()) return "{}";
    constexpr int kMapCatEnum = 8586;
    auto bytes = enums->ReadFile(kMapCatEnum >> 8, kMapCatEnum & 0xff);
    if (bytes.empty()) return "{}";
    // Same opcode walk as the panel-mount registry: int->int maps are ops 6 and 8.
    std::vector<std::pair<int, int>> pairs;
    InputStream s(std::move(bytes));
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if      (op == 1 || op == 2) s.ReadUnsignedByte();
        else if (op == 101 || op == 102) s.ReadUnsignedSmart();
        else if (op == 3) s.ReadString();
        else if (op == 4) s.ReadInt();
        else if (op == 5) { int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { s.ReadInt(); s.ReadString(); } }
        else if (op == 6) { int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { int k = s.ReadInt(); pairs.emplace_back(k, s.ReadInt()); } }
        else if (op == 7) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { s.ReadUnsignedShort(); s.ReadString(); } }
        else if (op == 8) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { int k = s.ReadUnsignedShort(); pairs.emplace_back(k, s.ReadInt()); } }
        else break;
    }
    const auto& entries = structs->ref().entries();
    std::string out = "{";
    bool first = true;
    for (const auto& [cat, structId] : pairs) {
        if (structId < 0) continue;
        int a = structId >> 5, f = structId & 31;
        if (a < 0 || a >= (int)entries.size()) continue;
        DecodedStruct ds;
        if (!DecodeStructFile(structs->ReadFile(a, f), ds)) continue;
        auto nm = ds.strs.find(596);
        if (nm == ds.strs.end() || nm->second.empty()) continue;
        out += first ? "" : ","; first = false;
        out += "\"" + std::to_string(cat) + "\":{\"n\":" + JStr(nm->second);
        auto grp = ds.ints.find(597);                       // legend grouping, for a filter UI
        if (grp != ds.ints.end()) out += ",\"g\":" + std::to_string(grp->second);
        out += "}";
    }
    out += "}";
    return out;
}

namespace {
// Content group id -> mount comp sub under group 1477. Enum 7716 maps slot id (not a group id) -> panel struct;
// params 3514-3517 = content comps packed (group<<16)|sub, param 3503 = mount comp packed the same way (non-1477 skipped).
std::unordered_map<int, int> g_panel_mounts;
bool                         g_panel_mounts_built = false;
std::chrono::steady_clock::time_point g_panel_mounts_retry_at{};   // a struct read missed: rebuild after this

void BuildPanelMountsLocked() {
    if (g_panel_mounts_built) return;
    if (std::chrono::steady_clock::now() < g_panel_mounts_retry_at) return;   // keep the partial table for now
    auto* enums   = g_store ? g_store->Get(kIndexEnums)   : nullptr;
    auto* structs = g_store ? g_store->Get(kIndexStructs) : nullptr;
    if (!enums || !enums->ready() || !structs || !structs->ready()) return;
    auto bytes = enums->ReadFile(7716 >> 8, 7716 & 0xff);
    if (bytes.empty()) return;
    std::vector<std::pair<int, int>> pairs;
    InputStream s(std::move(bytes));
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if      (op == 1 || op == 2) s.ReadUnsignedByte();
        else if (op == 101 || op == 102) s.ReadUnsignedSmart();
        else if (op == 3) s.ReadString();
        else if (op == 4) s.ReadInt();
        else if (op == 5) { int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { s.ReadInt(); s.ReadString(); } }
        else if (op == 6) { int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { int k = s.ReadInt(); pairs.emplace_back(k, s.ReadInt()); } }
        else if (op == 7) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { s.ReadUnsignedShort(); s.ReadString(); } }
        else if (op == 8) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort();
                            for (int i = 0; i < n; ++i) { int k = s.ReadUnsignedShort(); pairs.emplace_back(k, s.ReadInt()); } }
        else break;
    }
    const auto& entries = structs->ref().entries();
    g_panel_mounts.clear();                                  // first claim wins, so start over each pass
    bool missed = false;
    for (auto& [slot, structId] : pairs) {
        if (structId < 0) continue;
        int a = structId >> 5, f = structId & 31;
        if (a < 0 || a >= (int)entries.size()) continue;
        auto sb = structs->ReadFile(a, f);
        if (sb.empty() && FileListed(structs, a, f)) { missed = true; continue; }
        DecodedStruct ds;
        if (!DecodeStructFile(std::move(sb), ds)) continue;
        auto it = ds.ints.find(3503);
        if (it == ds.ints.end() || (it->second >> 16) != 1477) continue;
        int mount_sub = it->second & 0xFFFF;
        for (int p = 3514; p <= 3517; ++p) {                 // content comps -> hosted group ids
            auto ct = ds.ints.find(p);
            if (ct == ds.ints.end()) continue;
            int cg = ct->second >> 16;
            if (cg > 0 && cg != 1477 && !g_panel_mounts.count(cg)) g_panel_mounts[cg] = mount_sub;
        }
        (void)slot;   // slot ids are registry-internal, not group ids
    }
    if (missed) { g_panel_mounts_retry_at = std::chrono::steady_clock::now() + kReadRetryDelay; return; }
    g_panel_mounts_built = true;
}
}  // namespace

int PanelMountComp(int group_id) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    BuildPanelMountsLocked();
    auto it = g_panel_mounts.find(group_id);
    return it == g_panel_mounts.end() ? -1 : it->second;
}

// Raw op-249 params of one item (js5-19; archive = id>>8, file = id&0xff): {"ints":{"<key>":v},"strs":{"<key>":"v"}}.
std::unordered_map<int, std::vector<int>> g_item_varobjs_cache;   // under g_mu; cleared on cache update
std::vector<int> ItemVarobjs(int item_id) {
    auto& cache = g_item_varobjs_cache;
    if (item_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    auto hit = cache.find(item_id);
    if (hit != cache.end()) return hit->second;
    EnsureInit();
    std::vector<int> out;
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (index && index->ready()) {
        auto bytes = index->ReadFile(item_id >> 8, item_id & 0xff);
        if (!bytes.empty()) out = DecodeItem(item_id, std::move(bytes)).varobjs;
    }
    cache[item_id] = out;
    return out;
}

int WalkGridExport(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexMaps) : nullptr;
    if (!index || !index->ready()) return -1;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return -1;
    constexpr std::uint8_t kExported = kTileBlockN | kTileBlockS | kTileBlockE | kTileBlockW | kTileBlockFull;
    constexpr std::uint8_t kSettingVoid = 0x1, kSettingBridge = 0x2;
    constexpr std::uint8_t kTerrainVoid = 1, kTerrainBridge = 2, kTerrainScenery = 4;
    std::uint32_t count = 0;
    f.write("WAL2", 4);
    f.write(reinterpret_cast<const char*>(&count), 4);
    std::vector<std::uint8_t> plane(64 * 64), terrain(4 * 64 * 64);
    for (int rx = 0; rx < 128; ++rx) {
        for (int ry = 0; ry < 256; ++ry) {
            RegionMemoBeginLocked();   // keeps the region memos trimmed over the whole sweep
            const auto& settings = RegionTilesLocked(rx, ry).settings;
            if (settings.empty() && RegionLocationsLocked(rx, ry).empty()) continue;
            const auto& grid = RegionBlockedGridLocked(rx, ry);
            // Terrain layer: the map's own void flag, shifted under a bridge deck as the blocked grid
            // is; the bridge flag on plane 0 (plane 1 content drawn and walked at plane 0); and the
            // footprint of every scenery placement whether or not it clips, so a tile the map itself
            // blocks under a rock can be told from open water.
            std::fill(terrain.begin(), terrain.end(), 0);
            if (!settings.empty())
                for (int x = 0; x < 64; ++x)
                    for (int y = 0; y < 64; ++y) {
                        const bool bridge = (settings[(std::size_t)(64 + x) * 64 + y] & kSettingBridge) != 0;
                        if (bridge) terrain[(std::size_t)x * 64 + y] |= kTerrainBridge;
                        for (int z = 0; z < 4; ++z) {
                            if (!(settings[(std::size_t)(z * 64 + x) * 64 + y] & kSettingVoid)) continue;
                            const int at = bridge ? z - 1 : z;
                            if (at >= 0) terrain[((std::size_t)at * 64 + x) * 64 + y] |= kTerrainVoid;
                        }
                    }
            for (int nrx = rx - 1; nrx <= rx; ++nrx)
                for (int nry = ry - 1; nry <= ry; ++nry) {
                    if (nrx < 0 || nry < 0) continue;
                    const int ox = (nrx - rx) * 64, oy = (nry - ry) * 64;
                    const auto& nsettings = RegionTilesLocked(nrx, nry).settings;
                    for (const auto& p : RegionLocationsLocked(nrx, nry)) {
                        if (p.type != 9 && p.type != 10 && p.type != 11) continue;
                        const bool anchorBridge = !nsettings.empty() && (nsettings[(std::size_t)(64 + p.x) * 64 + p.y] & kSettingBridge) != 0;
                        const int pl = anchorBridge ? p.plane - 1 : p.plane;
                        if (pl < 0 || pl > 3) continue;
                        const LocClip c = LocClipLocked(p.id);
                        int dx = c.dim_x, dy = c.dim_y;
                        if (p.rotation == 1 || p.rotation == 3) { int t = dx; dx = dy; dy = t; }
                        for (int oxx = 0; oxx < dx; ++oxx)
                            for (int oyy = 0; oyy < dy; ++oyy) {
                                const int ax = p.x + ox + oxx, ay = p.y + oy + oyy;
                                if (ax >= 0 && ax < 64 && ay >= 0 && ay < 64) terrain[((std::size_t)pl * 64 + ax) * 64 + ay] |= kTerrainScenery;
                            }
                    }
                }
            std::uint8_t mask = 0;
            for (int z = 0; z < 4; ++z)
                for (int i = 0; i < 64 * 64 && !(mask & (1 << z)); ++i)
                    if ((grid[(std::size_t)z * 64 * 64 + i] & kExported) || terrain[(std::size_t)z * 64 * 64 + i])
                        mask |= (std::uint8_t)(1 << z);
            if (!mask) continue;
            const std::uint8_t head[3] = { (std::uint8_t)rx, (std::uint8_t)ry, mask };
            f.write(reinterpret_cast<const char*>(head), 3);
            for (int z = 0; z < 4; ++z) {
                if (!(mask & (1 << z))) continue;
                for (int i = 0; i < 64 * 64; ++i) plane[i] = grid[(std::size_t)z * 64 * 64 + i] & kExported;
                f.write(reinterpret_cast<const char*>(plane.data()), plane.size());
                f.write(reinterpret_cast<const char*>(terrain.data() + (std::size_t)z * 64 * 64), 64 * 64);
            }
            ++count;
        }
    }
    f.seekp(4);
    f.write(reinterpret_cast<const char*>(&count), 4);
    return f ? (int)count : -1;
}

int LocDumpTsv(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = g_store ? g_store->Get(kIndexLocations) : nullptr;
    if (!idx || !idx->ready()) return -1;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return -1;
    auto esc = [](std::string v) { for (auto& c : v) if (c == '\t' || c == '\n' || c == '\r') c = ' '; return v; };
    f << "id\tname\tdim_x\tdim_y\tactions\tmodels\tmorph_varbit\tmorph_varp\tmorph_children\n";
    int rows = 0;
    const auto& entries = idx->ref().entries();
    for (std::size_t a = 0; a < entries.size(); ++a) {
        for (int fid : entries[a].valid_file_ids) {
            auto bytes = idx->ReadFile((int)a, fid);
            if (bytes.empty()) continue;
            const int id = ((int)a << 8) | fid;
            LocDef d = DecodeLoc(id, std::move(bytes));
            if (d.name.empty() && d.models.empty() && d.morph_children.empty()) continue;
            f << id << '\t' << esc(d.name) << '\t' << d.dim_x << '\t' << d.dim_y << '\t';
            bool first = true;
            for (std::size_t i = 0; i < d.options.size(); ++i) {
                const std::string& o = !d.members_options[i].empty() ? d.members_options[i] : d.options[i];
                if (o.empty()) continue;
                f << (first ? "" : "|") << esc(o); first = false;
            }
            f << '\t';
            for (std::size_t i = 0; i < d.models.size(); ++i) f << (i ? "|" : "") << d.models[i];
            f << '\t' << d.morph_varbit << '\t' << d.morph_varp << '\t';
            for (std::size_t i = 0; i < d.morph_children.size(); ++i) f << (i ? "|" : "") << d.morph_children[i];
            f << '\n';
            ++rows;
        }
    }
    return rows;
}

// Raw loc definition bytes (index 16, archive id >> 8, file id & 0xff) as hex, for opcode digging.
std::string LocFileHex(int loc_id) {
    if (loc_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = g_store ? g_store->Get(kIndexLocations) : nullptr;
    if (!idx || !idx->ready()) return {};
    auto bytes = idx->ReadFile(loc_id >> 8, loc_id & 0xff);
    static const char* hx = "0123456789abcdef";
    std::string out; out.reserve(bytes.size() * 2);
    for (auto b : bytes) { out.push_back(hx[b >> 4]); out.push_back(hx[b & 15]); }
    return out;
}

std::string NpcFileHex(int npc_id) {   // raw definition bytes, 128 files per archive
    if (npc_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = g_store ? g_store->Get(kIndexNpcs) : nullptr;
    if (!idx || !idx->ready()) return {};
    auto bytes = idx->ReadFile(npc_id >> 7, npc_id & 0x7f);
    static const char* hx = "0123456789abcdef";
    std::string out; out.reserve(bytes.size() * 2);
    for (auto b : bytes) { out.push_back(hx[b >> 4]); out.push_back(hx[b & 15]); }
    return out;
}

std::string ConfigFileHex(int archive, int file) {
    if (archive < 0 || file < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return {};
    auto bytes = cfg->ReadFile(archive, file);
    static const char* hx = "0123456789abcdef";
    std::string out; out.reserve(bytes.size() * 2);
    for (auto b : bytes) { out.push_back(hx[b >> 4]); out.push_back(hx[b & 15]); }
    return out;
}

std::string VarbitDomainsJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return "{}";
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kVarbitArchive) return "{}";
    struct D { int n = 0, vmin = 1 << 30, vmax = -1, bmin = 1 << 30, bmax = -1; std::vector<int> sample; };
    std::map<int, D> doms;
    for (int fid : entries[kVarbitArchive].valid_file_ids) {
        auto bytes = index->ReadFile(kVarbitArchive, fid);
        if (bytes.empty()) continue;
        InputStream s(std::move(bytes));
        int domain = -1, var = -1;
        while (s.remaining() > 0) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            if (op == 1)      { domain = s.ReadUnsignedByte(); var = s.ReadBigSmart(); }
            else if (op == 2) { s.ReadUnsignedByte(); s.ReadUnsignedByte(); }
            else if (op == 16) { }
            else break;
        }
        if (domain < 0) continue;
        D& d = doms[domain];
        ++d.n;
        if (var < d.vmin) d.vmin = var; if (var > d.vmax) d.vmax = var;
        if (fid < d.bmin) d.bmin = fid; if (fid > d.bmax) d.bmax = fid;
        if (d.sample.size() < 6) d.sample.push_back(fid);
    }
    std::string out = "{"; bool first = true;
    for (auto& kv : doms) {
        const D& d = kv.second;
        out += first ? "" : ","; first = false;
        out += "\"" + std::to_string(kv.first) + "\":{\"n\":" + std::to_string(d.n) +
               ",\"var\":[" + std::to_string(d.vmin) + "," + std::to_string(d.vmax) + "]" +
               ",\"vb\":[" + std::to_string(d.bmin) + "," + std::to_string(d.bmax) + "],\"sample\":[";
        for (std::size_t i = 0; i < d.sample.size(); ++i) out += (i ? "," : "") + std::to_string(d.sample[i]);
        out += "]}";
    }
    return out + "}";
}

int VarbitDomain(int varbit_id) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadVarbitMapLocked();
    if (g_varbit_defs.count(varbit_id)) return 0;
    for (const auto& dom : g_dombit_defs)
        for (const auto& var : dom.second)
            for (const auto& b : var.second) if (b[0] == varbit_id) return dom.first;
    return -1;
}

std::string VarbitDomainMapJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadVarbitMapLocked();
    std::string out = "{"; bool fd = true; char buf[64];
    for (const auto& dom : g_dombit_defs) {
        out += fd ? "" : ","; fd = false;
        out += "\"" + std::to_string(dom.first) + "\":{"; bool fv = true;
        for (const auto& var : dom.second) {
            out += fv ? "" : ","; fv = false;
            out += "\"" + std::to_string(var.first) + "\":["; bool fb = true;
            for (const auto& b : var.second) {
                std::snprintf(buf, sizeof(buf), "%s[%d,%d,%d]", fb ? "" : ",", b[0], b[1], b[2]);
                out += buf; fb = false;
            }
            out += "]";
        }
        out += "}";
    }
    return out + "}";
}

// Var defs: op 3 = value type (CS2 subtype: 0 int, 1 boolean, 33 obj, 39 inv, 71 hash64, 73 struct, 110 long, ...),
// op 4 = u8 flag (1 = persists), op 110 = u16. Non-int vars only: {"archive":60,"n":N,"types":{"<id>":33},"flags":{"<id>":1},"ops":{..}}.
std::string VarDefsJson(int archive) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return "{}";
    const auto& entries = cfg->ref().entries();
    if (archive < 0 || archive >= (int)entries.size()) return "{}";
    std::string types, flags, unk; std::map<int, int> ops; int n = 0, unknown = 0;
    for (int fid : entries[archive].valid_file_ids) {
        auto bytes = cfg->ReadFile(archive, fid);
        if (bytes.empty()) continue;
        ++n;
        std::string hex;
        if (unknown < 6) { static const char* hx = "0123456789abcdef"; for (auto b : bytes) { hex.push_back(hx[b >> 4]); hex.push_back(hx[b & 15]); } }
        InputStream s(std::move(bytes));
        int type = 0, flag = 0;
        while (s.remaining() > 0) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            ++ops[op];
            if (op == 3)        type = s.ReadUnsignedByte();
            else if (op == 4)   flag |= s.ReadUnsignedByte();
            else if (op == 5)   s.ReadUnsignedByte();          // u8, read by the client, unused in the cache so far
            else if (op == 7)   flag |= 0x100;                 // no payload (client vars 2852.., with op 4 = 2)
            else if (op == 8)   flag |= 0x200;                 // no payload (40 player vars 12352..)
            else if (op == 9)   flag |= 0x400;                 // no payload (plugin client: player var 13511)
            else if (op == 110) s.ReadUnsignedShort();
            else {
                if (unknown < 6) unk += (unk.empty() ? "" : ",") + ("\"" + std::to_string(fid) + ":" + hex + "\"");
                ++unknown; break;
            }
        }
        if (type != 0) types += (types.empty() ? "" : ",") + ("\"" + std::to_string(fid) + "\":" + std::to_string(type));
        if (flag != 0) flags += (flags.empty() ? "" : ",") + ("\"" + std::to_string(fid) + "\":" + std::to_string(flag));
    }
    std::string o; bool first = true;
    for (const auto& kv : ops) { o += (first ? "" : ",") + ("\"" + std::to_string(kv.first) + "\":" + std::to_string(kv.second)); first = false; }
    return "{\"archive\":" + std::to_string(archive) + ",\"n\":" + std::to_string(n) + ",\"unknown\":" + std::to_string(unknown) +
           ",\"unknownSample\":[" + unk + "],\"types\":{" + types + "},\"flags\":{" + flags + "},\"ops\":{" + o + "}}";
}

std::string ConfigArchiveInfo(int archive) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return "not ready";
    const auto& entries = cfg->ref().entries();
    if (archive < 0 || archive >= (int)entries.size()) return "archive out of range (" + std::to_string(entries.size()) + " archives)";
    const auto& e = entries[archive];
    std::string out = "files " + std::to_string(e.valid_file_ids.size()) + " largest " + std::to_string(e.largest_file_id) + " ids";
    int n = 0;
    for (int fid : e.valid_file_ids) { if (n++ >= 12) { out += " ..."; break; } out += " " + std::to_string(fid); }
    return out;
}

std::string ItemFileHex(int item_id) {
    if (item_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (!index || !index->ready()) return {};
    auto bytes = index->ReadFile(item_id >> 8, item_id & 0xff);
    static const char* hx = "0123456789abcdef";
    std::string out; out.reserve(bytes.size() * 2);
    for (auto b : bytes) { out.push_back(hx[b >> 4]); out.push_back(hx[b & 15]); }
    return out;
}

std::string ItemParamsJson(int item_id) {
    if (item_id < 0) return "{}";
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (!index || !index->ready()) return "{}";
    auto bytes = index->ReadFile(item_id >> 8, item_id & 0xff);
    if (bytes.empty()) return "{}";
    ItemDef def = DecodeItem(item_id, std::move(bytes));   // shared decoder keeps op-249 params
    const auto& ints = def.params_i;
    const auto& strs = def.params_s;
    if (ints.empty() && strs.empty()) return "{}";
    auto jstr = [](const std::string& v) {
        std::string r = "\"";
        for (char c : v) { if (c == '"' || c == '\\') r += '\\';
                           if ((unsigned char)c >= 0x20) r += c; }
        r += '"'; return r;
    };
    std::string out = "{\"ints\":{"; bool first = true;
    for (const auto& kv : ints) {
        out += first ? "" : ","; first = false;
        out += "\"" + std::to_string(kv.first) + "\":" + std::to_string(kv.second);
    }
    out += "},\"strs\":{"; first = true;
    for (const auto& kv : strs) {
        out += first ? "" : ","; first = false;
        out += "\"" + std::to_string(kv.first) + "\":" + jstr(kv.second);
    }
    out += "}}";
    return out;
}

// All DBRows of one table (archive 41): [{"f":fileId,"i":{"<col>":[ints..]},"s":{"<col>":[strs..]}},..]. Capped at 2000 rows.
std::string DbRowScanJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return "{}";
    constexpr int kDbRowsArchive = 41;
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kDbRowsArchive) return "{}";
    std::map<int, int> typeHist, opHist;
    struct T { int rows = 0, clean = 0, bad = 0; std::map<int, int> types; std::vector<std::string> samples; };
    std::map<int, T> tables;
    static const char* hx = "0123456789abcdef";
    int total = 0;
    for (int fid : entries[kDbRowsArchive].valid_file_ids) {
        auto bytes = index->ReadFile(kDbRowsArchive, fid);
        if (bytes.size() < 2) continue;
        std::string hex; for (std::size_t i = 0; i < bytes.size() && i < 120; ++i) { hex.push_back(hx[bytes[i] >> 4]); hex.push_back(hx[bytes[i] & 15]); }
        std::size_t len = bytes.size();
        InputStream s(std::move(bytes));
        int master = -1; bool bad = false, ended = false;
        std::map<int, int> rowTypes;
        while (s.remaining() > 0 && !bad) {
            int op = s.ReadUnsignedByte();
            opHist[op]++;
            if (op == 0) { ended = true; break; }
            if (op == 4) { int t = s.ReadUnsignedSmart(); master = t >= 256 ? (t >> 8) : t; continue; }
            if (op != 3) { bad = true; break; }
            s.ReadUnsignedByte();
            while (s.remaining() > 0) {
                int b = s.ReadUnsignedByte();
                if (b == 0xFF) break;
                int subN = s.ReadUnsignedByte();
                if (subN <= 0) continue;
                std::vector<int> types((std::size_t)subN);
                for (int i = 0; i < subN; ++i) { types[i] = s.ReadUnsignedSmart(); typeHist[types[i]]++; rowTypes[types[i]]++; }
                int rowCount = s.ReadUnsignedSmart();
                if (rowCount < 0 || rowCount > 100000) { bad = true; break; }
                for (int r = 0; r < rowCount && !bad; ++r)
                    for (int sub = 0; sub < subN; ++sub) {
                        if (s.remaining() <= 0) { bad = true; break; }
                        if (types[sub] == 0x24) s.ReadString(); else s.ReadInt();
                    }
            }
        }
        ++total;
        T& t = tables[master];
        t.rows++;
        for (auto& kv : rowTypes) t.types[kv.first] += kv.second;
        if (!bad && ended && s.remaining() == 0) t.clean++;
        else {
            t.bad++;
            if (t.samples.size() < 3) t.samples.push_back(std::to_string(fid) + ":" + std::to_string(len) + ":rem" + std::to_string((int)s.remaining()) + ":" + hex);
        }
    }
    std::string out = "{\"rows\":" + std::to_string(total) + ",\"types\":{";
    bool f = true;
    for (auto& kv : typeHist) { out += (f ? "" : ",") + std::string("\"") + std::to_string(kv.first) + "\":" + std::to_string(kv.second); f = false; }
    out += "},\"ops\":{"; f = true;
    for (auto& kv : opHist) { out += (f ? "" : ",") + std::string("\"") + std::to_string(kv.first) + "\":" + std::to_string(kv.second); f = false; }
    out += "},\"tables\":{"; f = true;
    for (auto& kv : tables) {
        if (!kv.second.bad) continue;
        out += (f ? "" : ",") + std::string("\"") + std::to_string(kv.first) + "\":{\"rows\":" + std::to_string(kv.second.rows) + ",\"bad\":" + std::to_string(kv.second.bad) + ",\"types\":{";
        f = false; bool g = true;
        for (auto& tv : kv.second.types) { out += (g ? "" : ",") + std::string("\"") + std::to_string(tv.first) + "\":" + std::to_string(tv.second); g = false; }
        out += "},\"samples\":[";
        for (std::size_t i = 0; i < kv.second.samples.size(); ++i) out += (i ? ",\"" : "\"") + kv.second.samples[i] + "\"";
        out += "]}";
    }
    out += "}}";
    return out;
}

std::string DbRowDumpJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return "[]";
    constexpr int kDbRowsArchive = 41;
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kDbRowsArchive) return "[]";
    std::string out = "["; bool first = true;
    for (int fid : entries[kDbRowsArchive].valid_file_ids) {
        auto bytes = index->ReadFile(kDbRowsArchive, fid);
        if (bytes.size() < 2) continue;
        InputStream s(std::move(bytes));
        int master = -1, subt = 0;
        std::map<int, std::string> cols; std::map<int, int> ctype;
        bool bad = false;
        while (s.remaining() > 0 && !bad) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            if (op == 4) { int t = s.ReadUnsignedSmart(); master = t >= 256 ? (t >> 8) : t; subt = t >= 256 ? (t & 0xff) : 0; continue; }
            if (op != 3) { probe::unknown(probe::kUnkDbrow, op); break; }
            s.ReadUnsignedByte();
            while (s.remaining() > 0) {
                int b = s.ReadUnsignedByte();
                if (b == 0xFF) break;
                int columnId = b & 0x3F;
                int subN = s.ReadUnsignedByte();
                if (subN <= 0) continue;
                std::vector<int> types((std::size_t)subN);
                for (int i = 0; i < subN; ++i) types[i] = s.ReadUnsignedSmart();
                int rowCount = s.ReadUnsignedSmart();
                for (int r = 0; r < rowCount && !bad; ++r)
                    for (int sub = 0; sub < subN; ++sub) {
                        if (s.remaining() <= 0) { bad = true; break; }
                        int col = columnId + sub;
                        std::string& c = cols[col];
                        ctype[col] = types[sub];
                        if (!c.empty()) c += ",";
                        if (types[sub] == 0x24) {
                            std::string v = s.ReadString(), q = "\"";
                            for (char ch : v) { if (ch == '"' || ch == '\\') q += '\\'; if ((unsigned char)ch >= 0x20) q += ch; }
                            c += q + "\"";
                        } else c += std::to_string(s.ReadInt());
                    }
            }
        }
        out += first ? "" : ","; first = false;
        out += "{\"id\":" + std::to_string(fid) + ",\"table\":" + std::to_string(master) + ",\"sub\":" + std::to_string(subt) + ",\"cols\":{";
        bool f = true;
        for (auto& kv : cols) { out += (f ? "" : ",") + std::string("\"") + std::to_string(kv.first) + "\":[" + kv.second + "]"; f = false; }
        out += "},\"types\":{"; f = true;
        for (auto& kv : ctype) { out += (f ? "" : ",") + std::string("\"") + std::to_string(kv.first) + "\":" + std::to_string(kv.second); f = false; }
        out += "}}";
    }
    return out + "]";
}

std::map<int, std::string> g_dbrows_memo;   // under g_mu; cleared on cache update
std::string DbRowsJson(int masterTable) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto& s_dbrows_memo = g_dbrows_memo;
    { auto it = s_dbrows_memo.find(masterTable); if (it != s_dbrows_memo.end()) return it->second; }
    auto* index = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!index || !index->ready()) return "[]";
    // Wardrobe catalogue (table 163) exceeds the 2,000-row guard.
    const int kMaxRows = (masterTable == 163) ? 6000 : 2000;
    constexpr int kDbRowsArchive = 41;
    // Table id (CS2-space) = sub*128 + master; the row's op-4 tag = master*256 + sub. Ids < 128 match any subtable;
    // ids >= 128 require the exact (master, sub) pair.
    const int wantMaster = masterTable & 127, wantSub = masterTable >> 7;
    const auto& entries = index->ref().entries();
    if ((int)entries.size() <= kDbRowsArchive) return "[]";
    auto jstr = [](const std::string& v) {
        std::string r = "\"";
        for (char c : v) { if (c == '"' || c == '\\') r += '\\';
                           if ((unsigned char)c >= 0x20) r += c; }
        r += '"'; return r;
    };
    std::string out = "["; int emitted = 0;
    for (int fid : entries[kDbRowsArchive].valid_file_ids) {
        if (emitted >= kMaxRows) break;
        auto bytes = index->ReadFile(kDbRowsArchive, fid);
        if (bytes.size() < 2) continue;
        InputStream s(std::move(bytes));
        int master = -1, sub = 0; bool bad = false;
        std::map<int, std::vector<int>>         icols;
        std::map<int, std::vector<std::string>> scols;
        while (s.remaining() > 0 && !bad) {
            int op = s.ReadUnsignedByte();
            if (op == 0) break;
            if (op == 4) {                       // table tag: (master<<8)|subtable when >= 256
                int t = s.ReadUnsignedSmart();
                master = t >= 256 ? (t >> 8) : t;
                sub    = t >= 256 ? (t & 0xff) : 0;
                continue;
            }
            if (op != 3) { probe::unknown(probe::kUnkDbrow, op); break; }
            s.ReadUnsignedByte();                // totalCols (unused)
            while (s.remaining() > 0) {
                int b = s.ReadUnsignedByte();
                if (b == 0xFF) break;
                int columnId = b & 0x3F;
                int subN = s.ReadUnsignedByte();
                if (subN <= 0) continue;
                std::vector<int> types((std::size_t)subN);
                for (int i = 0; i < subN; ++i) types[i] = s.ReadUnsignedSmart();
                int rowCount = s.ReadUnsignedSmart();
                for (int r = 0; r < rowCount && !bad; ++r) {
                    for (int sub = 0; sub < subN; ++sub) {
                        if (s.remaining() <= 0) { bad = true; break; }
                        int col = columnId + sub;
                        if (types[sub] == 0x24) scols[col].push_back(s.ReadString());
                        else                    icols[col].push_back(s.ReadInt());
                    }
                }
            }
        }
        if (master != wantMaster || (icols.empty() && scols.empty())) continue;
        if (wantSub && sub != wantSub) continue;
        out += (emitted ? "," : ""); ++emitted;
        out += "{\"f\":" + std::to_string(fid) + ",\"i\":{";
        bool f1 = true;
        for (const auto& kv : icols) {
            out += (f1 ? "" : ","); f1 = false;
            out += "\"" + std::to_string(kv.first) + "\":[";
            for (std::size_t i = 0; i < kv.second.size(); ++i)
                out += (i ? "," : "") + std::to_string(kv.second[i]);
            out += "]";
        }
        out += "},\"s\":{"; f1 = true;
        for (const auto& kv : scols) {
            out += (f1 ? "" : ","); f1 = false;
            out += "\"" + std::to_string(kv.first) + "\":[";
            for (std::size_t i = 0; i < kv.second.size(); ++i)
                out += (i ? "," : "") + jstr(kv.second[i]);
            out += "]";
        }
        out += "}}";
    }
    out += "]";
    if (emitted > 0) s_dbrows_memo[masterTable] = out;
    return out;
}

std::string GetBuffName(int id) {
    if (id <= 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadBuffNamesLocked();
    std::string n = LookupBuffNameAdj(id, g_buff_names);
    return n.empty() ? LookupBuffNameAdj(id, g_debuff_names) : n;
}

std::string GetDebuffName(int id) {
    if (id <= 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadBuffNamesLocked();
    std::string n = LookupBuffNameAdj(id, g_debuff_names);
    return n.empty() ? LookupBuffNameAdj(id, g_buff_names) : n;
}

int GetBuffKind(int id) {
    if (id <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadBuffNamesLocked();
    for (int d : { 0, -1, 1 }) {                 // same inactive/active adjacency as the name
        auto it = g_buff_kind.find(id + d);
        if (it != g_buff_kind.end()) return it->second;
    }
    return 0;
}

bool GetBuffIconIsItem(int id) {
    if (id <= 0) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    LoadBuffNamesLocked();
    for (int d : { 0, -1, 1 }) {                 // same inactive/active adjacency as the name
        auto it = g_buff_icon_item.find(id + d);
        if (it != g_buff_icon_item.end()) return it->second;
    }
    return false;
}


namespace { const int kItemXpTable[20] = {
    0, 1160, 2607, 5176, 8286, 11760, 15835, 21152, 28761, 40120,
    57095, 81960, 117397, 166496, 232755, 320080, 432785, 575592, 753631, 972440 }; }
int ItemLevelFromXp(int item_xp) {
    // kItemXpTable[L] = XP to reach level L+1.
    if (item_xp <= 0) return 1;
    for (int level = 1; level < 20; ++level)
        if (item_xp < kItemXpTable[level]) return level;
    return 20;
}

// Assumes g_mu held. Archive id = rx | (ry << 7); rx must fit 7 bits, ry capped at 255 for the (rx<<8|ry) memo key.
static const std::vector<LocPlacement>& RegionLocationsLocked(int region_x, int region_y) {
    static const std::vector<LocPlacement> kEmpty;
    if (region_x < 0 || region_x > 127 || region_y < 0 || region_y > 255) return kEmpty;
    int key = (region_x << 8) | region_y;
    auto hit = g_region_cache.find(key);
    if (hit == g_region_cache.end()) {
        RegionMemo<std::vector<LocPlacement>> e;
        auto* index = g_store ? g_store->Get(kIndexMaps) : nullptr;
        if (index) {
            int archive = region_x | (region_y << 7);
            for (int file : {0, 1}) {   // 0 = land, 1 = water
                auto bytes = index->ReadFile(archive, file);
                if (bytes.empty()) { if (FileListed(index, archive, file)) e.retry = true; continue; }
                auto part = DecodeMapLocations(std::move(bytes));
                e.value.insert(e.value.end(), part.begin(), part.end());
            }
        }
        if (e.retry) RegionRetryLocked();
        hit = g_region_cache.emplace(key, std::move(e)).first;
    }
    hit->second.used = g_region_call;
    if (hit->second.retry) g_region_retry_seen = true;
    return hit->second.value;
}

std::vector<LocPlacement> RegionLocations(int region_x, int region_y) {
    if (region_x < 0 || region_x > 127 || region_y < 0 || region_y > 255) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    return RegionLocationsLocked(region_x, region_y);
}

void RegionBlockedFill(int player_x, int player_y, int plane, int radius,
                       std::vector<std::uint8_t>& out) {
    if (radius < 1) radius = 1;
    const int T = 2 * radius + 1;
    out.assign((std::size_t)T * T, 0);
    if (plane < 0 || plane > 3) plane = 0;

    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    for (int gx = 0; gx < T; ++gx) {
        for (int gy = 0; gy < T; ++gy) {
            int wx = player_x - radius + gx, wy = player_y - radius + gy;
            if (wx < 0 || wy < 0) continue;
            int rx = wx >> 6, ry = wy >> 6;
            if (rx > 127 || ry > 255) continue;
            const auto& grid = RegionBlockedGridLocked(rx, ry);
            int lx = wx & 0x3f, ly = wy & 0x3f;
            out[(std::size_t)gx * T + gy] = grid[(plane * 64 + lx) * 64 + ly];
        }
    }
}

namespace {
// Per-plane cache heights are deltas: absolute surface = sum through the effective plane; a bridge column
// (0x2 on plane 1) shifts the surface one plane up. Entity fine-z = 32 * absolute height.
int EffPlaneLocked(const MapTileData& td, int lx, int ly, int plane) {
    std::size_t si = (std::size_t)(64 + lx) * 64 + ly;
    if (si < td.settings.size() && (td.settings[si] & 0x2) && plane < 3) return plane + 1;
    return plane;
}
std::int16_t AbsSumLocked(const MapTileData& td, int lx, int ly, int ep) {
    int sum = 0; bool any = false;
    for (int z = 0; z <= ep; ++z) {
        std::size_t i = (std::size_t)(z * 64 + lx) * 64 + ly;
        if (i >= td.heights.size()) break;
        std::int16_t v = td.heights[i];
        if (v == (std::int16_t)-32768) { if (z == 0) break; continue; }
        sum += v; any = true;
    }
    return any ? (std::int16_t)sum : (std::int16_t)-32768;
}
std::int16_t AbsHeightLocked(const MapTileData& td, int lx, int ly, int plane) {
    return AbsSumLocked(td, lx, ly, EffPlaneLocked(td, lx, ly, plane));
}
}  // namespace

int TileEffPlane(int wx, int wy, int plane) {
    if (wx < 0 || wy < 0) return plane;
    if (plane < 0 || plane > 3) plane = 0;
    int rx = wx >> 6, ry = wy >> 6;
    if (rx > 127 || ry > 255) return plane;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    return EffPlaneLocked(RegionTilesLocked(rx, ry), wx & 0x3f, wy & 0x3f, plane);
}

std::int16_t TileHeightAtPlane(int wx, int wy, int eff_plane) {
    if (wx < 0 || wy < 0 || eff_plane < 0 || eff_plane > 3) return (std::int16_t)-32768;
    int rx = wx >> 6, ry = wy >> 6;
    if (rx > 127 || ry > 255) return (std::int16_t)-32768;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    return AbsSumLocked(RegionTilesLocked(rx, ry), wx & 0x3f, wy & 0x3f, eff_plane);
}

void TileCornerHeights(int wx, int wy, int plane, std::int16_t out[4]) {
    out[0] = out[1] = out[2] = out[3] = (std::int16_t)-32768;
    if (wx < 0 || wy < 0) return;
    if (plane < 0 || plane > 3) plane = 0;
    int rx = wx >> 6, ry = wy >> 6;
    if (rx > 127 || ry > 255) return;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    const int ep = EffPlaneLocked(RegionTilesLocked(rx, ry), wx & 0x3f, wy & 0x3f, plane);
    static const int CX[4] = { 0, 1, 1, 0 }, CY[4] = { 0, 0, 1, 1 };
    for (int c = 0; c < 4; ++c) {
        int cwx = wx + CX[c], cwy = wy + CY[c];
        int crx = cwx >> 6, cry = cwy >> 6;
        if (crx > 127 || cry > 255) continue;
        out[c] = AbsSumLocked(RegionTilesLocked(crx, cry), cwx & 0x3f, cwy & 0x3f, ep);
    }
}

std::int16_t TileHeight(int wx, int wy, int plane) {
    if (wx < 0 || wy < 0) return (std::int16_t)-32768;
    if (plane < 0 || plane > 3) plane = 0;
    int rx = wx >> 6, ry = wy >> 6;
    if (rx > 127 || ry > 255) return (std::int16_t)-32768;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    const auto& td = RegionTilesLocked(rx, ry);
    return AbsHeightLocked(td, wx & 0x3f, wy & 0x3f, plane);
}

void RegionCornerHeightsFill(int player_x, int player_y, int plane, int radius,
                             std::vector<std::int16_t>& out) {
    if (radius < 1) radius = 1;
    const int T = 2 * radius + 1;          // tiles per axis
    out.assign((std::size_t)T * T * 4, (std::int16_t)-32768);
    if (plane < 0 || plane > 3) plane = 0;
    static const int CX[4] = { 0, 1, 1, 0 }, CY[4] = { 0, 0, 1, 1 };   // SW,SE,NE,NW

    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    for (int tx = 0; tx < T; ++tx) {
        for (int ty = 0; ty < T; ++ty) {
            const int wx = player_x - radius + tx, wy = player_y - radius + ty;
            if (wx < 0 || wy < 0) continue;
            const int rx = wx >> 6, ry = wy >> 6;
            if (rx > 127 || ry > 255) continue;
            const int ep = EffPlaneLocked(RegionTilesLocked(rx, ry), wx & 0x3f, wy & 0x3f, plane);
            const std::size_t base = ((std::size_t)tx * T + ty) * 4;
            for (int c = 0; c < 4; ++c) {
                const int cwx = wx + CX[c], cwy = wy + CY[c];
                const int crx = cwx >> 6, cry = cwy >> 6;
                if (crx > 127 || cry > 255) continue;
                out[base + c] = AbsSumLocked(RegionTilesLocked(crx, cry), cwx & 0x3f, cwy & 0x3f, ep);
            }
        }
    }
}

void RegionHeightsFill(int player_x, int player_y, int plane, int radius,
                       std::vector<std::int16_t>& out) {
    if (radius < 1) radius = 1;
    const int N = 2 * radius + 2;   // corner-tile lattice (matches the overlay grid)
    out.assign((std::size_t)N * N, (std::int16_t)-32768);
    if (plane < 0 || plane > 3) plane = 0;

    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    RegionMemoBeginLocked();
    for (int gx = 0; gx < N; ++gx) {
        for (int gy = 0; gy < N; ++gy) {
            int wx = player_x - radius + gx, wy = player_y - radius + gy;
            if (wx < 0 || wy < 0) continue;
            int rx = wx >> 6, ry = wy >> 6;
            if (rx > 127 || ry > 255) continue;
            const auto& td = RegionTilesLocked(rx, ry);
            out[(std::size_t)gx * N + gy] = AbsHeightLocked(td, wx & 0x3f, wy & 0x3f, plane);
        }
    }
}

// archive 0 "details": cstr internal name, cstr display name, 11-byte header (u8 flags, u32, u32 bg colour, u8, u8 zoom), u8 record count; 17-byte records: u8 type, source rect x0,y0,x1,y1, display rect x0,y0,x1,y1 (u16 tiles, inclusive).
// archive 1 "compositemap": u16 count, records u8 type; type 0 = u8 planes, u16 srcX, u16 srcY, u8 dstPlane, u16 dstX, u16 dstY. archive 4 / 2: u32 length + PNG (full composited image, 1 px per tile, north up) / thumbnail.
namespace {
struct WmZone { int planes, sx, sy, dp, dx, dy; };
struct WmArea {
    int id = -1; std::string name, display; int flags = 0, bg = 0, zoom = 100;
    std::vector<std::array<int, 8>> rects;   // src x0,y0,x1,y1, dst x0,y0,x1,y1 (tiles, inclusive)
    std::vector<WmZone> zones;
    int x0 = 0, y0 = 0, x1 = -1, y1 = -1;    // display squares covered by the zone table
    int imgW = 0, imgH = 0;                  // full image size (px)
};
std::string g_wmAreasJson;                   // memo: built once (static cache data)
bool wm_read_png_size(const std::vector<std::uint8_t>& f, int& w, int& h) {
    if (f.size() < 4 + 24) return false;
    std::size_t off = 4;                     // u32 length prefix, then the PNG
    if (!(f[off] == 0x89 && f[off+1] == 'P' && f[off+2] == 'N' && f[off+3] == 'G')) return false;
    auto be32 = [&](std::size_t p) { return ((int)f[p] << 24) | ((int)f[p+1] << 16) | ((int)f[p+2] << 8) | (int)f[p+3]; };
    w = be32(off + 16); h = be32(off + 20);
    return w > 0 && h > 0;
}
}  // namespace

std::string MapAreasJson() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    if (!g_wmAreasJson.empty()) return g_wmAreasJson;
    auto* idx = g_store ? g_store->Get(kIndexWorldMap) : nullptr;
    if (!idx || !idx->ready()) return "{}";
    const auto& ents = idx->ref().entries();
    if (ents.size() < 5) return "{}";
    auto jstr = [](const std::string& v) {
        std::string r = "\"";
        for (char c : v) { if (c == '"' || c == '\\') r += '\\'; if ((unsigned char)c >= 0x20) r += c; }
        r += '"'; return r;
    };
    std::string out = "{"; bool first = true; int emitted = 0;
    bool missed = false;                      // a listed file read empty: answer, but do not memoise
    for (int fid : ents[0].valid_file_ids) {
        auto d = idx->ReadFile(0, fid);
        if (d.empty()) missed = true;
        if (d.size() < 14) continue;
        WmArea a; a.id = fid;
        std::size_t p = 0;
        auto cstr = [&](std::string& dst) { while (p < d.size() && d[p]) dst.push_back((char)d[p++]); if (p < d.size()) ++p; };
        cstr(a.name); cstr(a.display);
        if (p + 12 > d.size()) continue;
        a.flags = d[p]; p += 1; p += 4;                                          // u8 flags, u32 (unresolved)
        a.bg = ((int)d[p] << 24) | ((int)d[p+1] << 16) | ((int)d[p+2] << 8) | (int)d[p+3]; p += 4;
        p += 1;                                                                  // u8 (1 on 949)
        a.zoom = d[p]; p += 1;
        int nrect = d[p]; p += 1;
        for (int i = 0; i < nrect && p + 17 <= d.size(); ++i) {
            int t = d[p]; (void)t;
            auto u16 = [&](std::size_t q) { return ((int)d[q] << 8) | d[q+1]; };
            a.rects.push_back({ u16(p+1), u16(p+3), u16(p+5), u16(p+7), u16(p+9), u16(p+11), u16(p+13), u16(p+15) }); p += 17;
        }
        auto c = idx->ReadFile(1, fid);
        if (c.empty() && FileListed(idx, 1, fid)) missed = true;
        if (c.size() >= 2) {
            int n = ((int)c[0] << 8) | c[1]; std::size_t q = 2;
            auto u16 = [&](std::size_t k) { return ((int)c[k] << 8) | c[k+1]; };
            for (int i = 0; i < n; ++i) {
                if (q >= c.size()) break;
                int t = c[q];
                if (t == 0) {
                    if (q + 11 > c.size()) break;
                    WmZone z{ c[q+1], u16(q+2), u16(q+4), c[q+6], u16(q+7), u16(q+9) };
                    a.zones.push_back(z); q += 11;
                } else {
                    // Zone-level (8x8) record, 15 bytes; skip.
                    if (q + 15 > c.size()) break;
                    q += 15;
                }
            }
        }
        for (const auto& z : a.zones) {
            if (a.x1 < a.x0) { a.x0 = a.x1 = z.dx; a.y0 = a.y1 = z.dy; }
            a.x0 = std::min(a.x0, z.dx); a.x1 = std::max(a.x1, z.dx);
            a.y0 = std::min(a.y0, z.dy); a.y1 = std::max(a.y1, z.dy);
        }
        auto img = idx->ReadFile(4, fid);
        if (img.empty() && FileListed(idx, 4, fid)) missed = true;
        wm_read_png_size(img, a.imgW, a.imgH);
        if (a.zones.empty() && a.imgW == 0) continue;
        out += first ? "" : ","; first = false; ++emitted;
        out += "\"" + std::to_string(a.id) + "\":{\"n\":" + jstr(a.name) + ",\"dn\":" + jstr(a.display) +
               ",\"zoom\":" + std::to_string(a.zoom) + ",\"bg\":" + std::to_string(a.bg & 0xFFFFFF) +
               ",\"x0\":" + std::to_string(a.x0) + ",\"y0\":" + std::to_string(a.y0) +
               ",\"x1\":" + std::to_string(a.x1) + ",\"y1\":" + std::to_string(a.y1) +
               ",\"w\":" + std::to_string(a.imgW) + ",\"h\":" + std::to_string(a.imgH) + ",\"z\":[";
        bool f2 = true;
        for (const auto& z : a.zones) {
            out += f2 ? "" : ","; f2 = false;
            out += "[" + std::to_string(z.planes) + "," + std::to_string(z.sx) + "," + std::to_string(z.sy) + "," +
                   std::to_string(z.dp) + "," + std::to_string(z.dx) + "," + std::to_string(z.dy) + "]";
        }
        out += "],\"r\":[";
        f2 = true;
        for (const auto& r : a.rects) {
            out += f2 ? "" : ","; f2 = false;
            out += "[" + std::to_string(r[0]) + "," + std::to_string(r[1]) + "," + std::to_string(r[2]) + "," + std::to_string(r[3]) + "," +
                   std::to_string(r[4]) + "," + std::to_string(r[5]) + "," + std::to_string(r[6]) + "," + std::to_string(r[7]) + "]";
        }
        out += "]}";
    }
    out += "}";
    if (emitted && !missed) g_wmAreasJson = out;
    return out;
}

std::string MapAreaImageDataUrl(int areaId, bool thumb) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = g_store ? g_store->Get(kIndexWorldMap) : nullptr;
    if (!idx || !idx->ready() || areaId < 0) return {};
    auto f = idx->ReadFile(thumb ? 2 : 4, areaId);
    if (f.size() < 8) return {};
    std::size_t off = 0;
    // The full-size archive prefixes a u32 length; the thumbnail archive stores the bare PNG.
    if (!(f[0] == 0x89 && f[1] == 'P')) {
        std::size_t ln = ((std::size_t)f[0] << 24) | ((std::size_t)f[1] << 16) | ((std::size_t)f[2] << 8) | f[3];
        off = 4; if (ln > 0 && off + ln <= f.size()) f.resize(off + ln);
    }
    if (f.size() <= off + 8 || f[off] != 0x89) return {};
    std::vector<std::uint8_t> png(f.begin() + (std::ptrdiff_t)off, f.end());
    std::string b64 = base64(png);
    return b64.empty() ? std::string() : ("data:image/png;base64," + b64);
}

std::string SpriteDataUrl(int sprite_id) {
    if (sprite_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto hit = g_sprite_cache.find(sprite_id);
    if (hit != g_sprite_cache.end()) return hit->second;

    std::string url;
    auto* idx = g_store ? g_store->Get(kIndexSprites) : nullptr;
    if (idx) {
        auto png = SpriteAsPng(*idx, sprite_id);
        if (!png.empty()) {
            std::string b64 = base64(png);
            if (!b64.empty()) url = "data:image/png;base64," + b64;
        }
    }
    if (!url.empty()) g_sprite_cache[sprite_id] = url;
    return url;
}

std::string SpriteDataUrlScaled(int sprite_id, int px, int frame) {
    if (sprite_id < 0) return {};
    if (frame < 0) frame = 0;
    if (px <= 0 && frame == 0) return SpriteDataUrl(sprite_id);
    if (px <= 0) px = 64;
    if (px < 8) px = 8;
    if (px > 256) px = 256;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    const long long key = ((long long)sprite_id << 24) | ((long long)(frame & 0xFF) << 16) | px;
    auto hit = g_sprite_scaled_cache.find(key);
    if (hit != g_sprite_scaled_cache.end()) return hit->second;

    std::string url;
    auto* idx = g_store ? g_store->Get(kIndexSprites) : nullptr;
    if (idx) {
        auto png = SpriteAsPngScaled(*idx, sprite_id, px, frame);
        if (!png.empty()) {
            std::string b64 = base64(png);
            if (!b64.empty()) url = "data:image/png;base64," + b64;
        }
    }
    if (!url.empty()) g_sprite_scaled_cache[key] = url;   // never memoise a miss (see SpriteDataUrl)
    return url;
}

// Sprite archive id whose reference-table name hash (Jagex ASCII hash) matches `name`, e.g. "modicons". -1 if none.
int SpriteIdByName(const std::string& name) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = g_store ? g_store->Get(kIndexSprites) : nullptr;
    if (!idx || !idx->ready()) return -1;
    // The name hash is the reference table's `identifier`, not `hash`.
    const int want = NameHash(name);
    const auto& ents = idx->ref().entries();
    for (std::size_t i = 0; i < ents.size(); ++i)
        if (ents[i].identifier == want && ents[i].identifier != -1) return (int)i;
    return -1;
}

std::vector<std::uint8_t> SpriteRgba(int sprite_id, int& w, int& h) {
    w = h = 0;
    if (sprite_id < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = g_store ? g_store->Get(kIndexSprites) : nullptr;
    if (!idx) return {};
    return SpriteRawRgba(*idx, sprite_id, w, h);
}

std::vector<std::uint8_t> SpritePng(int sprite_id, int frame) {
    if (sprite_id < 0 || frame < 0) return {};
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = g_store ? g_store->Get(kIndexSprites) : nullptr;
    if (!idx) return {};
    return SpriteAsPngScaled(*idx, sprite_id, 4096, frame);
}

std::string ItemIconCoverageJson(bool (*has)(int item_id)) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    long long items = 0, with = 0;
    std::string missing;
    auto* idx = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (idx && idx->ready()) {
        const auto& entries = idx->ref().entries();
        for (int a = 0; a < (int)entries.size(); ++a) {
            for (int fid : entries[a].valid_file_ids) {
                auto bytes = idx->ReadFile(a, fid);
                if (bytes.empty()) continue;
                const int id = (a << 8) | fid;
                ItemDef def = DecodeItem(id, std::move(bytes));
                if (def.name.empty() || def.name == "null") continue;
                ++items;
                if (has(id)) { ++with; continue; }
                if (!missing.empty()) missing += ',';
                missing += std::to_string(id);
            }
        }
    }
    return "{\"items\":" + std::to_string(items) + ",\"withIcon\":" + std::to_string(with) +
           ",\"missing\":[" + missing + "]}";
}

// Unknown-opcode probe (Probe.h): brute-force the payload size that lets each failing record parse cleanly. Holds g_mu.
std::string CacheProbeUnknownOps() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    if (!g_store) return "cache not open\n";
    std::string log;
    auto probe_index = [&](const char* name, int index_id, int archive, auto&& decode) {
        auto* idx = g_store->Get(index_id);
        if (!idx || !idx->ready()) { log += std::string(name) + ": index not open\n"; return; }
        const auto& entries = idx->ref().entries();
        int a0 = archive >= 0 ? archive : 0, a1 = archive >= 0 ? archive + 1 : (int)entries.size();
        std::unordered_map<int, std::vector<std::vector<std::uint8_t>>> failing;
        int total = 0;
        probe::g_op = -1;
        for (int a = a0; a < a1 && a < (int)entries.size(); ++a)
            for (int fid : entries[a].valid_file_ids) {
                auto bytes = idx->ReadFile(a, fid);
                if (bytes.empty()) continue;
                ++total;
                int st = decode(bytes);
                if (st > 0 && st < 256 && failing[st].size() < 400) failing[st].push_back(std::move(bytes));
            }
        log += std::string(name) + ": " + std::to_string(total) + " records\n";
        for (auto& kv : failing) {
            const int op = kv.first; auto& recs = kv.second;
            log += "  opcode " + std::to_string(op) + ": " + std::to_string(recs.size()) + " failing records (capped at 400); first records (hex from the opcode byte):\n";
            for (size_t i = 0; i < recs.size() && i < 400; ++i) {
                probe::g_op = -1; (void)decode(recs[i]);
                int from = probe::g_stop > 0 ? probe::g_stop - 1 : 0; char hx[6];
                std::string lens;
                for (int L = 0; L <= 300; ++L) { probe::g_op = op; probe::g_len = L; int st = decode(recs[i]); if (st == 0 && probe::g_tail == 0) { if (!lens.empty()) lens += ','; lens += std::to_string(L); } }
                probe::g_op = -1;
                log += "    stop@" + std::to_string(from) + "/" + std::to_string(recs[i].size()) + " len=[" + lens + "] whole record: ";
                for (int k = 0; k < (int)recs[i].size() && k < 600; ++k) { std::snprintf(hx, sizeof(hx), (k == from ? "|%02x " : "%02x "), recs[i][k]); log += hx; }
                log += "\n";
            }
            std::vector<std::pair<int, int>> res;
            for (int L = 0; L <= 200; ++L) {
                probe::g_op = op; probe::g_len = L; int okc = 0, okAny = 0;
                for (const auto& r : recs) { int st = decode(r); if (st == 0) { ++okAny; if (probe::g_tail == 0) ++okc; } }
                res.push_back({ okc * 1000 + okAny, L });
            }
            std::sort(res.rbegin(), res.rend());
            for (int i = 0; i < 6 && i < (int)res.size(); ++i)
                log += "    L=" + std::to_string(res[i].second) + " exact=" + std::to_string(res[i].first / 1000) + " clean=" + std::to_string(res[i].first % 1000) + " of " + std::to_string(recs.size()) + "\n";
        }
        probe::g_op = -1;
    };
    probe_index("npcs", kIndexNpcs, -1, [](const std::vector<std::uint8_t>& b) { int st = 0; DecodeNpc(0, b, &st); return st; });
    probe_index("objects", kIndexLocations, -1, [](const std::vector<std::uint8_t>& b) { int st = 0; DecodeLoc(0, b, &st); return st; });
    probe_index("items", kIndexItems, -1, [](const std::vector<std::uint8_t>& b) { int st = 0; DecodeItem(0, b, &st); return st; });
    probe_index("quests", kIndexConfigs, kQuestArchive, [](const std::vector<std::uint8_t>& b) { int st = 0; QuestDef q; DecodeQuestFile(b, q, &st); return st; });
    AchievementsProbeUnknown(log);
    probe::g_op = -1;
    return log;
}

// Every record of a kind walked with nothing but the game's shapes: a kind whose shapes are right
// ends each record on its closing zero with no byte left over. Holds g_mu.
std::string CacheFormatCheck() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    if (!g_store) return "cache not open\n";
    std::string log;
    {   // as a user's client meets it: no shapes loaded yet, the item decoder not knowing the name opcode
        bool cold = false;
        { std::lock_guard<std::mutex> fl(gamefmt::Mu()); cold = gamefmt::All().empty(); }
        auto* idx = g_store->Get(kIndexItems);
        if (cold && idx && idx->ready()) {
            const auto& entries = idx->ref().entries();
            int n = 0, clean = 0;
            probe::g_hide = 2;
            for (int a = 0; a < (int)entries.size() && n < 3000; ++a)
                for (int fid : entries[a].valid_file_ids) {
                    auto bytes = idx->ReadFile(a, fid);
                    if (bytes.empty()) continue;
                    int st = 0; DecodeItem(0, bytes, &st);
                    ++n; if (st == 0) ++clean;
                }
            probe::g_hide = -1;
            log += "cold start, item names hidden from the decoder: " + std::to_string(clean) + " of " + std::to_string(n) + " records end cleanly (the shapes loaded themselves)\n";
        }
    }
    std::vector<gamefmt::Type> types;
    { std::lock_guard<std::mutex> fl(gamefmt::Mu()); types = gamefmt::All(); }
    log += std::to_string(types.size()) + " record kinds read from the game's decoders\n";
    long long ignored = 0;
    auto walk = [&ignored](const gamefmt::Type& t, const std::vector<std::uint8_t>& b, int& why) {
        InputStream s(b); int last = -1; why = 0;
        return WalkOps(s, last, [&](int op) {
            auto it = t.shape.find(op);
            if (it == t.shape.end()) { ++ignored; return true; }   // the game's decoder has no case for it: it reads nothing
            if (!gamefmt::Skip(s, it->second)) { why = 2; return false; }
            return true;
        });
    };
    auto check = [&](const char* name, int index_id, auto&& decode) {
        auto* idx = g_store->Get(index_id);
        if (!idx || !idx->ready()) { log += std::string(name) + ": index not open\n"; return; }
        const auto& entries = idx->ref().entries();
        std::vector<std::vector<std::uint8_t>> recs;
        for (int a = 0; a < (int)entries.size(); ++a)
            for (int fid : entries[a].valid_file_ids) { auto bytes = idx->ReadFile(a, fid); if (!bytes.empty()) recs.push_back(std::move(bytes)); }
        // the kind these records belong to: the one whose shapes never contradict them
        const gamefmt::Type* best = nullptr; int bestBad = 1 << 30, bestClean = -1;
        for (const gamefmt::Type& t : types) {
            int clean = 0, bad = 0, why = 0;
            for (std::size_t i = 0; i < recs.size(); i += (recs.size() / 300) + 1) { const int st = walk(t, recs[i], why); if (st == 0) ++clean; else if (why != 2) ++bad; }
            if (bad < bestBad || (bad == bestBad && clean > bestClean)) { bestBad = bad; bestClean = clean; best = &t; }
        }
        if (!best) { log += std::string(name) + ": no kind\n"; return; }
        int clean = 0, own = 0;
        std::map<int, int> notHandled, notFollowed, other;
        for (const auto& r : recs) {
            int why = 0;
            const int st = walk(*best, r, why);
            if (st == 0) ++clean; else if (why == 1) ++notHandled[st]; else if (why == 2) ++notFollowed[st]; else ++other[st];
            if (decode(r) == 0) ++own;
        }
        char b[240];
        std::snprintf(b, sizeof(b), "%s: %d records; the game's decoder %x (%d opcodes): %d end cleanly by its shapes alone; this client's decoder: %d clean\n",
                      name, (int)recs.size(), best->decoder, (int)best->shape.size(), clean, own);
        log += b;
        auto list = [&](const char* what, const std::map<int, int>& m) {
            if (m.empty()) return;
            log += std::string("  ") + what + ":";
            for (const auto& kv : m) log += " " + std::to_string(kv.first) + " x" + std::to_string(kv.second);
            log += "\n";
        };
        list("stopped at an opcode the game's decoder does not handle", notHandled);
        list("stopped at an opcode whose shape was not followed", notFollowed);
        list("did not end on the closing zero (256 ran off the end, 258 bytes left over)", other);
        // The step-over itself: this client's decoder acts as if it did not know one opcode at a time
        // and must still end every record cleanly, by the game's shape of that opcode alone.
        const std::size_t stride = recs.size() / 20000 + 1;
        int base = 0;
        for (std::size_t i = 0; i < recs.size(); i += stride) if (decode(recs[i]) == 0) ++base;
        int tried = 0, held = 0; std::string lost;
        for (const auto& kv : best->shape) {
            if (kv.second.find('?') != std::string::npos) continue;
            probe::g_hide = kv.first;
            int ok = 0;
            for (std::size_t i = 0; i < recs.size(); i += stride) if (decode(recs[i]) == 0) ++ok;
            probe::g_hide = -1;
            ++tried;
            if (ok == base) ++held; else lost += " " + std::to_string(kv.first) + " (" + std::to_string(base - ok) + ")";
        }
        std::snprintf(b, sizeof(b), "  opcodes hidden from this client's decoder one at a time, %d records each: %d of %d still end every record cleanly\n", base, held, tried);
        log += b;
        if (!lost.empty()) log += "  records lost with the opcode hidden:" + lost + "\n";
    };
    check("npcs", kIndexNpcs, [](const std::vector<std::uint8_t>& b) { int st = 0; DecodeNpc(0, b, &st); return st; });
    check("objects", kIndexLocations, [](const std::vector<std::uint8_t>& b) { int st = 0; DecodeLoc(0, b, &st); return st; });
    check("items", kIndexItems, [](const std::vector<std::uint8_t>& b) { int st = 0; DecodeItem(0, b, &st); return st; });
    return log;
}


std::string CacheKindsMap() {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    if (!g_store) return "cache not open\n";
    std::vector<gamefmt::Type> types;
    { std::lock_guard<std::mutex> fl(gamefmt::Mu()); types = gamefmt::All(); }
    if (types.empty()) return "no record kinds read from the game\n";
    // 0 clean, 1 an opcode the kind does not have, 2 a shape not followed, 3 a bad end
    auto walk = [](const gamefmt::Type& t, const std::vector<std::uint8_t>& b) {
        InputStream s(b); int last = -1, why = 0;
        const int st = WalkOps(s, last, [&](int op) {
            auto it = t.shape.find(op);
            if (it == t.shape.end()) return true;   // the game reads nothing for an opcode it has no case for
            if (!gamefmt::Skip(s, it->second)) { why = 2; return false; }
            return true;
        });
        return st == 0 ? 0 : why ? why : 3;
    };
    std::string out;
    auto fit = [&](const std::string& what, const std::vector<std::vector<std::uint8_t>>& recs, int total) {
        if (recs.empty()) return;
        struct Score { const gamefmt::Type* t; int clean, unread, bad; };
        std::vector<Score> sc;
        for (const gamefmt::Type& t : types) {
            Score s{ &t, 0, 0, 0 };
            for (const auto& r : recs) { const int w = walk(t, r); if (w == 0) ++s.clean; else if (w == 2) ++s.unread; else ++s.bad; }
            sc.push_back(s);
        }
        std::sort(sc.begin(), sc.end(), [](const Score& a, const Score& b) { return a.bad != b.bad ? a.bad < b.bad : a.clean > b.clean; });
        char b[320];
        const Score& a = sc[0];
        std::snprintf(b, sizeof(b), "%-14s %6d records (%d read): decoder %x%s%s  clean %d, unfollowed %d, contradicted %d",
                      what.c_str(), total, (int)recs.size(), a.t->decoder, a.t->kind.empty() ? "" : " ", a.t->kind.c_str(), a.clean, a.unread, a.bad);
        out += b;
        if (sc.size() > 1 && sc[1].bad == a.bad) { std::snprintf(b, sizeof(b), "   (tie with %x)", sc[1].t->decoder); out += b; }
        out += "\n";
    };
    auto gather = [&](SqliteIndexFile* idx, int onlyArchive, std::vector<std::vector<std::uint8_t>>& recs, int cap) {
        const auto& entries = idx->ref().entries();
        int total = 0;
        for (int a = 0; a < (int)entries.size(); ++a) {
            if (onlyArchive >= 0 && a != onlyArchive) continue;
            total += (int)entries[a].valid_file_ids.size();
        }
        const int stride = total / cap + 1;
        int k = 0;
        for (int a = 0; a < (int)entries.size(); ++a) {
            if (onlyArchive >= 0 && a != onlyArchive) continue;
            for (int fid : entries[a].valid_file_ids) {
                if (k++ % stride) continue;
                auto bytes = idx->ReadFile(a, fid);
                if (!bytes.empty()) recs.push_back(std::move(bytes));
            }
        }
        return total;
    };
    if (auto* cfg = g_store->Get(kIndexConfigs); cfg && cfg->ready()) {
        const auto& entries = cfg->ref().entries();
        for (int a = 0; a < (int)entries.size(); ++a) {
            if (entries[a].valid_file_ids.empty()) continue;
            std::vector<std::vector<std::uint8_t>> recs;
            const int total = gather(cfg, a, recs, 400);
            fit("configs/" + std::to_string(a), recs, total);
        }
    }
    for (int i : { 16, 17, 18, 19, 20, 21, 22, 26, 46, 57 }) {
        if (!g_store->Get(i)) { try { g_store->Add(i, 0); } catch (...) {} }
        auto* idx = g_store->Get(i);
        if (!idx || !idx->ready()) { out += "index " + std::to_string(i) + ": not open\n"; continue; }
        std::vector<std::vector<std::uint8_t>> recs;
        const int total = gather(idx, -1, recs, 400);
        fit("index " + std::to_string(i), recs, total);
    }
    return out;
}

namespace {
constexpr int kIndexSeqCfg = 20;   // archive = id >> 7, file = id & 0x7f
struct SeqDef {
    int status = -1;               // 0 read to its end; else the opcode it stopped at
    int frames = 0;                // frame-by-frame animations: their frames
    long long cycles = 0;          // and their length in client cycles (20 ms)
    int skeletal = -1, rangeFrom = -1, rangeTo = -1;
    std::map<int, std::vector<long long>> ops;   // every other opcode with its numbers
};
// Opcodes whose payload the game reads in a way the shapes do not follow: read here by their layout.
bool SeqSpecial(InputStream& s, int op, SeqDef& d) {
    auto list = [&](int count, int arrays, bool lengths) {
        if (count < 0 || count > 0x4000) return false;
        for (int a = 0; a < arrays; ++a)
            for (int k = 0; k < count; ++k) { const int v = s.ReadUnsignedShort(); if (lengths && a == 0) d.cycles += v; }
        if (lengths) d.frames += count;
        return !s.overran();
    };
    switch (op) {
        case 1: return list(s.ReadUnsignedShort(), 3, true);
        case 12: return list(s.ReadUnsignedByte(), 2, false);
        case 112: return list(s.ReadUnsignedShort(), 2, false);
        case 3: { const int n = s.ReadUnsignedByte(); s.skip(n); return !s.overran(); }
        case 13: {
            const int n = s.ReadUnsignedShort();
            for (int k = 0; k < n && !s.overran(); ++k) {
                const int keys = s.ReadUnsignedByte();
                if (keys) { s.ReadUnsignedShort(); s.ReadUnsignedByte(); for (int j = 0; j + 1 < keys; ++j) s.ReadUnsignedShort(); }
            }
            return !s.overran();
        }
        case 19: s.ReadUnsignedShort(); return !s.overran();
        case 20: s.skip(5); return !s.overran();
        case 119: s.ReadUnsignedShort(); s.ReadUnsignedByte(); return !s.overran();
        case 120: s.ReadUnsignedShort(); s.ReadUnsignedShort(); s.ReadUnsignedShort(); return !s.overran();
        case 249: {
            const int n = s.ReadUnsignedByte();
            for (int k = 0; k < n && !s.overran(); ++k) { const int str = s.ReadUnsignedByte(); s.Read24BitInt(); if (str) (void)s.ReadString(); else s.ReadInt(); }
            return !s.overran();
        }
    }
    return false;
}
const gamefmt::Type* SeqKind() {
    for (const gamefmt::Type& t : gamefmt::All()) if (t.kind == "jag::game::SeqType") return &t;
    return nullptr;
}
SeqDef DecodeSeq(const std::vector<std::uint8_t>& bytes, const gamefmt::Type* kind) {
    SeqDef d;
    InputStream s(bytes);
    int last = -1;
    d.status = WalkOps(s, last, [&](int op) {
        if (op == 1 || op == 3 || op == 12 || op == 13 || op == 19 || op == 20 || op == 112 || op == 119 || op == 120 || op == 249) return SeqSpecial(s, op, d);
        if (!kind) return op == 2 || op == 6 || op == 7 || op == 23 || op == 24 || op == 25 ? (s.ReadUnsignedShort(), !s.overran())
                        : op == 5 || op == 8 || op == 9 || op == 10 || op == 11 || op == 22 || op == 27 ? (s.ReadUnsignedByte(), !s.overran())
                        : op == 26 ? (s.ReadUnsignedShort(), s.ReadUnsignedShort(), !s.overran())
                        : op == 14 || op == 15 || op == 16 || op == 17 || op == 18;
        auto it = kind->shape.find(op);
        if (it == kind->shape.end()) { d.ops[op]; return true; }   // the game has no case for it: it reads nothing
        std::vector<long long> v;
        if (!gamefmt::Read(s, it->second, v)) return false;
        if (op == 25 && !v.empty()) d.skeletal = (int)v[0];
        if (op == 26 && v.size() >= 2) { d.rangeFrom = (int)v[0]; d.rangeTo = (int)v[1]; }
        d.ops[op] = std::move(v);
        return true;
    });
    return d;
}
}  // namespace

namespace {
std::mutex g_seq_mu;
std::unordered_map<int, int> g_seq_ms;   // animation id -> length in ms, -1 none
}

namespace {
std::mutex g_wear_mu;
std::unordered_map<int, int> g_wear_extra;
}

int ItemWearExtra(int item_id) {
    if (item_id < 0) return -1;
    {
        std::lock_guard<std::mutex> lk(g_wear_mu);
        auto it = g_wear_extra.find(item_id);
        if (it != g_wear_extra.end()) return it->second;
    }
    std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);
    if (!lk.owns_lock()) return -1;
    EnsureInit();
    auto* index = g_store ? g_store->Get(kIndexItems) : nullptr;
    if (!index) return -1;
    auto bytes = index->ReadFile(item_id >> 8, item_id & 0xff);
    int v = 0;
    if (!bytes.empty()) v = DecodeItem(item_id, std::move(bytes)).wear_extra;
    std::lock_guard<std::mutex> wl(g_wear_mu);
    g_wear_extra[item_id] = v;
    return v;
}

int SeqLengthMs(int seq_id) {
    if (seq_id < 0) return -1;
    {
        std::lock_guard<std::mutex> lk(g_seq_mu);
        auto it = g_seq_ms.find(seq_id);
        if (it != g_seq_ms.end()) return it->second;
    }
    std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);
    if (!lk.owns_lock()) return -1;
    EnsureInit();
    if (!g_store) return -1;
    if (!g_store->Get(kIndexSeqCfg)) { try { g_store->Add(kIndexSeqCfg, 0); } catch (...) {} }
    auto* idx = g_store->Get(kIndexSeqCfg);
    if (!idx || !idx->ready()) return -1;
    auto bytes = idx->ReadFile(seq_id >> 7, seq_id & 0x7f);
    int ms = -1;
    if (!bytes.empty()) {
        gamefmt::Type kind; bool have = false;
        { std::lock_guard<std::mutex> fl(gamefmt::Mu()); if (const gamefmt::Type* k = SeqKind()) { kind = *k; have = true; } }
        const SeqDef d = DecodeSeq(bytes, have ? &kind : nullptr);
        if (d.frames > 0) ms = (int)(d.cycles * 20);
    }
    std::lock_guard<std::mutex> ml(g_seq_mu);
    g_seq_ms[seq_id] = ms;
    return ms;
}

std::string SeqJson(int seq_id) {
    if (rtx::cache::gamefmt::All().empty() && rtx::cache::gamefmt::Learner()) rtx::cache::gamefmt::Learner()();
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    if (!g_store) return "{}";
    if (!g_store->Get(kIndexSeqCfg)) { try { g_store->Add(kIndexSeqCfg, 0); } catch (...) {} }
    auto* idx = g_store->Get(kIndexSeqCfg);
    if (!idx || !idx->ready()) return "{\"err\":\"animation index not open\"}";
    const gamefmt::Type* kind = nullptr;
    std::lock_guard<std::mutex> fl(gamefmt::Mu());
    kind = SeqKind();
    auto one = [&](int id, const SeqDef& d) {
        std::string o = "{\"id\":" + std::to_string(id) + ",\"read\":" + std::to_string(d.status);
        if (d.frames) o += ",\"frames\":" + std::to_string(d.frames) + ",\"cycles\":" + std::to_string(d.cycles) + ",\"ms\":" + std::to_string(d.cycles * 20);
        if (d.skeletal >= 0) o += ",\"skeletal\":" + std::to_string(d.skeletal);
        if (d.rangeFrom >= 0) o += ",\"range\":[" + std::to_string(d.rangeFrom) + "," + std::to_string(d.rangeTo) + "]";
        for (const auto& kv : d.ops) {
            if (kv.first == 25 || kv.first == 26) continue;
            std::string name;
            if (kind) { auto f = kind->field.find(kv.first); if (f != kind->field.end()) name = f->second; }
            if (name.empty()) name = "op" + std::to_string(kv.first);
            for (char& c : name) if (c == '+') c = '_';
            o += ",\"" + name + "\":";
            if (kv.second.empty()) o += "true";
            else if (kv.second.size() == 1) o += std::to_string(kv.second[0]);
            else { o += "["; for (std::size_t k = 0; k < kv.second.size(); ++k) o += (k ? "," : "") + std::to_string(kv.second[k]); o += "]"; }
        }
        return o + "}";
    };
    if (seq_id >= 0) {
        auto bytes = idx->ReadFile(seq_id >> 7, seq_id & 0x7f);
        if (bytes.empty()) return "{\"id\":" + std::to_string(seq_id) + ",\"err\":\"none\"}";
        return one(seq_id, DecodeSeq(bytes, kind));
    }
    const auto& entries = idx->ref().entries();
    int n = 0, clean = 0, framed = 0, skel = 0, both = 0;
    std::map<int, int> stops; std::map<int, int> seen;
    for (int a = 0; a < (int)entries.size(); ++a)
        for (int fid : entries[a].valid_file_ids) {
            auto bytes = idx->ReadFile(a, fid);
            if (bytes.empty()) continue;
            const SeqDef d = DecodeSeq(bytes, kind);
            ++n; if (d.status == 0) ++clean; else ++stops[d.status];
            if (d.frames) ++framed;
            if (d.skeletal >= 0) ++skel;
            if (d.frames && d.skeletal >= 0) ++both;
            for (const auto& kv : d.ops) ++seen[kv.first];
        }
    std::string o = "{\"animations\":" + std::to_string(n) + ",\"readToEnd\":" + std::to_string(clean) + ",\"withFrames\":" + std::to_string(framed) +
                    ",\"skeletal\":" + std::to_string(skel) + ",\"both\":" + std::to_string(both) + ",\"kind\":\"" + (kind ? kind->kind : std::string()) + "\",\"stops\":{";
    bool first = true;
    for (const auto& kv : stops) { o += (first ? "" : ",") + std::string("\"") + std::to_string(kv.first) + "\":" + std::to_string(kv.second); first = false; }
    o += "},\"opcodes\":{";
    first = true;
    for (const auto& kv : seen) { o += (first ? "" : ",") + std::string("\"") + std::to_string(kv.first) + "\":" + std::to_string(kv.second); first = false; }
    return o + "}}";
}

// ---- cache updates while running ----
void AchievementsResetLocked();   // Achievements.cpp

namespace {
std::atomic<std::uint64_t>             g_cache_gen{ 1 };
std::chrono::steady_clock::time_point  g_update_check_at{};
void ResetSweepLocked();   // the parse sweep memo, defined with the sweep below

void ResetCacheStateLocked() {
    g_store.reset();
    g_init_attempted = false;
    g_item_cache.clear(); g_sprite_cache.clear(); g_sprite_scaled_cache.clear();
    g_npc_cache.clear(); g_loc_cache.clear(); g_region_cache.clear();
    { std::lock_guard<std::mutex> sl(g_seq_mu); g_seq_ms.clear(); }
    { std::lock_guard<std::mutex> wl(g_wear_mu); g_wear_extra.clear(); }
    g_perk_names.clear(); g_perk_descs.clear(); g_perk_ranks.clear(); g_perks_loaded = false;
    g_buff_names.clear(); g_debuff_names.clear(); g_buff_kind.clear(); g_buff_icon_item.clear(); g_buffs_loaded = false;
    g_locclip_cache.clear(); g_blocked_cache.clear(); g_tiles_cache.clear(); g_region_retry_pending = false;
    // Rebuilt on the next ask. A sweep still running reads the old Store it holds, sees the new
    // generation and drops its result.
    g_guide_by_item.clear(); g_guide_by_name.clear(); g_guide_all.clear(); g_guide_state = 0; g_guide_gen.fetch_add(1);
    g_mapscene_sprite.clear(); g_mapscene_px.clear(); g_loc_mapscene.clear(); g_mapscenes_loaded = false;
    g_maplabel_def.clear(); g_maplabel_px.clear(); g_loc_mapfunc.clear(); g_loc_name.clear(); g_maplabels_loaded = false;
    for (int i = 0; i < 3; ++i) { g_name_index[i].clear(); g_name_index_built[i] = false; }
    g_item_linked_from.clear();
    g_loc_morph_cache.clear(); g_npc_morph_cache.clear();
    g_myst_pages_json.clear(); g_arch_research_json.clear();
    g_dbtable_cols.clear(); g_dbtables_loaded = false;
    g_param_defs.clear(); g_params_loaded = false;
    g_varbit_map_json.clear(); g_varbit_map_loaded = false; g_varbit_defs.clear(); g_objvarbit_defs.clear(); g_dombit_defs.clear();
    g_quests_json.clear(); g_quests_loaded = false;
    g_iface_defs_json.clear(); g_iface_defs_lite.clear();
    g_mapWinCache.clear();
    g_struct_memo.clear(); g_enum_int_memo.clear();
    g_panel_mounts.clear(); g_panel_mounts_built = false; g_panel_mounts_retry_at = {};
    g_wmAreasJson.clear();
    g_config_colour_cache.clear(); g_buff_catalog_json.clear(); g_ability_configs_json.clear(); g_map_symbols_json.clear();
    g_item_varobjs_cache.clear(); g_dbrows_memo.clear();
    AchievementsResetLocked();
    ResetSweepLocked();
    probe::unknown_reset();
}

// An index that was absent when the Store opened (the launcher started before the client wrote
// its cache), or whose reference table could not be read then (the client held the file while
// it wrote a download). True once a fresh open would get its reference table. Opened the same way
// EnsureInit opens it, so an index that open can never reach does not reset the cache each time.
bool IndexOpensNowLocked(const CacheIndexSpec& ix) {
    try {
        Store probe(ResolveCacheRoot());
        if (!probe.Add(ix.id, ix.files_per_archive)) return false;
        auto* f = probe.Get(ix.id);
        return f && f->ready();
    } catch (...) {
        return false;
    }
}
}  // namespace

bool CheckCacheUpdate() {
    std::unique_lock<std::mutex> lk(g_mu, std::try_to_lock);
    if (!lk.owns_lock() || !g_store) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now < g_update_check_at) return false;
    g_update_check_at = now + std::chrono::seconds(10);
    for (const auto& ix : kCacheIndexes) {
        auto* f = g_store->Get(ix.id);
        const bool changed = (f && f->ready()) ? f->RefTableChanged() : IndexOpensNowLocked(ix);
        if (!changed) continue;
        ResetCacheStateLocked();
        g_cache_gen.fetch_add(1);
        return true;
    }
    return false;
}

std::uint64_t CacheGeneration() { return g_cache_gen.load(); }

// ---- parse sweep: every decoder run over the cache, with the panels each type feeds ----
namespace {

constexpr int kSweepSample = 1200;   // records a sampled pass decodes per type

// The panels that read each type, so a failing row names what it breaks.
constexpr const char* kFeatItems      = "Item tooltips|Bank|Loot|Grand Exchange|Inventory|Equipment|Plugins: item API";
constexpr const char* kFeatNpcs       = "NPC tooltips|Slayer & Reaper|Thieving levels|Scene";
constexpr const char* kFeatLocs       = "Loc labels|Tree timers|Blocked tiles|World Map";
constexpr const char* kFeatQuests     = "Browse Quests|Focused Quest|Quest helper";
constexpr const char* kFeatVarbits    = "Vars|Every varbit read";
constexpr const char* kFeatParams     = "Cache Explorer|Item tooltips|Buffs";
constexpr const char* kFeatEnums      = "Cache Explorer|Slayer & Reaper|Panel mounts|Skills";
constexpr const char* kFeatStructs    = "Buffs|Ability tooltips|Skill guides|Map categories";
constexpr const char* kFeatDbrows     = "Perks|Archaeology|Map tooltips|Mysteries|Research";
constexpr const char* kFeatIfaces     = "Interfaces|HUD windows|Interface pins";
constexpr const char* kFeatMapLabels  = "World Map: icons|Map tooltips";
constexpr const char* kFeatMapScenes  = "World Map|Map window";
constexpr const char* kFeatAchieve    = "Achievements";
constexpr const char* kFeatTiles      = "Terrain heights|Blocked tiles|Map window";
constexpr const char* kFeatSprites    = "Skills: icons|Map window|Buffs: icons";
constexpr const char* kFeatColours    = "World Map|Map window";
constexpr const char* kFeatPlacements = "World Map|Blocked tiles|Scene: objects";
constexpr const char* kFeatAreas      = "World Map";
constexpr const char* kFeatInvs       = "Bank|Inventory|Containers";
constexpr const char* kFeatAudio      = "Sounds";
constexpr const char* kFeatCooldown   = "Buffs|Ability tooltips";

// One record's verdict: how the decode ended, the opcode before that, the plausibility rule it
// failed (nullptr = none) and the bytes left unread.
struct RecStat { int stop = 0; int last = -1; const char* bad = nullptr; int tail = 0; };

// Reference-table facts the plausibility rules compare against, gathered once per sweep.
struct SweepRefs {
    int maxItem = -1, maxNpc = -1, maxLoc = -1, maxSprite = -1, maxQuest = -1, maxUnderlay = -1, maxOverlay = -1;
    std::vector<bool> varbit, mapscene, maplabel;   // id -> listed in its archive
    int varMax[16] = {};                             // archive 60 + d -> largest var file id, -1 none
    bool has(const std::vector<bool>& v, int id) const { return id >= 0 && id < (int)v.size() && v[id]; }
};

int LargestFileOf(SqliteIndexFile* idx, int archive) {
    if (!idx || !idx->ready()) return -1;
    const auto& e = idx->ref().entries();
    if (archive < 0 || archive >= (int)e.size()) return -1;
    int m = -1;
    for (int f : e[archive].valid_file_ids) m = std::max(m, f);
    return m;
}
int LargestIdOf(SqliteIndexFile* idx, int shift) {   // split index: (archive << shift) | file
    if (!idx || !idx->ready()) return -1;
    int maxA = -1;
    for (int a : idx->ref().valid_archive_ids()) maxA = std::max(maxA, a);
    if (maxA < 0) return -1;
    return shift ? ((maxA << shift) | std::max(0, LargestFileOf(idx, maxA))) : maxA;
}
std::vector<bool> ListedFiles(SqliteIndexFile* idx, int archive) {
    std::vector<bool> v;
    const int m = LargestFileOf(idx, archive);
    if (m < 0) return v;
    v.assign((std::size_t)m + 1, false);
    for (int f : idx->ref().entries()[archive].valid_file_ids) v[f] = true;
    return v;
}
SweepRefs GatherRefs(const Store& store) {
    SweepRefs r;
    r.maxItem = LargestIdOf(store.Get(kIndexItems), 8);
    r.maxNpc = LargestIdOf(store.Get(kIndexNpcs), 7);
    r.maxLoc = LargestIdOf(store.Get(kIndexLocations), 8);
    r.maxSprite = LargestIdOf(store.Get(kIndexSprites), 0);
    auto* cfg = store.Get(kIndexConfigs);
    r.maxQuest = LargestFileOf(cfg, kQuestArchive);
    r.maxUnderlay = LargestFileOf(cfg, 1);
    r.maxOverlay = LargestFileOf(cfg, 4);
    r.varbit = ListedFiles(cfg, kVarbitArchive);
    r.mapscene = ListedFiles(cfg, 34);
    r.maplabel = ListedFiles(cfg, 36);
    for (int d = 0; d < 16; ++d) r.varMax[d] = LargestFileOf(cfg, 60 + d);
    return r;
}
// Var config archive of a varbit domain: 60 player .. 68 campaign, 75 player group.
int VarArchiveOfDomain(int domain) { return domain == 9 ? 75 : (domain >= 0 && domain <= 8 ? 60 + domain : -1); }

struct SweepOut {
    std::uint64_t gen = 0;
    long long records = 0, ms = 0;
    std::vector<CacheParseRow> rows;
    std::vector<CacheOpCount>  hist;
};

// Accumulates one row: stop codes with the first record of each, plausibility rules with the first
// record of each, and the opcode histogram the decoders note into.
struct RowAcc {
    CacheParseRow row;
    std::map<int, int> stops, stopFirst, stopLast, stopTail;
    std::map<std::string, std::pair<int, int>> bad;   // rule -> {count, first id}
    int hist[512] = {};

    void Record(int id, const RecStat& st) {
        if (st.stop == 0) ++row.ok;
        else if (++stops[st.stop] == 1) { stopFirst[st.stop] = id; stopLast[st.stop] = st.last; stopTail[st.stop] = st.tail; }
        if (st.bad) { auto& b = bad[st.bad]; if (b.first++ == 0) b.second = id; ++row.implausible; }
    }
    static std::string StopPhrase(int stop, int last, int tail) {
        const std::string after = last >= 0 ? " after opcode " + std::to_string(last) : std::string();
        if (stop == kStopOverrun)  return "ran past their end" + after;
        if (stop == kStopTrailing) return "ended with " + std::to_string(tail) + " bytes unread" + after;
        if (stop == kStopMisfit)   return last >= 0 ? "length-prefixed opcode " + std::to_string(last) + " did not fit" : "did not fit the shape the reader expects";
        if (stop == kStopSchema)   return "disagree with their table schema";
        return "stopped at opcode " + std::to_string(stop) + " (not in the decoder)" + after;
    }
    void Finish(SweepOut& out) {
        for (const auto& kv : stops)
            if (kv.second > row.stop_n) { row.stop_op = kv.first; row.stop_n = kv.second; }
        if (row.stop_n > 0) {
            row.first_id = stopFirst[row.stop_op];
            row.stop_last = stopLast[row.stop_op];
            row.first_detail = StopPhrase(row.stop_op, row.stop_last, stopTail[row.stop_op]);
        }
        int worst = 0;
        for (const auto& kv : bad)
            if (kv.second.first > worst) { worst = kv.second.first; row.implausible_rule = kv.first; row.implausible_id = kv.second.second; }
        for (int op = 1; op < 512; ++op) if (hist[op]) out.hist.push_back({ row.name, op, hist[op] });
        out.rows.push_back(std::move(row));
    }
};

// Grammar of the colour configs (underlay archive 1, overlay archive 4). Returns the stop code.
struct ColourDef { int col = -1, col2 = -1, col3 = -1, material = -1; };
int DecodeColourConfig(std::vector<std::uint8_t> bytes, int archive, ColourDef& c, int& last) {
    InputStream s(std::move(bytes));
    auto rgb = [&] { int r = s.ReadUnsignedByte(), g = s.ReadUnsignedByte(), b = s.ReadUnsignedByte(); return (r << 16) | (g << 8) | b; };
    return WalkOps(s, last, [&](int op) {
        probe::note(op);
        if (op == 1)       c.col = rgb();
        else if (op == 7)  c.col2 = rgb();                                // secondary RGB
        else if (op == 13) c.col3 = rgb();                                // ternary RGB
        // Material opcode differs per archive: overlays (4) material at 3, scale at 9; underlays (1) material at 2, scale at 3.
        else if (op == 3)  { int v = s.ReadUnsignedShort(); if (archive == 4) c.material = v; }
        else if (op == 2)  { int v = s.ReadUnsignedShort(); if (archive == 1) c.material = v; }
        else if (op == 9)  s.ReadUnsignedShort();                          // texture scale
        else if (op == 11 || op == 14 || op == 16) s.ReadUnsignedByte();  // u8 fields
        else if (op == 4 || op == 5 || op == 8 || op == 10 || op == 12) { /* bool flag, no payload */ }
        else return false;
        return true;
    });
}

// Grammar of the map scene configs (archive 34). Returns the stop code.
int DecodeMapsceneConfig(std::vector<std::uint8_t> bytes, int& sprite, int& last) {
    InputStream s(std::move(bytes));
    return WalkOps(s, last, [&](int op) {
        probe::note(op);
        if (op == 1) sprite = s.ReadBigSmart();                 // sprite_id (variable unsigned int)
        else if (op == 2) s.Read24BitInt();                     // colour
        else if (op >= 3 && op <= 5) { /* bool flag, no payload */ }
        else return false;
        return true;
    });
}

// Grammar of the inventory configs (archive 5): op 2 = u16 size, op 21 = u8 n x { u24 item, u16 count }.
int DecodeInvConfig(std::vector<std::uint8_t> bytes, int& size, std::vector<int>& items, int& last) {
    InputStream s(std::move(bytes));
    return WalkOps(s, last, [&](int op) {
        probe::note(op);
        if (op == 2) size = s.ReadUnsignedShort();
        else if (op == 21) { int n = s.ReadUnsignedByte(); for (int i = 0; i < n; ++i) { items.push_back(s.Read24BitInt()); s.ReadUnsignedShort(); } }
        else if (op == 24) {}   // a flag with no payload (9 inventories since 951-1; meaning not established)
        else return false;
        return true;
    });
}

// One dbrow through the grammar every dbrow reader uses; `types` collects the value type codes.
int DecodeDbRowShape(std::vector<std::uint8_t> bytes, std::vector<int>* types, int& last) {
    InputStream s(std::move(bytes));
    return WalkOps(s, last, [&](int op) {
        probe::note(op);
        if (op == 4) { s.ReadUnsignedSmart(); return true; }
        if (op != 3) return false;
        s.ReadUnsignedByte();
        while (!s.overran()) {
            int cb = s.ReadUnsignedByte();
            if (cb == 0xFF) break;
            int subN = s.ReadUnsignedByte();
            if (subN <= 0) continue;
            std::vector<int> t((std::size_t)subN);
            for (int i = 0; i < subN; ++i) { t[i] = s.ReadUnsignedSmart(); if (types) types->push_back(t[i]); }
            int rowCount = s.ReadUnsignedSmart();
            for (int r = 0; r < rowCount && !s.overran(); ++r)
                for (int sub = 0; sub < subN; ++sub) {
                    if (t[sub] == 0x24) s.ReadString(); else s.ReadInt();
                }
        }
        return true;
    });
}

// World map area record (index 23 archive 0: two strings, 12 header bytes, u8 n x 17-byte bounds) and
// its zone table (archive 1: u16 n x 11-byte map squares, u16 m x 15-byte zones, u16 size in squares).
// Returns the stop code; `zones` and `trailing` describe what was found.
int DecodeWorldMapArea(const std::vector<std::uint8_t>& d, const std::vector<std::uint8_t>& c, int& zones, int& trailing) {
    zones = 0; trailing = 0;
    if (d.size() < 14) return kStopOverrun;
    std::size_t p = 0;
    for (int k = 0; k < 2; ++k) { while (p < d.size() && d[p]) ++p; if (p >= d.size()) return kStopOverrun; ++p; }   // name, display name
    if (p + 12 > d.size()) return kStopOverrun;
    p += 1 + 4 + 4 + 1 + 1;                      // flags, u32, bg, u8, zoom
    int nrect = d[p]; p += 1;
    if (p + (std::size_t)nrect * 17 > d.size()) return kStopOverrun;
    p += (std::size_t)nrect * 17;
    trailing = (int)(d.size() - p);
    if (!c.empty()) {
        auto u16 = [&](std::size_t k) { return ((int)c[k] << 8) | c[k + 1]; };
        std::size_t q = 0;
        if (q + 2 > c.size()) return kStopOverrun;
        const int n = u16(q); q += 2;
        if (q + (std::size_t)n * 11 > c.size()) return kStopOverrun;
        zones = n; q += (std::size_t)n * 11;
        if (q + 2 > c.size()) return kStopOverrun;
        const int m = u16(q); q += 2;
        if (q + (std::size_t)m * 15 + 2 > c.size()) return kStopOverrun;
        q += (std::size_t)m * 15 + 2;
        if (q != c.size()) return kStopTrailing;
    }
    return 0;
}

// Decodes every record of every type (or an every-Nth sample when `full` is false) through its own
// decoder and fills `out`. Reads through `store` only, so it runs with or without g_mu held;
// `cancelled` makes it stop early and return false.
template <class Cancel>
bool RunParseSweep(const Store& store, bool full, Cancel&& cancelled, SweepOut& out) {
    using Bytes = std::vector<std::uint8_t>;
    const SweepRefs refs = GatherRefs(store);
    bool stopped = false;

    // `archives` empty = every archive of the index. Record ids: the reader's split for split
    // indexes, the file id inside a single config archive, else archive << 16 | file.
    auto sweep = [&](const char* name, const char* features, int index_id, std::vector<int> archives, auto&& decode) {
        if (stopped) return;
        RowAcc acc; acc.row.name = name; acc.row.features = features;
        auto* idx = store.Get(index_id);
        if (idx && idx->ready()) {
            const auto& entries = idx->ref().entries();
            const bool single = archives.size() == 1;
            if (archives.empty()) for (int a = 0; a < (int)entries.size(); ++a) archives.push_back(a);
            long long files = 0;
            for (int a : archives) if (a >= 0 && a < (int)entries.size()) files += (long long)entries[a].valid_file_ids.size();
            const long long step = (!full && files > kSweepSample) ? files / kSweepSample : 1;
            acc.row.sampled = step > 1;
            acc.row.full = step == 1;
            const int bits = IdSplitBits(index_id);
            probe::t_hist = acc.hist;
            long long k = 0;
            for (int a : archives) {
                if (a < 0 || a >= (int)entries.size() || stopped) continue;
                for (int fid : entries[a].valid_file_ids) {
                    if ((k++ % step) != 0) continue;
                    if ((k & 255) == 0 && cancelled()) { stopped = true; break; }
                    Bytes bytes = idx->ReadFile(a, fid);
                    if (bytes.empty()) continue;
                    ++acc.row.total; ++out.records;
                    const int id = bits ? ((a << bits) | fid) : (single ? fid : ((a << 16) | fid));
                    acc.Record(id, decode(a, fid, std::move(bytes)));
                }
            }
            probe::t_hist = nullptr;
        }
        if (!stopped) acc.Finish(out);
    };
    // Last opcode and leftover of a decode that reports through probe::g_tail.
    auto tail = [](RecStat& r) { r.tail = probe::g_tail; return r; };

    sweep("items", kFeatItems, kIndexItems, {}, [&](int a, int f, Bytes b) {
        RecStat r; ItemDef d = DecodeItem((a << 8) | f, std::move(b), &r.stop, &r.last);
        if (d.value < -1 || d.value > (1LL << 40)) r.bad = "value -1..2^40";
        else if (d.ge_limit < -1 || d.ge_limit > 10000000) r.bad = "ge limit -1..10000000";   // 100000 is the usual bulk limit
        else if (d.wearpos < -1 || d.wearpos > 20 || d.wearpos2 < -1 || d.wearpos2 > 20) r.bad = "wearpos -1..20";   // 18 in use today
        else if (d.noted_unnoted > refs.maxItem || d.noted_template > refs.maxItem) r.bad = "note link below the item ceiling";
        else for (int l : d.linked) if (l > refs.maxItem) { r.bad = "linked item below the item ceiling"; break; }
        return tail(r); });
    sweep("npcs", kFeatNpcs, kIndexNpcs, {}, [&](int a, int f, Bytes b) {
        RecStat r; NpcDef d = DecodeNpc((a << 7) | f, std::move(b), &r.stop, &r.last);
        if (d.size < 0 || d.size > 16) r.bad = "size 0..16";   // 10 is the largest today (Telos); combat level is a u16 up to 50000 (Lucien)
        else if (d.varbit >= 0 && !refs.has(refs.varbit, d.varbit)) r.bad = "morph varbit listed in archive 69";
        else for (int t : d.transform_to) if (t > refs.maxNpc) { r.bad = "morph child below the npc ceiling"; break; }
        return tail(r); });
    sweep("objects", kFeatLocs, kIndexLocations, {}, [&](int a, int f, Bytes b) {
        RecStat r; LocDef d = DecodeLoc((a << 8) | f, std::move(b), &r.stop, &r.last);
        if (d.dim_x < 0 || d.dim_x > 64 || d.dim_y < 0 || d.dim_y > 64) r.bad = "footprint 0..64";   // 48 is the largest today
        else if (d.mapscene >= 0 && !refs.has(refs.mapscene, d.mapscene)) r.bad = "mapscene listed in archive 34";
        else if (d.mapFunction >= 0 && !refs.has(refs.maplabel, d.mapFunction)) r.bad = "map function listed in archive 36";
        else if (d.morph_varbit >= 0 && !refs.has(refs.varbit, d.morph_varbit)) r.bad = "morph varbit listed in archive 69";
        else for (int c : d.morph_children) if (c > refs.maxLoc) { r.bad = "morph child below the loc ceiling"; break; }
        return tail(r); });
    sweep("quests", kFeatQuests, kIndexConfigs, { kQuestArchive }, [&](int, int, Bytes b) {
        RecStat r; QuestDef q; DecodeQuestFile(std::move(b), q, &r.stop, &r.last);
        if (q.parent != -1 && (q.parent < 0 || q.parent > refs.maxQuest)) r.bad = "parent is a quest id";
        else for (int qr : q.questreqs) if (qr < 0 || qr > refs.maxQuest) { r.bad = "required quest is a quest id"; break; }
        return tail(r); });
    sweep("varbits", kFeatVarbits, kIndexConfigs, { kVarbitArchive }, [&](int, int, Bytes b) {
        RecStat r; InputStream s(std::move(b));
        int domain = -1, var = -1, lsb = -1, msb = -1;
        r.stop = WalkOps(s, r.last, [&](int op) {
            probe::note(op);
            if (op == 1) { domain = s.ReadUnsignedByte(); var = s.ReadBigSmart(); }
            else if (op == 2) { lsb = s.ReadUnsignedByte(); msb = s.ReadUnsignedByte(); }
            else if (op == 16) { }
            else return false;
            return true; });
        r.tail = s.remaining();
        if (r.stop) return r;
        const int va = VarArchiveOfDomain(domain);
        if (va < 0) r.bad = "domain 0..9";
        else if (lsb < 0 || msb < lsb || msb > 31) r.bad = "bits lsb <= msb < 32";
        else if (var < 0 || var > refs.varMax[va - 60]) r.bad = "var listed in the domain's var archive";
        return r; });
    sweep("params", kFeatParams, kIndexConfigs, { kParamsArchive }, [&](int, int, Bytes b) {
        RecStat r; r.stop = DecodeParamFile(std::move(b), nullptr, &r.last); return tail(r); });
    sweep("enums", kFeatEnums, kIndexEnums, {}, [&](int, int, Bytes b) {
        RecStat r; InputStream s(std::move(b));
        r.stop = WalkOps(s, r.last, [&](int op) {
            probe::note(op);
            if (op == 1 || op == 2) { int t = s.ReadUnsignedByte(); if (t < 0x21 || t > 0x7E) r.bad = "type is a printable char"; }
            else if (op == 101 || op == 102) s.ReadUnsignedSmart();
            else if (op == 3) s.ReadString();
            else if (op == 4) s.ReadInt();
            else if (op == 5 || op == 6) { int n = s.ReadUnsignedShort(); if (n > s.remaining() / 5) r.bad = "entry count fits the record";
                for (int i = 0; i < n; ++i) { s.ReadInt(); if (op == 5) s.ReadString(); else s.ReadInt(); } }
            else if (op == 7 || op == 8) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort(); if (n > s.remaining() / 3) r.bad = "entry count fits the record";
                for (int i = 0; i < n; ++i) { s.ReadUnsignedShort(); if (op == 7) s.ReadString(); else s.ReadInt(); } }
            else return false;
            return true; });
        r.tail = s.remaining();
        return r; });
    sweep("structs", kFeatStructs, kIndexStructs, {}, [&](int, int, Bytes b) {
        RecStat r; InputStream s(std::move(b));
        r.stop = WalkOps(s, r.last, [&](int op) {
            probe::note(op);
            if (op != 249) return false;
            int n = s.ReadUnsignedByte();
            for (int i = 0; i < n && !s.overran(); ++i) { bool str = s.ReadUnsignedByte() == 1; s.Read24BitInt(); if (str) s.ReadString(); else s.ReadInt(); }
            return true; });
        r.tail = s.remaining();
        return r; });
    sweep("perks (DBRows)", kFeatDbrows, kIndexConfigs, { 41 }, [&](int, int, Bytes b) {
        RecStat r; std::vector<int> types;
        r.stop = DecodeDbRowShape(std::move(b), &types, r.last);
        for (int t : types) if (t == 71 || t == 110 || t > 255) { r.bad = "value type is 4 bytes or a string"; break; }   // hash64 / long would misread as i32
        return r; });
    sweep("dbtables", kFeatDbrows, kIndexConfigs, { kDbTablesArchive }, [&](int, int, Bytes b) {
        RecStat r; r.stop = DecodeDbTableFile(std::move(b), nullptr, &r.last); return r; });
    {   // dbrows against the table schemas, read fresh for this sweep
        std::unordered_map<int, std::map<int, std::vector<int>>> schemas;
        auto* cfg = store.Get(kIndexConfigs);
        if (cfg && cfg->ready() && kDbTablesArchive < (int)cfg->ref().entries().size()) {
            for (int fid : cfg->ref().entries()[kDbTablesArchive].valid_file_ids) {
                std::map<int, std::vector<int>> cols;
                if (DecodeDbTableFile(cfg->ReadFile(kDbTablesArchive, fid), &cols) == 0) schemas[fid] = std::move(cols);
            }
        }
        sweep("DBRows vs schema", kFeatDbrows, kIndexConfigs, { 41 }, [&](int, int, Bytes b) {
            RecStat r; r.stop = DbRowSchemaCheck(std::move(b), schemas, r.last); return r; });
    }
    {
        auto* ifIdx = store.Get(kIndexInterfaces);
        sweep("interfaces", kFeatIfaces, kIndexInterfaces, {}, [&](int a, int f, Bytes b) {
            RecStat r; IfaceCompDef c; r.stop = DecodeIfaceComp(std::move(b), c);
            if (r.stop) return r;                     // a type the client does not define, or cut short
            if (!c.tail) { r.stop = kStopTrailing; r.tail = c.left; return r; }   // options and hooks did not end at the record's end
            if (c.ver < -1 || c.ver > 15) r.bad = "version -1..15";   // -1, 3..6, 9 and 11 in use today; sizes carry the 0x4000 fill flag, so no geometry rule
            else if (c.type == 5 && c.sprite > refs.maxSprite && c.sprite < 0x01000000) r.bad = "sprite below the sprite ceiling";   // top byte set = a typed reference, not a sprite archive
            else if (c.parent >= 0 && c.parent != f) {
                const auto& e = ifIdx->ref().entries();
                const auto& ids = e[a].valid_file_ids;
                if (std::find(ids.begin(), ids.end(), c.parent) == ids.end()) r.bad = "parent is a component of the group";
            }
            return r; });
    }
    sweep("map elements", kFeatMapLabels, kIndexConfigs, { 36 }, [&](int, int, Bytes b) {
        RecStat r; MaplabelDef d; r.stop = DecodeMaplabel(std::move(b), d, &r.last);
        if (d.sprite > refs.maxSprite || d.bg_sprite > refs.maxSprite) r.bad = "sprite below the sprite ceiling";
        else if (!d.sw.kids.empty() && d.sw.varbit != 0xFFFF && d.sw.varbit != 0xFFFFFF && !refs.has(refs.varbit, d.sw.varbit)) r.bad = "switch varbit listed in archive 69";
        return r; });
    sweep("map scenes", kFeatMapScenes, kIndexConfigs, { 34 }, [&](int, int, Bytes b) {
        RecStat r; int sprite = -1; r.stop = DecodeMapsceneConfig(std::move(b), sprite, r.last);
        if (sprite > refs.maxSprite) r.bad = "sprite below the sprite ceiling";
        return r; });
    sweep("achievements", kFeatAchieve, kIndexAchievements, {}, [&](int, int, Bytes b) {
        RecStat r; r.stop = AchievementDecodeStop(b, r.last); return tail(r); });

    // Regions used as the fixed sample for the map files (Lumbridge, Varrock, Falador, Burthorpe and three more).
    static const int kRegions[][2] = { {49,54},{50,50},{48,54},{52,53},{55,24},{58,25},{39,52} };
    if (!stopped) {   // map tiles: ok = the full 4*64*64 walk completed (a trailing section is normal, running short is not)
        RowAcc acc; acc.row.name = "map tiles"; acc.row.features = kFeatTiles; acc.row.sampled = true;
        auto* idx = store.Get(kIndexMaps);
        if (idx && idx->ready()) {
            for (const auto& rg : kRegions) {
                const int archive = rg[0] | (rg[1] << 7);
                Bytes bytes = idx->ReadFile(archive, 3);
                if (bytes.empty()) continue;
                ++acc.row.total; ++out.records;
                int left = 0;
                const MapTileData td = DecodeMapTiles(std::move(bytes), &left);
                RecStat r;
                if (left < 0) r.stop = kStopOverrun;
                for (std::size_t i = 0; i < td.overlay.size() && !r.bad; ++i) {
                    if (td.overlay[i] > refs.maxOverlay) r.bad = "overlay listed in archive 4";
                    else if (td.underlay[i] > refs.maxUnderlay) r.bad = "underlay listed in archive 1";
                    else if (td.shape[i] > 47) r.bad = "shape 0..47";
                }
                acc.Record(archive, r);
            }
        }
        acc.Finish(out);
    }
    if (!stopped) {   // sprites: decode two UI staples (Magic skill icon + a quest journal icon)
        RowAcc acc; acc.row.name = "sprites"; acc.row.features = kFeatSprites; acc.row.sampled = true;
        auto* idx = store.Get(kIndexSprites);
        if (idx && idx->ready()) {
            for (int id : { 16055, 3797 }) {
                ++acc.row.total; ++out.records;
                int w = 0, h = 0;
                auto px = SpriteRawRgba(*idx, id, w, h);
                RecStat r;
                if (px.empty() || w <= 0 || h <= 0) r.stop = kStopMisfit;
                acc.Record(id, r);
            }
        }
        acc.Finish(out);
    }
    sweep("map colours", kFeatColours, kIndexConfigs, { 1, 4 }, [&](int a, int, Bytes b) {   // underlays and overlays
        RecStat r; ColourDef c; r.stop = DecodeColourConfig(std::move(b), a, c, r.last); return r; });
    if (!stopped) {   // map placements: the land and water files of the sample regions
        RowAcc acc; acc.row.name = "map placements"; acc.row.features = kFeatPlacements; acc.row.sampled = true;
        auto* idx = store.Get(kIndexMaps);
        if (idx && idx->ready()) {
            probe::t_hist = acc.hist;
            for (const auto& rg : kRegions) {
                const int archive = rg[0] | (rg[1] << 7);
                for (int file : { 0, 1 }) {
                    Bytes bytes = idx->ReadFile(archive, file);
                    if (bytes.empty()) continue;
                    ++acc.row.total; ++out.records;
                    RecStat r;
                    const std::size_t n = bytes.size();
                    auto placements = DecodeMapLocations(std::move(bytes), &r.stop);
                    r.tail = r.stop == kStopTrailing ? (int)n : 0;
                    for (const auto& p : placements) {
                        if (p.id < 0 || p.id > refs.maxLoc) { r.bad = "loc id below the loc ceiling"; break; }
                        if (p.type > 22) { r.bad = "placement type 0..22"; break; }
                    }
                    acc.Record((archive << 1) | file, r);
                }
            }
            probe::t_hist = nullptr;
        }
        acc.Finish(out);
    }
    if (!stopped) {   // world map areas: every area record with its zone table and image size
        RowAcc acc; acc.row.name = "world map areas"; acc.row.features = kFeatAreas; acc.row.full = true;
        auto* idx = store.Get(kIndexWorldMap);
        if (idx && idx->ready() && idx->ref().entries().size() >= 5) {
            for (int fid : idx->ref().entries()[0].valid_file_ids) {
                Bytes d = idx->ReadFile(0, fid);
                if (d.empty()) continue;
                ++acc.row.total; ++out.records;
                Bytes c = idx->ReadFile(1, fid);
                RecStat r; int zones = 0;
                r.stop = DecodeWorldMapArea(d, c, zones, r.tail);
                if (r.stop == 0 && r.tail > 0) r.stop = kStopTrailing;
                int w = 0, h = 0;
                Bytes img = idx->ReadFile(4, fid);
                if (!img.empty() && !wm_read_png_size(img, w, h)) r.bad = "full image is a PNG";
                acc.Record(fid, r);
            }
        }
        acc.Finish(out);
    }
    sweep("inventories", kFeatInvs, kIndexConfigs, { 5 }, [&](int, int, Bytes b) {
        RecStat r; int size = 0; std::vector<int> items;
        r.stop = DecodeInvConfig(std::move(b), size, items, r.last);
        for (int it : items) if (it > refs.maxItem) { r.bad = "stock item below the item ceiling"; break; }
        return r; });
    if (!stopped) {   // audio: 50 downloaded streams per index; effects are JAGA-wrapped Ogg, music bare Ogg
        RowAcc acc; acc.row.name = "audio"; acc.row.features = kFeatAudio; acc.row.sampled = true;
        for (int index_id : { kIndexSoundEffects, kIndexMusic }) {
            auto* idx = store.Get(index_id);
            if (!idx || !idx->ready()) continue;
            const std::vector<int> present = idx->ArchiveIdsFrom(0, 1 << 20);   // the client downloads streams on demand
            if (present.empty()) continue;
            const std::size_t step = std::max<std::size_t>(1, present.size() / 50);
            int taken = 0;
            for (std::size_t i = 0; i < present.size() && taken < 50; i += step) {
                Bytes raw = idx->ReadRawArchive(present[i]);
                if (raw.empty()) continue;
                ++taken; ++acc.row.total; ++out.records;
                RecStat r;
                std::string why;
                Bytes bytes = Decompress(raw, &why);
                const bool ogg = bytes.size() >= 4 && std::memcmp(bytes.data(), "OggS", 4) == 0;
                if (bytes.empty()) r.stop = kStopOverrun;
                else if (!ogg && !ParseJaga(bytes).ok) r.stop = kStopMisfit;
                acc.Record((index_id << 16) | present[i], r);
            }
        }
        acc.Finish(out);
    }
    if (!stopped) {   // ability cooldown pairs: script 6506 keeps the shape the reader fits
        RowAcc acc; acc.row.name = "cooldown pairs"; acc.row.features = kFeatCooldown; acc.row.full = true;
        auto* cs = store.Get(kIndexClientScript);
        if (cs && cs->ready() && FileListed(cs, 6506, 0)) {
            ++acc.row.total; ++out.records;
            RecStat r;
            if (AbilityCooldownVarcsFrom(cs).empty()) r.stop = kStopMisfit;
            acc.Record(6506, r);
        }
        acc.Finish(out);
    }
    return !stopped;
}

// The finished full sweep for the current cache generation, and whether one is running.
std::shared_ptr<const SweepOut> g_sweep_done;   // under g_mu
bool                            g_sweep_running = false;   // under g_mu

void ResetSweepLocked() { g_sweep_done.reset(); }

void FullSweepThread(std::shared_ptr<Store> store, std::uint64_t gen) {
    const auto t0 = std::chrono::steady_clock::now();
    auto out = std::make_shared<SweepOut>();
    bool done = false;
    try {
        done = RunParseSweep(*store, true, [gen] { return g_cache_gen.load() != gen; }, *out);
    } catch (...) {
        done = false;
    }
    out->gen = gen;
    out->ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    int notClean = 0;
    for (const auto& r : out->rows) if (r.total > 0 && (r.ok != r.total || r.implausible > 0)) ++notClean;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_sweep_running = false;
        if (!done || g_cache_gen.load() != gen) return;
        g_sweep_done = out;
    }
    rtx::log::Launcher("cache: full sweep " + std::to_string(out->records) + " records in " + std::to_string(out->ms) + " ms" +
                       (notClean ? ", " + std::to_string(notClean) + " rows not clean" : std::string()));
}

}  // namespace

void CacheFullSweepStart() {
    std::shared_ptr<Store> store;
    std::uint64_t gen = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureInit();
        if (!g_store) return;
        gen = g_cache_gen.load();
        if (g_sweep_running || (g_sweep_done && g_sweep_done->gen == gen)) return;
        auto* cfg = g_store->Get(kIndexConfigs);
        if (!cfg || !cfg->ready()) return;       // cache not open yet: a sweep now would memoise empty rows
        g_sweep_running = true;
        store = g_store;
    }
    try {
        std::thread(FullSweepThread, store, gen).detach();
    } catch (...) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_sweep_running = false;
    }
}

bool CacheFullSweepReady() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_sweep_done && g_sweep_done->gen == g_cache_gen.load();
}

bool CacheFullSweepRunning() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_sweep_running;
}

std::vector<CacheParseRow> CacheParseHealth() {
    std::vector<CacheParseRow> rows;
    std::shared_ptr<Store> store;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        EnsureInit();
        if (!g_store) return rows;
        if (g_sweep_done && g_sweep_done->gen == g_cache_gen.load()) return g_sweep_done->rows;
        store = g_store;
    }
    CacheFullSweepStart();
    SweepOut out;
    RunParseSweep(*store, false, [] { return false; }, out);
    return out.rows;
}

std::vector<CacheOpCount> CacheOpHist() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_sweep_done || g_sweep_done->gen != g_cache_gen.load()) return {};
    return g_sweep_done->hist;
}

std::vector<CacheOpCount> CacheUnknownOps() {
    std::vector<CacheOpCount> out;
    for (int k = 0; k < probe::kUnkKinds; ++k)
        for (int op = 0; op < 256; ++op) {
            const int n = probe::g_unknown[k][op].load(std::memory_order_relaxed);
            if (n) out.push_back({ probe::kUnknownKindNames[k], op, n });
        }
    return out;
}

// ---- update check: what the code relies on about one cache entry ----
namespace {

std::uint32_t Fnv32(const std::uint8_t* p, std::size_t n, std::uint32_t h = 2166136261u) {
    for (std::size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
    return h;
}

std::string Hex8(std::uint32_t v) {
    char b[12]; std::snprintf(b, sizeof(b), "%08x", v);
    return b;
}

// An index the cache view does not keep open (spot animations, models): opened on first ask and
// dropped with the rest on a cache update.
SqliteIndexFile* PinIndexLocked(int id) {
    if (!g_store) return nullptr;
    auto* f = g_store->Get(id);
    if (!f) {
        try { g_store->Add(id, 0); } catch (...) {}
        f = g_store->Get(id);
    }
    return (f && f->ready()) ? f : nullptr;
}

std::vector<int> PinWant(const std::string& want) {
    std::vector<int> out;
    std::size_t at = 0;
    while (at < want.size()) {
        std::size_t e = want.find(',', at);
        if (e == std::string::npos) e = want.size();
        if (e > at) out.push_back(std::atoi(want.c_str() + at));
        at = e + 1;
    }
    return out;
}

std::string PinVarbitLocked(int id) {
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return "?";
    auto bytes = cfg->ReadFile(kVarbitArchive, id);
    if (bytes.empty()) return {};
    InputStream s(std::move(bytes));
    int domain = -1, var = -1, lsb = -1, msb = -1;
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if (op == 1)       { domain = s.ReadUnsignedByte(); var = s.ReadBigSmart(); }
        else if (op == 2)  { lsb = s.ReadUnsignedByte(); msb = s.ReadUnsignedByte(); }
        else if (op == 16) { }
        else return "op=" + std::to_string(op);          // a new opcode: the layout cannot be read
    }
    return "dom=" + std::to_string(domain) + ";var=" + std::to_string(var) + ";lo=" + std::to_string(lsb) + ";hi=" + std::to_string(msb);
}

std::string PinVarLocked(int archive, int id) {
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return "?";
    auto bytes = cfg->ReadFile(archive, id);
    if (bytes.empty()) return {};
    InputStream s(std::move(bytes));
    int type = 0;
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if (op == 3)        type = s.ReadUnsignedByte();
        else if (op == 4 || op == 5) s.ReadUnsignedByte();
        else if (op == 7 || op == 8 || op == 9) { }    // flags, no payload
        else if (op == 110) s.ReadUnsignedShort();
        else return "op=" + std::to_string(op);
    }
    return "type=" + std::to_string(type);
}

// Enum: key and value type, entry count, the values at `want` keys; hash: every pair, sorted.
std::string PinEnumLocked(int id, const std::string& want, bool hash) {
    auto* index = g_store ? g_store->Get(kIndexEnums) : nullptr;
    if (!index || !index->ready()) return "?";
    auto bytes = index->ReadFile(id >> 8, id & 0xff);
    if (bytes.empty()) return {};
    InputStream s(std::move(bytes));
    int kt = 0, vt = 0;
    std::map<int, std::string> vals;
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if (op == 1)                   kt = s.ReadUnsignedByte();
        else if (op == 101)            kt = s.ReadUnsignedSmart();
        else if (op == 2)              vt = s.ReadUnsignedByte();
        else if (op == 102)            vt = s.ReadUnsignedSmart();
        else if (op == 3) s.ReadString();
        else if (op == 4) s.ReadInt();
        else if (op == 5) { int n = s.ReadUnsignedShort(); for (int i = 0; i < n; ++i) { int k = s.ReadInt(); vals[k] = "s:" + s.ReadString(); } }
        else if (op == 6) { int n = s.ReadUnsignedShort(); for (int i = 0; i < n; ++i) { int k = s.ReadInt(); vals[k] = std::to_string(s.ReadInt()); } }
        else if (op == 7) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort(); for (int i = 0; i < n; ++i) { int k = s.ReadUnsignedShort(); vals[k] = "s:" + s.ReadString(); } }
        else if (op == 8) { s.ReadUnsignedShort(); int n = s.ReadUnsignedShort(); for (int i = 0; i < n; ++i) { int k = s.ReadUnsignedShort(); vals[k] = std::to_string(s.ReadInt()); } }
        else return "op=" + std::to_string(op);
    }
    if (hash) {
        std::uint32_t h = 2166136261u;
        for (const auto& kv : vals) {
            const std::string one = std::to_string(kv.first) + "=" + kv.second + ";";
            h = Fnv32(reinterpret_cast<const std::uint8_t*>(one.data()), one.size(), h);
        }
        return "h=" + Hex8(h) + ";n=" + std::to_string(vals.size());
    }
    std::string out = "kt=" + std::to_string(kt) + ";vt=" + std::to_string(vt) + ";n=" + std::to_string(vals.size());
    for (int k : PinWant(want)) {
        auto it = vals.find(k);
        std::string v = it == vals.end() ? "-" : it->second;
        if (v.size() > 40) v = "s:#" + Hex8(Fnv32(reinterpret_cast<const std::uint8_t*>(v.data()), v.size()));
        for (char& c : v) if (c == ';' || c == '\t' || c == '=') c = '_';
        out += ";k" + std::to_string(k) + "=" + v;
    }
    return out;
}

// Struct: param count, the kinds of the `want` params, and a hash over every param (sorted) so a
// changed value is seen on a pinned struct.
std::string PinStructLocked(int id, const std::string& want) {
    const DecodedStruct* ds = struct_memo_locked(id);
    if (!ds) return "?";
    if (ds->ints.empty() && ds->strs.empty()) return {};
    std::string out = "n=" + std::to_string(ds->ints.size() + ds->strs.size());
    for (int k : PinWant(want))
        out += ";p" + std::to_string(k) + "=" + (ds->ints.count(k) ? "i" : ds->strs.count(k) ? "s" : "-");
    std::map<int, std::string> all;
    for (const auto& kv : ds->ints) all[kv.first] = std::to_string(kv.second);
    for (const auto& kv : ds->strs) all[kv.first] = "s:" + kv.second;
    std::uint32_t h = 2166136261u;
    for (const auto& kv : all) {
        const std::string one = std::to_string(kv.first) + "=" + kv.second + ";";
        h = Fnv32(reinterpret_cast<const std::uint8_t*>(one.data()), one.size(), h);
    }
    return out + ";h=" + Hex8(h);
}

// Item, npc and loc definitions: the name, a hash of the set of opcodes the record carries and a
// hash of every field the readers use. A new or vanished opcode moves `ops`; a changed value moves `f`.
std::string PinDefLocked(SqliteIndexFile* idx, int archive, int file, const char* kind) {
    if (!idx || !idx->ready()) return "?";
    auto bytes = idx->ReadFile(archive, file);
    if (bytes.empty()) return {};
    int hist[512] = {};
    probe::t_hist = hist;
    std::string name, f;
    auto num = [&f](long long v) { f += std::to_string(v); f += ','; };
    auto str = [&f](const std::string& v) { f += v; f += '|'; };
    const int id = file;
    if (kind[0] == 'i') {
        ItemDef d = DecodeItem(id, std::move(bytes));
        name = d.name;
        num(d.value); num(d.ge_limit); num(d.wearpos); num(d.wearpos2); num(d.category); num(d.members); num(d.stackable);
        num(d.tradeable); num(d.noted); num(d.noted_unnoted); num(d.noted_template); num(d.inv_model_id); num(d.augmented);
        for (int l : d.linked) num(l);
        for (int v : d.varobjs) num(v);
        for (const auto& o : d.options) str(o);
        for (const auto& o : d.worn_options) str(o);
        for (const auto& kv : d.params_i) { num(kv.first); num(kv.second); }
        for (const auto& kv : d.params_s) { num(kv.first); str(kv.second); }
        str(d.desc);
    } else if (kind[0] == 'n') {
        NpcDef d = DecodeNpc(id, std::move(bytes));
        name = d.name;
        num(d.size); num(d.combat_level); num(d.wander_range); num(d.max_range); num(d.varbit); num(d.varp);
        for (int t : d.transform_to) num(t);
        for (const auto& o : d.options) str(o);
        for (const auto& o : d.members_options) str(o);
    } else {
        LocDef d = DecodeLoc(id, std::move(bytes));
        name = d.name;
        num(d.dim_x); num(d.dim_y); num(d.mapscene); num(d.mapFunction); num(d.members); num(d.no_clip);
        num(d.morph_varbit); num(d.morph_varp); num(d.morph_default);
        for (int c : d.morph_variants) num(c);
        for (int m : d.models) num(m);
        for (const auto& o : d.options) str(o);
        for (const auto& o : d.members_options) str(o);
    }
    probe::t_hist = nullptr;
    std::string ops;
    for (int op = 1; op < 512; ++op) if (hist[op]) { ops += std::to_string(op); ops += ','; }
    for (char& c : name) if (c == ';' || c == '\t' || c == '=') c = ' ';
    return "name=" + name + ";ops=" + Hex8(Fnv32(reinterpret_cast<const std::uint8_t*>(ops.data()), ops.size())) +
           ";f=" + Hex8(Fnv32(reinterpret_cast<const std::uint8_t*>(f.data()), f.size()));
}

std::string PinParamLocked(int id) {
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return "?";
    auto bytes = cfg->ReadFile(kParamsArchive, id);
    if (bytes.empty()) return {};
    ParamDef p;
    const int st = DecodeParamFile(std::move(bytes), &p);
    if (st) return "op=" + std::to_string(st);
    return "type=" + std::to_string(p.type);
}

std::string PinDbTableLocked(int id, const std::string& want) {
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return "?";
    auto bytes = cfg->ReadFile(kDbTablesArchive, id);
    if (bytes.empty()) return {};
    std::map<int, std::vector<int>> cols;
    const int st = DecodeDbTableFile(std::move(bytes), &cols);
    if (st) return "op=" + std::to_string(st);
    std::string out = "cols=" + std::to_string(cols.size());
    for (int c : PinWant(want)) {
        auto it = cols.find(c);
        out += ";c" + std::to_string(c) + "=";
        if (it == cols.end()) { out += "-"; continue; }
        for (std::size_t i = 0; i < it->second.size(); ++i) out += (i ? "." : "") + std::to_string(it->second[i]);
    }
    return out;
}

std::string PinIfaceLocked(int group, int comp) {
    auto* index = g_store ? g_store->Get(kIndexInterfaces) : nullptr;
    if (!index || !index->ready()) return "?";
    const auto& entries = index->ref().entries();
    if (group < 0 || group >= (int)entries.size() || entries[group].valid_file_ids.empty()) return {};
    if (comp < 0) return "comps=" + std::to_string(entries[group].valid_file_ids.size());
    auto bytes = index->ReadFile(group, comp);
    if (bytes.empty()) return {};
    IfaceCompDef d;
    const int st = DecodeIfaceComp(std::move(bytes), d);
    if (st == 256) return "undecodable";
    int kids = 0;
    for (int fid : entries[group].valid_file_ids) {
        if (fid == comp) continue;
        auto kb = index->ReadFile(group, fid);
        if (kb.empty()) continue;
        IfaceCompDef k;
        if (DecodeIfaceComp(std::move(kb), k) != 256 && k.parent == comp) ++kids;
    }
    std::string out = "type=" + std::to_string(d.type) + ";parent=" + std::to_string(d.parent) + ";kids=" + std::to_string(kids);
    if (d.type == 5) out += ";sprite=" + std::to_string(d.sprite);
    return out;
}

// Inventory configs (archive 5): op 2 = u16 size.
std::string PinInvLocked(int id) {
    auto* cfg = g_store ? g_store->Get(kIndexConfigs) : nullptr;
    if (!cfg || !cfg->ready()) return "?";
    auto bytes = cfg->ReadFile(5, id);
    if (bytes.empty()) return {};
    InputStream s(std::move(bytes));
    while (s.remaining() > 0) {
        int op = s.ReadUnsignedByte();
        if (op == 0) break;
        if (op == 2) return "size=" + std::to_string(s.ReadUnsignedShort());
        return "op=" + std::to_string(op);
    }
    return "size=0";
}

std::string PinSpriteLocked(int id) {
    auto* index = g_store ? g_store->Get(kIndexSprites) : nullptr;
    if (!index || !index->ready()) return "?";
    auto raw = index->ReadFile(id, 0);
    if (raw.empty()) return {};
    int frames = 1;
    if (!(raw.size() > 8 && raw[0] == 0x89 && raw[1] == 'P'))
        frames = raw.size() >= 2 ? (((raw[raw.size() - 2] << 8) | raw[raw.size() - 1]) & 0x7FFF) : 0;
    int w = 0, h = 0;
    SpriteRawRgba(*index, id, w, h);
    return "w=" + std::to_string(w) + ";h=" + std::to_string(h) + ";f=" + std::to_string(frames);
}

// A script is its name, its instructions (a u16 opcode, then the operand the opcode decides) and a
// trailer: the instruction count, six u16 and the switch tables. Every update renumbers the opcodes
// and leaves each operand byte as it was, so a raw hash changes on every script. The canonical form
// replaces each opcode by the order it first appears in the script: a script the update only
// renumbered keeps it. Operand widths are the client's own (UseScriptOperands); the typed constant
// push (a type byte, then 0 an int, 1 a long, 2 a string) is the wide operation that lets the
// most scripts parse to their last byte.
std::vector<std::uint8_t> g_opWidth;   // by opcode: 0 not registered, 1 or 4
int g_constOp = -2;                    // -2 not derived yet, -1 none found

struct ScriptParts { const std::uint8_t* code = nullptr; std::size_t len = 0; std::uint32_t count = 0; };
bool SplitScript(const std::vector<std::uint8_t>& b, ScriptParts& s) {
    if (b.size() < 21) return false;
    const std::size_t sw = ((std::size_t)b[b.size() - 2] << 8) | b[b.size() - 1];
    if (b.size() < 2 + sw + 16 + 1) return false;
    const std::size_t t = b.size() - 2 - sw - 16;
    const std::uint8_t* z = (const std::uint8_t*)std::memchr(b.data(), 0, t);
    if (!z) return false;
    s.code = z + 1; s.len = (std::size_t)(b.data() + t - s.code);
    s.count = ((std::uint32_t)b[t] << 24) | ((std::uint32_t)b[t + 1] << 16) | ((std::uint32_t)b[t + 2] << 8) | b[t + 3];
    return true;
}

// Walks the instructions; with `canon`, appends the canonical form. False when they do not end
// exactly at the trailer with the count it gives.
bool WalkScript(const ScriptParts& s, int constOp, std::vector<std::uint8_t>* canon) {
    std::unordered_map<std::uint16_t, std::uint16_t> order;
    std::size_t p = 0; std::uint32_t c = 0;
    while (p < s.len && c < s.count) {
        if (p + 2 > s.len) return false;
        const std::uint16_t op = (std::uint16_t)((s.code[p] << 8) | s.code[p + 1]);
        const int w = op < g_opWidth.size() ? g_opWidth[op] : 0;
        if (!w) return false;
        std::size_t q = p + 2;
        if (op == constOp) {
            if (q >= s.len) return false;
            const std::uint8_t type = s.code[q++];
            if (type == 2) {
                const void* e = std::memchr(s.code + q, 0, s.len - q);
                if (!e) return false;
                q = (std::size_t)((const std::uint8_t*)e - s.code) + 1;
            } else if (type <= 1) q += type ? 8 : 4;
            else return false;
        } else q += (std::size_t)w;
        if (q > s.len) return false;
        if (canon) {
            const std::uint16_t ord = order.emplace(op, (std::uint16_t)order.size()).first->second;
            canon->push_back((std::uint8_t)(ord >> 8)); canon->push_back((std::uint8_t)ord);
            canon->insert(canon->end(), s.code + p + 2, s.code + q);
        }
        p = q; ++c;
    }
    return p == s.len && c == s.count;
}

// The constant push over a sample of the scripts: the one wide operation that parses nearly all of
// them, clearly ahead of the next.
int ConstOpLocked(SqliteIndexFile& index) {
    if (g_constOp != -2) return g_constOp;
    g_constOp = -1;
    std::vector<std::vector<std::uint8_t>> sample;
    const auto& entries = index.ref().entries();
    for (std::size_t a = 0; a < entries.size() && sample.size() < 1500; ++a) {
        if (entries[a].valid_file_ids.empty()) continue;
        auto b = index.ReadFile((int)a, 0);
        ScriptParts s;
        if (SplitScript(b, s) && s.count > 0) sample.push_back(std::move(b));
    }
    if (sample.size() < 200) return g_constOp;
    int best = -1, bestN = 0, nextN = 0;
    for (std::size_t op = 0; op < g_opWidth.size(); ++op) {
        if (g_opWidth[op] != 4) continue;
        int n = 0;
        for (const auto& b : sample) { ScriptParts s; SplitScript(b, s); n += WalkScript(s, (int)op, nullptr) ? 1 : 0; }
        if (n > bestN) { nextN = bestN; bestN = n; best = (int)op; }
        else if (n > nextN) nextN = n;
    }
    if (best >= 0 && (std::size_t)bestN * 100 >= sample.size() * 98 && nextN * 2 < bestN) g_constOp = best;
    rtx::log::Launcher("cache: script constant push " + (g_constOp >= 0 ? "0x" + Hex8((std::uint32_t)g_constOp).substr(4) : std::string("not found")) +
                       " (" + std::to_string(bestN) + " of " + std::to_string(sample.size()) + " sample scripts parse, next best " + std::to_string(nextN) + ")");
    return g_constOp;
}

std::string PinScriptLocked(int id) {
    auto* index = g_store ? g_store->Get(kIndexClientScript) : nullptr;
    if (!index || !index->ready()) return "?";
    auto bytes = index->ReadFile(id, 0);
    if (bytes.empty()) return {};
    std::string out;
    ScriptParts s;
    if (!g_opWidth.empty() && ConstOpLocked(*index) >= 0 && SplitScript(bytes, s)) {
        const std::uint8_t* b = bytes.data();
        std::vector<std::uint8_t> canon(b, s.code);
        if (WalkScript(s, g_constOp, &canon)) {
            canon.insert(canon.end(), s.code + s.len, b + bytes.size());
            out = "c=" + Hex8(Fnv32(canon.data(), canon.size())) + ";";
        }
    }
    return out + "h=" + Hex8(Fnv32(bytes.data(), bytes.size())) + ";n=" + std::to_string(bytes.size());
}

std::string PinArchiveLocked(int idx, int archive) {
    auto* index = PinIndexLocked(idx);
    if (!index) return "?";
    const auto& entries = index->ref().entries();
    if (archive < 0 || archive >= (int)entries.size() || entries[archive].valid_file_ids.empty()) return {};
    const auto& e = entries[archive];
    return "files=" + std::to_string(e.valid_file_ids.size()) + ";max=" + std::to_string(e.largest_file_id) +
           ";crc=" + Hex8((std::uint32_t)e.crc);
}

bool PinExistsLocked(int idx, int archive, int file) {
    auto* index = PinIndexLocked(idx);
    if (!index) return false;
    const auto& entries = index->ref().entries();
    if (archive < 0 || archive >= (int)entries.size() || entries[archive].valid_file_ids.empty()) return false;
    const auto& ids = entries[archive].valid_file_ids;
    return std::find(ids.begin(), ids.end(), file) != ids.end();
}

}  // namespace

std::string PinFingerprint(const std::string& kind, const std::string& key, const std::string& want) {
    const int id = std::atoi(key.c_str());
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    if (!g_store) return "?";
    if (kind == "item")     return id < 0 ? std::string() : PinDefLocked(g_store->Get(kIndexItems), id >> 8, id & 0xff, "item");
    if (kind == "npc")      return id < 0 ? std::string() : PinDefLocked(g_store->Get(kIndexNpcs), id >> 7, id & 0x7f, "npc");
    if (kind == "loc")      return id < 0 ? std::string() : PinDefLocked(g_store->Get(kIndexLocations), id >> 8, id & 0xff, "loc");
    if (kind == "varbit")   return PinVarbitLocked(id);
    if (kind == "varp")     return PinVarLocked(60, id);
    if (kind == "varc")     return PinVarLocked(62, id);
    if (kind == "var") {    // "archive:id"
        const std::size_t c = key.find(':');
        if (c == std::string::npos) return {};
        return PinVarLocked(std::atoi(key.c_str()), std::atoi(key.c_str() + c + 1));
    }
    if (kind == "enum")     return PinEnumLocked(id, want, false);
    if (kind == "enumhash") return PinEnumLocked(id, want, true);
    if (kind == "struct")   return PinStructLocked(id, want);
    if (kind == "param")    return PinParamLocked(id);
    if (kind == "dbtable")  return PinDbTableLocked(id, want);
    if (kind == "iface") {  // "group" or "group:comp"
        const std::size_t c = key.find(':');
        return PinIfaceLocked(id, c == std::string::npos ? -1 : std::atoi(key.c_str() + c + 1));
    }
    if (kind == "inv")      return PinInvLocked(id);
    if (kind == "sprite")   return PinSpriteLocked(id);
    if (kind == "script")   return PinScriptLocked(id);
    if (kind == "model")    return PinExistsLocked(47, id, 0) ? "exists=1" : std::string();
    if (kind == "spotanim") return PinExistsLocked(21, id >> 8, id & 0xff) ? "exists=1" : std::string();
    if (kind == "archive") {   // "index/archive"
        const std::size_t c = key.find('/');
        if (c == std::string::npos) return {};
        return PinArchiveLocked(std::atoi(key.c_str()), std::atoi(key.c_str() + c + 1));
    }
    return "?";
}

void UseScriptOperands(std::vector<std::uint8_t> widths) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_opWidth = std::move(widths);
    g_constOp = -2;
}

IndexFacts IndexInfo(int index) {
    IndexFacts f;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = PinIndexLocked(index);
    if (!idx) return f;
    f.open = true;
    const auto& rt = idx->ref();
    f.protocol = rt.protocol();
    f.revision = rt.version();
    f.archives = (int)rt.valid_archive_ids().size();
    for (int a : rt.valid_archive_ids()) {
        if (a > f.maxArchive) f.maxArchive = a;
        // the file ids the cache holds: largest_file_id is the reader's own split for items, npcs and locs
        if (a >= 0 && a < (int)rt.entries().size()) for (int fid : rt.entries()[a].valid_file_ids) f.maxFile = std::max(f.maxFile, fid);
    }
    f.failed = idx->FailedArchives();
    f.flags = rt.flags();
    f.exact = rt.consumedExactly();
    f.leftover = rt.leftoverBytes();
    f.firstFail = idx->FirstFailure();
    f.stale = idx->StaleArchives();
    f.firstStale = idx->FirstStale();
    return f;
}

IndexStored IndexStoredNow(int index) {
    IndexStored s;
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = PinIndexLocked(index);
    if (!idx) return s;
    std::uint64_t hash = 0;
    s.ok = idx->StoredState(s.refVersion, s.refCrc, s.rows, hash);
    s.hash = hash;
    return s;
}

int ArchiveRevision(int index, int archive) {
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    auto* idx = PinIndexLocked(index);
    if (!idx) return -1;
    const auto& e = idx->ref().entries();
    if (archive < 0 || archive >= (int)e.size() || e[archive].valid_file_ids.empty()) return -1;
    return e[archive].version;
}

std::string CacheRoot() {
    try { return ResolveCacheRoot(); } catch (...) { return {}; }
}

int MaxId(const std::string& kind) {
    struct K { const char* kind; int index; int shift; int archive; };
    static const K kKinds[] = {
        { "item", kIndexItems, 8, -1 }, { "npc", kIndexNpcs, 7, -1 }, { "loc", kIndexLocations, 8, -1 },
        { "enum", kIndexEnums, 8, -1 }, { "struct", kIndexStructs, 5, -1 }, { "varbit", kIndexConfigs, 0, kVarbitArchive },
        { "param", kIndexConfigs, 0, kParamsArchive }, { "sprite", kIndexSprites, 0, -2 }, { "iface", kIndexInterfaces, 0, -2 },
        { "achievement", kIndexAchievements, 7, -1 }, { "script", kIndexClientScript, 0, -2 },
        { "dbtable", kIndexConfigs, 0, kDbTablesArchive },
        { "varp", kIndexConfigs, 0, 60 }, { "varc", kIndexConfigs, 0, 62 },   // var configs: player, client
    };
    std::lock_guard<std::mutex> lk(g_mu);
    EnsureInit();
    for (const auto& k : kKinds) {
        if (kind != k.kind) continue;
        auto* idx = PinIndexLocked(k.index);
        if (!idx) return -1;
        const auto& rt = idx->ref();
        // the files an archive really holds (largest_file_id is the reader's split for split indexes)
        auto maxFile = [&](int a) {
            int m = -1;
            if (a >= 0 && a < (int)rt.entries().size()) for (int f : rt.entries()[a].valid_file_ids) m = std::max(m, f);
            return m;
        };
        if (k.archive >= 0) return maxFile(k.archive);
        int maxA = -1;
        for (int a : rt.valid_archive_ids()) if (a > maxA) maxA = a;
        if (k.archive == -2 || maxA < 0) return maxA;
        return (maxA << k.shift) | std::max(0, maxFile(maxA));
    }
    return -1;
}

}  // namespace rtx::cache
