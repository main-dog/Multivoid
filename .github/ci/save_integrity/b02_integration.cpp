// Execute the game's actual receiver and registered drop callbacks. Substitute
// the VM stack, engine actor and session transport, never the state machines.
#include "coop/interactables/drone_sync.h"
#include "coop/interactables/drone_cargo_sync.h"
#include "coop/net/session.h"
#include "coop/props/container_writer_watch.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/cached_obj_ref.h"
#include "ue_wrap/devices/drone.h"
#include "ue_wrap/engine/engine.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <chrono>
#include <thread>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
namespace sg = ue_wrap::script_gate;
namespace drop = coop::props::container_writer_watch;
namespace ds = coop::drone_sync;
static int actor, liveDepth, frozen, gates, moves, arrivals;
static bool allowFreeze, sack;
static float location;
static sg::PreFn enter;
static sg::PostFn leave;
void ue_wrap::log::Write(Level, const char*, ...) {}
ue_wrap::facts::Function::Function(detail::MacroToken, const char* id, const char* feature,
        const wchar_t* cls, const wchar_t* fn, Mode mode)
    : ident_(id), feature_(feature), cls_(cls), fn_(fn), mode_(mode), next_(nullptr) {}
bool sg::WatchName(const ue_wrap::facts::Function& f, int, PreFn pre, PostFn post) {
    if (std::wstring(f.Name()) == L"dropItems") { enter = pre; leave = post; }
    return true;
}
bool sg::IsBodyActive(void* fn, void*) { return fn == &actor && liveDepth > 0; }
namespace ue_wrap::reflection {
int32_t ParamOffset::Of(void*) { return -1; }
int32_t InternalIndexOf(void*) { return 1; }
int32_t AllocateSlotSerial(int32_t) { return 2; }
int32_t SlotSerial(int32_t) { return 2; }
bool IsLiveByIndex(void* obj, int32_t) { return obj == &actor; }
void* ClassOf(void*) { return nullptr; }
const FName& NameOf(void*) { static FName n{}; return n; }
bool NameEquals(const FName&, const wchar_t*) { return false; }
bool FindBoolProperty(void*, const wchar_t*, int32_t&, uint8_t&) { return false; }
}
namespace ue_wrap::world_identity {
void* WorldOf(void*) { return nullptr; }
void* CurrentWorld() { return nullptr; }
}
namespace ue_wrap::engine { bool TryGetActorLocation(void*, FVector&) { return false; } }
namespace ue_wrap::object_index { void* ClassByName(const wchar_t*) { return nullptr; } }
namespace ue_wrap::prop { bool WalksToBase(void*, void*) { return false; } }
namespace ue_wrap::container_inventory {
bool IsInventory(void*) { return false; }
bool IsWorldInventory(void*) { return false; }
void* OwnerOf(void*) { return nullptr; }
}
namespace coop::dev::container_route_census { void OnVerb(const sg::Call&, bool) {} }
namespace coop::dev::container_writer_probe { void OnClientVerb(uint32_t, void*, const sg::Call&, bool) {} }
namespace coop::props::container_act_request { bool InReplay() { return false; } }
namespace coop::props::container_birth { bool IsBirthSlice(uint32_t) { return false; } }
namespace coop::props::container_contents_sync { void ForgetApplied(uint32_t) {} void MarkHostWrite(uint32_t) {} }
namespace coop::drone_cargo_sync {
void Install(coop::net::Session*) {}
void QueueConnectBroadcastForSlot(int) {}
void Tick() {}
void OnDisconnect() {}
}
namespace ue_wrap::drone {
bool EnsureResolved() { return true; }
void* Find() { return &actor; }
bool FreezeMirror(void*) { ++frozen; return allowFreeze; }
void UnfreezeMirror(void*) {}
bool DriveMirror(void*, const FVector& pos, const FRotator&) { ++moves; location = pos.X; return true; }
void WriteGateFields(void*, bool, bool hasSack) { ++gates; sack = hasSack; }
bool WriteLeaveAfter5min(void*, bool) { return true; }
void ApplyDustMirror(void*, bool, const FVector&) {}
void PlayArrivalCue(void*) { ++arrivals; }
void SetSignalLight(void*, bool) {}
bool IsActive(void*) { return false; }
bool ReadPose(void*, FVector&, FRotator&) { return false; }
bool ReadDustAnchor(void*, FVector&) { return false; }
uint8_t ReadFxBits(void*) { return 0; }
bool PutSackOn(void*, void*) { return false; }
bool ReadSackBoxLocation(void*, FVector&) { return false; }
bool ReadSackState(void*, bool&, bool&) { return false; }
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    const std::string name = argv[1];
    coop::net::Session session;
    session.side = coop::net::Role::Client;
    if (name == "b025-cancelled-drop") {
        drop::Install(&session);
        drop::Tick();
        sg::Call call{};
        call.function = &actor;
        CHECK(enter && enter(call) == sg::Verdict::Run);
        // A second consumer cancels. script_gate skips both body and post.
        CHECK(!drop::ExtractInFlight());
        for (int i = 0; i < 2; ++i) {
            CHECK(enter(call) == sg::Verdict::Run);
            ++liveDepth;
            CHECK(drop::ExtractInFlight() && drop::ExtractInFlight());
        }
        while (liveDepth) {
            --liveDepth;
            if (leave) leave(call);
            CHECK(drop::ExtractInFlight() == (liveDepth > 0));
        }
        return 0;
    }
    ds::Install(&session);
    coop::net::DroneStatePayload p{};
    p.adopt = 1;
    p.x = 120;
    p.stateBits = ue_wrap::drone::kFxHasSack | ue_wrap::drone::kFxArrived;
    allowFreeze = name == "b026-parked-sack";
    ds::OnReliable(p);
    if (!allowFreeze) {
        CHECK(frozen && gates == 0 && moves == 0 && arrivals == 0);
        p.x = 190;
        ds::OnReliable(p);
        allowFreeze = true;
    }
    ds::Tick();
    CHECK(moves && location == p.x && gates && sack && arrivals == 1);
    if (name == "b026-parked-sack") {
        sack = false;  // a local Blueprint overwrites the field after the last packet
        std::this_thread::sleep_for(std::chrono::milliseconds(275));
        ds::Tick();
        CHECK(sack && arrivals == 1);
    }
    ds::OnDisconnect();
}
