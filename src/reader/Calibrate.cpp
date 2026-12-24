#include "Calibrate.h"
#include "../../companion/MainDataOffsets.h"
#include "../../companion/SceneOffsets.h"
#include "../../companion/Signatures.h"
#include "../../companion/OpPrintsTable.h"
#include "Paths.h"
#include "Bindings.h"
#include "Configs.h"
#include "OfficialEnums.h"
#include "../cache/GameFormat.h"

#include <windows.h>
#include <algorithm>
#include <deque>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <fstream>
#include <sstream>

#pragma comment(lib, "version.lib")

namespace rtx::calib {
namespace {

// A rule: in the handler of `op`, the first instruction of the given shape whose displacement is
// in [lo, hi) is the offset, as long as no later one reads a different displacement. `head` is the
// instruction's bytes up to the displacement (opcode and ModRM with the root register as base and a
// 32-bit displacement); `nth` picks a later match when the first is a different field. `compiled`
// is set for a reference rule: an offset a compiled table carries, reported against that value and
// never applied (the reader's own offsets take theirs through Use()).
// `wrap`: the handler is a component setter wrapper and the shape sits in the callback it hands on.
// `span`: how far into the handler the instruction is looked for, for a handler that reads its field late.
// `call`: the shape sits in the routine the handler's n-th direct call names (0-based, in address
// order; only calls to a function the exe's unwind data knows count), for a field the handler reads
// through a helper. -1 reads the handler itself. kTail: the routine the handler ends in with a jump.
// A name may appear more than once: other operations that read the same field. The first rule that
// finds a value stands, so a build where one handler changed still calibrates; two rules that find
// different values cancel each other, since one of them reads some other field.
// `d8`: the displacement is one byte (a field below +0x80, which the compiler never encodes in four;
// also an immediate such as a stride). The range and the ambiguity rule apply as for four bytes.
// rel: lo and hi are offsets from the value the rule of that name found (a name earlier in the
// table); a rule whose anchor found nothing finds nothing.
struct Rule { const char* name; const char* op; const char* head; std::uint32_t lo, hi; int nth; std::uint32_t compiled = 0; bool wrap = false; const char* what = nullptr; std::uint32_t span = 0x140; int call = -1; bool d8 = false; const char* rel = nullptr; };
constexpr int kTail = -2;
constexpr std::uint32_t kMdLo = 0x18000, kMdHi = 0x60000, kInLo = 0x1000, kInHi = 0x10000;
// The varp hash map sits inside the player var store: derived from md::kVarpMgr, never pinned alone.
constexpr std::uint32_t kVarpHashFromMgr = rtx::md::kVarpHashFromMgr;

// Root register rcx is the first argument of every handler; rax after `mov rax,[rcx+disp]` holds
// the object the offset points at, which the inner rules read through.
const Rule kRules[] = {
    // MainData fields
    { "kOffClientClock",   "CLIENTCLOCK",             "8B 91",    0x100,   0x2000,  0 },   // mov edx,[rcx+disp]
    { "kOffWorld",         "MAP_WORLD",               "48 8B 81", 0x18000, 0x60000, 0 },   // mov rax,[rcx+disp]
    { "kOffStatus",        "WORLDLIST_FETCH",         "8B 81",    0x18000, 0x60000, 0 },   // mov eax,[rcx+disp]
    // the world list: the manager's records in list order, and a record's fields as the routine
    // both list operations end in pushes them (number, flags, activity, country, location, players, ping)
    { "wl.sorted",         "WORLDLIST_NEXT",          "49 2B 88", 0x40, 0x800, 0, 0, false, "world manager: vector of world record pointers in list order" },   // sub rcx,[r8+disp]
    { "wl.number",         "WORLDLIST_NEXT",          "44 8B 49", 0x08, 0x80,  0, 0, false, "world record: world number", 0x50, kTail, true },                  // mov r9d,[rcx+d8]
    { "wl.flags",          "WORLDLIST_NEXT",          "8B 51",    0x08, 0x80,  0, 0, false, "world record: flags", 0x70, kTail, true },                          // mov edx,[rcx+d8]
    { "wl.activity",       "WORLDLIST_NEXT",          "48 8D 53", 0x08, 0x80,  0, 0, false, "world record: activity text", 0x80, kTail, true },                  // lea rdx,[rbx+d8]
    { "wl.country",        "WORLDLIST_NEXT",          "8B 53",    0x04, 0x80,  1, 0, false, "world record: country id", 0x100, kTail, true },                     // mov edx,[rbx+d8], after the override's
    { "wl.location",       "WORLDLIST_NEXT",          "48 8D 53", 0x08, 0x80,  2, 0, false, "world record: location text", 0x140, kTail, true },
    { "wl.ping",           "WORLDLIST_NEXT",          "8B 93",    0x40, 0x400, 1, 0, false, "world record: last ping in ms", 0x170, kTail },                     // mov edx,[rbx+disp], the second
    { "wl.players",        "WORLDLIST_NEXT",          "8B 93",    (std::uint32_t)-8, 0, 0, 0, false, "world record: players online", 0x170, kTail, false, "wl.ping" },   // the read just below the ping
    { "kOffStats",         "STAT_BASE",               "48 8B 81", 0x18000, 0x60000, 0 },
    { "kStatsInner",       "STAT_BASE",               "48 8B 90", 0x1000,  0x10000, 0 },   // mov rdx,[rax+disp]
    { "kOffGE",            "STOCKMARKET_GETOFFERITEM","49 8B 82", 0x18000, 0x60000, 0 },   // mov rax,[r10+disp]
    { "kOffAccount",       "PLAYERMEMBER",            "48 8B 81", 0x18000, 0x60000, 0 },
    { "kOffVarcStore",     "GET_MOUSEX",              "48 8B 81", 0x18000, 0x60000, 0 },   // the store the varcs and the mouse share
    // references: MainDataOffsets.h
    { "md::kTracker",      "TELEMETRY_GET_GRID_VALUE",         "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kTracker },
    { "md::kChatStore",    "CHAT_LASTUID",                     "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kChatStore },
    { "md::kClanSettings", "ACTIVECLANSETTINGS_FIND_LISTENED", "48 8B 91", kMdLo, kMdHi, 0, rtx::md::kClanSettings },
    { "md::kMapMgr",       "MAP_LOADEDPERCENT",                "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kMapMgr },
    { "md::kMapMgr",       "MAP_PRELOAD",                      "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kMapMgr },        // mov rcx,[rcx+disp]; the loaded-percent handler changed on the plugin client
    { "md::kInputReport",  "AUTOSETUP_SETCUSTOM",              "48 8B 83", kMdLo, kMdHi, 0, rtx::md::kInputReport },   // mov rax,[rbx+disp]
    { "md::kIfaceOwner",   "IF_CLOSE",                         "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kIfaceOwner },
    { "md::kInputProc",    "MINIMENUOPEN",                     "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kInputProc },
    { "md::kPlayerGroup",  "PLAYER_GROUP_MEMBER_COUNT",        "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kPlayerGroup },
    { "md::kPlayers",      "COORD",                            "48 8B 88", kMdLo, kMdHi, 0, rtx::md::kPlayers },        // mov rcx,[rax+disp]
    { "md::kFriends",      "FRIEND_COUNT",                     "4C 8B 89", kMdLo, kMdHi, 0, rtx::md::kFriends },
    { "md::kContainers",   "INV_TOTALCAT",                     "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kContainers },
    { "md::kContainers",   "INV_FREESPACE",                    "48 8B 8D", kMdLo, kMdHi, 0, rtx::md::kContainers },    // mov rcx,[rbp+disp]; INV_TOTALCAT is not named by its code on the plugin client
    { "md::kSceneViews",   "HIGHLIGHT_GET_ENABLED",              "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kSceneViews },
    { "md::kCutscene",     "CUTSCENE2D_STOP",                  "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kCutscene },
    { "md::kSoundCtx",     "SOUND_SYNTH",                      "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kSoundCtx },
    { "md::kLanguage",     "MAP_LANG",                         "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kLanguage },
    { "md::kVarpMgr",      "QUEST_FINISHED",                   "48 8D 97", kMdLo, kMdHi, 0, rtx::md::kVarpMgr },        // lea rdx,[rdi+disp]
    { "md::kOptions",      "CLIENTOPTION_GET",                 "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kOptions },
    { "md::kConfigs",      "QUEST_GETDIFFICULTY",              "4C 8B 81", kMdLo, kMdHi, 0, rtx::md::kConfigs },        // mov r8,[rcx+disp]
    { "md::kDisplay",      "WINDOW_GETINSETS",                 "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kDisplay },
    { "md::kConnection",   "ABORT_DIALOG",                     "48 8B 91", kMdLo, kMdHi, 0, rtx::md::kConnection },
    { "md::kFriendsChat",  "CLAN_GETCHATCOUNT",                "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kFriendsChat },
    { "md::kLoginMgr",     "LOGIN_REPLY",                      "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kLoginMgr },
    { "md::kWorldMapMgr",  "WORLDMAP_GETCURRENTMAP",           "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kWorldMapMgr },
    { "md::kServerTimeOffset", "DATE_RUNEDAY",                 "48 F7 A9", kMdLo, kMdHi, 0, rtx::md::kServerTimeOffset },   // imul [rcx+disp]
    { "md::kCountry",      "PLAYERCOUNTRY",                    "8B 91",    kMdLo, kMdHi, 0, rtx::md::kCountry },        // mov edx,[rcx+disp]
    { "md::kWorldInfo",    "REBOOTTIMER",                      "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kWorldInfo },
    { "md::kFps",          "FPS_STATS",                        "F3 44 0F 2C 89", 0x100, 0x2000, 0, rtx::md::kFps },   // cvttss2si r9d,[rcx+disp]
    { "md::kVarWatch",     "popvar",                           "49 8B 9E", kMdLo, kMdHi, 0, rtx::md::kVarWatch, false, nullptr, 0x280 },   // mov rbx,[r14+disp], after the var is looked up
    // references: offsets written out in the reader and the companion
    { "dbMgr",             "DB_FIND_GET",                      "48 8B B1", kMdLo, kMdHi, 0, 0x19998, false, "ScriptRunner" },
    { "dbOther",           "DB_LISTALL",                       "48 8B 89", kMdLo, kMdHi, 0, 0x198C8, false, "DbDatabase" },
    // the script string stack: cc_settext's callback adds the stack base to the state and counts the pointer down
    { "stringStack",       "CC_SETTEXT",                       "49 81 C1", kInLo, kInHi, 0, 0x10A8, true, "string stack base in the script state" },
    { "stringSp",          "CC_SETTEXT",                       "41 FF 89", kInLo, kInHi, 0, 0x8DA8, true, "string stack pointer in the script state" },
    { "varcMouseX",        "GET_MOUSEX",                       "44 0F 2C 80", kInLo, kInHi, 0, 0x43A8 },   // cvttss2si r8d,[rax+disp], in the store
    { "varcMouseY",        "GET_MOUSEY",                       "44 0F 2C 80", kInLo, kInHi, 0, 0x43AC },
    { "varcButtons",       "GET_MOUSEBUTTONS",                 "44 38 80", kInLo, kInHi, 0, 0x43B8 },
    { "varcKeys",          "KEYHELD_CTRL",                     "8B 90", 0x100, 0x1000, 0, 0x188 },          // mov edx,[rax+disp]: the held modifier keys
    { "varcClan",          "CLANPROFILE_FIND",                 "48 39 90", kInLo, kInHi, 0, 0x7480 },
    { "stateEntityRef",    "GET_ENTITY_BOUNDING_BOX",          "48 8B 9A", kInLo, kInHi, 0, 0xC3B8 },      // the script state (rdx)
    { "stateEntityObj",    "GET_ENTITY_OVERLAY_HEIGHT",        "48 8B 8A", kInLo, kInHi, 0, 0xC3C0 },
    { "scn::kCombat",      "COMLEVEL_ACTIVE",                  "8B 91",    kInLo, kInHi, 0, (std::uint32_t)rtx::scn::kCombat },   // in the player's actor
    // references: MainData fields the reader and the companion read with no rule until now. Every
    // operation below is named by its handler's own code on the builds checked (unk<id> is the
    // export's name for an operation the official list leaves unnamed; the id is the cache's own
    // and does not change between builds).
    { "md::kMiniMap",      "unk11190",                         "48 8B 81", kMdLo, kMdHi, 0, rtx::md::kMiniMap, false, "minimap: mask shape +0x38, walk destination +0x14/+0x18/+0x1C" },
    { "md::kWalkMgr",      "unk11014",                         "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kWalkMgr, false, "walk marker appearance: ids +0x68/+0x6C, sprite +0x70, model +0x80" },
    { "md::kEntityLookup", "unk11164",                         "48 8B 89", kMdLo, kMdHi, 0, rtx::md::kEntityLookup, false, "entity lookup by uid (the zone event registry)" },   // the handler's one mov rcx,[rcx+disp]: the lookup
    { "md::kOptionsArray", "CLIENTOPTION_GET",                 "48 8B 8C F8", kInLo, kInHi, 0, 0x2DA8, false, "client option objects in the options object, 8 bytes per id" },
    { "md::kOptionsArray", "CLIENTOPTION_CANSET",                         "48 8B 8C C8", kInLo, kInHi, 0, 0x2DA8 },
    { "map.loadA",         "MAP_LOADEDPERCENT",                "44 8B 80", 0x700, 0x800, 0, 0x740, false, "map manager loading counter (reader data.input2)" },
    { "map.loadB",         "MAP_LOADEDPERCENT",                "8B 90",    0x700, 0x800, 0, 0x744, false, "map manager loading counter (reader data.input2)" },
    { "map.loadScreen",    "MAP_LOADINGSCREEN_ISOPEN",         "0F B6 90", 0x700, 0x800, 0, 0x74C, false, "map manager loading screen flag (reader data.input2)" },
    // the actor (scene entity object): what the NPC ops read through the state's entity slot
    { "scn::kConfig",      "NPC_TYPE",                         "8B 90",    kInLo, kInHi, 0, (std::uint32_t)rtx::scn::kConfig, false, "NPC base type id in the actor" },
    { "npc.visLevel",      "GET_NPC_VISLEVEL",                 "8B 90",    kInLo, kInHi, 0, 0x1188, false, "NPC visible combat level in the actor (the reader's kNpcVisLevel)" },
    { "npc.statCur",       "GET_NPC_STAT",                     "8B 8C 81", kInLo, kInHi, 0, 0x1150, false, "NPC current stats in the actor, 4 bytes per stat; life points at +0xC (scn::kLpCur)" },
    { "npc.statBase",      "GET_NPC_STAT",                     "44 8B 84 81", kInLo, kInHi, 0, 0x116C, false, "NPC base stats in the actor; life points at +0xC (scn::kLpMax)" },
    { "actor.npcType",     "IS_NPC_ACTIVE",                    "48 8B 88", kInLo, kInHi, 0, 0x10B8, false, "NPC type object in the actor (the reader's overhead height chain)" },   // 0x10A8 on 950-1; between scn::kNpcCur and scn::kCombat, both moved +0x10
    { "actor.nameString",  "CHAT_PLAYERNAME",                  "48 8D 91", 0x80, 0x100, 0, 0x90, false, "the actor's name string object; the reader's kName 0xB8 is its inline buffer", 0x140, 0 },
    // the game world (worldView): the screen-position helper's matrix reads and the area box
    { "wv.projDepth",      "GET_OBJ_SCREEN_POSITION",          "F3 41 0F 59 A8", 0x13000, 0x14000, 0, 0x13808, false, "view-projection depth column in the worldView (kMatrixOffDefault + 0x98)", 0x140, 1 },
    { "wv.areaEntries",    "unk10994",                         "4C 2B 81", 0xE0000, 0xF0000, 0, (std::uint32_t)rtx::scn::kWvBox + 0x28, false, "area box: entries vector (kWvBox + 0x28)" },
    { "wv.areaEntriesEnd", "unk10994",                         "4C 8B 81", 0xE0000, 0xF0000, 0, (std::uint32_t)rtx::scn::kWvBox + 0x30, false, "area box: entries vector end (kWvBox + 0x30)" },
    { "wv.areaSpawnFlag",  "unk10996",                         "80 B9",    0xE8000, 0xE9000, 0, (std::uint32_t)rtx::scn::kWvBox + 0x40, false, "area box: spawn point set flag (kWvBox + 0x40)" },
    { "wv.areaSpawn",      "unk10996",                         "F2 0F 11 81", 0xE8000, 0xE9000, 0, (std::uint32_t)rtx::scn::kWvBox + 0x4C, false, "area box: spawn point (kWvBox + 0x4C)" },
    // both corners are read with the same head, six compares in the order min x, max x, min y, max y,
    // min z, max z: each window sits on the spawn flag the row above found (flag + 0x30 / + 0x3C)
    { "wv.areaMin",        "unk10993",                         "3B 91",    0x30, 0x3C, 0, (std::uint32_t)rtx::scn::kWvBox + 0x70, false, "area box: min corner (kWvBox + 0x70, spawn flag + 0x30)", 0x200, -1, false, "wv.areaSpawnFlag" },
    { "wv.areaMax",        "unk10993",                         "3B 91",    0x3C, 0x48, 0, (std::uint32_t)rtx::scn::kWvBox + 0x7C, false, "area box: max corner (kWvBox + 0x7C, spawn flag + 0x3C)", 0x200, -1, false, "wv.areaSpawnFlag" },
    // the script state and the interface manager
    { "state.settingsCtx", "ACTIVECLANSETTINGS_GETAFFINEDCOUNT", "48 8B 82", 0xC000, 0xD000, 0, 0xC830, false, "clan settings context in the script state (the companion's settings context)" },
    { "state.settingsCtx", "ACTIVECLANSETTINGS_GETCLANNAME",   "48 8B 92", 0xC000, 0xD000, 0, 0xC830 },
    { "state.settingsCtx", "ACTIVECLANSETTINGS_FIND_LISTENED", "48 8B 9F", 0xC000, 0xD000, 0, 0xC830 },
    { "iface.subBuckets",  "IF_HASSUB",                        "48 8B 99", 0x80, 0x200, 0, 0x118, false, "interface owner: sub table buckets (the reader's kIfaceSubBuckets)", 0x140, 0 },
    { "iface.subCount",    "IF_HASSUB",                        "44 8B 89", 0x80, 0x200, 0, 0x120, false, "interface owner: sub table bucket count", 0x140, 0 },
    // the component object (the reader's interface node + 0x20): the getter and setter callbacks
    // the cc_ and if_ wrappers hand on
    { "iface.compWidth",   "CC_GETWIDTH",                      "8B 90",    0x80, 0x84, 0, 0x80, true, "component width; the reader's node offset is this + 0x20" },
    { "iface.compWidth",   "IF_GETWIDTH",                      "8B 90",    0x80, 0x84, 0, 0x80, true },
    { "iface.compHeight",  "CC_GETHEIGHT",                     "8B 90",    0x84, 0x88, 0, 0x84, true, "component height (node offset = this + 0x20)" },
    { "iface.compHeight",  "IF_GETHEIGHT",                     "8B 90",    0x84, 0x88, 0, 0x84, true },
    { "iface.compColour",  "CC_GETCOLOUR",                     "8B 90",    0x80, 0x100, 0, 0x88, true, "component colour (node offset = this + 0x20); the transparency byte follows it" },
    { "iface.compColour",  "CC_SETCOLOUR",                     "44 89 88", 0x80, 0x100, 0, 0x88, true },
    { "iface.compSprite",  "IF_GETGRAPHIC",                    "48 8D 81", 0x188, 0x190, 0, 0x188, true, "graphic sub-object of component kinds 3 and 6 (node offset = this + 0x20); its first dword is the sprite id" },
    { "iface.compKey",     "IF_GETGRAPHIC",                    "48 8D 81", 0x190, 0x198, 0, 0x190, true, "graphic sub-object of the text kind (node offset = this + 0x20)" },
    // the minimenu: its entry vector and the left-click record slots
    { "menu.entriesBegin", "unk11099",                         "48 2B 90", 0x80, 0x100, 0, 0x90, false, "minimenu entry vector begin (MenuProbe kEntriesBegin)" },
    { "menu.entriesEnd",   "unk11099",                         "48 8B 90", 0x80, 0x100, 0, 0x98, false, "minimenu entry vector end (MenuProbe kEntriesEnd)" },
    { "menu.slotLeft",     "MINIMENU_CLOSE",                   "48 8B BB", 0x13E0, 0x13F0, 0, rtx::sig::kMenuLeftClickSlot, false, "minimenu left-click record slot (the lift's slot)", 0x140, 0 },
    { "menu.slotLeft",     "FORMATMINIMENU",                   "48 8B BB", 0x13E0, 0x13F0, 0, rtx::sig::kMenuLeftClickSlot, false, nullptr, 0x140, 0 },
    { "menu.slotSecond",   "MINIMENU_CLOSE",                   "48 8B BB", 0x1400, 0x1410, 0, 0x1408, false, "minimenu second option record slot", 0x140, 0 },
    { "menu.slotSecond",   "FORMATMINIMENU",                   "48 8B BB", 0x1400, 0x1410, 0, 0x1408, false, nullptr, 0x140, 0 },
    // the chat store
    { "chat.buckets",      "unk11195",                         "49 8B 9B", 0x800, 0x900, 0, 0x8C0, false, "chat store: record hash buckets (reader chat_store_json, companion Unlink)" },
    { "chat.buckets",      "printmessage",                     "4D 8B 96", 0x800, 0x900, 0, 0x8C0, false, nullptr, 0x200, 4 },
    { "chat.bucketCount",  "unk11195",                         "41 8B 8B", 0x800, 0x900, 0, 0x8C8, false, "chat store: bucket count" },
    { "chat.bucketCount",  "printmessage",                     "41 8B 8E", 0x800, 0x900, 0, 0x8C8, false, nullptr, 0x200, 4 },
    { "chat.recordCount",  "printmessage",                     "48 FF 8E", 0x800, 0x900, 0, 0x8D0, false, "chat store: record count", 0x300, 5 },
    { "chat.recordNext",   "unk11195",                         "48 8B 80", 0x80, 0x100, 0, 0xB8, false, "chat record: next in the bucket chain" },
    { "chat.recordNext",   "printmessage",                     "48 8B 80", 0x80, 0x100, 0, 0xB8, false, nullptr, 0x200, 4 },
    { "chat.recordText",   "printmessage",                     "0F 10 9A", 0x80, 0x100, 0, 0x90, false, "chat record: message text", 0x400, 4 },
    { "chat.recordText",   "printmessage",                     "0F 10 99", 0x80, 0x100, 0, 0x90, false, nullptr, 0x400, 4 },   // 951-1 fills the record through rcx
    // One-byte fields (d8). The game world list, the account and the players registry: the chain
    // the scene root and the local player are read through.
    { "scn::kActiveIdx",   "unk10994",                   "49 63 41", 0x60, 0x80, 0, (std::uint32_t)rtx::scn::kActiveIdx, false, "game world list: i32 current world index", 0x140, -1, true },
    { "scn::kActiveIdx",   "LOC_FINDNEXT",                   "48 63 42", 0x60, 0x80, 0, (std::uint32_t)rtx::scn::kActiveIdx, false, nullptr, 0x140, -1, true },
    { "scn::kActiveIdx",   "unk10996",                   "48 63 42", 0x60, 0x80, 0, (std::uint32_t)rtx::scn::kActiveIdx, false, nullptr, 0x140, -1, true },
    { "scn::kEntryArr",    "unk10994",                   "49 03 41", 0x50, 0x60, 0, (std::uint32_t)rtx::scn::kEntryArr, false, "game world list: vector of 0x10-byte world handles", 0x140, -1, true },
    { "scn::kEntryArr",    "LOC_FINDNEXT",                   "48 03 42", 0x50, 0x60, 0, (std::uint32_t)rtx::scn::kEntryArr, false, nullptr, 0x140, -1, true },
    { "scn::kEntryArr",    "unk10996",                   "48 03 42", 0x50, 0x60, 0, (std::uint32_t)rtx::scn::kEntryArr, false, nullptr, 0x140, -1, true },
    { "scn::kEntryWv",     "unk10994",                   "48 8B 48", 0x8, 0x10, 0, (std::uint32_t)rtx::scn::kEntryWv, false, "world handle: the game world (worldView)", 0x140, -1, true },
    { "scn::kEntryWv",     "LOC_FINDNEXT",                   "48 8B 40", 0x8, 0x10, 0, (std::uint32_t)rtx::scn::kEntryWv, false, nullptr, 0x140, -1, true },
    { "scn::kEntryWv",     "unk10996",                   "48 8B 48", 0x8, 0x10, 0, (std::uint32_t)rtx::scn::kEntryWv, false, nullptr, 0x140, -1, true },
    { "scn::kLocalUid",    "COMLEVEL_ACTIVE",            "48 63 48", 0x40, 0x50, 0, (std::uint32_t)rtx::scn::kLocalUid, false, "account: i32 local player index", 0x140, -1, true },
    { "scn::kLocalUid",    "COORD",                      "48 63 48", 0x40, 0x50, 0, (std::uint32_t)rtx::scn::kLocalUid, false, nullptr, 0x140, -1, true },
    { "scn::kLocalUid",    "CHAT_PLAYERNAME_UNFILTERED", "49 63 40", 0x40, 0x50, 0, (std::uint32_t)rtx::scn::kLocalUid, false, nullptr, 0x140, -1, true },
    { "scn::kLocalUid",    "GENDER",                     "49 63 40", 0x40, 0x50, 0, (std::uint32_t)rtx::scn::kLocalUid, false, nullptr, 0x140, -1, true },
    { "players.table",     "COMLEVEL_ACTIVE",            "48 8B 41", 0x10, 0x18, 0, 0x10, false, "players registry: entry table, entry = [table + index * 8]", 0x140, -1, true },
    { "players.table",     "COORD",                      "48 8B 41", 0x10, 0x18, 0, 0x10, false, nullptr, 0x140, -1, true },
    { "players.table",     "CHAT_PLAYERNAME_UNFILTERED", "48 8B 41", 0x10, 0x18, 0, 0x10, false, nullptr, 0x140, -1, true },
    { "actor.posSlot",     "COORD",                            "FF 90",    0x40, 0x400, 0, 0xB0, false, "actor vtable slot of the position getter (lea rax,[rcx+position]; ret)" },
    { "players.entryActor", "CHAT_PLAYERNAME_UNFILTERED", "48 83 C0", 0x38, 0x40, 0, 0x38, false, "player entry: the actor (counted pair at +0x30, object at +8)", 0x140, -1, true },
    { "players.entryActor", "CHAT_PLAYERNAME",           "48 83 C0", 0x38, 0x40, 0, 0x38, false, nullptr, 0x140, -1, true },
    { "players.entryActor", "CLAN_ISSELF",               "48 83 C0", 0x38, 0x40, 0, 0x38, false, nullptr, 0x140, -1, true },
    { "account.member",    "PLAYERMEMBER",               "80 78",    0x20, 0x30, 0, 0x28, false, "account: u8 members flag (the reader's kOffAcctIsMember)", 0x140, -1, true },
    { "account.member",    "FRIEND_ADD",                 "80 78",    0x20, 0x30, 0, 0x28, false, nullptr, 0x140, -1, true },
    { "account.expiry",    "USERDETAIL_LOBBY_MEMBERSHIP", "4C 8B 47", 0x30, 0x38, 0, 0x30, false, "account: u64 membership end in ms (the reader's kOffAcctExpiry)", 0x140, -1, true },
    { "account.name",      "CHAT_PLAYERNAME",            "4D 8D 48", 0x60, 0x70, 0, 0x68, false, "account: display name string", 0x140, -1, true },
    { "account.name",      "CHAT_PLAYERNAME_UNFILTERED", "4D 8D 48", 0x60, 0x70, 0, 0x68, false, nullptr, 0x140, -1, true },
    { "account.name",      "CLAN_ISSELF",                "4C 8D 49", 0x60, 0x70, 0, 0x68, false, nullptr, 0x140, -1, true },
    { "scn::kWalkResX",    "unk11014",                   "39 51",    0x60, 0x70, 0, (std::uint32_t)rtx::scn::kWalkResX, false, "walk marker manager: i32 custom sprite id", 0x140, 0, true },
    { "scn::kWalkResX",    "unk11014",                   "89 51",    0x60, 0x70, 0, (std::uint32_t)rtx::scn::kWalkResX, false, nullptr, 0x140, 0, true },
    { "scn::kWalkResY",    "unk11014",                   "39 7D",    0x60, 0x70, 0, (std::uint32_t)rtx::scn::kWalkResY, false, "walk marker manager: i32 custom model id", 0x140, 0, true },
    { "scn::kWalkResY",    "unk11014",                   "89 7D",    0x60, 0x70, 0, (std::uint32_t)rtx::scn::kWalkResY, false, nullptr, 0x140, 0, true },
    // the component object, its group and the interface owner
    { "iface.compX",       "IF_GETX",                    "8B 50",    0x78, 0x7C, 0, 0x78, true, "component x (node offset = this + 0x20)", 0x140, -1, true },
    { "iface.compX",       "CC_GETX",                    "8B 50",    0x78, 0x7C, 0, 0x78, true, nullptr, 0x140, -1, true },
    { "iface.compY",       "IF_GETY",                    "8B 50",    0x7C, 0x80, 0, 0x7C, true, "component y (node offset = this + 0x20)", 0x140, -1, true },
    { "iface.compY",       "CC_GETY",                    "8B 50",    0x7C, 0x80, 0, 0x7C, true, nullptr, 0x140, -1, true },
    { "iface.compGroup",   "IF_GETLAYER",                "0F B7 48", 0x18, 0x1A, 0, 0x18, false, "component: u16 interface id (node offset = this + 0x20)", 0x140, -1, true },
    { "iface.compGroup",   "CC_GETLAYER",                "0F B7 41", 0x18, 0x1A, 0, 0x18, false, nullptr, 0x140, -1, true },
    { "iface.compGroup",   "UNKNOWN_COMMAND_120",        "41 0F B7 48", 0x18, 0x1A, 0, 0x18, false, nullptr, 0x140, -1, true },
    { "iface.compId",      "UNKNOWN_COMMAND_120",        "41 0F B7 48", 0x1A, 0x1C, 0, 0x1A, false, "component: u16 component id", 0x140, -1, true },
    { "iface.compId",      "IF_SETMODEL",                "0F B7 51", 0x1A, 0x1C, 0, 0x1A, true, nullptr, 0x140, -1, true },
    { "iface.compId",      "CC_SETMODELANIM",            "0F B7 51", 0x1A, 0x1C, 0, 0x1A, true, nullptr, 0x140, -1, true },
    { "iface.compId",      "IF_SETTEXTFONT",             "0F B7 51", 0x1A, 0x1C, 0, 0x1A, true, nullptr, 0x140, -1, true },
    { "iface.compId",      "IF_GET_GAMESCREEN",          "0F B7 49", 0x1A, 0x1C, 0, 0x1A, false, nullptr, 0x140, -1, true },
    { "iface.compSub",     "CC_GETID",                   "0F B7 48", 0x1C, 0x1E, 0, 0x1C, false, "component: u16 dynamic sub id (0xFFFF for a static one)", 0x140, -1, true },
    { "iface.compSub",     "CC_DELETE",                  "41 0F B7 4E", 0x1C, 0x1E, 0, 0x1C, false, nullptr, 0x140, -1, true },
    { "iface.compSub",     "CC_FINDBYCATEGORY",          "0F B7 48", 0x1C, 0x1E, 0, 0x1C, false, nullptr, 0x140, 1, true },
    { "iface.compParent",  "IF_GETLAYER",                "0F B7 48", 0x1E, 0x20, 0, 0x1E, false, "component: u16 parent layer id", 0x140, -1, true },
    { "iface.compParent",  "CC_GETLAYER",                "0F B7 41", 0x1E, 0x20, 0, 0x1E, false, nullptr, 0x140, -1, true },
    { "iface.compTrans",   "CC_SETTRANS",                "88 8A",    0x80, 0x100, 0, 0x8C, true, "component transparency byte, kept as 255 - trans (node offset = this + 0x20)" },
    { "iface.compTrans",   "IF_SETTRANS",                "88 8A",    0x80, 0x100, 0, 0x8C, true },
    { "iface.compTrans",   "CC_GETTRANS",                "0F B6 88", 0x80, 0x100, 0, 0x8C, true },
    { "iface.compTrans",   "IF_GETTRANS",                "0F B6 88", 0x80, 0x100, 0, 0x8C, true },
    { "iface.ownerMap",    "IF_GETLAYER",                "48 83 C1", 0x38, 0x3C, 0, 0x38, false, "interface owner: map of the open interfaces by id", 0x140, -1, true },
    { "iface.ownerMap",    "CC_FINDBYCATEGORY",          "48 83 C1", 0x38, 0x3C, 0, 0x38, false, nullptr, 0x140, -1, true },
    { "iface.groupCompsBegin", "IF_GETLAYER",            "4C 8B 49", 0x8, 0xC, 0, 0x8, false, "interface: component entry vector begin, one entry per component id", 0x140, -1, true },
    { "iface.groupCompsBegin", "CC_FINDBYCATEGORY",      "4C 8B 49", 0x8, 0xC, 0, 0x8, false, nullptr, 0x140, -1, true },
    { "iface.groupCompsEnd", "IF_GETLAYER",              "48 8B 49", 0x10, 0x14, 0, 0x10, false, "interface: component entry vector end", 0x140, -1, true },
    { "iface.groupCompsEnd", "CC_FINDBYCATEGORY",        "48 8B 49", 0x10, 0x14, 0, 0x10, false, nullptr, 0x140, -1, true },
    { "iface.entryStride", "CC_FINDBYCATEGORY",          "4D 8D 42", 0x18, 0x20, 0, 0x18, false, "component entry size: hidden byte +0, control block (the reader's node) +8, component +0x10", 0x140, 1, true },
    { "iface.entryStride", "IF_GETNEXTSUBID",            "49 8D 71", 0x18, 0x20, 0, 0x18, false, nullptr, 0x140, 1, true },
    { "iface.entryStride", "IF_GETNEXTSUBID",            "48 83 C1", 0x18, 0x20, 0, 0x18, false, nullptr, 0x400, 1, true },
    { "iface.entryComp",   "CC_FINDBYCATEGORY",          "49 8B 40", 0x10, 0x14, 0, 0x10, false, "component entry: the component object", 0x140, 1, true },
    { "iface.entryComp",   "IF_GETNEXTSUBID",            "48 8B 41", 0x10, 0x14, 0, 0x10, false, nullptr, 0x400, 1, true },
    { "iface.entryRef",    "CC_FINDBYCATEGORY",          "49 8D 40", 0x8, 0xC, 0, 0x8, false, "component entry: counted pair {control block, component}", 0x140, 1, true },
    // the minimenu: open flag, row lanes, entry records and their display objects
    { "menu.open",         "UNKNOWN_COMMAND_173",        "80 7B",    0x60, 0x70, 0, 0x68, false, "minimenu: open flag byte", 0x140, -1, true },
    { "menu.open",         "MINIMENUOPEN",               "80 79",    0x60, 0x70, 0, 0x68, false, nullptr, 0x140, 0, true },
    { "menu.open",         "MINIMENU_CLOSE",             "C6 43",    0x60, 0x70, 0, 0x68, false, nullptr, 0x140, 0, true },
    { "menu.open",         "FORMATMINIMENU",             "C6 43",    0x60, 0x70, 0, 0x68, false, nullptr, 0x140, 0, true },
    { "menu.open",         "unk11164",                   "80 7A",    0x60, 0x70, 0, 0x68, false, nullptr, 0x140, -1, true },
    { "menu.recentBegin",  "MINIMENU_CLOSE",             "48 8B 8B", 0x1400, 0x1500, 0, 0x1470, false, "minimenu: recent rows lane begin (16-byte records)", 0x200, 0 },
    { "menu.recentBegin",  "FORMATMINIMENU",             "48 8B 8B", 0x1400, 0x1500, 0, 0x1470, false, nullptr, 0x200, 0 },
    { "menu.recentEnd",    "MINIMENU_CLOSE",             "48 8B 93", 0x1400, 0x1500, 0, 0x1478, false, "minimenu: recent rows lane end", 0x200, 0 },
    { "menu.recentEnd",    "FORMATMINIMENU",             "48 8B 93", 0x1400, 0x1500, 0, 0x1478, false, nullptr, 0x200, 0 },
    { "menu.groupsBegin",  "MINIMENU_GETENTRY",        "48 8B 90", 0x1700, 0x1800, 0, 0x1798, false, "minimenu: groups lane begin (16-byte records)" },
    { "menu.groupsBegin",  "MINIMENU_CLOSE",             "48 8B 8B", 0x1700, 0x1800, 0, 0x1798, false, nullptr, 0x200, 0 },
    { "menu.groupsEnd",    "MINIMENU_GETENTRY",        "48 8B 88", 0x1700, 0x1800, 0, 0x17A0, false, "minimenu: groups lane end" },
    { "menu.groupsEnd",    "MINIMENU_CLOSE",             "48 8B 93", 0x1700, 0x1800, 0, 0x17A0, false, nullptr, 0x200, 0 },
    { "menu.entryDisplay", "UNKNOWN_COMMAND_180",        "48 8B 50", 0x8, 0x10, 0, 0x8, false, "minimenu entry record (16 bytes): the display object at +8, its control block at +0", 0x140, -1, true },
    { "menu.entryDisplay", "MINIMENU_RUNOPTION",        "48 8B 48", 0x8, 0x10, 0, 0x8, false, nullptr, 0x140, -1, true },
    { "menu.entryDisplay", "MINIMENUOPEN",               "48 8B 48", 0x8, 0x10, 0, 0x8, false, nullptr, 0x140, 0, true },
    { "menu.entryDisplay", "UNKNOWN_COMMAND_175",        "48 8B 68", 0x8, 0x10, 0, 0x8, false, nullptr, 0x140, -1, true },
    { "menu.classTag",     "UNKNOWN_COMMAND_180",        "48 8B 42", 0x30, 0x40, 0, 0x38, false, "minimenu display object: class tag (MenuProbe kDispTag; the verb string is at +0x18)", 0x140, -1, true },
    { "menu.classTag",     "MINIMENU_RUNOPTION",        "48 39 41", 0x30, 0x40, 0, 0x38, false, nullptr, 0x140, -1, true },
    { "menu.classTag",     "MINIMENUOPEN",               "48 8B 41", 0x30, 0x40, 0, 0x38, false, nullptr, 0x140, 0, true },
    { "menu.classTag",     "UNKNOWN_COMMAND_175",        "48 8B 45", 0x30, 0x40, 0, 0x38, false, nullptr, 0x140, -1, true },
    { "menu.tagKind",      "UNKNOWN_COMMAND_180",        "83 78",    0x40, 0x48, 0, 0x44, false, "minimenu class tag: row kind (1 interface item, 2 ground item, 3 loc, 4 NPC, 7 player)", 0x140, -1, true },
    { "menu.tagKind",      "MINIMENUOPEN",               "83 78",    0x40, 0x48, 0, 0x44, false, nullptr, 0x140, 0, true },
    { "menu.tagKind",      "UNKNOWN_COMMAND_175",        "8B 48",    0x40, 0x48, 0, 0x44, false, nullptr, 0x140, -1, true },
    { "menu.rowX",         "UNKNOWN_COMMAND_180",        "44 8B 4A", 0x48, 0x50, 0, 0x4C, false, "minimenu display object: tile x of a loc, walk or ground row", 0x140, -1, true },
    { "menu.rowX",         "MINIMENUOPEN",               "39 5A",    0x48, 0x50, 0, 0x4C, false, nullptr, 0x400, 0, true },
    { "menu.rowZ",         "UNKNOWN_COMMAND_180",        "44 8B 42", 0x50, 0x58, 0, 0x50, false, "minimenu display object: tile z of a loc, walk or ground row", 0x140, -1, true },
    { "menu.rowZ",         "MINIMENUOPEN",               "8B 59",    0x50, 0x58, 0, 0x50, false, nullptr, 0x140, 0, true },
    // stats, friends, the Grand Exchange box, containers, clan, group and chat records. These ranges
    // hold the compiled value alone: a move reads GONE, not the new value.
    { "stats.array",       "STAT_BASE",                  "48 8B 42", 0x10, 0x11, 0, 0x10, false, "stats object (at kStatsInner): skill entry array", 0x140, -1, true },
    { "stats.array",       "STAT",                       "49 8B 40", 0x10, 0x11, 0, 0x10, false, nullptr, 0x140, -1, true },
    { "stats.xp",          "STAT_VISIBLE_XP_ACTUAL",     "8B 54 C8", 0xC, 0xD, 0, 0xC, false, "skill entry (0x18 bytes): experience", 0x140, -1, true },
    { "stats.xp",          "STAT_VISIBLE_XP",            "41 8B 51", 0xC, 0xD, 0, 0xC, false, nullptr, 0x140, -1, true },
    { "stats.level",       "STAT_BASE_ACTUAL",           "8B 54 C8", 0x10, 0x11, 0, 0x10, false, "skill entry: real level", 0x140, -1, true },
    { "stats.level",       "STAT_BASE",                  "8B 4A",    0x10, 0x11, 0, 0x10, false, nullptr, 0x140, -1, true },
    { "stats.boosted",     "STAT",                       "8B 54 C8", 0x14, 0x15, 0, 0x14, false, "skill entry: boosted level", 0x140, -1, true },
    { "stats.runEnergy",   "RUNENERGY_VISIBLE",          "8B 51",    0x18, 0x19, 0, 0x18, false, "stats object: run energy", 0x140, -1, true },
    { "stats.runWeight",   "RUNWEIGHT_VISIBLE",          "8B 51",    0x1C, 0x1D, 0, 0x1C, false, "stats object: run weight", 0x140, -1, true },
    { "friends.state",     "FRIEND_GETWORLD",            "83 79",    0x10, 0x11, 0, 0x10, false, "friends list: state, 2 once loaded", 0x140, -1, true },
    { "friends.state",     "FRIEND_COUNT",               "41 8B 41", 0x10, 0x11, 0, 0x10, false, nullptr, 0x140, -1, true },
    { "friends.listBegin", "FRIEND_GETWORLD",            "4C 8B 59", 0x18, 0x19, 0, 0x18, false, "friends list: entry vector begin", 0x140, -1, true },
    { "friends.listBegin", "FRIEND_GETNAME",             "4C 8B 49", 0x18, 0x19, 0, 0x18, false, nullptr, 0x140, -1, true },
    { "friends.listEnd",   "FRIEND_GETWORLD",            "48 8B 49", 0x20, 0x21, 0, 0x20, false, "friends list: entry vector end", 0x140, -1, true },
    { "friends.listEnd",   "FRIEND_COUNT",               "49 8B 49", 0x20, 0x21, 0, 0x20, false, nullptr, 0x140, -1, true },
    { "friends.stride",    "FRIEND_GETWORLD",            "48 6B C8", 0x78, 0x79, 0, 0x78, false, "friend entry size", 0x140, -1, true },
    { "friends.stride",    "FRIEND_GETNAME",             "49 6B DA", 0x78, 0x79, 0, 0x78, false, nullptr, 0x140, -1, true },
    { "friends.world",     "FRIEND_GETWORLD",            "42 8B 44 19", 0x30, 0x31, 0, 0x30, false, "friend entry: world", 0x140, -1, true },
    { "friends.rank",      "FRIEND_GETRANK",             "42 8B 44 19", 0x50, 0x51, 0, 0x50, false, "friend entry: rank", 0x140, -1, true },
    { "ge.status",         "STOCKMARKET_ISOFFEREMPTY",   "39 54 C8", 0x10, 0x11, 0, 0x10, false, "GE box: first slot's status, so the slot array starts here (kGEArrayPad); slot fields = value - 0x10", 0x140, -1, true },
    { "ge.status",         "STOCKMARKET_ISOFFERFINISHED", "83 7C C8", 0x10, 0x11, 0, 0x10, false, nullptr, 0x140, -1, true },
    { "ge.type",           "STOCKMARKET_GETOFFERTYPE",   "8B 54 C8", 0x14, 0x15, 0, 0x14, false, "GE box: first slot's type (slot +4)", 0x140, -1, true },
    { "ge.item",           "STOCKMARKET_GETOFFERITEM",   "8B 54 C8", 0x18, 0x19, 0, 0x18, false, "GE box: first slot's item (slot +8)", 0x140, -1, true },
    { "ge.price",          "unk11086",                   "4A 8B 54 C0", 0x20, 0x21, 0, 0x20, false, "GE box: first slot's price (slot +0x10)", 0x140, -1, true },
    { "ge.filled",         "STOCKMARKET_GETOFFERCOMPLETEDCOUNT", "8B 54 C8", 0x2C, 0x2D, 0, 0x2C, false, "GE box: first slot's filled count (slot +0x1C)", 0x140, -1, true },
    { "ge.value",          "STOCKMARKET_GETOFFERCOMPLETEDGOLD", "4A 8B 54 C0", 0x30, 0x31, 0, 0x30, false, "GE box: first slot's filled value (slot +0x20)", 0x140, -1, true },
    { "containers.begin",  "INV_FREESPACE",              "4C 8B 41", 0x8, 0x9, 0, 0x8, false, "container manager: entry vector begin", 0x140, 0, true },
    { "containers.end",    "INV_FREESPACE",              "4C 8B 59", 0x10, 0x11, 0, 0x10, false, "container manager: entry vector end", 0x140, 0, true },
    { "containers.stride", "INV_FREESPACE",              "4D 8D 41", 0x48, 0x49, 0, 0x48, false, "container entry size (kContainerStride)", 0x140, 0, true },
    { "containers.stride", "INV_FREESPACE",              "49 8D 40", 0x48, 0x49, 0, 0x48, false, nullptr, 0x140, 0, true },
    { "containers.handle", "INV_FREESPACE",              "49 8D 48", 0x8, 0x9, 0, 0x8, false, "container entry: the handle the find returns (the reader's entry + 0x18 / 0x20 = handle + 0x10 / 0x18)", 0x140, 0, true },
    { "containers.itemsBegin", "INV_GETOBJ",             "48 8B 50", 0x10, 0x11, 0, 0x10, false, "container handle: item vector begin, 8 bytes per item", 0x140, 0, true },
    { "containers.itemsBegin", "INV_GETNUM",             "48 8B 50", 0x10, 0x11, 0, 0x10, false, nullptr, 0x140, 0, true },
    { "containers.itemsEnd", "INV_GETOBJ",               "48 8B 40", 0x18, 0x19, 0, 0x18, false, "container handle: item vector end", 0x140, 0, true },
    { "containers.itemsEnd", "INV_GETNUM",               "48 8B 40", 0x18, 0x19, 0, 0x18, false, nullptr, 0x140, 0, true },
    { "containers.itemStride", "INV_TOTAL",              "48 83 C0", 0x8, 0x9, 0, 0x8, false, "container item size: i32 id, i32 count", 0x140, 0, true },
    { "containers.itemStride", "INVOTHER_TOTAL",         "48 83 C0", 0x8, 0x9, 0, 0x8, false, nullptr, 0x140, 0, true },
    { "clan.listenedRef",  "ACTIVECLANSETTINGS_FIND_LISTENED", "48 83 C2", 0x60, 0x61, 0, 0x60, false, "clan manager: counted reference to the listened settings store", 0x140, -1, true },
    { "clan.listenedObj",  "ACTIVECLANSETTINGS_FIND_LISTENED", "48 83 7A", 0x8, 0x9, 0, 0x8, false, "clan listened reference: the settings store object", 0x140, -1, true },
    { "group.object",      "PLAYER_GROUP_MEMBER_COUNT",  "48 8B 50", 0x8, 0x9, 0, 0x8, false, "player group manager: the group", 0x140, -1, true },
    { "group.object",      "PLAYER_GROUP_FIND",          "48 39 50", 0x8, 0x9, 0, 0x8, false, nullptr, 0x140, -1, true },
    { "group.membersBegin", "PLAYER_GROUP_MEMBER_COUNT", "48 2B 4A", 0x60, 0x61, 0, 0x60, false, "player group: member vector begin", 0x140, -1, true },
    { "group.membersBegin", "PLAYER_GROUP_MEMBER_GET_RANK", "49 8B 40", 0x60, 0x61, 0, 0x60, false, nullptr, 0x140, -1, true },
    { "group.membersEnd",  "PLAYER_GROUP_MEMBER_COUNT",  "48 8B 4A", 0x68, 0x69, 0, 0x68, false, "player group: member vector end", 0x140, -1, true },
    { "group.memberStride", "PLAYER_GROUP_MEMBER_GET_RANK", "48 69 C8", 0xB0, 0xB1, 0, 0xB0, false, "player group member size" },
    { "group.memberStride", "PLAYER_GROUP_MEMBER_IS_ONLINE", "48 69 D0", 0xB0, 0xB1, 0, 0xB0 },
    { "group.maxSize",     "PLAYER_GROUP_GET_MAX_SIZE",  "0F BF 51", 0x22, 0x23, 0, 0x22, false, "player group: i16 max size", 0x140, -1, true },
    { "chat.recordId",     "printmessage",               "8B 48",    0x10, 0x11, 0, 0x10, false, "chat record: record id", 0x300, 4, true },
    { "chat.recordId",     "printmessage",               "89 42",    0x10, 0x11, 0, 0x10, false, nullptr, 0x300, 4, true },
    { "chat.recordId",     "printmessage",               "89 41",    0x10, 0x11, 0, 0x10, false, nullptr, 0x300, 4, true },   // the plugin client fills the record through rcx
    { "chat.recordTick",   "printmessage",               "89 42",    0x14, 0x15, 0, 0x14, false, "chat record: client tick at insert", 0x300, 4, true },
    { "chat.recordTick",   "printmessage",               "89 41",    0x14, 0x15, 0, 0x14, false, nullptr, 0x300, 4, true },
    { "chat.recordType",   "printmessage",               "89 42",    0x20, 0x21, 0, 0x20, false, "chat record: message type", 0x300, 4, true },
    { "chat.recordType",   "printmessage",               "89 41",    0x20, 0x21, 0, 0x20, false, nullptr, 0x300, 4, true },
    { "chat.recordType",   "unk11108",                   "8B 53",    0x20, 0x21, 0, 0x20, false, nullptr, 0x300, -1, true },
    { "chat.nextId",       "CHAT_LASTUID",               "8B 50",    0x18, 0x19, 0, 0x18, false, "chat store: next record id", 0x140, -1, true },
    { "chat.nextId",       "printmessage",               "4C 63 79", 0x18, 0x19, 0, 0x18, false, nullptr, 0x300, 4, true },
};

// Handlers that name themselves in their error text: the string, and the table name whose number
// must be one of the handlers taking its address. One that disagrees means the table numbers
// another build's handlers.
struct Spot { const char* text; const char* op; };
const Spot kSpots[] = {
    { "db_getfield",                    "dbrow_getfield" },
    { "array_sort",                     "ARRAY_SORT" },
    { "_minimenuopen",                  "MINIMENUOPEN" },
    { "_deeplink_get",                  "DEEPLINK_GET" },
    { "_shop_applypendingtransactions", "SHOP_APPLYPENDINGTRANSACTIONS" },
};

struct Cache {
    std::wstring key; std::vector<Found> found; std::string report, why;
    TableState table; std::vector<SpotCheck> spots;
    std::map<std::string, std::uint32_t> ops;   // every name in use: by the handlers' code, and the export's where one is used
    struct Differ { std::string name; std::uint32_t code, exported; std::string exportOnCode; };
    std::vector<Differ> differs;                 // names the code and the export give to different handlers
};
std::mutex g_mu;
Cache g_cache;

// The build in the exe's version resource ("950.1.0.0"), the form the launcher writes beside the
// operation table when it extracts it.
std::string ExeBuildImpl(const std::wstring& path) {
    DWORD ignored = 0;
    const DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!sz) return {};
    std::vector<std::uint8_t> buf(sz);
    if (!GetFileVersionInfoW(path.c_str(), 0, sz, buf.data())) return {};
    VS_FIXEDFILEINFO* ffi = nullptr; UINT n = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<LPVOID*>(&ffi), &n) || !ffi || n < sizeof(*ffi)) return {};
    char v[48];
    std::snprintf(v, sizeof(v), "%u.%u.%u.%u",
                  (unsigned)HIWORD(ffi->dwFileVersionMS), (unsigned)LOWORD(ffi->dwFileVersionMS),
                  (unsigned)HIWORD(ffi->dwFileVersionLS), (unsigned)LOWORD(ffi->dwFileVersionLS));
    return v;
}

// Operation numbers are reshuffled between game builds, so a table from another build names the
// wrong handlers and every rule would read some other field. Only a table extracted from this build
// is used. The launcher writes the build label ("950.1.0.0", then the exe's time stamp) when an
// extraction that rewrote the table ends: the build when the run succeeded and the game did not
// update during it, else an empty label. It gives a build label the table's write time. A label
// newer than its table was not written for that table (older launchers wrote it when an extraction
// started), so the table also has to be at least as new as its label. The time stamp is not
// required to match: the OpenGL and Vulkan clients of one build share their numbers, and the
// self-naming handlers settle whether this exe's numbers are the table's. Empty when the table can
// be used, else why not.
std::string TableBuildMismatch(const std::wstring& exePath, const std::wstring& opcodesJson, const std::wstring& buildTxt,
                               TableState& ts) {
    std::vector<std::uint8_t> b;
    std::string table;
    if (ReadFile(buildTxt, b)) table.assign(b.begin(), b.end());
    while (!table.empty() && (table.back() == '\r' || table.back() == '\n' || table.back() == ' ')) table.pop_back();
    ts.label = table;
    const std::size_t sp = table.find(' ');
    const std::string version = sp == std::string::npos ? table : table.substr(0, sp);
    const std::string running = ExeBuildImpl(exePath);
    ts.exeVersion = running;
    char line[200];
    if (running.empty() || version != running) {
        std::snprintf(line, sizeof(line), "operation table is for build %s, the client is %s",
                      version.empty() ? "(unknown)" : version.substr(0, 40).c_str(), running.empty() ? "(unknown)" : running.c_str());
        return line;
    }
    WIN32_FILE_ATTRIBUTE_DATA t{}, v{};
    if (!GetFileAttributesExW(opcodesJson.c_str(), GetFileExInfoStandard, &t) ||
        !GetFileAttributesExW(buildTxt.c_str(), GetFileExInfoStandard, &v) ||
        CompareFileTime(&t.ftLastWriteTime, &v.ftLastWriteTime) < 0) {
        std::snprintf(line, sizeof(line), "operation table for build %s was not rewritten by the last extraction", running.c_str());
        return line;
    }
    return {};
}

int ParseHex(const char* pat, std::uint8_t* out, int cap) {
    int n = 0;
    for (const char* p = pat; *p && n < cap; ) {
        while (*p == ' ') ++p;
        if (!*p) break;
        char two[3] = { p[0], p[1], 0 };
        out[n++] = (std::uint8_t)std::strtoul(two, nullptr, 16); p += 2;
    }
    return n;
}

// The instruction of shape `head` + disp32 in the first `span` bytes of the handler, never past
// `endRva` (the next handler), with the displacement in range; `nth` skips earlier matches. 0 when
// absent, or when a later match reads a different displacement (`ambiguous`): a guess would read
// the wrong field with no sign of it, where a rule that finds nothing is reported and keeps the
// compiled constant.
std::uint32_t FindDisp(const Pe& pe, std::uint32_t handlerRva, std::uint32_t endRva, const Rule& r, bool& ambiguous) {
    ambiguous = false;
    std::uint8_t head[8]; const int hn = ParseHex(r.head, head, 8);
    const bool headRex = (head[0] & 0xF0) == 0x40;
    const std::uint8_t* p = pe.base + pe.textRaw + (handlerRva - pe.textRva);
    std::size_t len = pe.textSize - (handlerRva - pe.textRva);
    if (len > r.span) len = r.span;
    if (endRva > handlerRva && endRva - handlerRva < len) len = endRva - handlerRva;
    int seen = 0; bool have = false; std::uint32_t got = 0;
    const std::size_t dn = r.d8 ? 1 : 4;
    for (std::size_t i = 0; i + hn + dn <= len; ++i) {
        if (std::memcmp(p + i, head, hn) != 0) continue;
        // a head without its own REX byte also matches one byte into the REX form, which is
        // another instruction (other register or width)
        if (!headRex && i > 0 && (p[i - 1] & 0xF0) == 0x40) continue;
        std::uint32_t disp = 0;
        if (r.d8) disp = p[i + hn]; else std::memcpy(&disp, p + i + hn, 4);
        if (disp < r.lo || disp >= r.hi) continue;
        if (seen++ < r.nth) continue;
        if (!have) { have = true; got = disp; continue; }
        if (disp != got) { ambiguous = true; return 0; }   // the same field read again is fine
    }
    return have ? got : 0;
}

// Every hit of a pattern (-1 = any byte) in the executable sections, at most `cap`.
std::vector<std::uint32_t> ScanCode(const Pe& pe, const int* pat, std::size_t n, std::size_t cap) {
    std::vector<std::uint32_t> hits;
    for (const auto& s : pe.sections) {
        if (!(s.flags & 0x20000000u)) continue;
        const std::uint8_t* b = pe.base + s.raw;
        const std::size_t len = std::min<std::size_t>(s.rawSize, s.vsize ? s.vsize : s.rawSize);
        for (std::size_t i = 0; i + n <= len; ++i) {
            if (b[i] != (std::uint8_t)pat[0]) continue;
            std::size_t k = 1;
            while (k < n && (pat[k] < 0 || b[i + k] == (std::uint8_t)pat[k])) ++k;
            if (k < n) continue;
            hits.push_back(s.rva + (std::uint32_t)i);
            if (hits.size() >= cap) return hits;
        }
    }
    return hits;
}

// The root global: the MainData constructor (32 bytes before the anchor) publishes it with its
// first mov [rip+disp],rax.
std::uint32_t RootGlobal(const Pe& pe) {
    int anchor[sizeof(rtx::sig::kMainAnchor)];
    for (std::size_t i = 0; i < sizeof(anchor) / sizeof(int); ++i) anchor[i] = rtx::sig::kMainAnchor[i];
    const auto hits = ScanCode(pe, anchor, sizeof(anchor) / sizeof(int), 2);
    if (hits.size() != 1 || hits[0] < 32) return 0;
    const std::uint32_t f0 = hits[0] - 32;
    const std::uint8_t* p = At(pe, f0, 0x200 + 7);
    if (!p) return 0;
    for (std::uint32_t i = 0; i < 0x200; ++i) {
        if (p[i] != 0x48 || p[i + 1] != 0x89 || p[i + 2] != 0x05) continue;
        std::int32_t rel; std::memcpy(&rel, p + i + 3, 4);
        return (std::uint32_t)((std::int64_t)f0 + i + 7 + rel);
    }
    return 0;
}

// A fourth clock read: mov rax,[clock] then add rax,20000 (a connection's ping deadline, 20 s
// ahead), at two sites: the pair sits together in one routine (exe+0xE9CD1 on 950-1) and an epilogue
// reload splits it in the connection constructor (exe+0xE9AFB), so the add is the anchor and the
// nearest mov rax,[rip+disp] before it is the read.
constexpr int kClockAdd[] = { 0x48, 0x05, 0x20, 0x4E, 0x00, 0x00 };
constexpr std::uint32_t kClockAddBack = 24;   // bytes before the add the mov is looked for in

// Where the engine clock sits after the root global, from the routines that read it; 0 when none
// is found or two disagree (`why` says which).
std::uint32_t EngineClock(const Pe& pe, std::string& why) {
    const std::uint32_t g = RootGlobal(pe);
    if (!g) { why = "root global not found"; return 0; }
    std::uint32_t off = 0;
    auto take = [&](const int* pat, std::size_t len) {
        const auto hits = ScanCode(pe, pat, len, 2);
        if (hits.size() != 1) return true;
        const std::uint8_t* p = At(pe, hits[0] + rtx::sig::kClockDispAt, 4);
        if (!p) return true;
        std::int32_t rel; std::memcpy(&rel, p, 4);
        const std::int64_t d = (std::int64_t)hits[0] + rtx::sig::kClockDispAt + 4 + rel - g;
        if (d <= 0 || d >= rtx::sig::kClockMax) return true;
        if (off && off != (std::uint32_t)d) { why = "the clock reads name two places"; return false; }
        off = (std::uint32_t)d;
        return true;
    };
    for (const auto& r : rtx::sig::kClockReads) if (!take(r.pat, r.len)) return 0;
    for (std::uint32_t at : ScanCode(pe, kClockAdd, sizeof(kClockAdd) / sizeof(int), 8)) {
        if (at < kClockAddBack) continue;
        const std::uint8_t* p = At(pe, at - kClockAddBack, kClockAddBack);
        if (!p) continue;
        for (int i = (int)kClockAddBack - 7; i >= 0; --i) {
            if (p[i] != 0x48 || p[i + 1] != 0x8B || p[i + 2] != 0x05) continue;
            std::int32_t rel; std::memcpy(&rel, p + i + 3, 4);
            const std::int64_t d = (std::int64_t)(at - kClockAddBack) + i + 7 + rel - g;
            if (d > 0 && d < rtx::sig::kClockMax) {
                if (off && off != (std::uint32_t)d) { why = "the clock reads name two places"; return 0; }
                off = (std::uint32_t)d;
            }
            break;
        }
    }
    if (!off) why = "no clock read of a known shape";
    return off;
}

// A component setter handler that is a wrapper: the callback it hands its dispatcher, else 0.
std::uint32_t WrapperCallback(const Pe& pe, std::uint32_t h) {
    using namespace rtx::sig;
    const std::uint8_t* p = At(pe, h, 0x40);
    if (!p) return 0;
    if (p[0] == 0x40) { ++h; ++p; }
    if (std::memcmp(p, kCcWrapHead, sizeof(kCcWrapHead)) || std::memcmp(p + kCcWrapMidAt, kCcWrapMid, sizeof(kCcWrapMid)) ||
        std::memcmp(p + kCcWrapTailAt, kCcWrapTail, sizeof(kCcWrapTail))) return 0;
    std::int32_t rel; std::memcpy(&rel, p + 25, 4);
    const std::int64_t cb = (std::int64_t)h + 29 + rel;
    if (cb < pe.textRva || cb >= (std::int64_t)pe.textRva + pe.textSize) return 0;
    return (std::uint32_t)cb;
}

// The functions the exe's unwind data names, start -> end. A call whose target starts one of them
// is a call; a byte that merely looks like one inside another instruction is passed over. The end
// bounds a rule's scan of the routine: what sits past it is another function, found only by where
// the linker put it. The compiler splits some functions into parts whose unwind data chains to a
// part before (UNW_FLAG_CHAININFO with the parent's entry after the unwind codes, or an entry that
// points at its parent's entry); a part that follows the function directly and chains to it is
// the same function, so its end is the function's end.
std::uint32_t ChainParent(const Pe& pe, std::uint32_t info) {
    if (info & 1) { const std::uint8_t* e = At(pe, info & ~1u, 4); std::uint32_t b = 0; if (e) std::memcpy(&b, e, 4); return b; }
    const std::uint8_t* u = At(pe, info, 4);
    if (!u || !((u[0] >> 3) & 4)) return 0;
    const std::uint32_t at = info + 4 + 2u * ((u[2] + 1u) & ~1u);   // past the unwind codes, kept to an even count
    const std::uint8_t* e = At(pe, at, 4);
    std::uint32_t b = 0; if (e) std::memcpy(&b, e, 4);
    return b;
}
std::map<std::uint32_t, std::uint32_t> FunctionRanges(const Pe& pe) {
    std::map<std::uint32_t, std::uint32_t> out;
    const std::uint8_t* p = pe.pdataSize ? At(pe, pe.pdataRva, pe.pdataSize) : nullptr;
    if (!p) return out;
    std::uint32_t lastBegin = 0, lastEnd = 0;
    std::vector<std::uint32_t> parts;   // where each part of the function being extended begins
    for (std::uint32_t i = 0; i + 12 <= pe.pdataSize; i += 12) {
        std::uint32_t begin, stop, info;
        std::memcpy(&begin, p + i, 4); std::memcpy(&stop, p + i + 4, 4); std::memcpy(&info, p + i + 8, 4);
        if (begin < pe.textRva || begin >= pe.textRva + pe.textSize || stop <= begin) continue;
        const std::uint32_t parent = ChainParent(pe, info);
        if (parent && lastEnd && begin == lastEnd && std::find(parts.begin(), parts.end(), parent) != parts.end()) {
            out[lastBegin] = stop; lastEnd = stop; parts.push_back(begin);
            continue;
        }
        out.emplace(begin, stop);
        lastBegin = begin; lastEnd = stop;
        parts.assign(1, begin);
    }
    return out;
}

// Where a routine ends, at most `limit` bytes from its start: its unwind data's end when it has
// one, else the first ret the linker's int3 padding follows. A small callback that saves no
// register has no unwind data, and the callback linked after it is not its code.
std::uint32_t RoutineEnd(const Pe& pe, std::uint32_t at, std::uint32_t limit, const std::map<std::uint32_t, std::uint32_t>& functions) {
    const std::uint32_t end = at + limit;
    if (const auto fe = functions.find(at); fe != functions.end()) return fe->second < end ? fe->second : end;
    const std::uint8_t* p = At(pe, at, limit);
    if (!p) return end;
    for (std::uint32_t i = 0; i + 1 < limit; ++i)
        if (p[i] == 0xC3 && p[i + 1] == 0xCC) return at + i + 1;
    return end;
}

// The routine the handler's `nth` direct call names (0-based, in address order, within the first
// 0x400 bytes of the handler and never past `end`), 0 when there is none.
std::uint32_t CallTarget(const Pe& pe, std::uint32_t at, std::uint32_t end, int nth, const std::map<std::uint32_t, std::uint32_t>& functions) {
    std::size_t len = 0x400;
    if (end > at && end - at < len) len = end - at;
    const std::uint8_t* p = At(pe, at, len);
    if (!p) return 0;
    int seen = 0;
    for (std::size_t i = 0; i + 5 <= len; ++i) {
        if (p[i] != 0xE8) continue;
        std::int32_t rel; std::memcpy(&rel, p + i + 1, 4);
        const std::int64_t t = (std::int64_t)at + (std::int64_t)i + 5 + rel;
        if (t < pe.textRva || t >= (std::int64_t)pe.textRva + pe.textSize || !functions.count((std::uint32_t)t)) continue;
        if (seen++ == nth) return (std::uint32_t)t;
    }
    return 0;
}

// The routine a handler hands over to: the last direct jump in its first 0x400 bytes (never past
// `end`) that lands on a function the exe's unwind data knows, 0 when there is none.
std::uint32_t TailTarget(const Pe& pe, std::uint32_t at, std::uint32_t end, const std::map<std::uint32_t, std::uint32_t>& functions) {
    std::size_t len = 0x400;
    if (end > at && end - at < len) len = end - at;
    const std::uint8_t* p = At(pe, at, len);
    if (!p) return 0;
    std::uint32_t last = 0;
    for (std::size_t i = 0; i + 5 <= len; ++i) {
        if (p[i] != 0xE9) continue;
        std::int32_t rel; std::memcpy(&rel, p + i + 1, 4);
        const std::int64_t t = (std::int64_t)at + (std::int64_t)i + 5 + rel;
        if (t < pe.textRva || t >= (std::int64_t)pe.textRva + pe.textSize || !functions.count((std::uint32_t)t)) continue;
        if ((std::uint32_t)t >= at && (std::uint32_t)t < at + len) continue;
        last = (std::uint32_t)t;
    }
    return last;
}

}  // namespace

bool ReadFile(const std::wstring& path, std::vector<std::uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (256ll << 20)) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0; std::size_t at = 0;
    while (at < out.size()) {
        if (!::ReadFile(h, out.data() + at, (DWORD)(out.size() - at), &got, nullptr) || !got) { CloseHandle(h); return false; }
        at += got;
    }
    CloseHandle(h);
    return true;
}

std::wstring FileKey(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return L"";
    wchar_t buf[64];
    _snwprintf_s(buf, _TRUNCATE, L"|%u|%u|%u", a.nFileSizeLow, a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime);
    return path + buf;
}

bool ParsePe(const std::vector<std::uint8_t>& f, Pe& pe) {
    if (f.size() < 0x200 || f[0] != 'M' || f[1] != 'Z') return false;
    std::uint32_t e_lfanew; std::memcpy(&e_lfanew, f.data() + 0x3C, 4);
    if ((std::uint64_t)e_lfanew + 0x108 > f.size() || std::memcmp(f.data() + e_lfanew, "PE\0\0", 4) != 0) return false;
    const std::uint8_t* nt = f.data() + e_lfanew;
    std::uint16_t nsec; std::memcpy(&nsec, nt + 6, 2);
    std::memcpy(&pe.stamp, nt + 8, 4);
    std::uint16_t optSize; std::memcpy(&optSize, nt + 20, 2);
    const std::uint8_t* opt = nt + 24;
    std::uint16_t magic; std::memcpy(&magic, opt, 2);
    if (magic != 0x20B) return false;
    std::memcpy(&pe.imageBase, opt + 24, 8);
    std::memcpy(&pe.sizeOfImage, opt + 56, 4);
    std::memcpy(&pe.importRva, opt + 112 + 8, 4); std::memcpy(&pe.importSize, opt + 112 + 12, 4);
    std::memcpy(&pe.pdataRva, opt + 112 + 24, 4); std::memcpy(&pe.pdataSize, opt + 112 + 28, 4);
    const std::uint8_t* sec = nt + 24 + optSize;
    bool text = false;
    pe.sections.clear();
    for (unsigned i = 0; i < nsec; ++i, sec += 40) {
        if ((const std::uint8_t*)(sec + 40) > f.data() + f.size()) return false;
        Section s;
        char nm[9] = {}; std::memcpy(nm, sec, 8); s.name = nm;
        std::memcpy(&s.vsize, sec + 8, 4); std::memcpy(&s.rva, sec + 12, 4);
        std::memcpy(&s.rawSize, sec + 16, 4); std::memcpy(&s.raw, sec + 20, 4);
        std::memcpy(&s.flags, sec + 36, 4);
        if ((std::uint64_t)s.raw + s.rawSize > f.size()) s.rawSize = s.raw < f.size() ? (std::uint32_t)(f.size() - s.raw) : 0;
        pe.sections.push_back(s);
        if (!text && s.name == ".text") {
            pe.textRva = s.rva; pe.textRaw = s.raw;
            pe.textSize = s.vsize > s.rawSize ? s.rawSize : s.vsize;
            text = true;
        }
    }
    pe.base = f.data(); pe.size = f.size();
    return text;
}

const Section* SectionOf(const Pe& pe, std::uint32_t rva) {
    for (const auto& s : pe.sections)
        if (rva >= s.rva && rva < s.rva + (s.vsize > s.rawSize ? s.vsize : s.rawSize)) return &s;
    return nullptr;
}

const std::uint8_t* At(const Pe& pe, std::uint32_t rva, std::size_t n) {
    const Section* s = SectionOf(pe, rva);
    if (!s) return nullptr;
    const std::uint32_t off = rva - s->rva;
    if ((std::uint64_t)off + n > s->rawSize) return nullptr;
    return pe.base + s->raw + off;
}

// Every registered handler by scrambled number: mov r8w, imm16 ; lea rdx, [rip+rel32]. The
// registrar is the one routine holding thousands of these; anything else matching the two
// instructions by chance is drowned by the requirement that the numbers form one dense run.
bool Handlers(const Pe& pe, std::map<std::uint32_t, std::uint32_t>& outByOp /* op -> rva */) {
    const std::uint8_t* t = pe.base + pe.textRaw;
    for (std::size_t i = 0; i + 12 <= pe.textSize; ++i) {
        if (t[i] != 0x66 || t[i + 1] != 0x41 || t[i + 2] != 0xB8 || t[i + 5] != 0x48 || t[i + 6] != 0x8D || t[i + 7] != 0x15) continue;
        std::uint16_t op; std::memcpy(&op, t + i + 3, 2);
        std::int32_t rel; std::memcpy(&rel, t + i + 8, 4);
        const std::int64_t rva = (std::int64_t)pe.textRva + (std::int64_t)i + 12 + rel;
        if (rva < pe.textRva || rva >= (std::int64_t)pe.textRva + pe.textSize) continue;
        auto it = outByOp.find(op);
        if (it != outByOp.end() && it->second != (std::uint32_t)rva) return false;   // the same number twice with different handlers: not the registrar
        outByOp[op] = (std::uint32_t)rva;
    }
    if (outByOp.size() < 1500) return false;
    // dense: the numbers run 1..N with few gaps
    std::uint32_t maxOp = outByOp.rbegin()->first;
    return outByOp.size() * 10 >= (std::size_t)maxOp * 9;
}

// The registrar passes each operation's operand width beside its number, in r9b just before:
// mov r9b,1 for a four-byte operand, mov r9b,0 / xor r9d,r9d for one byte.
std::vector<std::uint8_t> ScriptOperandWidths(const Pe& pe) {
    std::vector<std::uint8_t> out;
    const std::uint8_t* t = pe.base + pe.textRaw;
    std::size_t found = 0, open = 0;
    for (std::size_t i = 24; i + 12 <= pe.textSize; ++i) {
        if (t[i] != 0x66 || t[i + 1] != 0x41 || t[i + 2] != 0xB8 || t[i + 5] != 0x48 || t[i + 6] != 0x8D || t[i + 7] != 0x15) continue;
        std::uint16_t op; std::memcpy(&op, t + i + 3, 2);
        int w = 0;
        for (std::size_t j = i - 1; j + 24 > i && !w; --j) {
            if (t[j] == 0x41 && t[j + 1] == 0xB1) w = t[j + 2] ? 4 : 1;
            else if (t[j] == 0x45 && (t[j + 1] == 0x33 || t[j + 1] == 0x32) && t[j + 2] == 0xC9) w = 1;
        }
        if (!w) { ++open; continue; }
        if (op >= out.size()) out.resize((std::size_t)op + 1, 0);
        if (out[op] && out[op] != w) return {};   // one number, two widths: not the registrar
        out[op] = (std::uint8_t)w;
        ++found;
    }
    if (found < 1500 || open * 100 > found) return {};
    return out;
}

std::uint32_t OverheadFromCode(const Pe& pe) {
    const std::uint8_t* t = pe.base + pe.textRaw;
    const std::size_t n = pe.textSize;
    constexpr std::size_t kLookBack = 0x80;
    std::uint32_t found = 0;
    for (std::size_t i = kLookBack; i + 7 <= n; ++i) {
        // imul r64, r64, 0x1B0
        if ((t[i] & 0xFA) != 0x48 || t[i + 1] != 0x69 || (t[i + 2] & 0xC0) != 0xC0) continue;
        std::uint32_t imm; std::memcpy(&imm, t + i + 3, 4);
        if (imm != 0x1B0) continue;
        // mov r64,[r64+disp32] in the stretch before it
        for (std::size_t j = i - kLookBack; j < i; ++j) {
            if ((t[j] & 0xFA) != 0x48 || t[j + 1] != 0x8B || (t[j + 2] & 0xC0) != 0x80 || (t[j + 2] & 7) == 4) continue;
            std::uint32_t disp; std::memcpy(&disp, t + j + 3, 4);
            if (disp < 0x400 || disp > 0x3000) continue;
            if (found && found != disp) return 0;
            found = disp;
        }
    }
    return found;
}

ArrowSite ArrowSiteFromCode(const Pe& pe) {
    ArrowSite a;
    const int* pat = rtx::sig::kArrowFrame;
    const std::size_t len = sizeof(rtx::sig::kArrowFrame) / sizeof(int);
    const std::uint8_t* t = pe.base + pe.textRaw;
    const std::uint8_t* hit = nullptr;
    for (std::size_t i = 0; i + len + 0x20 <= pe.textSize; ++i) {
        std::size_t k = 0;
        for (; k < len; ++k) if (pat[k] >= 0 && t[i + k] != (std::uint8_t)pat[k]) break;
        if (k != len) continue;
        if (hit) return a;   // twice: not the site
        hit = t + i;
    }
    if (!hit) return a;
    std::memcpy(&a.arrow, hit + rtx::sig::kArrowFrameArrow, 4);
    std::memcpy(&a.trail, hit + rtx::sig::kArrowFrameTrail, 4);
    a.slot = rtx::sig::ArrowSlotSize(hit);
    a.ok = a.arrow >= 0x18000 && a.arrow < 0x60000 && a.trail >= 0x18000 && a.trail < 0x60000;
    // the message routine: its signature sits a little into it, the records are filled further on
    const int* mp = rtx::sig::kArrowMessage;
    const std::size_t ml = sizeof(rtx::sig::kArrowMessage) / sizeof(int);
    const std::uint8_t* msg = nullptr;
    for (std::size_t i = 0x40; i + ml + 0x600 <= pe.textSize; ++i) {
        std::size_t k = 0;
        for (; k < ml; ++k) if (mp[k] >= 0 && t[i + k] != (std::uint8_t)mp[k]) break;
        if (k != ml) continue;
        if (msg) { msg = nullptr; break; }   // twice: not the routine
        msg = t + i;
    }
    if (msg && !rtx::sig::ArrowRequests(msg - 0x40, 0x640, a.requests, a.requestSize)) a.requests = a.requestSize = 0;
    return a;
}

// The exporter's placeholders (unk11190, UNKNOWN_COMMAND_500, CHATCAT_UNK11187): numbered in sequence
// per export, so one operation more or less renumbers every one after it, and the same label names
// another handler in the next export.
static bool Placeholder(const std::string& n) {
    const auto digits_from = [&](std::size_t at) {
        if (at >= n.size()) return false;
        for (std::size_t i = at; i < n.size(); ++i) if (n[i] < '0' || n[i] > '9') return false;
        return true;
    };
    if (n.rfind("unk", 0) == 0 && digits_from(3)) return true;
    if (n.rfind("UNKNOWN_COMMAND_", 0) == 0 && digits_from(16)) return true;
    const std::size_t k = n.rfind("UNKNOWN");
    if (k != std::string::npos && digits_from(k + 7)) return true;
    const std::size_t u = n.rfind("UNK");
    return u != std::string::npos && digits_from(u + 3);
}

// name -> scrambled number, from the launcher's export: [{"op":N,"id":..,"name":"X"},...]
bool OpTable(const std::wstring& path, std::map<std::string, std::uint32_t>& out) {
    std::vector<std::uint8_t> f;
    if (!ReadFile(path, f)) return false;
    std::string s(f.begin(), f.end());
    std::size_t at = 0;
    while ((at = s.find("\"op\":", at)) != std::string::npos) {
        at += 5;
        const std::uint32_t op = (std::uint32_t)std::strtoul(s.c_str() + at, nullptr, 10);
        const std::size_t end = s.find('}', at);
        if (end == std::string::npos) break;
        const std::size_t nm = s.find("\"name\":\"", at);
        if (nm != std::string::npos && nm < end) {
            const std::size_t q = s.find('"', nm + 8);
            if (q != std::string::npos && q < end) out[s.substr(nm + 8, q - nm - 8)] = op;
        }
        at = end;
    }
    return out.size() > 500;
}

std::string ExeBuild(const std::wstring& path) { return ExeBuildImpl(path); }

std::vector<std::uint32_t> HandlersNaming(const Pe& pe, const std::map<std::uint32_t, std::uint32_t>& byOp, const char* text) {
    std::vector<std::uint32_t> out;
    const std::size_t tl = std::strlen(text);
    std::uint32_t str = 0;
    for (const auto& s : pe.sections) {
        if (s.name != ".rdata") continue;
        const std::uint8_t* b = pe.base + s.raw;
        for (std::size_t i = 0; i + tl + 1 <= s.rawSize; ++i) {
            if (b[i] != (std::uint8_t)text[0] || std::memcmp(b + i, text, tl) != 0 || b[i + tl] != 0) continue;
            std::size_t st = i;
            while (st > 0 && b[st - 1] != 0) --st;                 // the whole string ends in the text
            if (str) return out;                                   // more than one: not checkable
            str = s.rva + (std::uint32_t)st;
        }
    }
    if (!str) return out;
    std::map<std::uint32_t, std::uint32_t> seen;
    for (const auto& kv : byOp) {
        const std::uint8_t* h = At(pe, kv.second, 0x400);
        if (!h) continue;
        for (std::size_t i = 0; i + 7 <= 0x400; ++i) {
            if ((h[i] == 0x48 || h[i] == 0x4C) && h[i + 1] == 0x8D && (h[i + 2] & 0xC7) == 0x05) {
                std::int32_t rel; std::memcpy(&rel, h + i + 3, 4);
                if ((std::int64_t)kv.second + (std::int64_t)i + 7 + rel == (std::int64_t)str) { out.push_back(kv.first); break; }
            }
        }
    }
    return out;
}

// ---- read paths ----
namespace {
struct BuildPaths {
    std::string label;
    std::map<std::string, std::vector<std::string>> pushes;   // name -> "int0 <chain>" lines, chains only
    std::map<std::string, std::set<std::string>> reads;       // name -> chains of every root read
    // name -> every chain the operation touches, tagged by where: "int0 <chain>" a result, "int0~ <chain>"
    // a read inside a result's value, "r <chain>" an address it reads (any origin)
    std::map<std::string, std::set<std::string>> spots;
    std::map<std::string, std::uint32_t> ops;
    int handlers = 0, resolved = 0;
    std::map<std::uint16_t, int> unknown;   // instructions the trace met and does not follow, by opcode
    rtx::paths::StackDef stacks[rtx::paths::kStacks] = {};   // the script stacks as the handlers use them
    int stackVotes[rtx::paths::kStacks] = { 0, 0, 0 };
};
bool PathsOfData(const std::vector<std::uint8_t>& f, const Pe& pe, const std::map<std::uint32_t, std::uint32_t>& handlers,
                 const std::map<std::uint32_t, std::string>& names, BuildPaths& out, std::string* full) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "stamp %08x", pe.stamp);
    out.label = buf;
    rtx::paths::Atlas at;
    rtx::paths::Build(f.data(), f.size(), handlers, at);
    out.handlers = (int)handlers.size();
    out.unknown = at.unknown;
    for (int k = 0; k < rtx::paths::kStacks; ++k) { out.stacks[k] = at.stacks[k]; out.stackVotes[k] = at.stackVotes[k]; }
    for (const auto& kv : at.byOp) {
        const auto nm = names.find(kv.first);
        const std::string name = nm != names.end() ? nm->second : "op" + std::to_string(kv.first);
        out.ops[name] = kv.first;
        const rtx::paths::Result& r = kv.second;
        bool all = !r.pushes.empty();
        for (const auto& p : r.pushes) {
            for (const rtx::paths::Lin& v : p.second) {
                const bool unknown = at.pool.HasUnknown(v);
                if (unknown) all = false;
                rtx::paths::Chain c;
                const std::string slot = std::string(rtx::paths::kStackDefs[p.first.first].name) + std::to_string(p.first.second);
                if (rtx::paths::ChainOf(at.pool, v, c) && c.origin == rtx::paths::A::Root) out.pushes[name].push_back(slot + " " + rtx::paths::ChainText(c));
                if (rtx::paths::ChainOf(at.pool, v, c)) out.spots[name].insert(slot + " " + rtx::paths::ChainText(c));
                std::vector<rtx::paths::Lin> inner;
                rtx::paths::LoadsIn(at.pool, v, inner);
                for (const rtx::paths::Lin& l : inner)
                    if (rtx::paths::ChainOf(at.pool, l, c)) out.spots[name].insert(slot + "~ " + rtx::paths::ChainText(c));
                if (full) *full += name + "\t" + std::to_string(kv.first) + "\t" + slot + "\t" + at.pool.Text(v) + "\n";
            }
        }
        if (all) ++out.resolved;
        std::set<std::string> setRows;
        for (const auto& st : r.sets) {
            rtx::paths::Chain c;
            const bool chained = rtx::paths::ChainOf(at.pool, st.first, c, true);
            // what an operation writes outside its own frame: a field of something it reached
            if (!chained) continue;
            out.spots[name].insert("w " + rtx::paths::ChainText(c));
            if (full) {
                const std::string row = name + "\t" + std::to_string(kv.first) + "\tset\t" + rtx::paths::ChainText(c) + " = " + at.pool.Text(st.second) + "\n";
                if (setRows.insert(row).second) *full += row;
            }
        }
        for (const rtx::paths::Lin& a : r.reads) {
            rtx::paths::Chain c;
            if (rtx::paths::ChainOf(at.pool, a, c, true) && c.origin == rtx::paths::A::Root) out.reads[name].insert(rtx::paths::ChainText(c));
            if (rtx::paths::ChainOf(at.pool, a, c, true)) out.spots[name].insert("r " + rtx::paths::ChainText(c));
        }
        auto pv = out.pushes.find(name);
        if (pv != out.pushes.end()) {
            std::sort(pv->second.begin(), pv->second.end());
            pv->second.erase(std::unique(pv->second.begin(), pv->second.end()), pv->second.end());
        }
    }
    return true;
}
// "ROOT +0x19930 +0x72e8 :4" -> its steps as text, for comparing step by step
bool PathsOf(const std::wstring& exePath, BuildPaths& out, std::string* full) {
    std::vector<std::uint8_t> f; Pe pe{};
    std::map<std::uint32_t, std::uint32_t> handlers;
    if (!ReadFile(exePath, f) || !ParsePe(f, pe) || !Handlers(pe, handlers)) return false;
    std::vector<ExeOpName> labels;
    std::map<std::uint32_t, std::string> names;
    for (const ExeOpName& n : ExeOpNames(exePath, &labels)) names[n.op] = n.name;
    for (const ExeOpName& n : labels) if (!names.count(n.op)) names[n.op] = n.name;
    return PathsOfData(f, pe, handlers, names, out, full);
}
std::vector<std::string> StepsOf(const std::string& chain) {
    std::vector<std::string> v; std::istringstream in(chain); std::string w;
    while (in >> w) v.push_back(w);
    return v;
}
}  // namespace

namespace {
// Root offsets of the reference build placed in another build: old -> new for every field an operation
// of both builds reads, then any offset by the fields around it.
struct Layout {
    std::map<std::int64_t, std::int64_t> shift;   // accepted anchors: old field -> new - old
    int strong = 0, weak = 0, dropped = 0;
    bool Map(std::int64_t q, std::int64_t& out, std::string* why = nullptr) const {
        if (shift.empty()) { if (why) *why = "no anchors"; return false; }
        auto hi = shift.lower_bound(q);
        if (hi != shift.end() && hi->first == q) { out = q + hi->second; if (why) *why = "read by an operation"; return true; }
        if (hi == shift.begin() || hi == shift.end()) { if (why) *why = "outside the anchored fields"; return false; }
        auto lo = std::prev(hi);
        if (lo->second != hi->second) {
            if (why) { char b[120]; std::snprintf(b, sizeof(b), "an insertion between 0x%llx and 0x%llx", (unsigned long long)lo->first, (unsigned long long)hi->first); *why = b; }
            return false;
        }
        out = q + lo->second;
        if (why) { char b[120]; std::snprintf(b, sizeof(b), "between 0x%llx and 0x%llx, both %+lld", (unsigned long long)lo->first, (unsigned long long)hi->first, (long long)lo->second); *why = b; }
        return true;
    }
};
// The fields of one structure in two builds, keyed by the reference build's path to the structure:
// "ROOT" for the root's own fields, "ROOT +0x19930" for those of the structure root+0x19930 points to.
using Layouts = std::map<std::string, Layout>;
// A chain's steps: the origin, then each displacement as written ("+0x10[i*0x18]"); the result slot
// and the size are left out.
std::vector<std::string> PathSteps(const std::string& chain) {
    std::vector<std::string> v = StepsOf(chain);
    if (!v.empty() && v[0] != "ROOT" && v[0] != "ST" && v[0] != "G" && v[0] != "CREF" && v[0] != "CTX") v.erase(v.begin());
    if (!v.empty() && v.back()[0] == ':') v.pop_back();
    return v;
}
std::int64_t StepOff(const std::string& t) { return std::strtoll(t.c_str() + 1, nullptr, 16); }
std::string StepStride(const std::string& t) { const auto i = t.find('['); return i == std::string::npos ? std::string() : t.substr(i); }
// The last build this PC ran where every rule found its field: its read paths and the values the rules
// found. The next build is compared with it, so a rule an update breaks is filled in from the layout.
// Where a rule's value sits in what its operation reads: the result slot, how many steps the chain
// has, which step, and whether the value is that step's displacement or its element stride.
// `rank` of `count`: its order among the chains that differ from it only at that step (the fields of one
// structure an operation reads side by side); an update keeps the order of fields.
struct PathSpot { std::string op, slot; int steps = 0, at = 0; bool stride = false; std::string chain; int rank = 0, count = 0; };
struct Learned {
    std::string label;
    std::map<std::string, std::uint32_t> values;
    std::map<std::string, std::vector<PathSpot>> spots;
    std::map<std::string, std::vector<std::string>> push;
    std::map<std::string, std::set<std::string>> read;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> members;   // the root's members in the order the game makes them: field, size
};
std::wstring g_learnedAt;    // FillTest keeps its remembered build in a file of its own
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_members;   // this build's root members (field, size), when its interface was read
bool g_blankRules = false;   // FillTest: every rule result is dropped before the paths place them
std::vector<std::pair<std::string, std::uint32_t>> g_blanked;   // what the rules had found, by name
std::wstring LearnedPath() {
    if (!g_learnedAt.empty()) return g_learnedAt;
    wchar_t up[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH)) return {};
    return std::wstring(up) + L"\\RuneToolsX\\paths-last.txt";
}
bool LoadLearned(Learned& L) {
    const std::wstring path = LearnedPath();
    std::vector<std::uint8_t> f;
    if (path.empty() || !ReadFile(path, f)) return false;
    std::istringstream in(std::string(f.begin(), f.end()));
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const std::string kind = line.substr(0, t1);
        const auto t2 = line.find('\t', t1 + 1);
        const std::string a = line.substr(t1 + 1, t2 == std::string::npos ? std::string::npos : t2 - t1 - 1);
        const std::string b = t2 == std::string::npos ? std::string() : line.substr(t2 + 1);
        if (kind == "build") L.label = a;
        else if (kind == "v") L.values[a] = (std::uint32_t)std::strtoul(b.c_str(), nullptr, 16);
        else if (kind == "p") L.push[a].push_back(b);
        else if (kind == "r") L.read[a].insert(b);
        else if (kind == "m") L.members.push_back({ (std::uint32_t)std::strtoul(a.c_str(), nullptr, 16), (std::uint32_t)std::strtoul(b.c_str(), nullptr, 16) });
        else if (kind == "q") {
            std::istringstream q(b);
            PathSpot sp; std::string stride;
            const auto tab = b.find('\t');
            if (tab != std::string::npos) sp.chain = b.substr(tab + 1);
            if (q >> sp.op >> sp.slot >> sp.steps >> sp.at >> stride >> sp.rank >> sp.count) { sp.stride = stride.rfind("s", 0) == 0; L.spots[a].push_back(sp); }
        }
    }
    return !L.label.empty() && !L.values.empty() && !L.push.empty();
}
std::int64_t StrideOf(const std::string& t) {
    const auto i = t.find("[i*");
    return i == std::string::npos ? -1 : std::strtoll(t.c_str() + i + 3, nullptr, 16);
}
// The chains of `op` that differ from `t` at most at step `at`, ordered by that step.
std::vector<std::vector<std::string>> Siblings(const BuildPaths& b, const std::string& op, const std::vector<std::string>& t, int at, bool stride) {
    std::vector<std::vector<std::string>> out;
    auto it = b.spots.find(op);
    if (it == b.spots.end()) return out;
    for (const std::string& c : it->second) {
        auto u = StepsOf(c);
        if (u.size() != t.size() || u[at][0] != '+') continue;
        bool same = true;
        for (std::size_t i = 0; same && i < u.size(); ++i) if ((int)i != at && u[i] != t[i]) same = false;
        if (same) out.push_back(std::move(u));
    }
    std::sort(out.begin(), out.end(), [&](const auto& x, const auto& y) {
        return stride ? StrideOf(x[at]) < StrideOf(y[at]) : StepOff(x[at]) < StepOff(y[at]);
    });
    return out;
}
// Every place `value` sits in the chains `op` touches: a step's displacement or its stride.
std::vector<PathSpot> SpotsOf(const BuildPaths& b, const std::string& op, std::uint32_t value) {
    std::vector<PathSpot> out;
    auto it = b.spots.find(op);
    if (it == b.spots.end()) return out;
    for (const std::string& c : it->second) {
        const auto t = StepsOf(c);
        for (std::size_t i = 2; i < t.size(); ++i) {
            if (t[i][0] != '+') continue;
            for (const bool stride : { false, true }) {
                if (stride ? StrideOf(t[i]) != (std::int64_t)value : StepOff(t[i]) != value) continue;
                PathSpot sp{ op, t[0], (int)t.size(), (int)i, stride, c };
                const auto sib = Siblings(b, op, t, (int)i, stride);
                sp.count = (int)sib.size();
                for (std::size_t k = 0; k < sib.size(); ++k) if (sib[k] == t) sp.rank = (int)k;
                out.push_back(sp);
            }
        }
    }
    return out;
}
void SaveLearned(const BuildPaths& cur, const std::map<std::string, std::uint32_t>& values, const std::vector<Found>& found) {
    const std::wstring path = LearnedPath();
    if (path.empty()) return;
    std::string o = "build\t" + cur.label + "\n";
    char v[32];
    for (const auto& kv : values) { std::snprintf(v, sizeof(v), "%X", kv.second); o += "v\t" + kv.first + "\t" + v + "\n"; }
    for (const Found& fd : found) {
        if (!fd.found || !fd.op) continue;
        // a value the paths filled in is learned from the operation that read it
        std::string op = fd.op;
        if (op.rfind("paths (", 0) == 0 && op.size() > 8) op = op.substr(7, op.size() - 8);
        for (const PathSpot& sp : SpotsOf(cur, op, fd.found))
            o += "q\t" + std::string(fd.name) + "\t" + sp.op + " " + sp.slot + " " + std::to_string(sp.steps) + " " + std::to_string(sp.at) + (sp.stride ? " s " : " d ") + std::to_string(sp.rank) + " " + std::to_string(sp.count) + "\t" + sp.chain + "\n";
    }
    for (const auto& m : g_members) { char mb[48]; std::snprintf(mb, sizeof(mb), "m\t%X\t%X\n", m.first, m.second); o += mb; }
    for (const auto& kv : cur.pushes) for (const auto& c : kv.second) o += "p\t" + kv.first + "\t" + c + "\n";
    for (const auto& kv : cur.reads) for (const auto& c : kv.second) if (StepsOf(c).size() <= 4) o += "r\t" + kv.first + "\t" + c + "\n";
    const std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId());
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!f) return; f << o; }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
}
Layouts LayoutsFrom(const BuildPaths& cur, const Learned& ref) {
    const auto& refPush = ref.push;
    const auto& refRead = ref.read;
    // votes: structure -> old field -> new field
    std::map<std::string, std::map<std::int64_t, std::map<std::int64_t, int>>> strong, weak;
    // two chains of one shape: every step a field of the structure the steps before it lead to
    auto pair = [](const std::vector<std::string>& x, const std::vector<std::string>& y, std::map<std::string, std::map<std::int64_t, std::map<std::int64_t, int>>>& votes) {
        if (x.size() != y.size() || x.size() < 2 || x[0] != y[0] || x[0] == "G") return;
        std::string prefix = x[0];
        for (std::size_t s = 1; s < x.size(); ++s) {
            if (x[s][0] == '(' || y[s][0] == '(') {   // a lookup: no field of its own, the structure after it is another
                if (x[s] != y[s]) return;
                prefix += " " + x[s];
                continue;
            }
            if (StepStride(x[s]) != StepStride(y[s])) return;
            ++votes[prefix][StepOff(x[s])][StepOff(y[s])];
            prefix += " " + x[s];
        }
    };
    for (const auto& kv : refPush) {
        auto it = cur.pushes.find(kv.first);
        if (it == cur.pushes.end() || it->second.size() != kv.second.size()) continue;
        for (std::size_t k = 0; k < kv.second.size(); ++k) {
            const auto x = StepsOf(kv.second[k]), y = StepsOf(it->second[k]);
            if (x.empty() || y.empty() || x[0] != y[0]) continue;   // the same result slot
            pair(PathSteps(kv.second[k]), PathSteps(it->second[k]), strong);
        }
    }
    // reads carry no slot to pair by: an operation's reads of one depth pair in order, when it has as
    // many in both builds (an insertion keeps the order of fields)
    for (const auto& kv : refRead) {
        auto it = cur.reads.find(kv.first);
        if (it == cur.reads.end()) continue;
        std::map<std::size_t, std::vector<std::vector<std::string>>> xs, ys;
        for (const auto& c : kv.second) { auto st = PathSteps(c); xs[st.size()].push_back(st); }
        for (const auto& c : it->second) { auto st = PathSteps(c); if (st.size() <= 3) ys[st.size()].push_back(st); }
        auto order = [](std::vector<std::vector<std::string>>& v) {
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
                for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) {
                    if (a[i] == b[i]) continue;
                    if (i == 0) return a[i] < b[i];
                    return StepOff(a[i]) < StepOff(b[i]);
                }
                return a.size() < b.size();
            });
        };
        for (auto& d : xs) {
            auto y = ys.find(d.first);
            if (y == ys.end() || y->second.size() != d.second.size()) continue;
            order(d.second); order(y->second);
            for (std::size_t k = 0; k < d.second.size(); ++k) pair(d.second[k], y->second[k], weak);
        }
    }
    auto pick = [](const std::map<std::int64_t, int>& m, int& support, int& total) {
        std::int64_t at = -1; support = 0; total = 0;
        for (const auto& c : m) { total += c.second; if (c.second > support) { support = c.second; at = c.first; } }
        return at;
    };
    std::set<std::string> structs;
    for (const auto& kv : strong) structs.insert(kv.first);
    for (const auto& kv : weak) structs.insert(kv.first);
    Layouts out;
    for (const std::string& st : structs) {
        std::map<std::int64_t, std::pair<std::int64_t, bool>> cand;   // old -> (shift, strong)
    std::map<std::int64_t, int> support;
        auto sv = strong.find(st);
        if (sv != strong.end())
            for (const auto& kv : sv->second) {
                int sup, tot; const std::int64_t to = pick(kv.second, sup, tot);
                if (sup * 4 >= tot * 3) { cand[kv.first] = { to - kv.first, true }; support[kv.first] = sup; }
            }
        auto wv = weak.find(st);
        if (wv != weak.end())
            for (const auto& kv : wv->second) {
                if (cand.count(kv.first)) continue;
                int sup, tot; const std::int64_t to = pick(kv.second, sup, tot);
                if (sup >= 2 && sup * 4 >= tot * 3) { cand[kv.first] = { to - kv.first, false }; support[kv.first] = sup; }
            }
        // a weak anchor whose shift neither neighbour shares, while the two agree, is a pairing error
        Layout L;
        std::vector<std::pair<std::int64_t, std::pair<std::int64_t, bool>>> v(cand.begin(), cand.end());
        for (std::size_t k = 0; k < v.size(); ++k) {
            const bool lone = k > 0 && k + 1 < v.size() && v[k - 1].second.first == v[k + 1].second.first && v[k].second.first != v[k - 1].second.first;
            // a weak one is a pairing error; a result one is too when few operations vouch for it (an
            // operation whose code changed between the builds reads something else under the same name)
            if (lone && (!v[k].second.second || support[v[k].first] < 3)) { ++L.dropped; continue; }
            L.shift[v[k].first] = v[k].second.first;
            (v[k].second.second ? L.strong : L.weak)++;
        }
        if (!L.shift.empty()) out[st] = std::move(L);
    }
    return out;
}
// A remembered chain in this build's terms: every step but `at` placed by the layout of the structure it
// is a field of, where the layouts know it (the prefix keys are the remembered build's).
std::vector<std::string> Translate(std::vector<std::string> t, int at, const Layouts& layouts, bool* atPlaced = nullptr) {
    if (atPlaced) *atPlaced = false;
    std::string prefix = t.size() > 1 ? t[1] : std::string();
    const std::vector<std::string> orig = t;
    for (std::size_t i = 2; i < t.size(); ++i) {
        if (t[i][0] == '(') { prefix += " " + orig[i]; continue; }
        if (t[i][0] != '+') break;
        if ((int)i != at || atPlaced) {
            auto L = layouts.find(prefix);
            std::int64_t to = 0;
            if (L != layouts.end() && L->second.Map(StepOff(orig[i]), to)) {
                char b[40]; std::snprintf(b, sizeof(b), "+0x%llx", (unsigned long long)to);
                t[i] = b + StepStride(orig[i]);
                if ((int)i == at && atPlaced) *atPlaced = true;
            }
        }
        prefix += " " + orig[i];
    }
    return t;
}
// What the spots read in this build: the remembered chain itself when it is still there; else, of the
// chains that differ from it only at its step, the one of the same rank when there are as many as before.
// Spots that cannot tell are left out; those that can must agree.
bool ReadSpots(const BuildPaths& b, const std::vector<PathSpot>& spots, const Layouts& layouts, std::uint32_t& value) {
    std::set<std::int64_t> seen;
    for (const PathSpot& sp : spots) {
        const auto was = Translate(StepsOf(sp.chain), sp.at, layouts);
        if ((int)was.size() != sp.steps || sp.at >= sp.steps) continue;
        const auto sib = Siblings(b, sp.op, was, sp.at, sp.stride);
        const std::vector<std::string>* pick = nullptr;
        bool placed = false;
        const auto moved = sp.stride ? was : Translate(StepsOf(sp.chain), sp.at, layouts, &placed);
        if (placed) for (const auto& u : sib) if (u == moved) pick = &u;
        if (!pick) for (const auto& u : sib) if (u == was) pick = &u;
        if (!pick && (int)sib.size() == sp.count && sp.rank < (int)sib.size()) pick = &sib[sp.rank];
        if (!pick) continue;
        const std::int64_t v = sp.stride ? StrideOf((*pick)[sp.at]) : StepOff((*pick)[sp.at]);
        if (v > 0 && v <= 0xFFFFFFFFll) seen.insert(v);
    }
    if (seen.size() != 1) return false;
    value = (std::uint32_t)*seen.begin();
    return true;
}
std::deque<std::string> g_layoutNames;
Layouts g_layouts;   // of the last run, under g_mu
std::string g_layoutRef;
std::vector<std::string> g_layoutNotes;
// a structure's fields as runs of one shift: "0x0..0x19848 +0, 0x19850..0x198e8 +8"
std::string ShiftRuns(const Layout& L) {
    std::string o; std::int64_t from = 0, last = 0, sh = 0; bool open = false;
    auto close = [&]() {
        char b[96]; std::snprintf(b, sizeof(b), "%s0x%llx..0x%llx %+lld", o.empty() ? "" : ", ", (unsigned long long)from, (unsigned long long)last, (long long)sh);
        o += b;
    };
    for (const auto& kv : L.shift) {
        if (open && kv.second == sh) { last = kv.first; continue; }
        if (open) close();
        from = last = kv.first; sh = kv.second; open = true;
    }
    if (open) close();
    return o;
}
}  // namespace

static const std::vector<Found>& RunLocked(const std::wstring& exePath, const std::wstring& opcodesJson, bool needLabel) {
    // the build label the launcher keeps beside the table
    const std::size_t slash = opcodesJson.find_last_of(L"\\/");
    const std::wstring buildTxt = (slash == std::wstring::npos ? std::wstring() : opcodesJson.substr(0, slash + 1)) + L"client_version.txt";
    const std::wstring key = FileKey(exePath) + L"#" + FileKey(opcodesJson) + L"#" + FileKey(buildTxt) + (needLabel ? L"" : L"#nolabel");
    if (!g_cache.key.empty() && g_cache.key == key) return g_cache.found;
    g_cache = Cache{}; g_cache.key = key;
    std::ostringstream rep;
    std::vector<std::uint8_t> f; Pe pe{};
    std::map<std::uint32_t, std::uint32_t> handlers; std::map<std::string, std::uint32_t> ops;
    std::string clockLine;
    auto give_up = [&](const std::string& why) -> const std::vector<Found>& {
        g_cache.why = why;
        g_cache.report = "calibrate: " + why + "\n" + clockLine;
        return g_cache.found;
    };
    if (!ReadFile(exePath, f) || !ParsePe(f, pe)) return give_up("client exe not readable");
    g_cache.table.exeStamp = pe.stamp;
    {   // the engine clock comes from code, not from the operation table
        std::string why;
        Found fd{ "kEngineClock", 0, EngineClock(pe, why), "engine clock reads", Outcome::NotFound };
        fd.status = fd.found ? Outcome::Found : Outcome::NotFound;
        char line[160];
        if (fd.found) std::snprintf(line, sizeof(line), "  kEngineClock: root global + 0x%X (from engine clock reads)\n", fd.found);
        else std::snprintf(line, sizeof(line), "  kEngineClock: not found (%s)\n", why.c_str());
        clockLine = line;
        g_cache.found.push_back(fd);
    }
    if (!Handlers(pe, handlers)) return give_up("operation registrar not recognised");
    g_cache.table.handlers = (int)handlers.size();
    // the names the handlers earn by their own code
    rtx::opprints::Named byCode;
    {
        rtx::opprints::Image im;
        if (rtx::opprints::Open(f.data(), f.size(), false, im)) {
            rtx::opprints::Prints pr;
            rtx::opprints::Take(im, handlers, pr);
            rtx::opprints::Resolve(pr, rtx::opprints::kRefs, rtx::opprints::kRefCount, byCode);
        }
    }
    g_cache.table.fromCode = (int)byCode.byName.size();
    // The handlers that name themselves, against a set of names: the first disagreement, or empty.
    auto spot_fail = [&](const std::map<std::string, std::uint32_t>& names, std::vector<SpotCheck>* keep) {
        std::string fail;
        for (const Spot& sp : kSpots) {
            SpotCheck sc; sc.text = sp.text; sc.op = sp.op;
            auto o = names.find(sp.op);
            const std::vector<std::uint32_t> owners = HandlersNaming(pe, handlers, sp.text);
            for (std::size_t i = 0; i < owners.size(); ++i) sc.owners += (i ? "," : "") + std::to_string(owners[i]);
            if (o != names.end()) sc.number = (int)o->second;
            if (o == names.end() || owners.empty()) sc.ok = -1;
            else sc.ok = std::find(owners.begin(), owners.end(), o->second) != owners.end() ? 1 : 0;
            if (sc.ok == 0 && fail.empty())
                fail = std::string(sp.op) + " is named operation " + std::to_string(sc.number) +
                       ", the handler naming " + sp.text + " is op " + sc.owners;
            if (keep) keep->push_back(sc);
        }
        return fail;
    };
    // An export of this build's scripts, where the launcher keeps one, adds the names the code did
    // not settle. Where the two differ the code stands: the exporter numbers the ops it cannot name
    // in sequence (unk11010, ...), so one op more or less renumbers every placeholder after it, and
    // the names keyed to a placeholder move with it. It is not needed: without one the names are
    // the code's alone.
    ops = byCode.byName;
    {
        std::map<std::string, std::uint32_t> exported;
        const bool read = OpTable(opcodesJson, exported);
        const std::string mismatch = TableBuildMismatch(exePath, opcodesJson, buildTxt, g_cache.table);
        std::string note = !read ? std::string("none on this PC") : needLabel ? mismatch : std::string();
        if (note.empty()) {
            std::set<std::string> ruled;
            for (const Rule& r : kRules) ruled.insert(r.op);
            // Only real names are compared: a placeholder the code learned from an earlier export names
            // another handler in this one.
            int differ = 0, differRuled = 0, compared = 0;
            std::map<std::uint32_t, std::string> exportedByOp;
            for (const auto& kv : exported) exportedByOp.emplace(kv.second, kv.first);
            std::set<std::uint32_t> codeOps;
            for (const auto& kv : byCode.byName) {
                codeOps.insert(kv.second);
                if (Placeholder(kv.first)) continue;
                ++compared;
                const auto it = exported.find(kv.first);
                if (it != exported.end() && it->second != kv.second) {
                    ++differ;
                    if (ruled.count(kv.first)) ++differRuled;
                    const auto on = exportedByOp.find(kv.second);
                    g_cache.differs.push_back({ kv.first, kv.second, it->second, on == exportedByOp.end() ? std::string() : on->second });
                }
            }
            // the export's real names, less any on a handler the code named: one name per handler. Its
            // placeholders are left out, a rule keyed to one reads the handler the code gave it.
            std::map<std::string, std::uint32_t> merged = byCode.byName;
            for (const auto& kv : exported)
                if (!codeOps.count(kv.second) && !Placeholder(kv.first)) merged.insert(kv);
            // An export of this build names its handlers as their code does (0 differ on 950-1). One
            // whose version resource matches but whose names mostly disagree is another build's: the
            // plugin beta client carries the live version string on other operation numbers.
            if (compared > 0 && differ * 20 > compared) {
                char why[200];
                std::snprintf(why, sizeof(why), "the export names %d of %d handlers differently from their own code: it is another build's (%s)",
                              differ, compared, g_cache.table.label.empty() ? "no label" : g_cache.table.label.c_str());
                note = why;
            } else note = spot_fail(merged, nullptr);
            if (note.empty()) {
                ops.swap(merged);
                g_cache.table.exportUsed = true; g_cache.table.differ = differ; g_cache.table.differRuled = differRuled;
            }
        }
        g_cache.table.exportNote = note;
    }
    const std::string spotFail = spot_fail(ops, &g_cache.spots);
    if (!spotFail.empty()) return give_up(spotFail);
    if (ops.empty()) return give_up("no operation recognised by its code in this exe");
    g_cache.table.names = (int)ops.size();
    g_cache.table.usable = true;
    g_cache.ops = ops;
    rep << "calibrate: " << handlers.size() << " handlers, " << ops.size() << " named operations (" << byCode.byName.size() << " by their own code"
        << (g_cache.table.exportUsed ? ", the rest by the export of this build" : "; script export not used: " + g_cache.table.exportNote) << ")\n" << clockLine;
    // handler entry points in address order: a handler's scan stops where the next one begins
    std::vector<std::uint32_t> starts;
    for (const auto& kv : handlers) starts.push_back(kv.second);
    std::sort(starts.begin(), starts.end());
    const std::map<std::uint32_t, std::uint32_t> functions = FunctionRanges(pe);
    // One rule against this exe: the value it finds (0 for none) and why not.
    struct Try { std::uint32_t value = 0; Outcome status = Outcome::NotFound; };
    auto try_rule = [&](const Rule& rule) {
        Try t;
        // lo and hi from what the rule named by rel found earlier in the table; nothing found
        // there, nothing here
        Rule r = rule;
        if (r.rel) {
            std::uint32_t base = 0;
            for (const Found& f : g_cache.found) if (std::strcmp(f.name, r.rel) == 0) { base = f.found; break; }
            if (!base) return t;
            r.lo += base; r.hi += base;
        }
        // a name the code could not tell from its look-alikes stands for all of them: the rule
        // holds when every one reads the same place
        std::vector<std::uint32_t> cands;
        if (auto o = ops.find(r.op); o != ops.end()) cands.push_back(o->second);
        else if (auto sh = byCode.shared.find(r.op); sh != byCode.shared.end()) cands = sh->second;
        if (cands.empty()) { t.status = Outcome::NoOp; return t; }
        bool first = true;
        for (const std::uint32_t op : cands) {
            auto h = handlers.find(op);
            if (h == handlers.end()) { t.value = 0; t.status = Outcome::NoHandler; return t; }
            auto next = std::upper_bound(starts.begin(), starts.end(), h->second);
            std::uint32_t at = h->second, end = next != starts.end() ? *next : pe.textRva + pe.textSize;
            if (r.wrap) {
                // the shape sits in the callback the wrapper hands on, and nowhere past its end; a
                // handler that is no wrapper is read as is
                if (const std::uint32_t cb = WrapperCallback(pe, at)) { at = cb; end = RoutineEnd(pe, cb, 0x140, functions); }
            }
            if (r.call >= 0 || r.call == kTail) {
                // the shape sits in the routine the handler's call names, and nowhere past its end
                const std::uint32_t cb = r.call == kTail ? TailTarget(pe, at, end, functions) : CallTarget(pe, at, end, r.call, functions);
                if (!cb) { t.value = 0; t.status = Outcome::NotFound; return t; }
                at = cb; end = RoutineEnd(pe, cb, r.span, functions);
            }
            bool amb = false;
            const std::uint32_t v = FindDisp(pe, at, end, r, amb);
            if (amb || (!first && v != t.value)) { t.value = 0; t.status = Outcome::Ambiguous; return t; }
            t.value = v; first = false;
        }
        t.status = t.value ? Outcome::Found : Outcome::NotFound;
        return t;
    };
    // the rules by name, in table order
    std::vector<const Rule*> order;
    std::map<std::string, std::vector<const Rule*>> byName;
    for (const Rule& r : kRules) { auto& v = byName[r.name]; if (v.empty()) order.push_back(&r); v.push_back(&r); }
    static const char* kWord[] = { "found", "moved", "not found", "more than one candidate", "not recognised", "no handler" };
    for (const Rule* lead : order) {
        const auto& group = byName[lead->name];
        Found fd{ lead->name, lead->compiled, 0, lead->op, Outcome::NotFound };
        fd.ref = lead->compiled != 0;
        fd.what = lead->what;
        Try leadTry; bool conflict = false;
        std::string failed, values;   // the rules that found nothing, and every value found, for the report
        for (std::size_t i = 0; i < group.size(); ++i) {
            const Rule& r = *group[i];
            const Try t = try_rule(r);
            if (i == 0) leadTry = t;
            // two rules of a name on one operation are told apart by their shape
            std::string who = r.op;
            for (const Rule* o : group)
                if (o != &r && std::strcmp(o->op, r.op) == 0) { who += std::string(" [") + r.head + "]"; break; }
            char note[200];
            if (t.value) {
                std::snprintf(note, sizeof(note), "%s 0x%X", who.c_str(), t.value);
                values += std::string(values.empty() ? "" : ", ") + note;
                if (!fd.found) { fd.found = t.value; fd.op = r.op; }
                else if (t.value != fd.found) conflict = true;
            } else {
                std::snprintf(note, sizeof(note), "%s %s", who.c_str(), kWord[(int)t.status]);
                failed += std::string(failed.empty() ? "" : ", ") + note;
            }
        }
        if (conflict) { fd.found = 0; fd.status = Outcome::Ambiguous; }
        else if (fd.found) fd.status = Outcome::Found;
        else fd.status = leadTry.status;
        if (fd.ref && fd.status == Outcome::Found && fd.found != fd.compiled) fd.status = Outcome::Moved;
        char line[400];
        if (conflict) std::snprintf(line, sizeof(line), "  %s: not found, the rules disagree (%s)\n", fd.name, values.c_str());
        else if (!fd.found && fd.ref) std::snprintf(line, sizeof(line), "  %s: not found (%s; compiled 0x%X)\n", fd.name, failed.c_str(), fd.compiled);
        else if (!fd.found) std::snprintf(line, sizeof(line), "  %s: not found (%s)\n", fd.name, failed.c_str());
        else if (fd.ref) std::snprintf(line, sizeof(line), "  %s: 0x%X (from %s; compiled 0x%X%s%s)\n", fd.name, fd.found, fd.op, fd.compiled, failed.empty() ? "" : "; ", failed.c_str());
        else std::snprintf(line, sizeof(line), "  %s: 0x%X (from %s%s%s)\n", fd.name, fd.found, fd.op, failed.empty() ? "" : "; ", failed.c_str());
        rep << line;
        g_cache.found.push_back(fd);
    }
    // A name the code and the export give to different handlers counts against the table only where
    // a rule keyed to it found nothing: a rule that found its field in the handler the code names has
    // settled which of the two is that operation.
    if (g_cache.table.differRuled) {
        int open = 0;
        for (const auto& d : g_cache.differs) {
            bool ruled = false, missing = false;
            for (const Rule& r : kRules) {
                if (d.name != r.op) continue;
                ruled = true;
                for (const Found& f : g_cache.found) if (std::strcmp(f.name, r.name) == 0 && !f.found) missing = true;
            }
            if (ruled && missing) ++open;
        }
        g_cache.table.differRuled = open;
    }
    {   // the rules' fields placed by the layout against the last build this PC ran (Paths.h)
        BuildPaths cur;
        std::map<std::uint32_t, std::string> byOp;
        for (const auto& kv : ops) byOp[kv.second] = kv.first;
        g_layouts.clear(); g_layoutNotes.clear(); g_layoutRef.clear();
        Learned ref;
        // The build this PC remembers is this one: nothing to place and nothing new to remember, so the
        // handlers are not traced at all. Only the first run on a new build pays for the trace.
        char label[32];
        std::snprintf(label, sizeof(label), "stamp %08x", pe.stamp);
        const bool known = LoadLearned(ref);
        const bool same = known && ref.label == label;
        const bool traced = !same && PathsOfData(f, pe, handlers, byOp, cur, nullptr);
        const bool haveRef = traced && known;
        int agree = 0, filled = 0, differ = 0, open = 0, missing = 0;
        char line[300];
        if (g_blankRules) {
            g_blanked.clear();
            for (Found& x : g_cache.found) { g_blanked.push_back({ x.name, x.found }); x.found = 0; x.status = Outcome::NotFound; }
        }
        if (traced) {
            // The script stacks, as the handlers that push one value use them: no earlier build is needed.
            const struct { const char* rule; int stack; bool count; } kStackRules[] = {
                { "stringStack", rtx::paths::kStr, false }, { "stringSp", rtx::paths::kStr, true },
            };
            for (const auto& sr : kStackRules) {
                if (!cur.stackVotes[sr.stack]) continue;
                const std::uint32_t v = (std::uint32_t)(sr.count ? cur.stacks[sr.stack].count : cur.stacks[sr.stack].base);
                for (Found& fd : g_cache.found) {
                    if (std::strcmp(fd.name, sr.rule) != 0) continue;
                    if (fd.found == v) continue;
                    if (fd.found) {
                        ++differ;
                        std::snprintf(line, sizeof(line), "  paths: %s: the rule found 0x%X, %d handlers push to 0x%X; the rule's value in use\n", fd.name, fd.found, cur.stackVotes[sr.stack], v);
                    } else {
                        fd.found = v;
                        fd.status = !fd.compiled || fd.found == fd.compiled ? Outcome::Found : Outcome::Moved;
                        fd.op = "paths (stack layout)";
                        std::snprintf(line, sizeof(line), "  paths: %s: the rule found nothing, %d handlers push to 0x%X\n", fd.name, cur.stackVotes[sr.stack], v);
                    }
                    rep << line; g_layoutNotes.push_back(line);
                }
            }
            for (int k = 0; k < rtx::paths::kStacks; ++k) {
                if (cur.stackVotes[k] && cur.stacks[k].base == rtx::paths::kStackDefs[k].base && cur.stacks[k].count == rtx::paths::kStackDefs[k].count) continue;
                if (cur.stackVotes[k]) std::snprintf(line, sizeof(line), "  paths: the %s stack moved: values at 0x%llX, count at 0x%llX (%d handlers)\n", cur.stacks[k].name,
                                                     (unsigned long long)cur.stacks[k].base, (unsigned long long)cur.stacks[k].count, cur.stackVotes[k]);
                else std::snprintf(line, sizeof(line), "  paths: the %s stack could not be read from the handlers; its usual place is assumed\n", cur.stacks[k].name);
                rep << line; g_layoutNotes.push_back(line);
            }
        }
        if (haveRef) {
            g_layouts = LayoutsFrom(cur, ref);
            // Every rule first by where its value sat in its operation's paths in the remembered build:
            // the same place in this build's paths is the field, whatever value it has now.
            int pAgree = 0, pFilled = 0, pDiffer = 0, pOpen = 0;
            for (Found& fd : g_cache.found) {
                const auto sp = ref.spots.find(fd.name);
                if (sp == ref.spots.end()) continue;
                std::uint32_t v = 0;
                if (!ReadSpots(cur, sp->second, g_layouts, v)) { ++pOpen; continue; }
                if (fd.found) {
                    if (fd.found == v) { ++pAgree; continue; }
                    ++pDiffer;
                    std::snprintf(line, sizeof(line), "  paths: %s: the rule found 0x%X, %s reads 0x%X where it read the remembered value; the rule's value in use\n", fd.name, fd.found, sp->second[0].op.c_str(), v);
                    rep << line; g_layoutNotes.push_back(line);
                    continue;
                }
                ++pFilled;
                fd.found = v;
                fd.status = !fd.compiled || fd.found == fd.compiled ? Outcome::Found : Outcome::Moved;
                g_layoutNames.push_back("paths (" + sp->second[0].op + ")");
                fd.op = g_layoutNames.back().c_str();
                std::snprintf(line, sizeof(line), "  paths: %s: the rule found nothing, %s reads it at 0x%X\n", fd.name, sp->second[0].op.c_str(), v);
                rep << line; g_layoutNotes.push_back(line);
            }
            std::snprintf(line, sizeof(line), "  paths against %s: %d rule values confirmed, %d filled in, %d disagree, %d not readable\n", ref.label.c_str(), pAgree, pFilled, pDiffer, pOpen);
            rep << line; g_layoutNotes.push_back(line);
            differ += pDiffer;
            g_layoutRef = ref.label;
            static const Layout none;
            const auto rootIt = g_layouts.find("ROOT");
            const Layout& L = rootIt != g_layouts.end() ? rootIt->second : none;
            // Where its rule found the field the rule stands and the layout checks it; where the rule
            // found nothing the layout's place is taken.
            for (const auto& e : rtx::md::kTable) {
                if (!e.rule) continue;
                Found* fd = nullptr;
                for (auto& x : g_cache.found) if (std::strcmp(x.name, e.rule) == 0) fd = &x;
                const auto was = ref.values.find(e.rule);
                if (!fd || was == ref.values.end()) continue;
                std::int64_t to = 0; std::string why;
                if (!L.Map(was->second, to, &why)) { ++open; continue; }
                if (fd->found) {
                    if ((std::int64_t)fd->found == to) { ++agree; continue; }
                    ++differ;
                    std::snprintf(line, sizeof(line), "  layout: %s: the rule found 0x%X, the layout places it at 0x%llX (%s); the rule's value in use\n", e.rule, fd->found, (unsigned long long)to, why.c_str());
                    rep << line; g_layoutNotes.push_back(line);
                    continue;
                }
                ++filled;
                fd->found = (std::uint32_t)to;
                fd->status = fd->found == fd->compiled || !fd->compiled ? Outcome::Found : Outcome::Moved;
                g_layoutNames.push_back(std::string("layout (") + why + ")");
                fd->op = g_layoutNames.back().c_str();
                std::snprintf(line, sizeof(line), "  layout: %s: the rule found nothing, placed at 0x%llX (%s)\n", e.rule, (unsigned long long)to, why.c_str());
                rep << line; g_layoutNotes.push_back(line);
            }
            std::snprintf(line, sizeof(line), "  layout against %s: %d rule values confirmed, %d filled in, %d disagree, %d not placed\n", ref.label.c_str(), agree, filled, differ, open);
        } else {
            std::snprintf(line, sizeof(line), "  layout: %s\n", same ? "this build is the one remembered" : !traced ? "the handlers could not be traced" : "no earlier build remembered yet");
        }
        rep << line; g_layoutNotes.push_back(line);
        {   // The fields the game's own scripting interface names: read from this build alone, so they
            // need no earlier build. Worked out on a new build, or when one of their rules found nothing.
            static const struct { const char* rule; const char* cls; const char* name; int size; } kNamed[] = {
                { "iface.compX",      "jag::ui::Component", "x",           4 },
                { "iface.compY",      "jag::ui::Component", "y",           4 },
                { "iface.compWidth",  "jag::ui::Component", "width",       4 },
                { "iface.compHeight", "jag::ui::Component", "height",      4 },
                { "iface.compColour", "jag::ui::Component", "rgb",         4 },
                { "iface.compGroup",  "jag::ui::Component", "interfaceID", 2 },
                { "iface.compId",     "jag::ui::Component", "staticID",    2 },
            };
            // The root's own fields, by the part of the interface the game hands each one to (the part's
            // first name, and which argument of its registration routine).
            static const struct { const char* rule; const char* part; int arg; bool inner; } kHanded[] = {
                { "md::kIfaceOwner",   "MiniMenu",               1, false },
                { "md::kInputProc",    "MiniMenu",               2, false },
                { "kOffVarcStore",     "Mouse",                  1, false },
                { "md::kChatStore",    "ChatType",               1, false },
                { "kOffGE",            "GrandExchangeOfferType", 1, false },
                { "md::kMapMgr",       "World",                  1, false },
                { "md::kSceneViews",   "World",                  2, false },
                { "md::kConnection",   "World",                  3, false },
                { "md::kDisplay",      "ScreenConvert",          1, true  },
                { "md::kConfigs",      "Component",              2, false },
                { "md::kSoundCtx",     "SoundInstanceProxy",     1, false },
                { "md::kEntityLookup", "EntityType",             4, false },
                { "md::kPlayers",      "EntityType",             5, false },
            };
            bool wanted = !same;
            g_members.clear();
            // Fields of a record the game hands to plugins whole: where the event's object starts inside
            // the game's own record, plus the field's place in the object.
            static const struct { const char* rule; const char* event; const char* cls; const char* name; int size; } kInEvent[] = {
                { "chat.recordType", "ChatMessage", "jag::ChatLine", "chatType",    4 },
                { "chat.recordText", "ChatMessage", "jag::ChatLine", "chatMessage", 24 },
            };
            // Fields that sit a known distance from one another: the class gives the distance, another
            // rule's value the place.
            static const struct { const char* rule; const char* cls; const char* name; int size; const char* anchor; const char* anchorName; } kBeside[] = {
                { "ge.type",   "jag::StockmarketListing", "type",         4, "ge.status", "stage" },
                { "ge.price",  "jag::StockmarketListing", "price",        8, "ge.status", "stage" },
                { "ge.filled", "jag::StockmarketListing", "soldCount",    4, "ge.status", "stage" },
                { "ge.value",  "jag::StockmarketListing", "goldFromSale", 8, "ge.status", "stage" },
            };
            // What a function of the interface reads on its way to the value it hands back: `back` 1 is
            // the value's own offset, 2 the read before it, and so on.
            static const struct { const char* rule; const char* function; int back; } kByFunction[] = {
                { "stats.xp",        "GetXPUncapped",    1 },
                { "stats.level",     "GetLevelUncapped", 1 },
                { "stats.boosted",   "GetLevelGameplay", 1 },
                { "stats.array",     "GetLevelUncapped", 2 },
                { "stats.runEnergy", "GetRunEnergy",     1 },
                { "stats.runWeight", "GetWeight",        1 },
                { "kStatsInner",     "GetRunEnergy",     2 },
            };
            for (const auto& n : kNamed) for (const Found& x : g_cache.found) if (std::strcmp(x.name, n.rule) == 0 && !x.found) wanted = true;
            for (const auto& n : kByFunction) for (const Found& x : g_cache.found) if (std::strcmp(x.name, n.rule) == 0 && !x.found) wanted = true;
            for (const auto& n : kInEvent) for (const Found& x : g_cache.found) if (std::strcmp(x.name, n.rule) == 0 && !x.found) wanted = true;
            for (const auto& n : kBeside) for (const Found& x : g_cache.found) if (std::strcmp(x.name, n.rule) == 0 && !x.found) wanted = true;
            for (const auto& n : kHanded) for (const Found& x : g_cache.found) if (std::strcmp(x.name, n.rule) == 0 && !x.found) wanted = true;
            rtx::bindings::Map names;
            if (wanted && rtx::bindings::Build(f.data(), f.size(), names)) {
                int nAgree = 0, nFilled = 0, nDiffer = 0, nOpen = 0;
                for (const auto& n : kNamed) {
                    const rtx::bindings::Prop* pr = rtx::bindings::Find(names, n.cls, n.name);
                    if (!pr || pr->size != n.size) { ++nOpen; continue; }
                    for (Found& fd : g_cache.found) {
                        if (std::strcmp(fd.name, n.rule) != 0) continue;
                        if (fd.found == (std::uint32_t)pr->off) { ++nAgree; continue; }
                        if (fd.found) {
                            ++nDiffer;
                            std::snprintf(line, sizeof(line), "  names: %s: the rule found 0x%X, the interface reads %s.%s at 0x%llX; the rule's value in use\n", fd.name, fd.found, n.cls, n.name, (unsigned long long)pr->off);
                        } else {
                            ++nFilled;
                            fd.found = (std::uint32_t)pr->off;
                            fd.status = !fd.compiled || fd.found == fd.compiled ? Outcome::Found : Outcome::Moved;
                            g_layoutNames.push_back(std::string("names (") + n.cls + "." + n.name + ")");
                            fd.op = g_layoutNames.back().c_str();
                            std::snprintf(line, sizeof(line), "  names: %s: the rule found nothing, the interface reads %s.%s at 0x%X\n", fd.name, n.cls, n.name, fd.found);
                        }
                        rep << line; g_layoutNotes.push_back(line);
                    }
                }
                for (const auto& n : kHanded) {
                    const std::int64_t at = rtx::bindings::RootOf(names.handed, n.part, n.arg, n.inner);
                    if (at < 0) { ++nOpen; continue; }
                    for (Found& fd : g_cache.found) {
                        if (std::strcmp(fd.name, n.rule) != 0) continue;
                        if (fd.found == (std::uint32_t)at) { ++nAgree; continue; }
                        if (fd.found) {
                            ++nDiffer;
                            std::snprintf(line, sizeof(line), "  names: %s: the rule found 0x%X, the game hands %s the root's 0x%llX; the rule's value in use\n", fd.name, fd.found, n.part, (unsigned long long)at);
                        } else {
                            ++nFilled;
                            fd.found = (std::uint32_t)at;
                            fd.status = !fd.compiled || fd.found == fd.compiled ? Outcome::Found : Outcome::Moved;
                            g_layoutNames.push_back(std::string("names (handed to ") + n.part + ")");
                            fd.op = g_layoutNames.back().c_str();
                            std::snprintf(line, sizeof(line), "  names: %s: the rule found nothing, the game hands %s the root's 0x%X\n", fd.name, n.part, fd.found);
                        }
                        rep << line; g_layoutNotes.push_back(line);
                    }
                }
                auto place = [&](const char* rule, std::int64_t at, const std::string& how) {
                    for (Found& fd : g_cache.found) {
                        if (std::strcmp(fd.name, rule) != 0) continue;
                        if (fd.found == (std::uint32_t)at) { ++nAgree; continue; }
                        if (fd.found) {
                            ++nDiffer;
                            std::snprintf(line, sizeof(line), "  names: %s: the rule found 0x%X, %s gives 0x%llX; the rule's value in use\n", fd.name, fd.found, how.c_str(), (unsigned long long)at);
                        } else {
                            ++nFilled;
                            fd.found = (std::uint32_t)at;
                            fd.status = !fd.compiled || fd.found == fd.compiled ? Outcome::Found : Outcome::Moved;
                            g_layoutNames.push_back("names (" + how + ")");
                            fd.op = g_layoutNames.back().c_str();
                            std::snprintf(line, sizeof(line), "  names: %s: the rule found nothing, %s gives 0x%X\n", fd.name, how.c_str(), fd.found);
                        }
                        rep << line; g_layoutNotes.push_back(line);
                    }
                };
                for (const auto& n : kInEvent) {
                    const rtx::bindings::Prop* pr = rtx::bindings::Find(names, n.cls, n.name);
                    std::int64_t inside = -1;
                    for (const rtx::bindings::Event& ev : names.events) if (ev.name == n.event) inside = ev.inside;
                    if (!pr || pr->size != n.size || inside < 0) { ++nOpen; continue; }
                    place(n.rule, pr->off + inside, std::string(n.cls) + "." + n.name + " in the " + n.event + " event");
                }
                for (const auto& n : kByFunction) {
                    const rtx::bindings::Prop* pr = rtx::bindings::FindFunction(names, n.function);
                    if (!pr || (int)pr->path.size() < n.back + 1) { ++nOpen; continue; }
                    place(n.rule, pr->path[pr->path.size() - n.back], std::string("the ") + n.function + " function");
                }
                for (const auto& n : kBeside) {
                    const rtx::bindings::Prop* pr = rtx::bindings::Find(names, n.cls, n.name);
                    const rtx::bindings::Prop* an = rtx::bindings::Find(names, n.cls, n.anchorName);
                    std::uint32_t anchorAt = 0; bool byNames = false;
                    for (const Found& fd : g_cache.found) if (std::strcmp(fd.name, n.anchor) == 0 && fd.found) { anchorAt = fd.found; byNames = std::strncmp(fd.op, "names", 5) == 0; }
                    if (!pr || !an || pr->size != n.size || !anchorAt || byNames) continue;
                    place(n.rule, (std::int64_t)anchorAt + pr->off - an->off, std::string(n.cls) + "." + n.name + " beside " + n.anchor);
                }
                // The root's members keep their order from build to build, and most keep their size: a field
                // this PC remembers is the field of the member in the same place of the order now.
                for (const rtx::bindings::Member& m : names.members) g_members.push_back({ m.field, m.size });
                int nOrder = 0, oA = 0, oF = 0, oD = 0;
                if (known && !ref.members.empty() && !g_members.empty()) {
                    const auto& A = ref.members; const auto& B = g_members;
                    auto alike = [](std::uint32_t a, std::uint32_t b) { return a == b ? 3 : (a > b ? a - b : b - a) * 8 <= (std::max)(a, b) ? 1 : 0; };
                    std::vector<std::vector<int>> len(A.size() + 1, std::vector<int>(B.size() + 1, 0));
                    for (std::size_t i = A.size(); i-- > 0;) for (std::size_t j = B.size(); j-- > 0;) {
                        const int a = alike(A[i].second, B[j].second);
                        len[i][j] = (std::max)((std::max)(len[i + 1][j], len[i][j + 1]), a ? a + len[i + 1][j + 1] : 0);
                    }
                    std::map<std::uint32_t, std::uint32_t> now;   // remembered field -> this build's
                    for (std::size_t i = 0, j = 0; i < A.size() && j < B.size();) {
                        const int a = alike(A[i].second, B[j].second);
                        if (a && len[i][j] == a + len[i + 1][j + 1]) { now[A[i].first] = B[j].first; ++i; ++j; }
                        else if (len[i + 1][j] >= len[i][j + 1]) ++i; else ++j;
                    }
                    nOrder = (int)now.size();
                    oA = nAgree; oF = nFilled; oD = nDiffer;
                    for (const auto& kv : ref.values) {
                        auto at = now.find(kv.second);
                        if (at != now.end()) place(kv.first.c_str(), at->second, "the root's members in the order the game makes them");
                    }
                    oA = nAgree - oA; oF = nFilled - oF; oD = nDiffer - oD;
                }
                differ += nDiffer;
                std::snprintf(line, sizeof(line), "  names: %d of the root's members read, %d matched to the build remembered by order: %d root fields confirmed, %d filled in, %d disagree\n", (int)g_members.size(), nOrder, oA, oF, oD);
                rep << line; g_layoutNotes.push_back(line);
                std::snprintf(line, sizeof(line), "  names: %d fields and %d numbered names read from the scripting interface; %d rule values confirmed, %d filled in, %d disagree, %d not read\n",
                              names.kinds[rtx::bindings::Prop::Member] + names.kinds[rtx::bindings::Prop::Field] + names.kinds[rtx::bindings::Prop::Value], names.listed, nAgree, nFilled, nDiffer, nOpen);
                rep << line; g_layoutNotes.push_back(line);
            }
        }
        // this build is remembered for the next update when every rule found its field and the layout
        // contradicted none of them
        std::map<std::string, std::uint32_t> values;
        for (const auto& e : rtx::md::kTable) {
            if (!e.rule) continue;
            for (const auto& x : g_cache.found) if (std::strcmp(x.name, e.rule) == 0) { if (x.found && x.op && std::strncmp(x.op, "layout", 6) != 0 && std::strncmp(x.op, "paths", 5) != 0 && std::strncmp(x.op, "names", 5) != 0) values[e.rule] = x.found; else ++missing; }
        }
        if (traced && !missing && !differ && !values.empty() && !g_blankRules) SaveLearned(cur, values, g_cache.found);
    }
    {   // the varp hash map, derived from the varp manager the QUEST_FINISHED handler names
        static char from[64];
        std::snprintf(from, sizeof(from), "QUEST_FINISHED (varp manager + 0x%X)", kVarpHashFromMgr);
        Found fd{ "kOffVarpHash", 0, 0, from, Outcome::NotFound };
        for (const auto& f : g_cache.found)
            if (std::strcmp(f.name, "md::kVarpMgr") == 0 && f.found) { fd.found = f.found + kVarpHashFromMgr; fd.status = Outcome::Found; }
        char line[160];
        if (fd.found) std::snprintf(line, sizeof(line), "  kOffVarpHash: 0x%X (varp manager + 0x%X)\n", fd.found, kVarpHashFromMgr);
        else std::snprintf(line, sizeof(line), "  kOffVarpHash: not found (the varp manager was not)\n");
        rep << line;
        g_cache.found.push_back(fd);
    }
    g_cache.report = rep.str();
    return g_cache.found;
}

// The exe the record shapes come from: the attached game's once one was calibrated, else the
// launcher's install of the game.
std::mutex g_formatsMu;
std::wstring g_formatsExe, g_formatsFrom;
const std::vector<Found>& Run(const std::wstring& exePath, const std::wstring& opcodesJson) {
    {   // record shapes already read from another exe are read again from this one
        bool again = false;
        { std::lock_guard<std::mutex> fl(g_formatsMu); g_formatsExe = exePath; again = !g_formatsFrom.empty() && g_formatsFrom != FileKey(exePath); }
        if (again) LearnGameFormats(exePath);
    }
    std::lock_guard<std::mutex> lk(g_mu);
    return RunLocked(exePath, opcodesJson, true);
}

std::uint32_t Use(const char* name, std::uint32_t compiled) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& fd : g_cache.found) {
        if (std::strcmp(fd.name, name) != 0) continue;
        fd.compiled = compiled;
        fd.applied = true;
        if (fd.status == Outcome::Found && fd.found != compiled) fd.status = Outcome::Moved;
        else if (fd.status == Outcome::Moved && fd.found == compiled) fd.status = Outcome::Found;
        return fd.found ? fd.found : compiled;
    }
    return compiled;
}

std::string Report() {
    std::lock_guard<std::mutex> lk(g_mu);
    std::string r = g_cache.report;
    for (const auto& fd : g_cache.found)
        if (fd.found && fd.compiled && fd.found != fd.compiled) {
            char line[160];
            std::snprintf(line, sizeof(line), "  %s MOVED: compiled 0x%X, client 0x%X, %s\n", fd.name, fd.compiled, fd.found,
                          fd.ref && !fd.applied ? "the compiled copy still reads the old one" : "using the client's");
            r += line;
        }
    return r;
}

std::vector<Found> Results() {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<Found> out;
    for (const auto& fd : g_cache.found) if (!fd.ref || fd.applied) out.push_back(fd);
    return out;
}

std::vector<Found> References() {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<Found> out;
    for (const auto& fd : g_cache.found) if (fd.ref && !fd.applied) out.push_back(fd);
    return out;
}

std::string FillTest(const std::wstring& oldExe, const std::wstring& newExe, const std::wstring& scratchFile) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_learnedAt = scratchFile;
    DeleteFileW(scratchFile.c_str());
    g_cache = Cache{};
    RunLocked(oldExe, L"", false);
    Learned kept;
    const bool remembered = LoadLearned(kept);
    g_cache = Cache{};
    g_blankRules = true;
    RunLocked(newExe, L"", false);
    // and with no build remembered at all: what the second build's own names place
    const auto blankedKept = g_blanked;
    const auto foundKept = g_cache.found;
    const auto notesKept = g_layoutNotes;
    DeleteFileW(scratchFile.c_str());
    g_cache = Cache{};
    RunLocked(newExe, L"", false);
    int aloneRight = 0, aloneWrong = 0;
    std::string aloneNotes;
    for (const auto& b : g_blanked) {
        if (!b.second) continue;
        for (const Found& fd : g_cache.found) if (b.first == fd.name && fd.found) { if (fd.found == b.second) ++aloneRight; else { ++aloneWrong; aloneNotes += " " + b.first; } }
    }
    for (const auto& n : g_layoutNotes) if (n.find("names:") != std::string::npos && n.find("read from") != std::string::npos) aloneNotes += "\n" + n;
    g_blanked = blankedKept;
    g_cache.found = foundKept;
    g_layoutNotes = notesKept;
    g_blankRules = false;
    g_learnedAt.clear();
    DeleteFileW(scratchFile.c_str());
    std::ostringstream o;
    if (!remembered) { o << "the first build was not remembered: " << g_cache.why << "\n"; return o.str(); }
    int right = 0, wrong = 0, open = 0, none = 0;
    std::string wrongs, opens;
    for (const auto& b : g_blanked) {
        if (!b.second) { ++none; continue; }
        std::uint32_t now = 0;
        for (const Found& fd : g_cache.found) if (b.first == fd.name) now = fd.found;
        char t[160];
        if (!now) { ++open; opens += " " + b.first; }
        else if (now == b.second) ++right;
        else { ++wrong; std::snprintf(t, sizeof(t), "  WRONG %s: placed 0x%X, the rule had found 0x%X\n", b.first.c_str(), now, b.second); wrongs += t; }
    }
    int byOrder = 0, byOrderRight = 0;
    for (const Found& fd : g_cache.found) {
        if (!fd.found || !fd.op || !std::strstr(fd.op, "order the game")) continue;
        ++byOrder;
        for (const auto& b : g_blanked) if (b.first == fd.name && b.second == fd.found) ++byOrderRight;
    }
    for (const auto& n : g_layoutNotes) if (n.find("root's members read") != std::string::npos) o << n;
    o << "placed by the order of the root's members alone: " << byOrder << ", right " << byOrderRight << "\n";
    o << "remembered " << kept.label << ", then every rule result dropped on the second build: " << right << " placed right, " << wrong
      << " wrong, " << open << " left open, " << none << " the rules had not found either\n" << wrongs;
    if (!opens.empty()) o << "  open:" << opens << "\n";
    for (const auto& n : g_layoutNotes) if (n.find("against") != std::string::npos) o << n;
    o << "with no build remembered: " << aloneRight << " placed right, " << aloneWrong << " wrong" << aloneNotes;
    return o.str();
}

std::string CheckText(const std::wstring& exePath, const std::wstring& opcodesJson) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_cache = Cache{};
    RunLocked(exePath, opcodesJson, false);
    std::ostringstream o;
    o << "exe stamp " << std::hex << g_cache.table.exeStamp << std::dec << ", version " << g_cache.table.exeVersion
      << ", table label " << (g_cache.table.label.empty() ? "(none)" : g_cache.table.label) << "\n";
    o << "names " << (g_cache.table.usable ? "usable" : "NOT usable: " + g_cache.why) << ", " << g_cache.table.handlers
      << " handlers, " << g_cache.table.names << " named operations, " << g_cache.table.fromCode << " by their own code, export "
      << (g_cache.table.exportUsed ? "used (" + std::to_string(g_cache.table.differ) + " differ)" : "not used: " + g_cache.table.exportNote) << "\n";
    for (const auto& s : g_cache.spots)
        o << "spot " << s.op << " = " << s.number << ", handlers naming " << s.text << ": " << s.owners
          << (s.ok == 1 ? " (agrees)" : s.ok == 0 ? " (DISAGREES)" : " (not checkable)") << "\n";
    static const char* kStatus[] = { "found", "MOVED", "not found", "ambiguous", "no op", "no handler" };
    for (const auto& fd : g_cache.found) {
        char line[220];
        std::snprintf(line, sizeof(line), "%-18s %-34s %-10s found 0x%X", fd.name, fd.op, kStatus[(int)fd.status], fd.found);
        o << line;
        if (fd.ref) { std::snprintf(line, sizeof(line), " compiled 0x%X", fd.compiled); o << line; }
        if (fd.what) o << " (" << fd.what << ")";
        o << "\n";
    }
    if (g_layouts.empty()) for (const auto& n : g_layoutNotes) o << n;
    if (!g_layouts.empty()) {
        o << "\nlayouts against " << g_layoutRef << " (structure: fields as runs of one shift)\n";
        for (const auto& n : g_layoutNotes) o << n;
        for (const auto& kv : g_layouts) {
            bool moved = false;
            for (const auto& f : kv.second.shift) if (f.second) moved = true;
            o << (moved ? "* " : "  ") << kv.first << ": " << ShiftRuns(kv.second) << "\n";
        }
    }
    if (!g_cache.differs.empty()) {
        std::set<std::string> ruled;
        for (const Rule& r : kRules) ruled.insert(r.op);
        int usedByRule = 0;
        for (const auto& d : g_cache.differs) if (ruled.count(d.name)) ++usedByRule;
        o << "\nnamed differently by the code and the export: " << g_cache.differs.size() << " (" << usedByRule
          << " read by a rule above, marked *)\n";
        o << "  name                                      code   export  export's name for the code's number\n";
        for (const auto& d : g_cache.differs) {
            char line[260];
            std::snprintf(line, sizeof(line), "%c %-42s %5u  %5u  %s\n", ruled.count(d.name) ? '*' : ' ', d.name.c_str(), d.code, d.exported,
                          d.exportOnCode.empty() ? "(none)" : d.exportOnCode.c_str());
            o << line;
        }
    }
    return o.str();
}

std::string Why() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_cache.why;
}

TableState Table() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_cache.table;
}

