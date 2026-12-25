// coop/dev/b05_drill.h -- [dev] live verification drill for B05.1-B05.5 (synced caves).
// Modes via VOTVCOOP_B05_DRILL:
//   1 = two full round-trips (untitled_1 <-> sl_caves) + unauthorized loadLevel("untitled_1") test
//   2 = cross-map profile reconnect (main -> caves -> main)
//   3 = mid-travel join (host triggers sl_caves while client is still loading untitled_1)
// Inert unless VOTVCOOP_B05_DRILL is 1, 2, or 3.

#pragma once

namespace coop::net { class Session; }

namespace coop::dev::b05_drill {

void Tick(coop::net::Session& session);
void OnDisconnect();

}  // namespace coop::dev::b05_drill
