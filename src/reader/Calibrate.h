#pragma once
// Client offsets found from the client itself, so a game update moves them without a rebuild.
//
// The client registers every scripting-engine operation in one routine, each with the same two
// instructions: the operation's number and the address of its handler. That gives every handler.
// The numbers are scrambled per build, so each handler is named by its own code (OpPrints.h in the
// companion folder): no export of the game's scripts is needed. Where the launcher keeps one
// (cs2\opcodes.json) it adds the names the code did not settle, and is only used when the build
// the launcher labelled it with (cs2\client_version.txt) is the exe's own. Either way five handlers
// that name themselves in their error text have to sit under their names. A handler reads the
// client's state through fixed displacements from the root, and those displacements are the
// offsets the reader needs. Each rule below names an operation and the instruction shape to look
// for in its handler; the displacement in that instruction is the offset. A rule whose shape is
// found with two different displacements, or not at all, yields nothing, and the compiled
// constant stays in force.
//
// Static read of the exe on disk: no process is touched.
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace rtx::calib {

enum class Outcome : int { Found, Moved, NotFound, Ambiguous, NoOp, NoHandler };

struct Found {
    const char*  name;       // the constant's name in Reader.cpp
    std::uint32_t compiled;  // what the build was compiled with
    std::uint32_t found;     // what the exe says; 0 = not found
    const char*  op;         // the operation that proved it
    Outcome      status = Outcome::NotFound;
    bool         ref = false;   // a compiled table's offset: reported against its compiled value
    bool         applied = false;   // read through Use() by the reader: the found value is in force
    const char*  what = nullptr;    // what the client keeps there, when the name alone does not say
};

// Runs once per exe file and table (path + size + write time); later calls return the same table.
// `opcodesJson` is the launcher's cs2\opcodes.json, with client_version.txt beside it. Empty
// result: the exe or the table could not be read, the table is from another build, a handler that
// names itself sits under another number, or the registrar was not recognised; nothing is
// calibrated then and Why() says which.
const std::vector<Found>& Run(const std::wstring& exePath, const std::wstring& opcodesJson);

// The offset to use for `name`: the found one when there is one, else `compiled`. A rule read this
// way counts as applied: Results() lists it and References() no longer does.
std::uint32_t Use(const char* name, std::uint32_t compiled);

// One line per rule, for the log.
std::string Report();

// The rules as the last Run left them (compiled values filled in by Use): the reader's own offsets
// and every table offset read through Use(). References() are the rules for offsets the compiled
// tables (MainDataOffsets.h, SceneOffsets.h, literals in the companion) still carry unapplied: what
// the client says, against the compiled value, ready for an update.
std::vector<Found> Results();
std::vector<Found> References();

// --calib-check: every rule against an exe and an operation table on disk, as text. The table's
// build label is not required (the self-naming handlers still have to agree); nothing is applied.
std::string CheckText(const std::wstring& exePath, const std::wstring& opcodesJson);

// --op-prints: the table operations are named from (companion/OpPrintsTable.h), as a header,
// made from exes whose script export is at hand: {exe, its opcodes.json} each. With `basePath`,
// the shipped table, its rows are built on: a name keeps its handler while that handler's code is
// still found in a build, the export names the rest, and the shipped placeholder labels stay (the
// rules are keyed to them). `labels`: shipped placeholder labels with the operation number their
// handler has in the given builds (`--name unk11164=1234`), for a handler the shipped rows no longer
// find: the builds' rows for it go in under that label. Empty when a file cannot be read or an
// export is not its exe's; `log` says what each build gave.
// A label that is a real name takes its operation from the export's names (the export's own name
// for that operation, and the same name on another operation, are left out); `drop` are names
// whose shipped rows are left out before anything is added (a name the table carries on the wrong
// handler).
std::string OpPrintsTable(const std::vector<std::pair<std::wstring, std::wstring>>& builds, const std::wstring& basePath,
                          const std::vector<std::pair<std::string, std::uint32_t>>& labels, std::string& log,
                          const std::vector<std::string>& drop = {});

// Why nothing was calibrated, empty when the rules ran. Kept with the last Run.
std::string Why();

// The operation table's own state at the last Run.
struct TableState {
    int handlers = 0, names = 0;
    std::string label;           // client_version.txt as written
    std::string exeVersion;      // the exe's version resource
    std::uint32_t exeStamp = 0;  // the exe's PE time stamp
    bool usable = false;         // there are names to calibrate with
    int fromCode = 0;            // names the handlers earned by their own code
    bool exportUsed = false;     // the script export is this build's and its names are in use
    int differ = 0;              // names the export and the code give to different handlers (the code's stand)
    int differRuled = 0;         // of those, names a calibration rule reads
    std::string exportNote;      // why the export is not used, empty when it is
};
TableState Table();
// Every operation name in use, with this exe's number: the handlers' own code, plus the export's
// names where an export of this build is kept.
std::map<std::string, std::uint32_t> OpNames();

// The handlers that name themselves in their error text, checked against the table's numbers.
struct SpotCheck { std::string text, op; int number = -1; std::string owners; int ok = -1; };   // ok: 1 agrees, 0 disagrees, -1 not checkable
std::vector<SpotCheck> SpotChecks();

// An operation of the exe on disk with the name its own code gives it. `own`: the handler spells
// the name itself (the command name in its error text); else the name is the print table's.
struct ExeOpName { std::uint32_t op = 0; std::string name; bool own = false; };
// Every operation the exe's code names, no script export involved: the handlers that spell their
// command, then the print table's real names (a name several operations share when they are one
// handler). Placeholder labels are left out. Empty when the exe or its registrar cannot be read.
// `labels`: takes the placeholder labels instead of dropping them.
std::vector<ExeOpName> ExeOpNames(const std::wstring& exePath, std::vector<ExeOpName>* labels = nullptr);
// The same as a JSON array for the script exporter: [{"op":N,"name":"X","own":true}, ...], then the
// nameless operations by the label the print table knows their code by: {"op":N,"label":"unk11190"}.
std::string ExeOpNamesJson(const std::wstring& exePath);

// --getter-paths: every operation of an exe with what each result reads, as text (name, number,
// result slot, value); root chains are what the history compares.
std::string PathsText(const std::wstring& exePath);
// --api-map: the game's scripting interface as a map of its data, class by class: each property
// name with the member, getter or in-place routine it is bound to and what that reads.
std::string BindingsText(const std::wstring& exePath);
// Where the game's own world-to-screen routine keeps its matrix, viewport and camera position
// (-1: not read). Worked out once per exe and remembered on this PC.
struct GameView { long long matrix = -1, viewport = -1, camera = -1, tickGlobal = -1, tickCounter = -1; };
GameView GameProjection(const std::wstring& exePath);
// The plugin API's published enum values against the ones the game registers: "" when they agree,
// else "Enum.NAME published X, the game Y; ..." (also "not checked" when the exe could not be read).
std::string EnumCheck(const std::wstring& exePath);
// The game's cache record shapes, read from its decoders: as text, and handed to the cache decoders.
std::string FormatsText(const std::wstring& exePath);
int LearnGameFormats(const std::wstring& exePath);
// --getter-history: builds in order, each compared with the one before by operation name: which
// results kept their root chain, which moved a root field or an inner one, which changed shape.
std::string PathsHistory(const std::vector<std::wstring>& exes);
// --fill-test: the first build is remembered (in `scratchFile`, not the user's own), then on the second
// every rule result is dropped and the paths and the layout place them again: how many come back right.
std::string FillTest(const std::wstring& oldExe, const std::wstring& newExe, const std::wstring& scratchFile);
// Every handler the exe on disk registers, by this build's operation number: number -> handler RVA.
// Read now, not cached. Empty when the exe or its registrar cannot be read.
std::map<std::uint32_t, std::uint32_t> ExeHandlers(const std::wstring& exePath);

// ---- PE helpers shared with the code check ----
struct Section { std::string name; std::uint32_t rva = 0, vsize = 0, raw = 0, rawSize = 0, flags = 0; };
struct Pe {
    const std::uint8_t* base = nullptr; std::size_t size = 0;
    std::uint64_t imageBase = 0;
    std::uint32_t textRva = 0, textRaw = 0, textSize = 0;
    std::uint32_t stamp = 0, sizeOfImage = 0;
    std::uint32_t importRva = 0, importSize = 0, pdataRva = 0, pdataSize = 0;
    std::vector<Section> sections;
};
bool ReadFile(const std::wstring& path, std::vector<std::uint8_t>& out);
bool ParsePe(const std::vector<std::uint8_t>& f, Pe& pe);
const std::uint8_t* At(const Pe& pe, std::uint32_t rva, std::size_t n);   // file bytes at an RVA, null when outside the raw data
const Section* SectionOf(const Pe& pe, std::uint32_t rva);
bool Handlers(const Pe& pe, std::map<std::uint32_t, std::uint32_t>& outByOp);   // op -> handler RVA
// Each operation's operand width in a script, by this build's number: 1 or 4 bytes, 0 = not
// registered. Empty when the registrar is not recognised.
std::vector<std::uint8_t> ScriptOperandWidths(const Pe& pe);
// The actor's overhead object (hitsplats and head bars): the actor field the client loads just
// before indexing the head-bar vector (imul by its 0x1B0 element size). 0 when the code does not
// give exactly one.
std::uint32_t OverheadFromCode(const Pe& pe);
// Where the game gives the arrow manager its turn every frame (the companion's arrow-frame hook):
// both marker managers inside the root and the size of their slots; and, from the arrow message
// routine, where the arrow manager keeps its request records (0 when not read). ok is false unless
// the site is found exactly once with root-sized displacements.
struct ArrowSite { bool ok = false; std::uint32_t arrow = 0, trail = 0, slot = 0, requests = 0, requestSize = 0; };
ArrowSite ArrowSiteFromCode(const Pe& pe);
bool OpTable(const std::wstring& path, std::map<std::string, std::uint32_t>& out);
std::string ExeBuild(const std::wstring& path);
std::wstring FileKey(const std::wstring& path);

// Handlers whose body takes the address of the string ending in `text` (lea reg,[rip+..]).
std::vector<std::uint32_t> HandlersNaming(const Pe& pe, const std::map<std::uint32_t, std::uint32_t>& byOp, const char* text);

}  // namespace rtx::calib