// The rows of a table header TableText wrote, as `    { "NAME", depth, unique, 0x...ull },` lines,
// and its "Made from" builds. Rows of one name sit together (the header is written sorted).
struct TableRow { std::string name; int depth = 0, unique = 0; std::uint64_t print = 0; };
static bool ReadTable(const std::wstring& path, std::vector<TableRow>& rows, std::string& from) {
    std::vector<std::uint8_t> f;
    if (!ReadFile(path, f)) return false;
    std::string s(f.begin(), f.end());
    std::size_t at = 0;
    while (at < s.size()) {
        std::size_t nl = s.find('\n', at);
        if (nl == std::string::npos) nl = s.size();
        const std::string line = s.substr(at, nl - at);
        at = nl + 1;
        if (const std::size_t m = line.find("Made from: "); m != std::string::npos) {
            from = line.substr(m + 11);
            while (!from.empty() && (from.back() == '\r' || from.back() == ' ')) from.pop_back();
            continue;
        }
        char name[128]; int depth = 0, unique = 0; unsigned long long print = 0;
        if (std::sscanf(line.c_str(), " { \"%127[^\"]\", %d, %d, 0x%llx", name, &depth, &unique, &print) == 4)
            rows.push_back({ name, depth, unique, print });
    }
    return !rows.empty();
}

