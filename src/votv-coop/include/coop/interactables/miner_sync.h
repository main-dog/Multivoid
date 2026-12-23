// coop/interactables/miner_sync.h -- host-authoritative synchronization for prop_miner_C (crypto mining frame).
//
// Client:
//   - Intercepts prop_miner_C::playerUsedOn for scrap_metal / miner_gpu / miner_fan, runs a local capacity pre-check
//     (so full/insufficient-slots keeps the held item intact with the game's hint), sends MinerActionIntent to the host,
//     and only consumes holdingActor_main after the reliable send succeeds.
//   - Intercepts prop_miner_C::actionOptionIndex(4) (claim points) and forwards to the host.
//   - Suppresses ReceiveTick / calc / broken / firedamage on clients so RNG, overheat, generator damage, explosions,
//     and dropped GPU/fan spawns remain host-authoritative.
//   - Applies host MinerState: writes mirrored counts/points/overheat/cordPowered and calls upd() when counts change
//     (rebuilding ISM GPU/slot/fan meshes, audio volumes, maxPoints) or plugged() when power changes.
// Host:
//   - Authorizes client MinerActionIntent (alive, HandStateOwed wait, held/last-held item check, single-consume holdSeq,
//     reach 400 uu), runs upgrade() or actionOptionIndex(4) inside requester_feedback::Scope, refunds the upgrade prop
//     beside the sender if a valid consumed upgrade failed/raced, and immediately broadcasts MinerState.
//   - Declares prop_miner_C owned elsewhere in prop_save_data so stale betterLoadData records never overwrite live state.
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
