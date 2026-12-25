// coop/dev/container_poke.cpp -- see coop/dev/container_poke.h.

#include "coop/dev/container_poke.h"

#include "coop/props/container_contents_sync.h"

#include "ue_wrap/actors/container_inventory.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/reflection.h"

namespace coop::dev::container_poke {

namespace CI = ue_wrap::container_inventory;
namespace R  = ue_wrap::reflection;
namespace CC = coop::props::container_contents_sync;

// In 0.10.0_2, Aprop_container_C::extract is an empty stub (0 Return(Nothing)). Remove the first
// record through the real inventory verbs (removeInventoryItem + trimInventory), the path a player's
// UI drag and screen close run, so the writer watch catches the mutation organically.
bool Extract(void* actor, int32_t& before, int32_t& after, uint32_t eid) {
    void* const inv = actor ? CI::InventoryOf(actor) : nullptr;
    if (!inv) return false;
    void* const removeFn = R::FindDispatchFunction(R::ClassOf(inv), L"removeInventoryItem", nullptr);
    void* const trimFn = R::FindDispatchFunction(R::ClassOf(inv), L"trimInventory", nullptr);
    if (!removeFn || !trimFn) return false;
    float vol = 0.f;
    before = -1;
    CC::ContentsDigest(eid, before, vol);
    ue_wrap::ParamFrame rf(removeFn);
    if (!rf.valid() || !rf.Set<int32_t>(L"indexToRemove", 0) || !rf.Set<bool>(L"slotbar", false)) return false;
    if (!ue_wrap::Call(inv, rf)) return false;
    ue_wrap::ParamFrame tf(trimFn);
    if (!tf.valid() || !ue_wrap::Call(inv, tf)) return false;
    after = -1;
    CC::ContentsDigest(eid, after, vol);
    return true;
}

}  // namespace coop::dev::container_poke