std::string OpPrintsTable(const std::vector<std::pair<std::wstring, std::wstring>>& builds, const std::wstring& basePath,
                          const std::vector<std::pair<std::string, std::uint32_t>>& labels, std::string& log,
                          const std::vector<std::string>& drop) {
    std::set<std::string> rows;
    std::string from;
    std::vector<TableRow> base;
    std::vector<rtx::opprints::Ref> baseRefs;
    const auto index_base = [&] {
        std::stable_sort(base.begin(), base.end(), [](const TableRow& a, const TableRow& b) { return a.name < b.name; });
        baseRefs.clear();
        for (const TableRow& r : base) baseRefs.push_back({ r.name.c_str(), (std::uint8_t)r.depth, (std::uint8_t)r.unique, r.print });
    };
    if (!basePath.empty()) {
        if (!ReadTable(basePath, base, from)) { log += "the table to build on is not readable\n"; return {}; }
        if (!drop.empty()) {
            const std::set<std::string> gone(drop.begin(), drop.end());
            const std::size_t had = base.size();
            base.erase(std::remove_if(base.begin(), base.end(), [&](const TableRow& r) { return gone.count(r.name) != 0; }), base.end());
            char line[120];
            std::snprintf(line, sizeof(line), "%zu shipped rows of %zu dropped names left out\n", had - base.size(), gone.size());
            log += line;
        }
        index_base();
        char line[200];
        std::snprintf(line, sizeof(line), "building on %zu rows (made from %s)\n", base.size(), from.c_str());
        log += line;
    }
    for (const auto& b : builds) {
        std::vector<std::uint8_t> f; Pe pe{};
        std::map<std::uint32_t, std::uint32_t> handlers; std::map<std::string, std::uint32_t> names;
        rtx::opprints::Image im;
        char line[200];
        if (!ReadFile(b.first, f) || !ParsePe(f, pe) || !Handlers(pe, handlers) || !rtx::opprints::Open(f.data(), f.size(), false, im)) { log += "exe not readable, or no registrar in it\n"; return {}; }
        if (!OpTable(b.second, names)) { log += "script export's operation names not readable\n"; return {}; }
        // the export has to be this exe's: every handler that names itself sits under its number
        int checked = 0;
        for (const Spot& sp : kSpots) {
            const auto o = names.find(sp.op);
            const std::vector<std::uint32_t> owners = HandlersNaming(pe, handlers, sp.text);
            if (o == names.end() || owners.empty()) continue;
            ++checked;
            if (std::find(owners.begin(), owners.end(), o->second) == owners.end()) {
                std::snprintf(line, sizeof(line), "%08x: the export names %s %u, another handler names itself that: not this exe's export\n", pe.stamp, sp.op, o->second);
                log += line; return {};
            }
        }
        if (checked < 3) { log += "fewer than 3 self-naming handlers to hold the export against\n"; return {}; }
        rtx::opprints::Prints pr;
        rtx::opprints::Take(im, handlers, pr);
        int placeholders = 0, kept = 0;
        if (!base.empty()) {
            // The exporter labels operations by what their scripts do with them, and a label moves to
            // another handler between exports. A shipped name keeps its handler as long as that
            // handler's code is still found in this build: the client reads by code, and the rules
            // were proved on it. The export names what the shipped rows no longer find. Placeholders
            // are per-export labels and none of this build's go in beside the shipped ones.
            rtx::opprints::Named shipped;
            rtx::opprints::Resolve(pr, baseRefs.data(), baseRefs.size(), shipped);
            // A name given by hand is this build's truth for its operation. The shipped rows that
            // find that operation under another label take the name (their code is the right code),
            // and shipped rows that carry the name to another operation go.
            int renamed = 0, gone = 0;
            std::map<std::uint32_t, std::string> given;
            std::map<std::string, std::uint32_t> givenOp;
            for (const auto& l : labels) { given[l.second] = l.first; givenOp[l.first] = l.second; }
            std::set<std::string> told;
            for (auto r = base.begin(); r != base.end(); ) {
                const auto at = shipped.byName.find(r->name);
                const auto to = at == shipped.byName.end() ? given.end() : given.find(at->second);
                const auto as = givenOp.find(r->name);
                if (to != given.end() && to->second != r->name) {
                    if (told.insert(r->name).second) {
                        std::snprintf(line, sizeof(line), "  %s: the shipped rows of %s are operation %u and take the name\n", to->second.c_str(), r->name.c_str(), at->second);
                        log += line;
                    }
                    r->name = to->second; ++renamed; ++r;
                } else if (as != givenOp.end() && at != shipped.byName.end() && at->second != as->second) {
                    if (told.insert(r->name).second) {
                        std::snprintf(line, sizeof(line), "  %s: the shipped rows find operation %u, it is %u; they are left out\n", r->name.c_str(), at->second, as->second);
                        log += line;
                    }
                    r = base.erase(r); ++gone;
                } else ++r;
            }
            if (renamed || gone) {
                index_base();
                shipped = rtx::opprints::Named{};
                rtx::opprints::Resolve(pr, baseRefs.data(), baseRefs.size(), shipped);
            }
            for (auto it = names.begin(); it != names.end(); ) {
                const auto s = shipped.byName.find(it->first);
                if (Placeholder(it->first)) { ++placeholders; it = names.erase(it); }
                else if (s != shipped.byName.end() && s->second != it->second) {
                    ++kept;
                    std::snprintf(line, sizeof(line), "  %s: the shipped rows name operation %u, the export %u; the shipped handler stands\n", it->first.c_str(), s->second, it->second);
                    log += line;
                    it = names.erase(it);
                } else ++it;
            }
        }
        // a real name given by hand stands for its operation: the export's own name for it, and the
        // same name on another operation, are left out
        for (const auto& l : labels) {
            if (Placeholder(l.first)) continue;
            for (auto it = names.begin(); it != names.end(); )
                it = (it->second == l.second || it->first == l.first) ? names.erase(it) : std::next(it);
        }
        const std::size_t before = rows.size();
        rtx::opprints::RowsOf(pr, names, rows);
        // a shipped label whose handler changed code: this build's rows for it, under the shipped label
        for (const auto& l : labels) {
            if (handlers.find(l.second) == handlers.end()) { std::snprintf(line, sizeof(line), "  %s: operation %u is not a handler of this build\n", l.first.c_str(), l.second); log += line; return {}; }
            std::map<std::string, std::uint32_t> one{ { l.first, l.second } };
            rtx::opprints::RowsOf(pr, one, rows);
            std::snprintf(line, sizeof(line), "  %s: the rows of operation %u added under the shipped label\n", l.first.c_str(), l.second);
            log += line;
        }
        int alone = 0;
        for (const auto& kv : names) { const auto p = pr.of[rtx::opprints::kDeepest].find(kv.second); if (p != pr.of[rtx::opprints::kDeepest].end() && pr.at[rtx::opprints::kDeepest].at(p->second).size() == 1) ++alone; }
        const std::string ver = ExeBuildImpl(b.first);
        std::snprintf(line, sizeof(line), "%s %08x: %zu handlers, %zu names, %d alone in their code, %zu rows added", ver.c_str(), pe.stamp, handlers.size(), names.size(), alone, rows.size() - before);
        log += line;
        if (!base.empty()) { std::snprintf(line, sizeof(line), "; %d placeholders left out, %d names kept as shipped", placeholders, kept); log += line; }
        log += "\n";
        std::snprintf(line, sizeof(line), "%s%s %08x", from.empty() ? "" : ", ", ver.c_str(), pe.stamp);
        from += line;
    }
    char buf[64];
    for (const TableRow& r : base) {
        std::snprintf(buf, sizeof(buf), "\t%d\t%d\t%016llx", r.depth, r.unique, (unsigned long long)r.print);
        rows.insert(r.name + buf);
    }
    return rtx::opprints::TableText(rows, from);
}

