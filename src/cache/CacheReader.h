#pragma once

#include "MapLocations.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>


namespace rtx::cache {

struct ItemInfo {
    std::string name;
    int         ge_limit  = -1;  // 4-hour buy limit; -1 = no limit / unknown
    long long   value     = -1;  // store value in gp
    bool        augmented = false; // Invention-augmented (holds item XP + gizmos)
    std::string desc;            // examine text
    int         category  = -1;
    int         wearpos   = -1;  // worn slot, -1 = not wearable
    int         wearpos2  = -1;
    bool        members   = false;
    int         unnoted   = -1;  // the unnoted form of a noted item, -1 otherwise
    std::vector<int> varobjs;    // instance var keys the item carries (charges, xp, gizmos)
};

ItemInfo GetItem(int item_id);

std::string ItemName(int item_id);

bool ItemIsAugmented(int item_id);

std::string ItemInfoJson(int item_id);

// The items this one is linked to (item-definition opcodes 203-208), newest cache. Used to trace a
// variant the Grand Exchange does not list (augmented, charged, degraded) back to the form it does.
// Returns how many were filled into `out` (at most 6).
int ItemLinkedForms(int item_id, int out[6]);
// Everything the definition says about how this item relates to others, as text, for tracing.
std::string ItemRelationsText(int item_id);

// The form of this item the Grand Exchange lists. Augmented, charged and worn variants each carry
// their own id that the market never sees, so a price looked up by the id in hand comes back empty
// and the item looks worthless. The definitions link each variant to the form that is traded, and
// this follows those links. Returns `item_id` unchanged when it is already that form.
int ItemTradeableForm(int item_id);
// Items whose name contains `needle`, case-insensitive: id and name, at most `cap`.
int ItemsByName(const char* needle, int* ids, int cap);

// One decoder's verdict over its records. A record is clean when its decoder read it to the end
// marker exactly; stop_op names the most common way the others ended: 1..255 an opcode the decoder
// does not know, kStop* (InputStream.h) a record shape that is not what the decoder expects.
struct CacheParseRow {
    std::string name;              // surface label, e.g. "items"
    int  ok = 0, total = 0;        // clean / attempted
    bool sampled = false;          // total is an every-Nth sample, not the full index
    int  stop_op = -1;
    int  stop_n  = 0;              // records that stopped on stop_op
    std::string features;          // panels that read this type, '|' separated ("Panel" or "Panel: detail")
    int  first_id = -1;            // first record that stopped on stop_op (-1 none)
    std::string first_detail;      // what those records did, e.g. "ran past their end after opcode 102"
    int  implausible = 0;          // records whose decoded values fall outside the type's rules
    bool full = false;             // every record was decoded; false while the full sweep still runs
    int  stop_last = -1;           // the opcode read before the stop on the first stopped record
    int  implausible_id = -1;      // first record that failed implausible_rule
    std::string implausible_rule;  // the rule most records failed, e.g. "size 0..8"
};
// Rows for every decoder. The first call per cache generation returns an every-Nth sample and
// starts the full sweep on a background thread; once that finishes (a few seconds) every call
// returns its rows (full = true) until the cache changes.
std::vector<CacheParseRow> CacheParseHealth();
// Starts the full sweep for the current cache generation when none ran yet; returns at once.
void CacheFullSweepStart();
bool CacheFullSweepReady();
bool CacheFullSweepRunning();   // a full sweep is on its thread now
struct CacheOpCount { std::string type; int op = 0; int count = 0; };
// Per-type opcode counts from the finished full sweep (empty until it is): an opcode a decoder
// reads a field from that counts 0 means the field moved.
std::vector<CacheOpCount> CacheOpHist();
// Readers that stopped on an opcode they do not know since the cache opened, by type and opcode.
std::vector<CacheOpCount> CacheUnknownOps();

// Cache updates while running. The game client patches its jcache files (usually as it starts)
// without telling us; every index read after that through the old reference tables is misaligned.
// CheckCacheUpdate() compares each open index's stored reference table with the one on disk
// (throttled, never blocks: skips when the cache lock is busy) and, on a change, drops every open
// index and every memo so the next call rebuilds from the new cache. An index that was missing or
// unreadable when the cache opened counts as a change once it can be opened. CacheGeneration()
// increments on each rebuild so layers above can refresh what they derived from the old data.
bool          CheckCacheUpdate();
std::uint64_t CacheGeneration();
std::string CacheProbeUnknownOps();
// The game's own record shapes (GameFormat.h) against every NPC, scenery and item record of the cache.
std::string CacheFormatCheck();
// Every config set in the cache (each archive of the config index, and each config index) matched to
// the game's record kind whose shapes read its records cleanly, with how many records fit.
std::string CacheKindsMap();
// Animations (index 20): what each one is made of and how long it runs. One animation, or with
// id < 0 a summary of every animation.
std::string SeqJson(int seq_id);
// How long an animation runs in ms (frame-by-frame ones; skeletal ones and unknown ids give -1).
// Cheap to call every frame: remembered per id, and -1 for now when the cache is busy.
int SeqLengthMs(int seq_id);
// The extra worn models an item has (ItemDef::wear_extra); -1 when unknown or the cache is busy.
int ItemWearExtra(int item_id);

// Update check. What the code relies on about one cache entry, as "k=v;k=v" in a fixed order:
// empty when the entry is gone, "?" when the cache cannot be read. `want` selects the parts a
// kind reports a selection of: enum keys, struct params, dbtable columns ("1,5"). Kinds: varbit,
// varp, varc, var ("archive:id"), enum, enumhash, struct, param, dbtable, iface ("group" or
// "group:comp"), inv, sprite, script, model, spotanim, archive ("index/archive"), item, npc, loc.
// item/npc/loc: "name=..;ops=<hash of the opcodes the record carries>;f=<hash of the fields the readers use>";
// struct adds "h=<hash of every param>".
std::string PinFingerprint(const std::string& kind, const std::string& key, const std::string& want);
// script: "c=<canonical hash>;h=<raw hash>;n=<size>". c ignores the opcode renumbering each build
// does and is there once UseScriptOperands has the client's operand widths (1 or 4 bytes by
// opcode, 0 unregistered) and the scripts parse with them.
void UseScriptOperands(std::vector<std::uint8_t> widths);
// flags: the reference table's flags byte (-1 unread); exact: its decode consumed the table to the
// last byte (false = the table layout is not the one this code expects, leftover says by how much);
// firstFail: why the first archive that failed to decode did ("container type 4 at archive 12");
// stale: archives whose stored row is behind the reference table (an earlier download the game
// replaces when it next loads them), firstStale names the first with both versions.
struct IndexFacts {
    bool open = false; int archives = 0, maxArchive = -1, maxFile = -1, protocol = 0, revision = 0, failed = 0;
    int flags = -1; bool exact = false; int leftover = 0; std::string firstFail;
    int stale = 0; std::string firstStale;
};
IndexFacts IndexInfo(int index);
// What the jcache stores for an index now: its reference table's VERSION and CRC, its archive row
// count, and a hash of the table and of each row's key, VERSION and CRC (SqliteIndexFile::StoredState).
// ok = false when the index cannot be read now. Reads every archive row of the index.
struct IndexStored { bool ok = false; long long refVersion = 0, refCrc = 0; int rows = 0; unsigned long long hash = 0; };
IndexStored IndexStoredNow(int index);
int ArchiveRevision(int index, int archive);   // the archive's reference-table version, -1 when absent
std::string CacheRoot();
int MaxId(const std::string& kind);             // largest id in use: item, npc, loc, enum, struct, varbit, varp, varc, param, sprite, iface, achievement, script, dbtable

std::string ItemIconCoverageJson(bool (*has)(int item_id));

std::string MapAreasJson();
std::string MapAreaImageDataUrl(int areaId, bool thumb);
std::string SpriteDataUrl(int sprite_id);
std::string SpriteDataUrlScaled(int sprite_id, int px, int frame = 0);
int SpriteIdByName(const std::string& name);

std::vector<std::uint8_t> SpriteRgba(int sprite_id, int& w, int& h);
std::vector<std::uint8_t> SpritePng(int sprite_id, int frame);   // one frame as PNG bytes (empty when absent)   // raw RGBA pixels (for the HUD overlay)

struct NpcMeta {
    std::string              name;
    std::vector<std::string> actions;       // non-empty right-click options, in order
    int                      combat_level = -1;
    int                      size = 1;       // tile footprint from opcode 12; 2 = a 2x2 npc
    int                      id = -1;        // def that provided the name/model (resolved morph child for a morph base)
    bool                     pet = false;    // the base def carries a pet record: its owner may have named it
};

NpcMeta GetNpc(int npc_id);

bool GetNpcMorph(int npc_id, int& varbit, int& varp, int& def_child, std::vector<int>& variants);

struct LocMeta {
    std::string              name;
    std::vector<std::string> actions;   // non-empty right-click options, in order
    int                      dim_x = 1;  // footprint (opcode 14)
    int                      dim_y = 1;  // footprint (opcode 15)
};

LocMeta GetLoc(int loc_id);

// Every loc definition as TSV (id, name, dim_x, dim_y, actions '|'-joined, model ids '|'-joined, morph varbit,
// morph varp, morph children '|'-joined) for offline tooling. Returns rows written, -1 when the cache is closed.
int LocDumpTsv(const std::string& path);

// --walk-export <out.bin>: the blocked grid of every mapsquare in the cache, the same flags the
// tile grid draws (edges N/S/E/W and full block, bits 0..4), plus a terrain layer (bit 0 the map's
// void flag, bit 1 bridge: plane 1 content walked at plane 0, bit 2 a scenery footprint covers the
// tile whether or not it clips), for offline packing into plugin data.
// Layout: "WAL2", u32 record count, then per mapsquare u8 x, u8 y, u8 plane mask, and for each
// plane whose bit is set 4096 flag bytes then 4096 terrain bytes (index (local x * 64) + local y).
// Planes with nothing set are left out; mapsquares with nothing on any plane are not written.
// Returns the record count.
int WalkGridExport(const std::string& path);

std::string MenuDefJson(int kind, int id);

std::string MenuFindJson(int kind, const std::string& name);

std::string MenuSearchJson(int kind, const std::string& query, int limit);

bool GetLocMorph(int loc_id, int& varbit, int& varp, int& def_child, std::vector<int>& variants);

bool GetVarbit(int varbit_id, int& varp, int& lsb, int& msb);
// Bits of player varp `varp` that some varbit's field covers.
std::uint64_t VarpFieldMask(int varp);
// Domain-5 (item instance) varbit: `var` is the instance key (INV_GETVAR). Perks use 30212 (item XP), 30215..30222 (gizmo perks).
bool GetObjVarbit(int varbit_id, int& var, int& lsb, int& msb);

std::string PerkName(int perk_id);
std::string PerkDesc(int perk_id);
int PerkRankCount(int perk_id);

std::string MystPagesJson();

// Bit is over varps 9297/9298/11740 (field study) and 9299/9300/11741 (report), 32 bits each; the panel tests it.
std::string ArchResearchJson();

std::string VarbitMapJson();

std::string QuestsJson();
// Quest-tracker health: how many listed quests resolved a progress tracker, and whether the
// CONFIGS index had an archive it could not read. {"quests":n,"tracked":n,"failedArchives":n}
std::string QuestHealthJson();

std::string ParamDefJson(int param_id);

std::vector<std::uint8_t> SoundOgg(int index_id, int sound_id);

std::vector<std::vector<std::uint8_t>> SoundOggChunks(int index_id, int sound_id);

std::string SoundListJson(int index_id, int start_id, int limit);

std::string IfaceGroupDefsJson(int group_id);

// One component's js5 definition (interface archive), decoded once per group and cached. type: 0 layer,
// 3 rect, 4 text, 5 graphic, 6 model, 9 line. false when the cache is not open or the comp is unknown.
struct IfaceCompDefLite { int type = -1; bool hidden = false; int parent = -1; int sprite = -1; int colour = -1; };
bool IfaceCompDefLookup(int group_id, int comp_id, IfaceCompDefLite& out);

std::string EnumJson(int enum_id);

std::string AbilityConfigsJson();
// Every ability struct with its own cooldown varc pair (start, end) from client script 6506.
std::unordered_map<int, std::pair<int, int>> AbilityCooldownVarcs();
std::string BuffCatalogJson();

std::string NpcJson(int npc_id);

std::string MapWindowJson(int cx, int cy, int plane, int half = 0, int ts = 0, int want = 15);

std::string StructParamsJson(int structId);

// Level requirements from the game's own skill guides. `skill` is the guides' numbering: 1 Attack,
// 2 Strength, 3 Ranged, 4 Magic, 5 Defence, 6 Constitution, 7 Prayer, 8 Agility, 9 Herblore,
// 10 Thieving, 11 Crafting, 12 Runecrafting, 13 Mining, 14 Smithing, 15 Fishing, 16 Cooking,
// 17 Firemaking, 18 Woodcutting, 19 Fletching, 20 Slayer, 21 Farming, 22 Construction, 23 Hunter,
// 24 Summoning, 25 Dungeoneering, 26 Divination, 27 Invention, 28 Archaeology, 29 Necromancy.
// The index is built in the background on the first ask; until it is ready the lists are empty.
struct SkillReq { int skill = 0; int level = 0; };
std::vector<SkillReq> SkillGuideForItem(int item_id);             // entries that are about this item itself
// Lowest level among one skill's entries whose name starts with `prefix` and holds one of `words`
// (all lower case; no words = any). 0 = none.
int SkillGuideLevelByPrefix(int skill, const std::string& prefix, const std::vector<std::string>& words);
std::vector<SkillReq> SkillGuideForName(const std::string& name); // entries named exactly this
bool        SkillGuideReady();
const char* SkillGuideSkillName(int skill);
int         SkillGuideSkillSprite(int skill);                     // the game's 25 px inline icon for a skill id, 0 until the cache is open
// Single struct params (decoded once per struct and memoised). false when the struct or key is absent.
bool StructIntParam(int structId, int key, int& out);
bool StructStrParam(int structId, int key, std::string& out);
// Struct int param, or the param's own default when the struct leaves it out; `fallback` when neither is
// known or the cache is not open yet.
int StructIntParamOr(int structId, int key, int fallback);
// Value of an int-valued enum, or the enum's default when the key is absent; `fallback` when the enum is unknown.
int EnumIntValue(int enumId, int key, int fallback);

std::string MapLabelsJson();

std::string MapLocNamesJson();

std::string MapCategoriesJson();

std::string MapSymbolsJson();

// World tiles where a loc id (and its morph variants) is placed, from the live map cache.
std::string LocTilesJson(int loc_id);

int PanelMountComp(int group_id);

std::string DbRowsJson(int masterTable);
// Diagnostic: decode every DBRow with the current grammar and report clean vs desynced rows, value-type
// histograms and the first bad rows per table (hex). Used after cache updates.
std::string DbRowScanJson();
// Diagnostic: every DBRow as {id, table, sub, cols:{col:[values]}} (strings quoted), the cs2export shape.
std::string DbRowDumpJson();

std::string ItemParamsJson(int item_id);

std::vector<int> ItemVarobjs(int item_id);

std::string ItemFileHex(int item_id);
std::string ConfigFileHex(int archive, int file);
std::string LocFileHex(int loc_id);
std::string NpcFileHex(int npc_id);
std::string ConfigArchiveInfo(int archive);
std::string VarbitDomainsJson();
std::string VarbitDomainMapJson();
// The var domain a varbit's base var is in (0 player, 2 client, ...); -1 when the varbit is unknown.
int VarbitDomain(int varbit_id);
std::string VarDefsJson(int archive);

std::string GetBuffName(int id);

std::string GetDebuffName(int id);

// Kind bitfield from struct params 8110-8113: bit0 countdown, bit1 count, bit2 percentage, bit3 custom string. 0 = unknown.
int GetBuffKind(int id);

bool GetBuffIconIsItem(int id);

int ItemLevelFromXp(int item_xp);

std::vector<LocPlacement> RegionLocations(int region_x, int region_y);

std::string ClueSearchTargetJson(int x, int y, int plane);

constexpr std::uint8_t kTileBlockN   = 0x01;  // north edge (toward +Y)
constexpr std::uint8_t kTileBlockS   = 0x02;
constexpr std::uint8_t kTileBlockE   = 0x04;  // east edge (toward +X)
constexpr std::uint8_t kTileBlockW   = 0x08;
constexpr std::uint8_t kTileBlockFull = 0x10; // whole tile impassable
constexpr std::uint8_t kTileHasWall  = 0x20;  // a wall placement exists (render hint)

void RegionBlockedFill(int player_x, int player_y, int plane, int radius,
                       std::vector<std::uint8_t>& out);

void RegionHeightsFill(int player_x, int player_y, int plane, int radius,
                       std::vector<std::int16_t>& out);

std::int16_t TileHeight(int wx, int wy, int plane);

void TileCornerHeights(int wx, int wy, int plane, std::int16_t out[4]);

int TileEffPlane(int wx, int wy, int plane);
std::int16_t TileHeightAtPlane(int wx, int wy, int eff_plane);

void RegionCornerHeightsFill(int player_x, int player_y, int plane, int radius,
                             std::vector<std::int16_t>& out);

}  // namespace rtx::cache
