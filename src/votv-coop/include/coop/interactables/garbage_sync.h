// coop/interactables/garbage_sync.h -- coop replication of VOTV's garbage and trash entities.
//
// The family spans Aprop_C derivatives -- the garbage bag, bin, container and gun -- and actors
// that are not Aprop_C at all: trashBitsPile, garbageClump, chipPile. Pickup is per-class: a
// physics-handle grab for the bags and bins, and collect-and-morph for trashBitsPile, where the
// pile destroys itself and spawns N individual items at the player.
//
// Per-class state -- itemsInside, the amounts, the types -- is NOT broadcast, and that is the piece
// still unbuilt. It is fine right up until a client's blueprint walks a stale itemsInside array
// left by a per-peer-divergent spawner roll, dereferences a freed actor and crashes. What IS built
// are the two client-side guards Install() puts in: the container's blueprint body is cancelled,
// and the garbage spawners are cancelled, leaving the host's rolls the only ones.

#pragma once

#include <cstddef>

namespace coop::net {
class Session;
struct OpenContainerGluePayload;
}

namespace coop::garbage_sync {

// Install both client-side guards. Idempotent, and retried until the classes load, on independent
// latches so one success does not pre-empt the other's retry.
//
// The container guard PRE-intercepts Aprop_openContainer_C::ReceiveTick (both ProcessEvent and the
// script-body gate, covering subclasses such as prop_bucket_C's super-call) and cancels the body
// on a client for every prop_openContainer_C descendant; the host replicates glued itemsInside
// attachments via OpenContainerGlue.
void Install();

// Session pointer carrier. Mirrors the prop_lifecycle::SetSession pattern
// so the interceptors can read the live role (host vs client) without
// touching engine state. Stored as atomic to be safe against the
// parallel-anim-worker ProcessEvent dispatch shape per
// ue_wrap/core/game_thread.h:118-120.
void SetSession(coop::net::Session* session);

// Host 4 Hz itemsInside glue publisher and client pending-glue retry. Game thread.
void Tick();

// Host connect replay of every currently glued open-container child to `peerSlot`. Game thread.
void QueueConnectBroadcastForSlot(int peerSlot);

// Client receiver for host-authored OpenContainerGlue attach/detach updates. Game thread.
void OnOpenContainerGlue(const coop::net::OpenContainerGluePayload& p);

// Clear host glue ledger and client pending retries at disconnect. Game thread.
void OnDisconnect();

// Diagnostics/drill helper: number of child props currently tracked as glued on the host.
size_t HostGluedCount();

}  // namespace coop::garbage_sync