std::map<std::string, std::uint32_t> OpNames() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_cache.ops;
}

std::vector<SpotCheck> SpotChecks() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_cache.spots;
}

// A handler reports a bad argument under its command's name: the whole text ("loc_setalpha"), or
// the text before a colon ("_cc_list_addentry: ...", "jag::opcode::_picking_setmaxdistance: ...").
// The name's characters at `t`, empty when the text is no command name.
static std::string CommandNameIn(const std::uint8_t* t, std::size_t n) {
    static const char kScope[] = "jag::opcode::";
    std::size_t i = 0;
    if (n > sizeof(kScope) - 1 && std::memcmp(t, kScope, sizeof(kScope) - 1) == 0) i = sizeof(kScope) - 1;
    if (i < n && t[i] == '_') ++i;
    const std::size_t st = i;
    int parts = 0; bool inPart = false;
    for (; i < n; ++i) {
        const std::uint8_t c = t[i];
        const bool lower = c >= 'a' && c <= 'z', digit = c >= '0' && c <= '9';
        if (lower || (digit && i > st)) { if (!inPart) { inPart = true; ++parts; } continue; }
        if (c == '_' && inPart) { inPart = false; continue; }
        break;
    }
    if (parts < 2 || !inPart || i - st < 6) return {};
    if (i != n && !(i + 1 < n && t[i] == ':' && t[i + 1] == ' ')) return {};
    if (t[st] < 'a' || t[st] > 'z') return {};
    return std::string(reinterpret_cast<const char*>(t + st), i - st);
}

