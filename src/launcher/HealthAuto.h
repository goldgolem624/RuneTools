#pragma once
// The health check run by itself. A client whose exe or cache fingerprint builds.txt has not
// reviewed, and a cache update under a running client, queue one run; it starts once the client
// is in world with the companion booted and has settled, or after three minutes as an incomplete
// run. The panel's manual run goes through the same start and poll, so one run at a time is
// shared and a page picks up a run it did not start. The script export game text is rebuilt from
// starts the same way when no game text table matches the game's scripts (GameText.h).
//
// What a player is told comes from the user view (LatestJson "user"): a failing row counts once it
// fails again in a run 30 s or more after its first failure on the same build (a recheck is queued
// 45 s on for that), a minor row (HealthRun.h) never counts, and a feature counts as in use when a
// client page lists it (SetUses). Only the automatic runs and their rechecks raise the banner.
#include <cstdint>
#include <string>

namespace rtx::launcher::healthauto {

void ClientAttached(std::uint32_t pid);        // Dock::EnsureClient
void ClientGone(std::uint32_t pid);            // Dock::RemoveClient, dead client
void CacheChanged(std::uint64_t generation);   // Dock::Tick after the UI layers reloaded
void Tick();                                   // Dock::Tick; throttled inside

// Starts a run unless one is running; returns the seq the finished run will not equal (the
// panel's protocol). `trigger`: manual, new exe, cache update, recheck. `fresh`: the game build or
// cache is new to this PC (the launcher says it checks the game while it runs).
std::uint64_t Start(std::uint32_t pid, const std::string& pinsJson, const std::string& trigger, bool fresh = false);
// {"running":bool,"seq":n,"run":<the last finished run or null>}
std::string PollJson();
// {"seq":n,"running":bool,"trigger":"..","fresh":bool,"pending":{pid,trigger,why,version,stamp,fresh}|null,
//  "user":{state,origin,banner,dot,features,quiet,waiting,minor,complete,key,recheckIn}|null,
//  "run":<the last finished run when seq != since, else null>}
std::string LatestJson(std::uint64_t since);
// The readable form of a history run by name, or of the last finished run when the name is empty.
std::string SummaryText(const std::string& name);
// What a client page has in use, as {"<feature name, lower case>":"<label to show>"}: its open
// panels with the names the health rows give them, the overlay layers on, the plugins installed.
void SetUses(std::uint32_t pid, const std::string& usesJson);

}  // namespace rtx::launcher::healthauto
