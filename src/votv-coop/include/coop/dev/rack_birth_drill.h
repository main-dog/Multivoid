// coop/dev/rack_birth_drill.h -- [dev] a drive rack born holding rows reaches the client through the rack lane.
//   HOST   -- once a client's world is ready, spawns a drive rack and fills rows 0-3 in that same tick, then
//             judges the rack lane's first sight of it: the lane must have broadcast a canonical for it.
//   CLIENT -- must end holding the host's four rows, and send the host no op (the rig's --absent lines
//             "take idx=" and "set idx=" judge that half).
// Lines: "[RACK-BIRTH] host HOLD" (the rack as the host filled it, with its digest), "[RACK-BIRTH] host ANNOUNCED"
// (the rack lane broadcast its canonical), "[RACK-BIRTH] client DONE" (the run's end, with the client's digest)
// and "[RACK-BIRTH] FAIL" (a verdict against). The two digests must be equal (the rig's --compare).
// Run, on both peers: --config rack_birth_drill=1 --done-marker '[RACK-BIRTH] client DONE'
//                     --fail-marker '[RACK-BIRTH] FAIL'
// VOTVCOOP_RACK_RETURN_TEST=1 on both peers extends this to a real hotbar pickup
// and placement. Require [RACK-RETURN] ... after ... PASS on both. Reconnect
// with only the birth drill on the client and compare key, eid and digest.
// VOTVCOOP_RACK_FULL=1 on every peer tests all 16 slots instead of four.
// Add VOTVCOOP_RACK_BAG=1 to exercise inventory pickup and the bag screen's dropItems.
// VOTVCOOP_RACK_QUICK_TAKE=1 takes the last disk on the same tick as the bag pickup.
// VOTVCOOP_RACK_TRAVEL=1 with BAG instead travels to caves with the rack in the bag.
// Only run this variant on a disposable save, since the game saves on travel.
// For a separate run, set VOTVCOOP_RACK_RACE=1 and VOTVCOOP_NET_FAKELAG_MS=130
// Add VOTVCOOP_RACK_DROP_EARLY=1 on both peers to drop before the denial.
// on both peers on one PC. Each must log [RACK-RACE] final PASS.

#pragma once

namespace coop::net { class Session; }

namespace coop::dev::rack_birth_drill {

// Once per session (the pump's install).
void Install(coop::net::Session* session);

// Game thread, once per pump tick; a single latched read when off.
void Tick();

// Back to the start: a rejoin's peers run the drill again.
void OnDisconnect();

}  // namespace coop::dev::rack_birth_drill