// One routine's command names and the code it refers to outside itself (direct calls and jumps,
// and routines it takes the address of).
static void NamesAndCode(const rtx::opprints::Image& im, const rtx::opprints::Scan& s, std::uint32_t rva, std::uint32_t cap,
                         std::set<std::string>& names, std::set<std::uint32_t>* code) {
    using namespace rtx::opprints;
    std::uint32_t avail = 0;
    const std::uint8_t* p = im.At(rva, &avail);
    const auto e = im.ends.find(rva);
    const bool known = e != im.ends.end();
    const std::uint32_t len = known && e->second - rva < cap ? e->second - rva : cap;
    std::uint32_t at = 0; bool flowEnd = false;
    while (p && at < len) {
        if (!known && at > 0 && (s.IsStart(rva + at) || (flowEnd && at < avail && p[at] == 0xCC))) break;
        Insn in;
        if (at >= avail || !Decode(p + at, avail - at < 15 ? avail - at : 15, in)) break;
        if (in.rip && in.dispSize == 4 && in.dispAt >= 2 && p[at + in.dispAt - 2] == 0x8D) {
            std::int32_t d; std::memcpy(&d, p + at + in.dispAt, 4);
            const std::int64_t t = (std::int64_t)rva + at + in.len + d;
            const std::uint8_t* text = nullptr;
            if (const std::size_t n = TextAt(im, t, text)) { const std::string nm = CommandNameIn(text, n); if (!nm.empty()) names.insert(nm); }
            else if (code && im.InText(t)) code->insert((std::uint32_t)t);
        }
        if (code && in.immSize == 4 && (in.kind == kCall || in.kind == kJmp)) {
            std::int32_t rel; std::memcpy(&rel, p + at + in.immAt, 4);
            const std::int64_t t = (std::int64_t)rva + at + in.len + rel;
            if (im.InText(t) && !(t >= rva && t < (std::int64_t)rva + len)) code->insert((std::uint32_t)t);
        }
        at += in.len;
        flowEnd = in.kind == kRet || in.kind == kJmp || in.kind == kJmpOther;
    }
}

