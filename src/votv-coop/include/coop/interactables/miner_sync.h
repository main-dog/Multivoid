// coop/interactables/miner_sync.h -- host-authoritative synchronization for prop_miner_C (crypto mining frame).
//
// Client:
//   - Intercepts playerUsedOn (scrap_metal/miner_gpu/miner_fan): local capacity pre-check, sends
//     MinerActionIntent, consumes holdingActor_main only after reliable send succeeds.
//   - Intercepts actionOptionIndex(4) (claim points) and forwards to the host.
//   - Suppresses ReceiveTick/calc/broken/firedamage so RNG, overheat, damage, and drops stay host-owned.
//   - Applies host MinerState (counts/points/overheat/cordPowered) and calls upd() or plugged().
// Host:
//   - Authorizes MinerActionIntent (alive, HandStateOwed, hold check, single-consume holdSeq, reach 400 uu),
//     runs upgrade()/actionOptionIndex(4) in requester_feedback::Scope, refunds on race/fail, broadcasts state.
//   - Declares prop_miner_C owned elsewhere in prop_save_data so stale records never overwrite live state.
#pragma once

#include <cstdint>

namespace coop::net {
class Session;
struct MinerActionIntentPayload;
struct MinerStatePayload;
}  // namespace coop::net

namespace coop::miner_sync {

void Install(coop::net::Session* session);
void Tick(coop::net::Session& session);
void OnActionIntent(coop::net::Session& session, const coop::net::MinerActionIntentPayload& payload,
                    uint8_t senderSlot);
void OnState(const coop::net::MinerStatePayload& payload);
void QueueConnectBroadcastForSlot(int slot);
void OnDisconnect();

}  // namespace coop::miner_sync
