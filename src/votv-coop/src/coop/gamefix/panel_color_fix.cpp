// coop/gamefix/panel_color_fix.cpp -- see coop/gamefix/panel_color_fix.h.

#include "coop/gamefix/panel_color_fix.h"

#include "ue_wrap/core/call.h"
#include "ue_wrap/core/log.h"
#include "ue_wrap/core/reflection.h"
#include "ue_wrap/core/script_gate.h"
#include "ue_wrap/core/types.h"
#include "ue_wrap/engine/world_identity.h"
#include "ue_wrap/facts/function_row.h"
#include "ue_wrap/world/world_singleton.h"

#include <windows.h>

#include <cstdint>
#include <cstring>

namespace coop::gamefix::panel_color_fix {
namespace {

namespace R  = ue_wrap::reflection;
namespace sg = ue_wrap::script_gate;

UE_FACT_FN(kRowSetSettings, "panel_color_fix", L"lib_C", L"setSettings", Declared);
constexpr int kTag = 0x47585043;  // 'GXPC'

constexpr const wchar_t* kSaveSettingsClass = L"save_settings_C";
constexpr const wchar_t* kColorNames[5] = {
    L"color_panelBase",
    L"color_panelLow",
    L"color_panelMid",
    L"color_panelHigh",
    L"color_panelConsole",
};

constexpr ue_wrap::FLinearColor kFallbackColors[5] = {
    {0.0f, 0.75f, 1.0f, 1.0f},   // Base
    {0.1f, 0.85f, 0.25f, 1.0f},  // Low
    {1.0f, 0.75f, 0.0f, 1.0f},   // Mid
    {1.0f, 0.15f, 0.1f, 1.0f},   // High
    {0.0f, 0.9f, 0.35f, 1.0f},   // Console
};

bool    g_watched = false;
void*   g_settingsCls = nullptr;
int32_t g_colorOff[5] = {-1, -1, -1, -1, -1};
bool    g_offsetsTried = false;
bool    g_offsetsOk = false;

R::InstanceOffset g_gmActiveSettings{L"activeSettingsFile"};

uint64_t g_nextTickMs = 0;
void*    g_verifiedSettings = nullptr;
uint32_t g_verifiedWorldGen = 0;

bool IsZeroColor(const ue_wrap::FLinearColor& c) {
    return c.R == 0.f && c.G == 0.f && c.B == 0.f && c.A == 0.f;
}

bool EnsureColorOffsets() {
    if (g_offsetsOk) return true;
    void* cls = R::FindClass(kSaveSettingsClass);
    if (!cls) return false;
    if (g_offsetsTried && g_settingsCls == cls) return false;
    g_settingsCls = cls;
    g_offsetsTried = true;
    bool all = true;
    for (int i = 0; i < 5; ++i) {
        g_colorOff[i] = R::FindPropertyOffset(cls, kColorNames[i]);
        if (g_colorOff[i] < 0) {
            UE_LOGW("gamefix[panel_color]: '%ls' not found on save_settings_C -- repair disabled",
                    kColorNames[i]);
            all = false;
        }
    }
    g_offsetsOk = all;
    return g_offsetsOk;
}

ue_wrap::FLinearColor ReadColor(void* obj, int i) {
    ue_wrap::FLinearColor c{};
    std::memcpy(&c, static_cast<const uint8_t*>(obj) + g_colorOff[i], sizeof(c));
    return c;
}

void WriteColor(void* obj, int i, const ue_wrap::FLinearColor& c) {
    std::memcpy(static_cast<uint8_t*>(obj) + g_colorOff[i], &c, sizeof(c));
}

bool RepairIfAllZero(void* settingsObj) {
    if (!settingsObj || !R::IsLive(settingsObj)) return false;
    if (!EnsureColorOffsets()) return false;

    for (int i = 0; i < 5; ++i) {
        if (!IsZeroColor(ReadColor(settingsObj, i))) return false;
    }

    ue_wrap::FLinearColor defaults[5]{};
    bool useFallback = false;
    void* cdo = R::FindClassDefaultObject(kSaveSettingsClass);
    if (cdo && R::IsLive(cdo)) {
        for (int i = 0; i < 5; ++i) defaults[i] = ReadColor(cdo, i);
        if (IsZeroColor(defaults[0])) useFallback = true;
    } else {
        useFallback = true;
    }

    if (useFallback) {
        for (int i = 0; i < 5; ++i) defaults[i] = kFallbackColors[i];
        UE_LOGW("gamefix[panel_color]: Default__save_settings_C color_panelBase is zero or unavailable -- "
                "using built-in visible console defaults");
    }

    for (int i = 0; i < 5; ++i) WriteColor(settingsObj, i, defaults[i]);

    bool saved = false;
    if (void* saveFn = R::FindDispatchFunctionCached(R::ClassOf(settingsObj), L"saveSettings")) {
        ue_wrap::ParamFrame f(saveFn);
        if (f.valid()) {
            f.Set<bool>(L"mainSave", true);
            saved = ue_wrap::Call(settingsObj, f);
        }
    }
    if (!saved) {
        UE_LOGW("gamefix[panel_color]: restored colors in memory, but saveSettings(true) did not run");
    }
    UE_LOGI("gamefix[panel_color]: repaired all-zero color_panel* in save_settings_C "
            "(%s defaults restored & %s)",
            useFallback ? "fallback" : "CDO", saved ? "saved" : "in-memory");
    return true;
}

void* ActiveSettingsOf(void* gm) {
    if (!gm || !R::IsLive(gm)) return nullptr;
    const int32_t off = g_gmActiveSettings.Of(gm);
    if (off < 0) return nullptr;
    void* settingsObj = *reinterpret_cast<void* const*>(
        static_cast<const uint8_t*>(gm) + off);
    return (settingsObj && R::IsLive(settingsObj)) ? settingsObj : nullptr;
}

void DispatchSetSettings(void* gm) {
    void* libCdo = R::FindClassDefaultObject(L"lib_C");
    void* libCls = libCdo ? R::ClassOf(libCdo) : nullptr;
    void* fn = libCls ? R::FindFunction(libCls, L"setSettings") : nullptr;
    if (!libCdo || !fn) {
        UE_LOGW("gamefix[panel_color]: lib_C::setSettings unresolved -- live consoles will repaint on next settings apply");
        return;
    }
    ue_wrap::ParamFrame f(fn);
    if (!f.valid()) return;
    f.Set<void*>(L"__WorldContext", gm);
    ue_wrap::Call(libCdo, f);
}

sg::Verdict OnSetSettingsPre(const sg::Call&) {
    if (void* gm = ue_wrap::world_singleton::Gamemode()) {
        RepairIfAllZero(ActiveSettingsOf(gm));
    }
    return sg::Verdict::Run;
}

}  // namespace

void Install() {
    if (!g_watched) {
        g_watched = sg::WatchName(kRowSetSettings, kTag, &OnSetSettingsPre, nullptr);
    }
}

void Tick() {
    Install();
    const uint64_t now = ::GetTickCount64();
    if (now < g_nextTickMs) return;
    g_nextTickMs = now + 1000;

    void* gm = ue_wrap::world_singleton::Gamemode();
    void* settingsObj = ActiveSettingsOf(gm);
    if (!settingsObj) return;

    const uint32_t worldGen = ue_wrap::world_identity::Generation();
    if (settingsObj == g_verifiedSettings && worldGen == g_verifiedWorldGen) return;

    const bool repaired = RepairIfAllZero(settingsObj);
    if (repaired) {
        DispatchSetSettings(gm);
    }
    if (g_offsetsOk) {
        g_verifiedSettings = settingsObj;
        g_verifiedWorldGen = worldGen;
    }
}

}  // namespace coop::gamefix::panel_color_fix
