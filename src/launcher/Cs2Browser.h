// CS2 Scripts panel backend: runs the cs2export sidecar (separate GPL process) and serves its output.
#pragma once
#include <string>

namespace cs2browser {

// %USERPROFILE%\RuneToolsX\cs2 (created on demand).
std::wstring OutDir();

// {"running":bool,"sidecar":bool,"meta":<meta.json|null>,"progress":<progress.json|null>}
std::string StatusJson();

// Spawn the sidecar (node dist/cs2export.js <outdir> [--official <outdir>\official], the second when the
// launcher has Jagex's names to dump there). {"ok":true} or {"err":"..."}. `background`: a run the
// launcher starts by itself, at below normal priority so the game keeps its frames.
std::string StartExtract(bool background = false);

// An extraction runs now. Never waits: true while another call holds the backend (a run starting).
bool Running();

// Terminate a running extraction. {"ok":bool}
std::string Cancel();

// Case-insensitive substring search over every extracted script.
// {"query":"..","files":N,"truncated":bool,"results":[{"id":n,"line":n,"text":".."}]}
std::string SearchJson(const std::string& query, int max_results);

// One script's text, chunked. {"id":n,"size":n,"offset":n,"more":bool,"text":".."}
std::string ScriptJson(int id, size_t offset);

// {"varbit":{"<id>":"name"},"varp":{..},"varc":{..}} (official names first; with them also the other
// var domains and "guessed") or {} when never extracted.
std::string NamesJson();
// Baked switch maps from the last extraction; "{}" when none has been run.
std::string SwitchesJson();

}  // namespace cs2browser
