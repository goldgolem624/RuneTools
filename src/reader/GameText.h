#pragma once
// Game text: the table of the game's own tooltip scripts translated to JavaScript (window.GAME_TEXT).
// Two tables can run: the one shipped with the app (core/rtx-gametext.js, built from the scripts its
// "script" pins record) and the one the page builds from the script export after a game update
// (core/rtx-gametext-gen.js), kept in %USERPROFILE%\RuneToolsX\gametext with the fingerprint of every
// script it was built from (built.json). The judgement says which of them matches the game's scripts
// now, and which scripts changed under a table that does not, so the page can leave the paths through
// them off until a table built from the new scripts is in. The launcher brings the export up to date
// when no table matches (HealthAuto); the health check reports the table in use and its gaps.
#include "HealthRun.h"

#include <cstdint>
#include <string>
#include <vector>

namespace rtx::gametext {

std::wstring Dir();                          // %USERPROFILE%\RuneToolsX\gametext
void SetBundled(const std::wstring& path);   // the shipped table the page loads (Dock::Init)
void SetExportProbe(bool (*running)());      // whether the script export runs now (Dock::Init)

// An arm (buff struct id) or a path ("script 10761") of a root that has no text, and what it comes
// down to: engine ops the runtime lacks, scripts that did not parse ("engine op callback"). `known`:
// the table had it, for the same causes, when it was bundled or last reviewed (known.json, else the
// bundled table's own list); only a gap that is not known is a warning.
struct Gap { std::string root, key, why; std::vector<std::string> causes; bool known = false; };

struct State {
    bool judged = false;            // false: the cache is not readable, or the client's script operands are not known yet
    std::string waitWhy;            // why it is not judged
    std::uint64_t gen = 0;          // cache generation judged
    std::string table = "bundled";  // the table to run: "saved" or "bundled"
    bool current = false;           // every script the table to run was built from is the same in the cache now
    bool savedCurrent = false;      // the saved table is (nothing to translate)
    bool bundledCurrent = false;    // the bundled table is
    std::vector<int> changed;       // scripts of the table to run that changed since it was built
    int sources = 0;                // scripts the table to run was built from
    std::string savedWhy;           // why the saved table does not run, empty when it does
    std::string made, builtFrom;    // the saved table: when it was built, from the export of which date
    std::string stamp;              // the saved table's content: "<fnv>-<size>"
    std::vector<std::string> coverage;   // "buff: 95 of 95 arms have text", "item: translated; 2 reachable gap(s):"
    std::vector<Gap> gaps;          // of the table to run
    // the script export the page translates
    bool exportOk = false;          // there is one
    bool exportRunning = false;     // an export runs now
    std::string exportDate;         // its meta.json date
    std::string exportBehind;       // why it is behind the cache (or still running), empty when it matches
    std::vector<int> exportFailed;  // scripts it could not decompile
    // what the launcher did about it
    std::string failure;            // the last rebuild from this export failed, and why
    std::string exportNote;         // the last export the launcher started could not start, and why
    bool saving = false;            // a rebuilt table is being written
};

// Judges now on the calling thread (the health run): reads the saved and bundled tables, the pins,
// the export and the cache's script fingerprints. A table recorded with canonical hashes is compared
// on them; without the client's script operands there are none, and the judgement waits for them
// (three minutes at most) unless `rawNow` compares the raw hashes at once, as the pins do.
State Judge(bool rawNow = false);
// The last judgement, without waiting: a new one starts on a worker thread when the cache generation,
// the export or the saved table changed since. judged = false until the first is done.
State Latest();

// The page's view, for the bridge: the judgement, plus "translate" (with the struct dump's param
// types) for the one page whose turn it is to rebuild the table.
std::string PageJson(std::uint32_t pid);
// The saved table's text when it is whole (size and hash as built.json records), else empty.
std::string SavedText();
// A script of the export, false when the export has none.
bool ExportScript(int id, std::string& text);
// The page's rebuild. `js` is the table, `facts` its build facts as JSON: export (the export's date),
// sources (every script read), translated, report (coverage lines), gaps. The cache's fingerprints of
// the sources are taken and both files written on a worker thread; returns {"ok":true,"stamp":".."}
// at once, or {"err":".."}. An empty `js` records facts.error as the rebuild's failure for that
// export, and facts.reject (a stamp) marks a saved table that did not load.
std::string Save(const std::string& js, const std::string& facts);
// The launcher started the export for game text: empty `err` when it did, else why it did not.
void NoteExport(const std::string& err);
// The build was marked reviewed: the gaps of the table in use become the known ones (known.json).
// Judges on a worker thread; returns at once.
void AcceptGaps();

// The health rows: Game text: table (the table in use against the game's scripts, and what the
// rebuild waits on) and one row per root: arms or paths without text, by the op they come down to,
// a warning only for those that are not known, the known ones a note on a passing row.
void Report(rtx::health::Run& run, const State& s);

}  // namespace rtx::gametext