// The operations that spell their own command: a name counts when one handler alone carries it,
// in its own body or in a routine no other handler reaches, and that handler carries no other.
static std::map<std::uint32_t, std::string> SelfNames(const rtx::opprints::Image& im, const std::map<std::uint32_t, std::uint32_t>& handlers) {
    constexpr std::uint32_t kBody = 0x2000, kHelper = 0x1000;
    rtx::opprints::Scan s; s.im = &im;
    for (const auto& kv : im.ends) s.starts.push_back(kv.first);
    for (const auto& kv : handlers) s.starts.push_back(kv.second);
    std::sort(s.starts.begin(), s.starts.end());
    s.starts.erase(std::unique(s.starts.begin(), s.starts.end()), s.starts.end());
    std::map<std::uint32_t, std::vector<std::uint32_t>> opsOf;   // handler -> its operations
    for (const auto& kv : handlers) opsOf[kv.second].push_back(kv.first);
    std::map<std::uint32_t, std::set<std::string>> names;        // handler -> the names it carries
    std::map<std::uint32_t, std::set<std::uint32_t>> code;
    std::map<std::uint32_t, int> reached;
    for (const auto& kv : opsOf) {
        NamesAndCode(im, s, kv.first, kBody, names[kv.first], &code[kv.first]);
        for (const std::uint32_t c : code[kv.first]) ++reached[c];
    }
    for (const auto& kv : opsOf)
        for (const std::uint32_t c : code[kv.first])
            if (reached[c] == 1 && !opsOf.count(c)) NamesAndCode(im, s, c, kHelper, names[kv.first], nullptr);
    std::map<std::string, int> owners;
    for (const auto& kv : names) for (const auto& n : kv.second) ++owners[n];
    std::map<std::uint32_t, std::string> out;
    for (const auto& kv : names) {
        const std::string* only = nullptr; int mine = 0;
        for (const auto& n : kv.second) if (owners[n] == 1) { only = &n; ++mine; }
        if (mine != 1) continue;
        std::string up = *only;
        for (char& c : up) if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (opsOf[kv.first].size() == 1) out[opsOf[kv.first].front()] = up;
    }
    return out;
}

