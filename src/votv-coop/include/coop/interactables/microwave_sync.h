// coop/interactables/microwave_sync.h -- host-authoritative synchronization for prop_microwave_C.
//
// Client:
//   - Intercepts actionOptionIndex for action 4 (cycle timer mode) and action 8 (start wave), cancels locally, and
//     sends MicrowaveActionIntent to the host.
//   - Refuses prop_microwave_C::wave locally so food heating / metal sparking / eriePlush.microwave never double-fire.
//   - Applies host MicrowaveState: mirrors time/timer/timeMode/active, drives PointLight, microwave_loop, microwave_ding,
//     and rotates `spin` (turntable) at 60 deg/s every frame while active && cordPowered && !opened.
// Host:
//   - Authorizes client MicrowaveActionIntent (alive, reach 400 uu, rate-limited, exact class) and calls actionOptionIndex.
//   - Polls live microwaves and broadcasts MicrowaveState on edges (start/stop/timeMode/timer) + 500 ms resync while
//     active, plus connect snapshot for joiners.
#pragma once

#include <cstdint>

namespace coop::net {
class Session;
struct MicrowaveActionIntentPayload;
struct MicrowaveStatePayload;
}  // namespace coop::net

namespace coop::microwave_sync {

void Install(coop::net::Session* session);
void Tick(coop::net::Session& session);
void OnActionIntent(coop::net::Session& session, const coop::net::MicrowaveActionIntentPayload& payload,
                    uint8_t senderSlot);
void OnState(const coop::net::MicrowaveStatePayload& payload);
void QueueConnectBroadcastForSlot(int slot);
void OnDisconnect();

}  // namespace coop::microwave_sync
