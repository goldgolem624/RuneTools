#pragma once

#include <cstdint>
#include <functional>
#include <array>
#include <string>
#include <utility>
#include <vector>


namespace rtx::reader {

struct SkillLevel {
    int real    = 0;    // base level
    int boosted = 0;    // current level incl. buffs/drains
    int xp      = -1;   // experience points; -1 when not available (Necromancy)
};

struct GeSlot {
    int           slot     = 0;            // 0..7
    int           status   = 0;            // 0=empty, 2=active, 5=complete
    int           type     = 0;            // 0=BUY, 1=SELL (only meaningful when status != 0)
    int           item_id  = 0;
    long long     price    = 0;            // per item, gp (i64)
    int           quantity = 0;
    int           filled   = 0;            // completed_quantity
    long long     filled_value = 0;        // completed_value, gp
};

struct Snapshot {
    std::uint32_t pid           = 0;
    std::string   client_version;          // VS_VERSIONINFO ProductVersion

    bool          in_world      = false;   // world > 0
    int           world         = 0;
    int           status        = -1;
    std::string   status_label;             // "" when raw byte is unverified
    std::string   display_name;             // JX_DISPLAY_NAME from target PEB
    std::string   gfx_mode;                 // OpenGL | Vulkan | DirectX; empty when undetermined

    std::uint64_t tick_count    = 0;
    double        last_tick_ms  = 0.0;     // wall-clock ms between the last two ticks (~1 ms resolution)

    long long     working_set_mb = 0;      // process RSS in MiB
    long long     priv_bytes_mb  = 0;      // commit / private bytes in MiB
    double        cpu_pct        = 0.0;    // % of total host CPU since last sample

    std::vector<GeSlot> ge_slots;

    std::vector<SkillLevel> skills;