// The component operations: CC_X (the active component) and IF_X (a component by id) hand one shared
// routine to one of two runners, and the routine spells the pair's command as "cc_if_x". The runners
// are told apart by the names already known: each serves operations of one prefix only.
static std::map<std::uint32_t, std::string> ComponentNames(const rtx::opprints::Image& im, const std::map<std::uint32_t, std::uint32_t>& handlers,
                                                           const std::map<std::uint32_t, ExeOpName>& known) {
    constexpr std::uint32_t kBody = 0x2000, kRoutine = 0x1000;
    constexpr int kMinVotes = 12;
    static const std::string kPair = "cc_if_";
    rtx::opprints::Scan s; s.im = &im;
    for (const auto& kv : im.ends) s.starts.push_back(kv.first);
    for (const auto& kv : handlers) s.starts.push_back(kv.second);
    std::sort(s.starts.begin(), s.starts.end());
    s.starts.erase(std::unique(s.starts.begin(), s.starts.end()), s.starts.end());
    std::map<std::uint32_t, std::set<std::uint32_t>> code;       // operation -> the code it refers to
    std::map<std::uint32_t, int> perHandler;
    for (const auto& kv : handlers) ++perHandler[kv.second];
    struct Votes { int cc = 0, iff = 0; };
    std::map<std::uint32_t, Votes> votes;                        // routine -> prefixes of the operations that refer to it
    for (const auto& kv : handlers) {
        std::set<std::string> unused;
        NamesAndCode(im, s, kv.second, kBody, unused, &code[kv.first]);
        const auto k = known.find(kv.first);
        if (k == known.end()) continue;
        const std::string pre = k->second.name.substr(0, 3);
        if (pre != "CC_" && pre != "IF_") continue;
        for (const std::uint32_t c : code[kv.first]) { Votes& v = votes[c]; ++(pre == "CC_" ? v.cc : v.iff); }
    }
    std::map<std::uint32_t, const char*> runner;
    for (const auto& kv : votes) {
        const int lead = (std::max)(kv.second.cc, kv.second.iff), other = (std::min)(kv.second.cc, kv.second.iff);
        if (lead >= kMinVotes && other * 32 <= lead) runner[kv.first] = kv.second.cc > kv.second.iff ? "CC_" : "IF_";
    }
    std::map<std::uint32_t, std::map<std::string, std::vector<std::uint32_t>>> users;   // routine -> prefix -> operations
    for (const auto& kv : code) {
        if (perHandler[handlers.at(kv.first)] != 1) continue;
        const char* side = nullptr; bool mixed = false;
        for (const std::uint32_t c : kv.second) {
            const auto r = runner.find(c);
            if (r == runner.end()) continue;
            if (side && std::strcmp(side, r->second) != 0) mixed = true;
            side = r->second;
        }
        if (!side || mixed) continue;
        for (const std::uint32_t c : kv.second) if (!runner.count(c)) users[c][side].push_back(kv.first);
    }
    std::map<std::uint32_t, std::string> out;
    for (const auto& kv : users) {
        std::set<std::string> names;
        NamesAndCode(im, s, kv.first, kRoutine, names, nullptr);
        const std::string* only = nullptr; int mine = 0;
        for (const std::string& n : names) if (n.compare(0, kPair.size(), kPair) == 0) { only = &n; ++mine; }
        if (mine != 1) continue;
        std::string up = only->substr(kPair.size());
        for (char& c : up) if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        for (const auto& side : kv.second) if (side.second.size() == 1) out[side.second.front()] = side.first + up;
    }
    return out;
}

