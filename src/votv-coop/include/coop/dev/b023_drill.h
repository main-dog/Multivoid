// coop/dev/b023_drill.h -- [dev] live verification drill for B02.3:
//   - per-class disc readWrites CDO (base, blue, black, zip) + DiscLeafOk bounds
//   - >56 KB deflated world container & drone cargo sync (host -> client + rejoin)
//   - client hold-and-run PutRecord of a zip drive into an already >56 KB container
//   - client addItemAsObject cancellation on shared prop_dronesack_C
// Inert unless VOTVCOOP_B023_DRILL=1.

#pragma once

namespace coop::net { class Session; }

namespace coop::dev::b023_drill {

void Tick(coop::net::Session& session);
void OnDisconnect();

}  // namespace coop::dev::b023_drill
