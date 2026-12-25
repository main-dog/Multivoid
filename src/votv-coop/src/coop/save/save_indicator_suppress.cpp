// coop/save/save_indicator_suppress.cpp -- see the header.
#include "coop/save/save_indicator_suppress.h"

#include "ue_wrap/core/hot_path_guard.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/facts/function_row.h"

namespace coop::save_indicator_suppress {
namespace {
namespace sg = ue_wrap::script_gate;

UE_FACT_FN(kRowSaveAnim, "save_indicator_suppress", L"mainGamemode_C", L"saveAnim", Declared);
UE_FACT_FN(kRowAddHint, "save_indicator_suppress", L"mainGamemode_C", L"Add Hint from Gamemode", Declared);

constexpr int kTag = 0x53494E44;  // SIND
unsigned g_depth = 0, g_suppressed = 0, g_hints = 0;

// saveObjects -> LocalVirtualFunction(saveAnim) -> Delay -> UMG_quicksave.
// Stop the script before it schedules the latent work. A Func post-hook can
// miss the VM's local call and cannot take the delayed action back.
sg::Verdict OnSaveAnim(const sg::Call&) {
    if (!g_depth) return sg::Verdict::Run;
    ++g_suppressed;
    return sg::Verdict::Cancel;
}

sg::Verdict OnAddHint(const sg::Call&) {
    // Hints include failures. Never cancel them or interpret the parameter
    // frame, which gained a duration parameter in 0.10.0_2.
    if (g_depth) ++g_hints;
    return sg::Verdict::Run;
}
}  // namespace

CaptureScope::CaptureScope() {
    UE_ASSERT_GAME_THREAD("save_indicator_suppress::CaptureScope");
    if (g_depth) { ++g_depth; return; }
    static bool anim = false, hint = false;
    if (!anim) anim = sg::WatchName(kRowSaveAnim, kTag, &OnSaveAnim, nullptr);
    if (!hint) hint = sg::WatchName(kRowAddHint, kTag, &OnAddHint, nullptr);
    sg::ResolvePendingNames();
    UE_LOGI("save_indicator: join capture watches live saveAnim=%d addHint=%d",
            anim && sg::NameWatchLive(kRowSaveAnim, kTag), hint && sg::NameWatchLive(kRowAddHint, kTag));
    g_suppressed = g_hints = 0;
    ++g_depth;
}

CaptureScope::~CaptureScope() {
    if (--g_depth) return;
    UE_LOGI("save_indicator: join capture suppressed=%u hints forwarded=%u", g_suppressed, g_hints);
}

}  // namespace coop::save_indicator_suppress