std::vector<ExeOpName> ExeOpNames(const std::wstring& exePath, std::vector<ExeOpName>* labels) {
    std::vector<ExeOpName> out;
    std::vector<std::uint8_t> f; Pe pe{};
    std::map<std::uint32_t, std::uint32_t> handlers;
    rtx::opprints::Image im;
    if (!ReadFile(exePath, f) || !ParsePe(f, pe) || !Handlers(pe, handlers) || !rtx::opprints::Open(f.data(), f.size(), false, im)) return out;
    std::map<std::uint32_t, ExeOpName> byOp;
    rtx::opprints::Prints pr;
    rtx::opprints::Take(im, handlers, pr);
    rtx::opprints::Named byCode;
    rtx::opprints::Resolve(pr, rtx::opprints::kRefs, rtx::opprints::kRefCount, byCode);
    for (const auto& kv : byCode.byName) {
        if (!Placeholder(kv.first)) byOp[kv.second] = { kv.second, kv.first, false };
        else if (labels) labels->push_back({ kv.second, kv.first, false });
    }
    // operations alike in code get no name here: the linker folds equal routines into one handler,
    // and its name belongs to one of the operations on it, not to all of them
    for (const auto& kv : SelfNames(im, handlers)) byOp[kv.first] = { kv.first, kv.second, true };
    for (const auto& kv : ComponentNames(im, handlers, byOp)) byOp[kv.first] = { kv.first, kv.second, true };
    // one name, one handler: a name two handlers end up with names neither
    std::map<std::string, std::set<std::uint32_t>> on;
    for (const auto& kv : byOp) on[kv.second.name].insert(handlers[kv.first]);
    for (const auto& kv : byOp) if (on[kv.second.name].size() == 1) out.push_back(kv.second);
    return out;
}

std::string ExeOpNamesJson(const std::wstring& exePath) {
    std::string o = "[";
    std::vector<ExeOpName> labels;
    for (const ExeOpName& n : ExeOpNames(exePath, &labels)) {
        if (o.size() > 1) o += ",";
        o += "{\"op\":" + std::to_string(n.op) + ",\"name\":\"" + n.name + "\",\"own\":" + (n.own ? "true" : "false") + "}";
    }
    for (const ExeOpName& n : labels) {
        if (o.size() > 1) o += ",";
        o += "{\"op\":" + std::to_string(n.op) + ",\"label\":\"" + n.name + "\"}";
    }
    // every operation's operand width: the script exporter decodes with the client loader's own
    std::vector<std::uint8_t> f; Pe pe{};
    if (ReadFile(exePath, f) && ParsePe(f, pe)) {
        const std::vector<std::uint8_t> widths = ScriptOperandWidths(pe);
        for (std::size_t op = 0; op < widths.size(); ++op) {
            if (!widths[op]) continue;
            if (o.size() > 1) o += ",";
            o += "{\"op\":" + std::to_string(op) + ",\"width\":" + std::to_string((int)widths[op]) + "}";
        }
    }
    return o + "]";
}

std::map<std::uint32_t, std::uint32_t> ExeHandlers(const std::wstring& exePath) {
    std::map<std::uint32_t, std::uint32_t> out;
    std::vector<std::uint8_t> f; Pe pe{};
    if (!ReadFile(exePath, f) || !ParsePe(f, pe) || !Handlers(pe, out)) out.clear();
    return out;
}


std::string BindingsText(const std::wstring& exePath) {
    std::vector<std::uint8_t> f;
    if (!ReadFile(exePath, f)) return "the exe could not be read\n";
    rtx::bindings::Map m;
    const ULONGLONG t0 = GetTickCount64();
    if (!rtx::bindings::Build(f.data(), f.size(), m)) return "the exe is not a client build\n";
    char head[96];
    std::snprintf(head, sizeof(head), "# built in %llu ms\n", (unsigned long long)(GetTickCount64() - t0));
    return head + rtx::bindings::Text(m);
}

// The values the game's enum registration carries: a constant, or for the values the game fills at
// start a global whose starting value is in the file.
std::string EnumCheckOf(const rtx::bindings::Map& m) {
    std::map<std::string, std::map<std::string, long long>> game;
    for (const rtx::bindings::Prop& p : m.props) {
        if (p.cls.compare(0, 5, "enum ") != 0 || p.kind != rtx::bindings::Prop::Constant) continue;
        if (p.global && !p.constant) continue;   // filled at start from nothing the file holds: not checked
        game[p.cls.substr(5)][p.name] = p.constant;
    }
    std::string out; int checked = 0;
    for (const rtx::official::Value& v : rtx::official::kAll) {
        auto e = game.find(v.enumName);
        if (e == game.end()) continue;   // an enum the game registers under another name, or not at all
        auto n = e->second.find(v.name);
        if (n == e->second.end()) continue;
        ++checked;
        if (n->second == v.value) continue;
        out += (out.empty() ? "" : "; ") + std::string(v.enumName) + "." + v.name + " published " + std::to_string(v.value) + ", the game " + std::to_string(n->second);
    }
    for (const auto& e : game) {   // a value the game registers in a published enum that the published list lacks
        bool published = false;
        for (const rtx::official::Value& v : rtx::official::kAll) if (e.first == v.enumName) published = true;
        if (!published) continue;
        for (const auto& n : e.second) {
            bool have = false;
            for (const rtx::official::Value& v : rtx::official::kAll) if (e.first == v.enumName && n.first == v.name) have = true;
            if (!have && !n.first.empty() && n.first[0] != '_') out += (out.empty() ? "" : "; ") + e.first + "." + n.first + " = " + std::to_string(n.second) + " not published";
        }
    }
    return checked ? out : std::string("not checked: no published enum found in the game's registration");
}

std::mutex g_projMu;
std::map<std::wstring, std::string> g_enumCheck;   // exe -> EnumCheckOf, kept with the projection

std::string EnumCheck(const std::wstring& exePath) {
    GameProjection(exePath);
    std::lock_guard<std::mutex> lk(g_projMu);
    auto it = g_enumCheck.find(FileKey(exePath));
    return it == g_enumCheck.end() ? std::string("not checked: the exe could not be read") : it->second;
}

GameView GameProjection(const std::wstring& exePath) {
    static std::wstring have; static GameView last;
    std::lock_guard<std::mutex> lk(g_projMu);
    const std::wstring key = FileKey(exePath);
    if (key.empty()) return {};
    if (key == have) return last;
    g_enumCheck.erase(key);
    wchar_t up[MAX_PATH] = {};
    const std::wstring file = GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH) ? std::wstring(up) + L"\\RuneToolsX\\projection-last.txt" : std::wstring();
    GameView v;
    if (!file.empty()) {
        std::wifstream in(file);
        std::wstring k;
        std::wstring enums;
        if (in && std::getline(in, k) && k == key && (in >> v.matrix >> v.viewport >> v.camera >> v.tickGlobal >> v.tickCounter) && v.matrix > 0) {
            in.ignore(1); std::getline(in, enums);
            if (enums.rfind(L"enums ", 0) == 0) { std::string e; for (wchar_t c : enums.substr(6)) e += (char)c; g_enumCheck[key] = e; have = key; last = v; return v; }
        }
        v = {};
    }
    std::vector<std::uint8_t> f;
    rtx::bindings::Map m;
    if (ReadFile(exePath, f) && rtx::bindings::Build(f.data(), f.size(), m)) {
        v.matrix = m.projection.matrix; v.viewport = m.projection.viewport; v.camera = m.projection.camera;
        v.tickGlobal = m.tick.global; v.tickCounter = m.tick.counter;
        g_enumCheck[key] = EnumCheckOf(m);
    }
    if (!file.empty() && v.matrix > 0) {
        std::wofstream o(file, std::ios::trunc);
        std::wstring e; for (char c : g_enumCheck[key]) e += (wchar_t)(unsigned char)c;
        if (o) o << key << L"\n" << v.matrix << L" " << v.viewport << L" " << v.camera << L" " << v.tickGlobal << L" " << v.tickCounter << L"\n" << L"enums " << e << L"\n";
    }
    have = key; last = v;
    return v;
}

std::string FormatsText(const std::wstring& exePath) {
    std::vector<std::uint8_t> f;
    if (!ReadFile(exePath, f)) return "the exe could not be read\n";
    rtx::bindings::Image im;
    if (!rtx::bindings::OpenImage(f.data(), f.size(), im)) return "the exe is not a client build\n";
    const ULONGLONG t0 = GetTickCount64();
    std::vector<rtx::configs::Format> all = rtx::configs::Read(im);
    { rtx::bindings::Map m; if (rtx::bindings::Build(f.data(), f.size(), m)) rtx::configs::Name(all, m); }
    char head[96];
    std::snprintf(head, sizeof(head), "# %d record kinds read in %llu ms\n", (int)all.size(), (unsigned long long)(GetTickCount64() - t0));
    return head + rtx::configs::Text(all);
}

const bool g_formatsLearner = (rtx::cache::gamefmt::Learner() = [] {
    std::wstring exe;
    { std::lock_guard<std::mutex> lk(g_formatsMu); exe = g_formatsExe; }
    if (exe.empty()) exe = L"C:\\ProgramData\\Jagex\\launcher\\rs2client.exe";
    LearnGameFormats(exe);
}, true);

int LearnGameFormats(const std::wstring& exePath) {
    { std::lock_guard<std::mutex> lk(g_formatsMu); g_formatsFrom = FileKey(exePath); }
    std::vector<std::uint8_t> f;
    rtx::bindings::Image im;
    if (!ReadFile(exePath, f) || !rtx::bindings::OpenImage(f.data(), f.size(), im)) return 0;
    std::vector<rtx::cache::gamefmt::Type> types;
    std::vector<rtx::configs::Format> all = rtx::configs::Read(im);
    { rtx::bindings::Map m; if (rtx::bindings::Build(f.data(), f.size(), m)) rtx::configs::Name(all, m); }
    for (rtx::configs::Format& x : all) {
        rtx::cache::gamefmt::Type t; t.decoder = x.decoder; t.shape = std::move(x.shape); t.kind = std::move(x.kind); t.field = std::move(x.field);
        types.push_back(std::move(t));
    }
    const int n = (int)types.size();
    rtx::cache::gamefmt::Set(std::move(types));
    return n;
}

std::string PathsText(const std::wstring& exePath) {
    BuildPaths b; std::string full;
    if (!PathsOf(exePath, b, &full)) return "the exe or its operation registrar could not be read\n";
    char head[160];
    std::snprintf(head, sizeof(head), "%s: %d handlers, %d with every result resolved\n", b.label.c_str(), b.handlers, b.resolved);
    std::string o = head;
    std::vector<std::pair<int, std::uint16_t>> top;
    for (const auto& kv : b.unknown) top.push_back({ kv.second, kv.first });
    std::sort(top.rbegin(), top.rend());
    for (int k = 0; k < rtx::paths::kStacks; ++k) {
        char t[160];
        std::snprintf(t, sizeof(t), "# %s stack: values at ST+0x%llX, count at ST+0x%llX (%d handlers agree)\n", b.stacks[k].name,
                      (unsigned long long)b.stacks[k].base, (unsigned long long)b.stacks[k].count, b.stackVotes[k]);
        o += t;
    }
    o += "# instructions not followed, by opcode (1xx: 0F xx, 2xx: 0F 38/3A, 0: other):";
    for (std::size_t i = 0; i < top.size() && i < 30; ++i) { char t[40]; std::snprintf(t, sizeof(t), " %03X x%d", top[i].second, top[i].first); o += t; }
    return o + "\n" + full;
}

std::string PathsHistory(const std::vector<std::wstring>& exes) {
    std::vector<BuildPaths> builds(exes.size());
    std::string o;
    for (std::size_t i = 0; i < exes.size(); ++i) {
        if (!PathsOf(exes[i], builds[i], nullptr)) { o += "cannot read build " + std::to_string(i) + "\n"; return o; }
        char line[200];
        std::snprintf(line, sizeof(line), "build %zu: %s, %d handlers, %d fully resolved, %zu names with root paths\n", i, builds[i].label.c_str(), builds[i].handlers, builds[i].resolved, builds[i].pushes.size());
        o += line;
    }
    for (std::size_t i = 1; i < builds.size(); ++i) {
        const BuildPaths& a = builds[i - 1]; const BuildPaths& b = builds[i];
        int both = 0, same = 0, rootMoved = 0, innerMoved = 0, strideChanged = 0, shape = 0, lost = 0, gained = 0;
        std::map<std::string, std::set<std::string>> rootMoves;   // "old -> new" root field, by the names that show it
        std::map<std::string, std::set<std::string>> innerMoves;
        std::vector<std::string> shapes;
        for (const auto& kv : a.pushes) {
            auto it = b.pushes.find(kv.first);
            if (it == b.pushes.end()) { if (!b.ops.count(kv.first)) continue; ++lost; continue; }
            ++both;
            if (kv.second == it->second) { ++same; continue; }
            if (kv.second.size() != it->second.size()) { ++shape; if (shapes.size() < 40) shapes.push_back(kv.first); continue; }
            bool rm = false, im = false, sc = false, sh = false;
            for (std::size_t k = 0; k < kv.second.size(); ++k) {
                const auto x = StepsOf(kv.second[k]), y = StepsOf(it->second[k]);
                if (x.size() != y.size()) { sh = true; continue; }
                for (std::size_t s = 0; s < x.size(); ++s) {
                    if (x[s] == y[s]) continue;
                    if (x[s].find('[') != std::string::npos || y[s].find('[') != std::string::npos) {
                        const auto bx = x[s].substr(0, x[s].find('[')), by = y[s].substr(0, y[s].find('['));
                        if (bx == by) { sc = true; continue; }
                    }
                    if (s == 2) { rm = true; rootMoves[x[s] + " -> " + y[s]].insert(kv.first); }
                    else if (s > 2) { im = true; innerMoves[x[s] + " -> " + y[s] + " (step " + std::to_string(s - 1) + ")"].insert(kv.first); }
                    else sh = true;
                }
            }
            if (sh) { ++shape; if (shapes.size() < 40) shapes.push_back(kv.first); }
            else { if (rm) ++rootMoved; if (im) ++innerMoved; if (sc) ++strideChanged; }
        }
        for (const auto& kv : b.pushes) if (!a.pushes.count(kv.first) && a.ops.count(kv.first)) ++gained;
        // the root field each name reads in both builds: old -> new, from chains of the same shape
        std::map<std::int64_t, std::map<std::int64_t, int>> fieldMap;
        for (const auto& kv : a.pushes) {
            auto it = b.pushes.find(kv.first);
            if (it == b.pushes.end() || kv.second.size() != it->second.size()) continue;
            for (std::size_t k = 0; k < kv.second.size(); ++k) {
                const auto x = StepsOf(kv.second[k]), y = StepsOf(it->second[k]);
                if (x.size() != y.size() || x.size() < 3) continue;
                const std::int64_t ox = std::strtoll(x[2].c_str() + 1, nullptr, 16), oy = std::strtoll(y[2].c_str() + 1, nullptr, 16);
                ++fieldMap[ox][oy];
            }
        }
        // and every root field a name reads, paired in order: an insertion keeps the order of fields
        auto rootsOf = [](const std::set<std::string>& chains) {
            std::set<std::int64_t> r;
            for (const std::string& c : chains) { const auto st = StepsOf(c); if (st.size() >= 2) r.insert(std::strtoll(st[1].c_str() + 1, nullptr, 16)); }
            return std::vector<std::int64_t>(r.begin(), r.end());
        };
        for (const auto& kv : a.reads) {
            auto it = b.reads.find(kv.first);
            if (it == b.reads.end()) continue;
            const auto x = rootsOf(kv.second), y = rootsOf(it->second);
            if (x.size() != y.size()) continue;
            for (std::size_t k = 0; k < x.size(); ++k) ++fieldMap[x[k]][y[k]];
        }
        // a field paired two ways keeps the pairing most names agree on, when it is a clear majority
        for (auto& kv : fieldMap) {
            if (kv.second.size() < 2) continue;
            int total = 0, best = 0; std::int64_t at = 0;
            for (const auto& c : kv.second) { total += c.second; if (c.second > best) { best = c.second; at = c.first; } }
            if (best * 4 >= total * 3) kv.second = { { at, best } };
        }
        // each field predicted from its neighbours alone: the shift of the nearest field below when the
        // nearest above agrees (an update inserts fields, so everything between two anchors moves alike)
        std::vector<std::pair<std::int64_t, std::int64_t>> pts;   // old, shift (a field mapped two ways is left out)
        for (const auto& kv : fieldMap) if (kv.second.size() == 1) pts.push_back({ kv.first, kv.second.begin()->first - kv.first });
        int right = 0, wrong = 0, open = 0;
        std::string segs;
        for (std::size_t k = 0; k < pts.size(); ++k) {
            if (k == 0 || pts[k].second != pts[k - 1].second) {
                char sg[64]; std::snprintf(sg, sizeof(sg), " from 0x%llx %+lld", (unsigned long long)pts[k].first, (long long)pts[k].second);
                segs += sg;
            }
            if (k == 0 || k + 1 == pts.size()) { ++open; continue; }
            if (pts[k - 1].second != pts[k + 1].second) { ++open; continue; }
            if (pts[k - 1].second == pts[k].second) ++right; else ++wrong;
        }
        char fl[200];
        std::snprintf(fl, sizeof(fl), "  root fields mapped: %zu; from their neighbours alone %d right, %d wrong, %d not decidable (an insertion between the neighbours or an end)\n  shifts:", pts.size(), right, wrong, open);
        const std::string shiftText = std::string(fl) + segs + "\n";
        char line[400];
        std::snprintf(line, sizeof(line), "\n== build %zu -> %zu: %d names with root paths in both, %d unchanged; %d moved a root field, %d an inner field, %d a stride; %d changed shape; %d lost, %d gained a resolved path\n",
                      i - 1, i, both, same, rootMoved, innerMoved, strideChanged, shape, lost, gained);
        o += line;
        o += shiftText;
        for (const auto& kv : rootMoves) {
            o += "  root " + kv.first + ":";
            int n = 0; for (const auto& nm : kv.second) { if (n++ < 6) o += " " + nm; }
            if (kv.second.size() > 6) o += " +" + std::to_string(kv.second.size() - 6);
            o += "\n";
        }
        for (const auto& kv : innerMoves) {
            o += "  inner " + kv.first + ":";
            int n = 0; for (const auto& nm : kv.second) { if (n++ < 6) o += " " + nm; }
            if (kv.second.size() > 6) o += " +" + std::to_string(kv.second.size() - 6);
            o += "\n";
        }
        if (!shapes.empty()) {
            o += "  shape:";
            for (const auto& nm : shapes) o += " " + nm;
            o += "\n";
        }
    }
    return o;
}

}  // namespace rtx::calib
