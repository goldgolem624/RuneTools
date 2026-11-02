#pragma once
// Developer NPC mapping, for runetools.io accounts with the developer or admin role only (GET
// /api/client/npcmap/me says whether this PC's linked account may; nothing is sampled or sent for anyone
// else). While recording, the NPCs of every in-game client are read once a second from the same scene the
// plugin API's state.scene() serves; a new NPC, a move and a keep-alive every 6 s per NPC are sent in
// batches, with the stretches of time the player stood in each map square. Followers and pets (NPC config
// params 75 and 5051) are left out, and nothing is read for the map inside an instance (the game's own zone
// table for the scene says when the player is in one). The site merges every developer's sightings into
// spawns and says which map squares are complete, per floor.
// In game: boxes on NPCs, green when their spawn is mapped and red when not, and a border on the ground
// around the map squares next to the player, green complete, yellow partial, red none, grey visited and empty.
// Two threads of its own do the reading and the talking to the site; no call here waits on either.
#include <cstdint>
#include <string>

namespace rtx::launcher::npcmap {

void Start();   // starts the threads once; they idle until the account is allowed and something is on

// The panel's state for one client, from memory. `watching`: the panel is on screen, so the client's
// position and map square are read even while nothing is switched on (for a few seconds after each ask).
// `pick`: "rx,ry" of the square picked on the panel map ("" none); while it is asked for, that square is read
// again with the player's own. The squares in use and the map box are read every 20 s and at once after
// every sightings call the site took.
//   {"access":"unlinked"|"checking"|"allowed"|"denied"|"unavailable"|"offline","role":"..",
//    "record":bool,"colours":bool,"squares":bool,
//    "net":{"state":"idle"|"ok"|"offline"|"waiting","retryIn":s,"lastOk":unix ms,"note":".."},
//    "sent":{"samples":n,"posts":n,"pending":n,"presence":n},
//    "client":{"inWorld":bool,"instance":bool,"world":n,"x":n,"y":n,"plane":n,
//              "npcs":n,"mapped":n,"unmapped":n,"unknown":n},                      (absent until read)
//    "box":{"plane":p,"x0":..,"y0":..,"x1":..,"y1":..,"age":s,
//           "regions":[[rx,ry,status,npcs,mapped,watchedMinutes],..]},             (absent until fetched)
//    "here":{"rx":..,"ry":..,"plane":..,"status":n,"watched":n,"age":s,
//            "spawns":[["name",mapped,total],..]},                                  (absent until fetched)
//    "pick":{..as "here", for the picked square..},                                  (absent until fetched)
//    "export":{"state":"idle"|"working"|"done"|"failed","path":"..","bytes":n,"spawns":n}}
// status: 0 none, 1 partial, 2 complete. A map square inside the box and missing from "regions" is none.
std::string StateJson(std::uint32_t pid, bool watching, const std::string& pick);

// "record" | "colours" | "squares", remembered on this PC (%USERPROFILE%\RuneToolsX\npcmap.txt).
void SetOption(const std::string& key, bool on);
// Ask the site again now: access, the map around each client and the squares in view.
void Recheck();
// Every spawn for the server import, saved under %USERPROFILE%\RuneToolsX\npcmap\ (progress in "export").
void Export();
void OpenExportFolder();

// --npcmap-test <base-url> <script.json>: the sampling rules, the batches and every call against a stand-in
// server on this PC, fed a script of scenes instead of a game. The account link is not used: the token comes
// from RTX_DEV_TOKEN. Writes a JSON report; returns the process exit code.
int CliTest(const std::wstring& base_url, const std::wstring& script_path, std::string& report);

}  // namespace rtx::launcher::npcmap
