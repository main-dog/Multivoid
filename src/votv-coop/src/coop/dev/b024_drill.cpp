// coop/dev/b024_drill.cpp -- see coop/dev/b024_drill.h.

#include "coop/dev/b024_drill.h"

#include "coop/config/config.h"
#include "coop/dev/container_pick.h"
#include "coop/dev/drill_chat.h"
#include "coop/dev/drill_props.h"
#include "coop/element/registry.h"
#include "coop/interactables/garbage_sync.h"
#include "coop/net/session.h"
#include "coop/player/players_registry.h"
#include "coop/props/container_contents_sync.h"
#include "coop/props/container_record_edit.h"
#include "coop/props/container_target.h"
#include "coop/props/prop_wire_parity.h"
#include "coop/session/join_progress.h"
#include "coop/session/net_pump.h"

#include "ue_wrap/actors/container_inventory.h"
#include "ue_wrap/actors/container_view.h"
#include "ue_wrap/actors/inventory_item.h"
#include "ue_wrap/actors/prop.h"
#include "ue_wrap/core/asset_load.h"
#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/object_index.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/engine/engine.h"
#include "ue_wrap/engine/engine_attach.h"

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

namespace coop::dev::b024_drill {
namespace {

namespace CC  = coop::props::container_contents_sync;
namespace CI  = ue_wrap::container_inventory;
namespace CP  = coop::dev::container_pick;
namespace CRE = coop::props::container_record_edit;
namespace CT  = coop::props::container_target;
namespace CV  = ue_wrap::container_view;
namespace DC  = coop::dev::drill_chat;
namespace DP  = coop::dev::drill_props;
namespace E   = ue_wrap::engine;
namespace EL  = coop::element;
namespace II  = ue_wrap::inventory_item;
namespace R   = ue_wrap::reflection;

constexpr const char* kBoxPrefix     = "b024 box ";
constexpr const char* kBurstDoneLine = "b024 burstdone";
constexpr const char* kOcPrefix      = "b024 oc ";
constexpr const char* kOcMovedPrefix = "b024 ocmoved ";
constexpr const char* kOcDoneLine    = "b024 ocdone";

constexpr int kBurstTakes = 10;
constexpr int kSeedTarget = 12;

bool Enabled() {
    static const bool on = coop::config::ReadEnv("VOTVCOOP_B024_DRILL") == "1";
    return on;
}

int NonEmptyCount(void* inv) {
    std::vector<II::Item> recs;
    if (!CI::ReadContents(inv, recs, 4096)) return -1;
    int n = 0;
    for (const II::Item& r : recs) n += II::IsEmpty(r) ? 0 : 1;
    return n;
}

void* ResolveClass(const wchar_t* cls) {
    if (void* c = R::FindClass(cls)) return c;
    std::wstring leaf(cls);
    if (leaf.size() > 2 && leaf.compare(leaf.size() - 2, 2, L"_C") == 0) {
        leaf.resize(leaf.size() - 2);
    }
    const std::wstring path = L"/Game/objects/" + leaf + L"." + leaf + L"_C";
    return ue_wrap::asset_load::LoadObjectByPath(path.c_str());
}

bool SkipBox(void* actor) {
    if (CP::SkipLocked(actor)) return true;
    CI::PutTerms t{};
    if (!CI::ReadPutTerms(actor, t)) return true;
    if (t.ownerIsMailbox) return true;
    if (!t.infinite && t.maxVolume < 200.f) return true;
    return false;
}

bool ReadyHost(coop::net::Session& s) {
    if (!s.IsSlotWorldReady(1)) return false;
    return coop::players::Registry::Get().Local() != nullptr;
}

bool ReadyClient() {
    return coop::net_pump::HasAnnouncedWorldReady() &&
           coop::join_progress::CurrentPhase() == coop::join_progress::Phase::Idle &&
           coop::players::Registry::Get().Local() != nullptr;
}

// ---------- Host state ----------
enum class HPhase { WaitClient, SeedBox, WaitBurst, SetupOc, WaitGlueSync, MoveOc, WaitOcDone, Done };
HPhase   g_hPhase = HPhase::WaitClient;
uint32_t g_hBoxEid = 0;
int      g_hBoxStart = 0;
uint32_t g_hOcEid = 0;
uint32_t g_hChildEid = 0;
uint64_t g_hAtMs = 0;
bool     g_hBurstOk = false;
bool     g_hOcOk = false;

void HostFail(const char* why) {
    g_hPhase = HPhase::Done;
    UE_LOGW("[B024] host DONE FAIL: %s", why);
}

bool FindGluedOpenContainer(uint32_t& outOcEid, uint32_t& outChildEid, void*& outOc, void*& outChild,
                            bool& outIsGarbage) {
    void* ocBase = ue_wrap::object_index::ClassByName(L"prop_openContainer_C");
    void* garbCls = ue_wrap::object_index::ClassByName(L"prop_garbageContainer_C");
    if (!ocBase) return false;
    const int32_t itemsOff = R::FindPropertyOffset(ocBase, L"itemsInside");
    if (itemsOff < 0) return false;
    struct RawArr { void** data; int32_t num; int32_t max; };
    std::vector<EL::Registry::ActorIdPair> pairs;
    EL::Registry::Get().SnapshotActorsByType(EL::ElementType::Prop, pairs);
    bool haveFallback = false;
    for (const auto& pr : pairs) {
        if (!pr.actor || !R::IsLiveByIndex(pr.actor, pr.internalIdx)) continue;
        void* cls = R::ClassOf(pr.actor);
        if (!cls || !R::IsDescendantOfAny(cls, &ocBase, 1)) continue;
        const auto* arr = reinterpret_cast<const RawArr*>(static_cast<const uint8_t*>(pr.actor) + itemsOff);
        if (!arr->data || arr->num <= 0 || arr->num > 256 || arr->num > arr->max) continue;
        for (int32_t i = 0; i < arr->num; ++i) {
            void* const ch = arr->data[i];
            if (!ch || !R::IsLive(ch)) continue;
            void* parent = nullptr;
            if (!E::GetAttachParentActor(ch, parent) || parent != pr.actor) continue;
            const auto childEid = EL::Registry::Get().EidForActor(ch);
            if (childEid == 0u || childEid == EL::kInvalidId ||
                static_cast<uint32_t>(childEid) == static_cast<uint32_t>(pr.id)) {
                continue;
            }
            const bool isGarb = garbCls && R::IsDescendantOfAny(cls, &garbCls, 1);
            if (!isGarb) {
                outOcEid = static_cast<uint32_t>(pr.id);
                outChildEid = static_cast<uint32_t>(childEid);
                outOc = pr.actor;
                outChild = ch;
                outIsGarbage = false;
                return true;
            }
            if (!haveFallback) {
                outOcEid = static_cast<uint32_t>(pr.id);
                outChildEid = static_cast<uint32_t>(childEid);
                outOc = pr.actor;
                outChild = ch;
                outIsGarbage = true;
                haveFallback = true;
            }
            break;
        }
    }
    return haveFallback;
}

void HostSeedBox() {
    void* player = coop::players::Registry::Get().Local();
    ue_wrap::FVector pLoc{};
    if (!player || !E::TryGetActorLocation(player, pLoc)) return;
    struct PickCtx { uint32_t eid = 0; void* actor = nullptr; };
    PickCtx best;
    std::vector<EL::Registry::ActorIdPair> pairs;
    EL::Registry::Get().SnapshotActorsByType(EL::ElementType::Prop, pairs);
    for (const auto& pr : pairs) {
        if (!pr.actor || !R::IsLiveByIndex(pr.actor, pr.internalIdx)) continue;
        if (!CI::IsContainer(pr.actor)) continue;
        void* inv = CI::InventoryOf(pr.actor);
        if (!inv || !CI::IsWorldInventory(inv)) continue;
        if (SkipBox(pr.actor)) continue;
        best.eid = static_cast<uint32_t>(pr.id);
        best.actor = pr.actor;
        break;
    }
    if (!best.actor) { HostFail("no suitable world container found"); return; }
    E::SetActorSimulatePhysics(best.actor, false);
    ue_wrap::FVector boxLoc{pLoc.X + 110.f, pLoc.Y, pLoc.Z + 10.f};
    E::SetActorLocation(best.actor, boxLoc);
    // Ensure at least kSeedTarget records using a real item template.
    void* inv = CI::InventoryOf(best.actor);
    std::vector<II::Item> recs;
    if (!CI::ReadContents(inv, recs, 4096)) { HostFail("could not read box contents"); return; }
    II::Item tmpl;
    bool haveTmpl = false;
    for (const II::Item& r : recs) {
        if (!II::IsEmpty(r)) { tmpl = r; haveTmpl = true; break; }
    }
    if (!haveTmpl) {
        void* crowCls = ResolveClass(L"prop_crowbar_C");
        void* crow = nullptr;
        if (!crowCls ||
            DP::DropOnFloor(player, crowCls, nullptr, pLoc.X + 110.f, pLoc.Y + 40.f, pLoc.Z + 120.f,
                            400.f, 10.f, 20.f, &crow) != DP::Drop::Spawned ||
            !crow) {
            HostFail("could not spawn template item for box seeding");
            return;
        }
        if (!CI::AddItemAsObject(inv, crow)) {
            HostFail("AddItemAsObject failed on template crowbar");
            return;
        }
        if (!CI::ReadContents(inv, recs, 4096)) { HostFail("re-read failed after template insert"); return; }
        for (const II::Item& r : recs) {
            if (!II::IsEmpty(r)) { tmpl = r; haveTmpl = true; break; }
        }
    }
    if (!haveTmpl) { HostFail("template item missing after insert"); return; }
    int cur = NonEmptyCount(inv);
    while (cur >= 0 && cur < kSeedTarget) {
        II::Item copy = tmpl;
        copy.amount = 1;
        copy.posX = static_cast<float>((cur % 4) * 40);
        copy.posY = static_cast<float>((cur / 4) * 40);
        if (CRE::InsertAt(best.eid, static_cast<uint16_t>(recs.size()), copy) != CRE::EditResult::Done) {
            HostFail("InsertAt failed while seeding burst box");
            return;
        }
        ++cur;
    }
    CT::MarkWritten(best.eid);
    g_hBoxEid = best.eid;
    g_hBoxStart = NonEmptyCount(inv);
    char msg[64];
    std::snprintf(msg, sizeof(msg), "%s%u %d", kBoxPrefix, g_hBoxEid, g_hBoxStart);
    DC::Say(msg);
    UE_LOGI("[B024] host seeded box eid=%u count=%d at (%.1f,%.1f,%.1f)",
            g_hBoxEid, g_hBoxStart, boxLoc.X, boxLoc.Y, boxLoc.Z);
    g_hAtMs = ::GetTickCount64();
    g_hPhase = HPhase::WaitBurst;
}

void HostSetupOc() {
    void* oc = nullptr;
    void* child = nullptr;
    bool isGarb = false;
    if (!FindGluedOpenContainer(g_hOcEid, g_hChildEid, oc, child, isGarb)) {
        UE_LOGI("[B024] host no glued prop_openContainer_C in this save -- skipping oc arm");
        g_hOcOk = true;
        g_hPhase = HPhase::Done;
        UE_LOGI("[B024] host DONE PASS (burst=%d oc=skip)", g_hBurstOk ? 1 : 0);
        return;
    }
    E::SetActorSimulatePhysics(oc, false);
    UE_LOGI("[B024] host oc ready: class=%ls isGarbage=%d ocEid=%u childEid=%u gluedCount=%zu",
            R::ClassNameOf(oc).c_str(), isGarb ? 1 : 0, g_hOcEid, g_hChildEid,
            coop::garbage_sync::HostGluedCount());
    char msg[64];
    std::snprintf(msg, sizeof(msg), "%s%u %u", kOcPrefix, g_hOcEid, g_hChildEid);
    DC::Say(msg);
    g_hAtMs = ::GetTickCount64();
    g_hPhase = HPhase::WaitGlueSync;
}

void HostTick(coop::net::Session& s) {
    const uint64_t now = ::GetTickCount64();
    switch (g_hPhase) {
    case HPhase::WaitClient:
        if (ReadyHost(s)) {
            if (g_hAtMs == 0) g_hAtMs = now;
            if (now - g_hAtMs >= 3000) g_hPhase = HPhase::SeedBox;
        }
        break;
    case HPhase::SeedBox:
        HostSeedBox();
        break;
    case HPhase::WaitBurst:
        if (DC::SeenHas(kBurstDoneLine)) {
            void* box = EL::LivePropActor(g_hBoxEid);
            void* inv = box ? CI::InventoryOf(box) : nullptr;
            const int after = inv ? NonEmptyCount(inv) : -1;
            const int expected = g_hBoxStart - kBurstTakes;
            UE_LOGI("[B024] host burst check eid=%u count=%d -> %d (expected %d)",
                    g_hBoxEid, g_hBoxStart, after, expected);
            if (after != expected) {
                HostFail("host container count after burst did not drop by 10");
                return;
            }
            g_hBurstOk = true;
            g_hPhase = HPhase::SetupOc;
        } else if (now - g_hAtMs > 45000) {
            HostFail("timed out waiting for client burst done");
        }
        break;
    case HPhase::SetupOc:
        HostSetupOc();
        break;
    case HPhase::WaitGlueSync:
        if (coop::garbage_sync::HostGluedCount() > 0 && now - g_hAtMs >= 2000) {
            g_hPhase = HPhase::MoveOc;
        } else if (now - g_hAtMs > 15000) {
            HostFail("HostGluedCount never became > 0");
        }
        break;
    case HPhase::MoveOc: {
        void* oc = EL::LivePropActor(g_hOcEid);
        void* child = EL::LivePropActor(g_hChildEid);
        ue_wrap::FVector ocLoc{}, cLoc{};
        ue_wrap::FRotator ocRot{};
        if (!oc || !child || !E::TryGetActorLocation(oc, ocLoc) || !E::TryGetActorRotation(oc, ocRot)) {
            HostFail("oc/child lost before move");
            return;
        }
        const ue_wrap::FVector moved{ocLoc.X + 150.f, ocLoc.Y, ocLoc.Z};
        E::SetActorRootMovable(oc);
        E::SetActorLocation(oc, moved);
        // Send the parent's authoritative snap so CLIENT_1 moves its copy of oc and proves the glued child follows.
        coop::net::PropSnapPosPayload sp{};
        sp.eid = g_hOcEid;
        sp.locX = moved.X; sp.locY = moved.Y; sp.locZ = moved.Z;
        sp.rotPitch = ocRot.Pitch; sp.rotYaw = ocRot.Yaw; sp.rotRoll = ocRot.Roll;
        sp.physFlags = coop::prop_wire_parity::PhysFlagsOf(oc);
        s.SendReliableToSlot(1, coop::net::ReliableKind::PropSnapPos, &sp, sizeof(sp));
        if (!E::TryGetActorLocation(child, cLoc)) { HostFail("child loc unreadable after move"); return; }
        char msg[96];
        std::snprintf(msg, sizeof(msg), "%s%.1f %.1f %.1f", kOcMovedPrefix, cLoc.X, cLoc.Y, cLoc.Z);
        DC::Say(msg);
        UE_LOGI("[B024] host moved oc +150cm; host child now at (%.1f,%.1f,%.1f)", cLoc.X, cLoc.Y, cLoc.Z);
        g_hAtMs = now;
        g_hPhase = HPhase::WaitOcDone;
        break;
    }
    case HPhase::WaitOcDone:
        if (DC::SeenHas(kOcDoneLine)) {
            g_hOcOk = true;
            g_hPhase = HPhase::Done;
            UE_LOGI("[B024] host DONE PASS (burst=%d oc=%d)", g_hBurstOk ? 1 : 0, g_hOcOk ? 1 : 0);
        } else if (now - g_hAtMs > 25000) {
            HostFail("timed out waiting for client oc done");
        }
        break;
    case HPhase::Done:
        break;
    }
}

// ---------- Client state ----------
enum class CPhase { WaitBox, WaitBurstSettle, WaitOc, WaitOcMoved, Done };
CPhase   g_cPhase = CPhase::WaitBox;
uint32_t g_cBoxEid = 0;
int      g_cBoxStart = 0;
uint32_t g_cOcEid = 0;
uint32_t g_cChildEid = 0;
uint64_t g_cAtMs = 0;

void ClientFail(const char* why) {
    g_cPhase = CPhase::Done;
    UE_LOGW("[B024] client DONE FAIL: %s", why);
}

void ClientFireBurst() {
    void* box = EL::LivePropActor(g_cBoxEid);
    void* inv = box ? CI::InventoryOf(box) : nullptr;
    if (!box || !inv) { ClientFail("box actor/inventory missing"); return; }
    if (!CV::Open(box) || CV::Viewed() != box) {
        ClientFail("could not open inventory screen on burst box");
        return;
    }
    void* bag = CV::PlayerComponent();
    if (!bag) { ClientFail("player bag component missing"); return; }
    std::vector<II::Item> recs;
    if (!CI::ReadContents(inv, recs, 4096)) { ClientFail("could not read client box contents"); return; }
    void* const removeFn = R::FindDispatchFunctionCached(R::ClassOf(inv), L"removeInventoryItem");
    if (!removeFn) { ClientFail("removeInventoryItem unresolved"); return; }
    int fired = 0;
    const uint64_t t0 = ::GetTickCount64();
    for (int32_t i = static_cast<int32_t>(recs.size()) - 1; i >= 0 && fired < kBurstTakes; --i) {
        if (II::IsEmpty(recs[static_cast<size_t>(i)])) continue;
        // Fire removeInventoryItem via the real screen-open path; container_act_request watches it.
        if (!CI::AddItemAdvanced(bag, recs[static_cast<size_t>(i)])) {
            UE_LOGW("[B024] client bag refused copy #%d -- continuing burst with direct remove", fired);
        }
        ue_wrap::ParamFrame f(removeFn);
        if (!f.valid() || !f.Set<int32_t>(L"indexToRemove", i) || !f.Set<bool>(L"slotbar", false) ||
            !ue_wrap::Call(inv, f)) {
            ClientFail("removeInventoryItem call failed during burst");
            return;
        }
        ++fired;
    }
    const uint64_t elapsed = ::GetTickCount64() - t0;
    UE_LOGI("[B024] client fired %d rapid takes on eid=%u in %llu ms",
            fired, g_cBoxEid, static_cast<unsigned long long>(elapsed));
    if (fired != kBurstTakes) { ClientFail("could not fire all 10 takes"); return; }
    g_cAtMs = ::GetTickCount64();
    g_cPhase = CPhase::WaitBurstSettle;
}

void ClientTick() {
    if (!ReadyClient()) return;
    const uint64_t now = ::GetTickCount64();
    switch (g_cPhase) {
    case CPhase::WaitBox: {
        std::string rest;
        if (!DC::SeenRestOf(kBoxPrefix, &rest)) break;
        std::istringstream iss(rest);
        if (!(iss >> g_cBoxEid >> g_cBoxStart)) { ClientFail("malformed b024 box line"); return; }
        void* box = EL::LivePropActor(g_cBoxEid);
        void* inv = box ? CI::InventoryOf(box) : nullptr;
        if (!inv || NonEmptyCount(inv) < kBurstTakes) {
            if (g_cAtMs == 0) g_cAtMs = now;
            if (now - g_cAtMs > 15000) ClientFail("client mirror never received seeded box contents");
            break;
        }
        g_cBoxStart = NonEmptyCount(inv);
        ClientFireBurst();
        break;
    }
    case CPhase::WaitBurstSettle:
        if (now - g_cAtMs >= 4000) {
            CV::Close();
            void* box = EL::LivePropActor(g_cBoxEid);
            void* inv = box ? CI::InventoryOf(box) : nullptr;
            const int after = inv ? NonEmptyCount(inv) : -1;
            const int expected = g_cBoxStart - kBurstTakes;
            UE_LOGI("[B024] client burst settled eid=%u count=%d -> %d (expected %d)",
                    g_cBoxEid, g_cBoxStart, after, expected);
            if (after != expected) {
                ClientFail("client container count did not settle to start-10");
                return;
            }
            DC::Say(kBurstDoneLine);
            g_cAtMs = now;
            g_cPhase = CPhase::WaitOc;
        }
        break;
    case CPhase::WaitOc: {
        std::string rest;
        if (!DC::SeenRestOf(kOcPrefix, &rest)) {
            if (now - g_cAtMs > 30000) ClientFail("timed out waiting for b024 oc");
            break;
        }
        std::istringstream iss(rest);
        if (!(iss >> g_cOcEid >> g_cChildEid)) { ClientFail("malformed b024 oc line"); return; }
        g_cAtMs = now;
        g_cPhase = CPhase::WaitOcMoved;
        break;
    }
    case CPhase::WaitOcMoved: {
        std::string rest;
        if (!DC::SeenRestOf(kOcMovedPrefix, &rest)) {
            if (now - g_cAtMs > 30000) ClientFail("timed out waiting for b024 ocmoved");
            break;
        }
        static uint64_t s_ocMovedSeenMs = 0;
        if (s_ocMovedSeenMs == 0) { s_ocMovedSeenMs = now; break; }
        if (now - s_ocMovedSeenMs < 1500) break;
        s_ocMovedSeenMs = 0;
        float hx = 0.f, hy = 0.f, hz = 0.f;
        std::istringstream iss(rest);
        if (!(iss >> hx >> hy >> hz)) { ClientFail("malformed b024 ocmoved line"); return; }
        void* oc = EL::LivePropActor(g_cOcEid);
        void* child = EL::LivePropActor(g_cChildEid);
        void* parent = nullptr;
        const bool attached = oc && child && E::GetAttachParentActor(child, parent) && parent == oc;
        ue_wrap::FVector cLoc{};
        const bool gotLoc = child && E::TryGetActorLocation(child, cLoc);
        const float dist = gotLoc ? std::sqrt((cLoc.X - hx) * (cLoc.X - hx) +
                                              (cLoc.Y - hy) * (cLoc.Y - hy) +
                                              (cLoc.Z - hz) * (cLoc.Z - hz))
                                  : 99999.f;
        UE_LOGI("[B024] client oc check ocEid=%u childEid=%u attached=%d dist=%.1fcm (client=%.1f,%.1f,%.1f host=%.1f,%.1f,%.1f)",
                g_cOcEid, g_cChildEid, attached ? 1 : 0, dist, cLoc.X, cLoc.Y, cLoc.Z, hx, hy, hz);
        if (!attached || dist > 35.f) {
            ClientFail("open-container glued child did not follow container on client");
            return;
        }
        DC::Say(kOcDoneLine);
        g_cPhase = CPhase::Done;
        UE_LOGI("[B024] client DONE PASS");
        break;
    }
    case CPhase::Done:
        break;
    }
}

}  // namespace

void Tick(coop::net::Session& session) {
    if (!Enabled() || !session.running()) return;
    if (session.role() == coop::net::Role::Host) HostTick(session);
    else if (session.role() == coop::net::Role::Client) ClientTick();
}

void OnDisconnect() {
    g_hPhase = HPhase::WaitClient;
    g_hBoxEid = 0;
    g_hBoxStart = 0;
    g_hOcEid = 0;
    g_hChildEid = 0;
    g_hAtMs = 0;
    g_hBurstOk = false;
    g_hOcOk = false;
    g_cPhase = CPhase::WaitBox;
    g_cBoxEid = 0;
    g_cBoxStart = 0;
    g_cOcEid = 0;
    g_cChildEid = 0;
    g_cAtMs = 0;
}

}  // namespace coop::dev::b024_drill
