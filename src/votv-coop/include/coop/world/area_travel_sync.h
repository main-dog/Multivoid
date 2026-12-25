// coop/world/area_travel_sync.h -- synchronized group travel between untitled_1 and sl_caves.
//
// In a running co-op session:
// - Disallowed sub-levels (everything except untitled_1 and sl_caves) are refused at
//   area_transition_C::actionName("Enter") and lib_C::load level as area BEFORE save_slot->save
//   or createAreaSlot can run, preventing host save metadata corruption.
// - Allowed transitions (sl_caves <-> untitled_1) are host-authoritative: a client cancels locally
//   and sends AreaTravelIntent; the host validates reach, cooldown and active-event gate, grants
//   MV-H34 replay credits to every connected client, broadcasts AreaTravelGo, flushes for ~150 ms,
//   and then both host and clients run preparePlayerDataForTransfer() + save + load level as area.
// - Clients write only inside their throwaway zcoop_* scratch folder (save_block::ScopedScratchAreaWrite).
#pragma once

#include <string>

namespace coop::net {
class Session;
struct AreaTravelIntentPayload;
struct AreaTravelGoPayload;
}  // namespace coop::net

namespace coop::area_travel_sync {

void Install(coop::net::Session* session);
void Tick();
void OnDisconnect();

// Receive handlers (game thread, from event_dispatch).
void OnIntent(int senderSlot, const coop::net::AreaTravelIntentPayload& p);
void OnGo(const coop::net::AreaTravelGoPayload& p);

// True while the host has an authorized group area travel in flight (before world re-seed settles).
bool HostTravelInFlight();

// True when run_end_travel::OnLoadLevelPre should let this authorized loadLevel(level) pass through.
bool IsAuthorizedTravel(const std::wstring& level);

// Client: true (and clears) when a synchronized return from sl_caves to untitled_1 just ran,
// so net_pump places the client near the cave exit / host instead of KPP/base bed.
bool ConsumeRecentAreaReturnToMain();

// Called by registry_reaper once a new gameplay world has been re-seeded after a travel.
void OnWorldReseeded(coop::net::Session& session, void* newWorld);

// Strict allowlist of co-op travel targets (untitled_1 and sl_caves, case-insensitive).
bool IsCoopAllowedTravelLevel(const std::wstring& level);

}  // namespace coop::area_travel_sync