    bool          bank_open      = false;  // container 95 currently present
    int           bank_count     = 0;      // filled slots (live when open)
    long long     bank_cached_at = 0;      // unix seconds of the disk snapshot
    bool          metalbank_open      = false;
    int           metalbank_count     = 0;
    long long     metalbank_cached_at = 0;
    bool          materials_open      = false;
    int           materials_count     = 0;
    long long     materials_cached_at = 0;
    bool          groupbank_open      = false;
    int           groupbank_count     = 0;
    long long     groupbank_cached_at = 0;
    bool          baitbox_open      = false;
    int           baitbox_count     = 0;
    long long     baitbox_cached_at = 0;
    bool          workbench_open      = false;
    int           workbench_count     = 0;
    long long     workbench_cached_at = 0;
};

struct HostInfo {
    std::string   cpu_name;
    int           cpu_logical_cores = 0;
    std::string   gpu_name;                 // primary adapter
    long long     ram_total_mb     = 0;
    long long     ram_used_mb      = 0;     // live, refreshed each call
};

std::vector<Snapshot> SampleAll();

// What the background sampler (every 200 ms) last saw of each client, without sampling again: for callers
// that only need who is where and their skill XP.
struct ClientPresence {
    std::uint32_t pid = 0;
    int           status = -1;
    bool          in_world = false;
    std::string   display_name;
    bool          have_xp = false;
    int           xp[29] = {};        // -1 where unavailable
};
std::vector<ClientPresence> LastPresence();
HostInfo              ReadHost();

std::string SamplesJson();
// The same for the page's own refresh, whose pace the sampler follows.
std::string SamplesForPage();
std::string HostJson();

// The update check for one live client, as JSON (see HealthRun.h). `runtimePinsJson`: the ids the
// panels declare at run time ({"Feature":{"varbit":[..]}}), checked for existence when the
// manifest has no record of them. `trigger` says why the run started (manual, cli, new exe, cache
// update) and is recorded with it. Each run is also kept in the run history.
std::string ReaderHealthJson(std::uint32_t pid, const std::string& runtimePinsJson = "", const std::string& trigger = "");
// The command line: rows that need the launcher's own channels are reported as not checked.
void SetHealthHeadless(bool headless);

std::string AccountKey(std::uint32_t pid);

// The value last built for `key`, kept fresh on the reader's own threads while someone keeps asking.
// When none is held yet: with `pending` given, the build is handed to a reader thread, *pending is set
// and the result is empty (ask again shortly); without it the build runs on the calling thread.
std::string ReadAsync(const std::string& key, std::function<std::string()> build, bool* pending = nullptr);

std::string SceneJson(std::uint32_t pid, int obj_range = 20);

// Live terrain (the game's own height grids, fine units). Snapshot once per overlay build for the
// 3x3 regions around a tile, then look corners up from the snapshot. INT32_MIN = unknown.
bool LiveTerrainSnapshot(std::uint32_t pid, int cx, int cy, int plane);
std::int32_t LiveCornerHeight(std::uint32_t pid, int wx, int wy, int plane);
std::int32_t LiveTileLift(std::uint32_t pid, int wx, int wy, int plane);   // per-tile standing offset the game adds for actors (usually 0)
int LiveTileEffPlane(std::uint32_t pid, int wx, int wy, int plane);        // plane + 1 on bridge tiles, as the game samples them
int LiveTileVoid(std::uint32_t pid, int wx, int wy, int plane);            // map tile settings bit 0 (void/blocked) on the effective plane; -1 unknown
bool LiveCornerHeights(std::uint32_t pid, int wx, int wy, int plane, std::int32_t out[4]);   // tile corners as stood on: effective plane + offset

// Combat log: hitsplat events on every actor in the scene. Poll at 5 Hz from one thread; read
// events with seq > since (max_events capped at 2000). JSON: {seq, gap, events:[...]}.
void CombatLogPoll(std::uint32_t pid);
std::string CombatLogJson(std::uint32_t pid, std::uint64_t since, int max_events);

// Combat recorder reads: one pass over every actor in the scene, one block read per actor object,
// plus the overhead header, the hitsplat ring and (when asked) the head bars. Watched vars are read
// through their map nodes in coalesced windows. Hit records carry the EXPIRY cycle the game stores;
// creation = expiry - dur. All cycles are CLIENTCLOCK (MainData+0x528, 50/s, 30 per server tick).
struct CombatHitRec { int hitmark = -1, value = -1, expiry = 0, hm2 = -1, value2 = -1, dur = 0; };
struct CombatActorSample {
    int  type = 0;                 // 1 NPC, 2 player
    bool self = false;             // the local player
    int  uid = -1, id = -1;        // actor uid; NPC current type id (-1 for players)
    std::string name;              // live name (NPCs: the cache name when the live one is empty)
    int  tx = 0, ty = 0, plane = 0;
    int  anim = -1;                // sec+0xAA0
    bool haveAnimStart = false; int animCount = 0, animCycle = 0;   // NPCs: sec+0xB0C moves on every animation start, +0xB10 its cycle
    int  targetUid = -1;           // sec+0x1C4 (players)
    int  targetKind = -1;          // sec+0x238: what +0x1C4 indexes, 1 NPC, 2 player, 0x7F none (players and NPCs)
    int  npcTarget = -1;           // sec+0x1374 (NPCs)
    int  combat = -1;              // players
    bool haveStats = false; int stats[7] = {}, base[7] = {}; int vis = -1;   // NPCs
    int  lp = -1, lpMax = -1;      // NPC stats[3] / base[3]
    std::uint64_t addr = 0;        // the actor object this was read from (diagnostics)
    bool haveRing = false; CombatHitRec ring[6];
    int  nbars = 0; int barStamp[4] = {}, barFill[4] = {};   // head bar slots (cycle stamp, fill 0..255)
};
struct CombatTrackerCell { int group = 0, row = 0, col = 0, value = 0; };
struct CombatSample {
    bool ok = false;               // the client was attached and its scene readable
    long long wallMs = 0;          // system time of the clock read, ms since the epoch
    std::uint32_t clock = 0;       // CLIENTCLOCK
    int localUid = -1;
    bool haveMapBase = false; int mapBaseX = 0, mapBaseY = 0;   // the loaded map's base tile (zone packets are relative to it)
    bool haveItems = false;        // inventory (container 93) and equipment (94) were read this pass
    std::vector<std::pair<int, int>> inv, equip;   // per slot (item id, count); item -1 = empty
    std::vector<std::array<int, 8>> equipPerks;      // per equipment slot: perk id, rank x 4 (gizmo 1, gizmo 2); zeros = none
    // per inventory / equipment slot: -2 no Essence of Finality there, -3 its vars could not be read, else the
    // special attack it stores (item var 3, an index into enum 15970; 0 = none)
    std::vector<int> invEof, equipEof;
    std::vector<CombatActorSample> actors;
    std::vector<std::pair<int, int>> varps, varcs;   // watched vars whose node exists: (id, value)
    int reads = 0, fails = 0;
};
// The vars every CombatSample of this client reads. Call once per client (again to change the set).
void CombatWatch(std::uint32_t pid, const std::vector<int>& varps, const std::vector<int>& varcs);
bool CombatRead(std::uint32_t pid, bool bars, CombatSample& out);
// Every actor's entity vars (the per-entity var map at +0x148 the sync packets fill: id, int value, type), as JSON
// rows {type, uid, id, name, self, target, kind, vars: [[id, value, type], ...]}. Read only; diagnostics.
std::string EntityVarsJson(std::uint32_t pid);
// --path-peek: the bytes at the end of each path from the client root, as --getter-paths writes them
// ("ROOT +0x19890 +0x78 +0x0 :96": every step but the last is a pointer followed; :n is how many bytes).
// Read only; diagnostics.
std::string PathPeekText(std::uint32_t pid, const std::vector<std::string>& specs);
// Three reads for the local player between passes: the clock, its animation and its target uid.
bool CombatReadLocal(std::uint32_t pid, std::uint32_t& clock, int& anim, int& targetUid);
// The game's own tracker grid (groups 1..3: skills, combat, loot) as (group, row, column, value) cells.
bool CombatTrackers(std::uint32_t pid, std::vector<CombatTrackerCell>& out);
void CombatForget(std::uint32_t pid);

std::string GroundItemsJson(std::uint32_t pid);

// Every scene entity's class pointer and the entry its class holds for the height the game
// anchors overhead drawing at, so that slot can be read back in the binary rather than assumed.
std::string OverheadClassJson(std::uint32_t pid);
std::string LiveLocsJson(std::uint32_t pid);
std::string OverheadBarsJson(std::uint32_t pid);

struct OverlayPoint {
    float       wx = 0, wy = 0, wz = 0;   // world FINE coords (tile * 512), z = height
    int         kind = 0;
    std::string label;
    bool        has_box = false;
    bool        outline_only = false;      // the box's marked edges alone: no fill over the ground
    bool        no_height = false;         // neither the game nor the cache has the ground height here: not drawn
    float       box[12] = {0};             // 4 * (x,y,z)
    float       box_h = 0;                 // prism height in world-fine units (0 = flat)
    bool        has_box3d = false;
    bool        label_only = false;        // anchor a label on this shape and draw no geometry for it
    float       bmin[3] = {0}, bmax[3] = {0};
    int         tile_x = 0, tile_y = 0;
    float       head_z = 0;
    bool        is_self = false;  // local player (nameplates skip it)
    int         uid = 0;                  // entity uid (sec+0x88)
    int         rgb = 0;                  // guide marks only: 0 = default marker colour, else 0xRRGGBB
    int         rgb2 = 0;                 // guide marks only: optional second tone (two-tone flat tile)
    int         edge_mask = 15;           // flat guide tiles only: outline edges to draw (bit 0 south, 1 east, 2 north, 3 west)
    bool        has_true = false;         // players/NPCs: true_x/y came from a live movement route (actor is moving)
    int         true_x = 0, true_y = 0;   // players/NPCs: server tile (visible tile when has_true is false)
    int         src = 0;                  // kind 5 (true-tile outline) only: 1 = NPC, 2 = player
};

// decor: drawn like any other site but never a destination (no arrow, and highlighted NPCs ignore it).
struct GuideSite { int gx = 0, gy = 0; std::string label; bool snap_obj = false; int rgb = 0; int gx2 = 0, gy2 = 0; int region = 0; int plane = 0; int rgb2 = 0; int snap_id = 0; bool decor = false; };

// matrix: live view-projection, 16 floats at worldView + 0x13070; perspective-divide to project.
struct OverlayFrame {
    bool        ok = false;
    float       matrix[16] = {0};
    std::uint64_t matrix_addr = 0;        // where in the game that matrix was read from
    int         player_tx = 0, player_ty = 0, plane = 0;
    float       player_z  = 0;            // fine z used as the grid plane height
    float       player_fx = 0, player_fy = 0;   // player FINE world position (smooth, sub-tile)
    int         player_ttx = 0, player_tty = 0; // player server tile from the movement route (visible tile when stationary)
    bool        player_route = false;           // the route was non-empty (player is moving)
    std::int16_t anchor_h = -32768;       // player tile cache surface height (informational; heights are absolute: fine-z = 32 * h); -32768 = none
    std::vector<OverlayPoint> points;     // players/NPCs/objects (per the want* flags)
    int         grid_r = 0;               // grid radius; blocked grid is (2r+1)^2
    std::vector<std::uint8_t> blocked;    // 1 = unwalkable; idx gx*(2r+1)+gy, tile (player-r+g)
    std::vector<std::int16_t> heights;    // cache tile-height per grid corner ((2r+2)^2); -32768 = unknown
    std::vector<std::int32_t> heights_fine; // live terrain per grid corner, fine units, same indexing; INT32_MIN = unknown (empty when the live grid was unreadable)
    std::uint32_t pid = 0;                // client the frame was built from (live terrain lookups)
    std::vector<OverlayPoint> highlights; // NPCs to highlight (e.g. random events), drawn prominently
    std::vector<OverlayPoint> guides;     // resolved guide sites (footprint prism or flat tile + label)
    std::vector<int> guide_path;          // BFS walkable path player -> first guide site, tile (x,y) pairs
    bool        has_arrow = false;
    int         arrow_tx = 0, arrow_ty = 0;
    // Gameview rect in interface space: varcs (view 1000) x 3005, y 3006, w 3001, h 3002; fallback widget 1477:27->28.
    int gv_x = 0, gv_y = 0, gv_w = 0, gv_h = 0;
    int lc_w = 0, lc_h = 0;
    float ui_scale = 0.0f;
};

struct OutlineLocReq { int id = 0, x = 0, y = 0, plane = 0; int rgb = 0; };   // rgb 0 = the default box colour
struct OutlineNpcReq { int uid = 0; int rgb = 0; };

bool BuildOverlayFrame(std::uint32_t pid, bool want_players, bool want_npcs,
                       bool want_objects, bool want_specials, int grid_radius, bool interactable,
                       bool want_true_tile,
                       const std::vector<std::string>& highlight_names,
                       const std::vector<OutlineNpcReq>& outline_uids,
                       const std::vector<OutlineLocReq>& outline_locs,
                       const std::vector<GuideSite>& guide_sites,
                       OverlayFrame& out);

bool ReadViewMetrics(std::uint32_t pid, OverlayFrame& out);

std::string PlayerInfoJson(std::uint32_t pid);
std::string SocialJson(std::uint32_t pid);   // world id + friends list with worlds
std::string WorldsJson(std::uint32_t pid);   // the world list in the game's order: number, flags, activity, location, players, ping

bool PlayerTile(std::uint32_t pid, int& tx, int& ty, int& plane);


std::string BankJson(std::uint32_t pid);

std::string MetalBankJson(std::uint32_t pid);

std::string MaterialsJson(std::uint32_t pid);

std::string GroupBankJson(std::uint32_t pid);

std::string BaitBoxJson(std::uint32_t pid);
std::string NexusJson(std::uint32_t pid);      // Necromancy nexus (container 953), disk-cached

std::string WorkbenchJson(std::uint32_t pid);

std::string InventoryJson(std::uint32_t pid);
std::string EquipmentJson(std::uint32_t pid);
std::string ContainerItemsJson(std::uint32_t pid, int container_id);
std::string OpenContainersJson(std::uint32_t pid);
std::string PofJson(std::uint32_t pid);
std::string ItemExtraIntsJson(std::uint32_t pid, int container_id, int item_id, int slot = -1);

std::string LocMorphsJson(std::uint32_t pid, const std::string& ids_csv);
std::string VarpsJson(std::uint32_t pid, const std::string& ids_csv);
// The same read without JSON: out[i] = value of ids[i]. False when the client is not readable.
bool Varps(std::uint32_t pid, const std::vector<int>& ids, std::vector<int>& out);
std::string VarbitsJson(std::uint32_t pid, const std::string& ids_csv);

std::string MembershipJson(std::uint32_t pid);
std::string ClientStateJson(std::uint32_t pid);   // typing focus, cutscene id, client option values

std::string VarpsDumpAllJson(std::uint32_t pid);
std::string ServerOpsJson();
// Every server packet the reader has no decoder of its own for: kind, reference opcode, wire length,
// whether its effect is read and named, and the names of the values a fixed-length one carries.
std::string PacketKindsJson();
// The packets read by where their values go, in one exe: a line each (a check of PacketShapes.h).
std::string PacketShapesText(const std::wstring& exe);
// A recorded session's server packets through the decoders (a check of the event feed), per kind.
// `every`: a kind whose packets are all listed after the summary, each with its time in the recording (seconds).
std::string PacketReplayText(const std::wstring& exe, const std::wstring& recording, const std::string& every = {});
std::string VarcsDumpAllJson(std::uint32_t pid);
std::string VarDomainStoresJson(std::uint32_t pid);
std::string VarcLongsJson(std::uint32_t pid, const std::string& ids_csv);
std::string VarcIntsJson(std::uint32_t pid, const std::string& ids_csv);
std::string VarpsLongJson(std::uint32_t pid, const std::string& ids_csv);
std::string VarcStringsJson(std::uint32_t pid, const std::string& ids_csv);
std::string VarcStringsDumpAllJson(std::uint32_t pid);

std::string VarsDumpJson(std::uint32_t pid);

bool VarsWatch(std::uint32_t pid, bool on);

std::string ServerPacketsJson(std::uint32_t pid);
std::string ServerPacketFeedJson(std::uint32_t pid, std::uint64_t since);
bool ServerPacketFeedEnable(std::uint32_t pid, bool on);
std::string OutboundPacketFeedJson(std::uint32_t pid, std::uint64_t since);
bool OutboundPacketFeedEnable(std::uint32_t pid, bool on);
std::string EventsJson(std::uint32_t pid, std::uint64_t since);
bool EventsMaskSet(std::uint32_t pid, const std::uint32_t mask[8]);

bool RenderToggle(std::uint32_t pid, int which, bool on);
// Which NPCs and players the game draws. An actor is hidden when it is on its hide list, or when its
// whole class is hidden and it is not on the keep list. Players are also hidden past a distance from
// the local player, and all of them while more than a number stand within a range of it; the keep
// list wins over both. Names are matched without case; an NPC entry made of digits is an NPC id. The
// rules are applied to the actors in the scene a few times a second for as long as any of them needs
// the scene. Empty rules put everything back.
struct RenderRules {
    bool npcAll = false, playerAll = false;
    std::vector<std::string> npcHide, npcKeep, playerHide, playerKeep;
    int playerMaxDist = 0;                       // tiles; 0 = no limit
    int crowdCount = 0, crowdRange = 0;          // more than crowdCount other players within crowdRange tiles; 0 = off
};
void RenderRulesSet(std::uint32_t pid, const RenderRules& rules);
// The name of an actor that is in the scene right now, as the lists take it. kind 1 NPC, 2 player;
// false when no actor in the scene sits at that address any more.
bool RenderActorName(std::uint32_t pid, std::uint64_t actor, int& kind, std::string& name);

// Instances. The game builds an instance out of 8x8 tile zones copied from the real map, and puts it
// at a different place each visit, so a tile inside one is only the same tile next time by the place
// it was copied from. These translate between the two.
// InstanceSource: 0 = not in an instance (the tile is itself, outputs untouched), 1 = the tile's
// source in sx/sy/splane, -1 = in an instance but this tile was copied from nowhere.
int InstanceSource(std::uint32_t pid, int x, int y, int plane, int& sx, int& sy, int& splane);
// Every tile of the instance the player is in that shows source tile (sx, sy, splane), as
// {x, y, plane}; a zone copied more than once gives more than one. Empty outside an instance.
struct InstanceTile { int x, y, plane; };
std::vector<InstanceTile> InstanceTargets(std::uint32_t pid, int sx, int sy, int splane);
bool InInstance(std::uint32_t pid);
std::string GpuTimingJson(std::uint32_t pid);   // companion per-pass GPU timing (Vulkan)
std::uint64_t RenderInputWindow(std::uint32_t pid);

bool TickState(std::uint32_t pid, std::uint32_t& count, double& age_ms);

bool SkillsXp(std::uint32_t pid, int out[29]);

std::string PerksJson(std::uint32_t pid);

std::string InterfaceGroupsJson(std::uint32_t pid);
std::string InterfaceGroupIdsJson(std::uint32_t pid);   // "[ids]" of the open groups only
std::string InterfaceGroupJson(std::uint32_t pid, int groupId);
std::string IfaceCompRectsJson(std::uint32_t pid, int group, const std::string& compsCsv, int mountComp);
std::string IfaceSpriteParentRectJson(std::uint32_t pid, int group, int sprite);
int CompassHeadingValue(std::uint32_t pid);
std::string CompassTargetJson(std::uint32_t pid);

std::string ScanSolutionJson(std::uint32_t pid);
// Hover target from the engine slot *(input_proc+0x13F8).
std::string HoverEntityJson(std::uint32_t pid);
// The scenery under the cursor, from the same slot, and the entry the scene walk has for it:
// the tile and definition id the scene share lists the object under. in_scene is false when
// the walk has no such object.
struct HoverLocInfo {
    int         id = 0, x = 0, y = 0;   // what the game reports: definition and hovered tile
    std::string verb;                   // the default action the game shows for it
    // an item in an interface slot instead of scenery: HoverLoc returns false and fills these
    int         item_id = -1, item_slot = -1, item_iface = 0, item_comp = 0;
    // an NPC instead: HoverLoc returns false and fills its definition and its index in the scene,
    // which is what the hover object keeps to say which NPC it is
    int         npc_id = -1, npc_uid = -1;
    bool        in_scene = false;
    int         scene_x = 0, scene_y = 0, scene_id = 0;
};
bool HoverLoc(std::uint32_t pid, HoverLocInfo& out);
std::string PuzzleStateJson(std::uint32_t pid);
std::string PuzzleCellRectsJson(std::uint32_t pid);
std::string InterfaceSizeSearchJson(std::uint32_t pid, int w, int h, int tol);
// The interface component a rectangle (interface coordinates) lies in: the smallest visible one
// that contains it. `parent` = group << 16 | the layer to put a child under (the component's own
// container when it is a dynamic child, else its parent), `px`,`py` = that layer's position.
struct IfaceHit { bool ok = false; int parent = 0, px = 0, py = 0; };
IfaceHit InterfaceLocate(std::uint32_t pid, int x, int y, int w, int h);

void SetIfaceOffset(int group, int dx, int dy);

std::string DialogJson(std::uint32_t pid);

std::string InterfaceCompsJson(std::uint32_t pid, int group, const std::string& compsCsv);

std::string PanelRectsJson(std::uint32_t pid);

std::string InvSlotRectJson(std::uint32_t pid, int slotIndex);

std::string ChatJson(std::uint32_t pid);

// Buff slot: slotArr=*(slot+0x1c8); icon *(slotArr+0x8) (sprite u16 @+0x188, item i32 @+0x1a0); timer *(slotArr+0x20), inline @+0x180.
std::string BuffsJson(std::uint32_t pid);

std::string AbilityCooldownsJson(std::uint32_t pid);

std::string ActionBarJson(std::uint32_t pid);

}  // namespace rtx::reader
