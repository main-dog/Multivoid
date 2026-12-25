// coop/dev/b024_drill.h -- [dev] live verification drill for B02.4:
//   - burst of 10 rapid client takes from a shared container (RAW-317/464/612)
//   - host prop_openContainer_C glue replicated via OpenContainerGlue + move follow (RAW-157)
// Inert unless VOTVCOOP_B024_DRILL=1.

#pragma once

namespace coop::net { class Session; }

namespace coop::dev::b024_drill {

void Tick(coop::net::Session& session);
void OnDisconnect();

}  // namespace coop::dev::b024_drill
