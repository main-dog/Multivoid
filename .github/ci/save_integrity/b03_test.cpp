// Offline unit tests for Block B03 (crashes, hangs, and object lifetimes).
#include "ue_wrap/core/object_index_aba.h"
#include "ue_wrap/core/script_loop_guard.h"
#include "ui/overlay_texture_table.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

namespace fs = std::filesystem;

void TestDirScan() {
    const fs::path base = fs::current_path() / "b03_dir_scan_tmp";
    std::error_code ec;
    fs::remove_all(base, ec);

    // Missing directory must not throw.
    {
        std::error_code iterEc;
        fs::directory_iterator it(base / "does_not_exist", iterEc);
        Check(static_cast<bool>(iterEc), "missing dir yields error_code");
    }

    // Valid directory with regular files and a subdirectory traversed with increment(ec) and separate entryEc.
    fs::create_directories(base / "sub", ec);
    Check(!ec, "create temp dir");
    {
        std::ofstream(base / "a.txt") << "a";
        std::ofstream(base / "b.txt") << "b";
    }
    int files = 0;
    int dirs = 0;
    std::error_code iterEc;
    fs::directory_iterator it(base, fs::directory_options::skip_permission_denied, iterEc);
    const fs::directory_iterator end;
    for (; !iterEc && it != end; it.increment(iterEc)) {
        std::error_code entryEc;
        if (it->is_regular_file(entryEc) && !entryEc) ++files;
        else if (it->is_directory(entryEc) && !entryEc) ++dirs;
    }
    Check(!iterEc, "valid dir scan completed without error");
    Check(files == 2, "found 2 regular files");
    Check(dirs == 1, "found 1 subdirectory");

    fs::remove_all(base, ec);
}

void TestLoopGuard() {
    using ue_wrap::script_gate::CheckLoopDepth;
    using ue_wrap::script_gate::LoopAction;
    using ue_wrap::script_gate::kLoopBreakDepth;
    using ue_wrap::script_gate::kLoopWarnDepth;

    Check(CheckLoopDepth(0) == LoopAction::Run, "depth 0 runs");
    Check(CheckLoopDepth(1) == LoopAction::Run, "depth 1 runs");
    Check(CheckLoopDepth(kLoopWarnDepth - 1) == LoopAction::Run, "warn-1 runs");
    Check(CheckLoopDepth(kLoopWarnDepth) == LoopAction::Warn, "warn depth warns");
    Check(CheckLoopDepth(kLoopWarnDepth + 1) == LoopAction::Run, "warn+1 runs without warning spam");
    Check(CheckLoopDepth(kLoopBreakDepth - 1) == LoopAction::Run, "break-1 runs");
    Check(CheckLoopDepth(kLoopBreakDepth) == LoopAction::Break, "break depth breaks");
    Check(CheckLoopDepth(kLoopBreakDepth + 100) == LoopAction::Break, "above break depth breaks");
}

void TestObjectAba() {
    using ue_wrap::object_index::IsStaleDeleteEvent;
    char objA = 0, objB = 0, cls1 = 0, cls2 = 0;

    // Different object already occupies slot -> stale.
    Check(IsStaleDeleteEvent(&objB, &cls1, &objA, &cls1, &objB, true, &cls1), "different slot obj is stale");
    // Same address, different class -> stale.
    Check(IsStaleDeleteEvent(&objA, &cls2, &objA, &cls1, &objA, true, &cls2), "different class is stale");
    // Same address and class, live successor in object array -> stale (ABA).
    Check(IsStaleDeleteEvent(&objA, &cls1, &objA, &cls1, &objA, false, &cls1), "live successor ABA is stale");
    // Same address and class, unreachable in array -> genuine death.
    Check(!IsStaleDeleteEvent(&objA, &cls1, &objA, &cls1, &objA, true, &cls1), "unreachable same obj is genuine");
    // Same address and class, array slot cleared -> genuine death.
    Check(!IsStaleDeleteEvent(&objA, &cls1, &objA, &cls1, nullptr, true, nullptr), "cleared array slot is genuine");
    // Event with null class still catches live successor ABA and different slot obj.
    Check(!IsStaleDeleteEvent(&objA, &cls1, &objA, nullptr, &objA, true, &cls1), "null evCls genuine death");
    Check(IsStaleDeleteEvent(&objA, &cls1, &objA, nullptr, &objA, false, &cls1), "null evCls live ABA stale");
}

void TestOverlayTextures() {
    struct FakeTex {
        int id = 0;
        bool destroyed = false;
    };
    ui::overlay_backend::OverlayTextureTable<FakeTex, 4> tbl;
    Check(tbl.Insert(nullptr) == 0, "null insert refused");
    Check(tbl.LookupLive(0) == nullptr, "invalid handle lookup null");

    FakeTex t1{1, false}, t2{2, false}, t3{3, false}, t4{4, false}, t5{5, false};
    const uint64_t h1 = tbl.Insert(&t1);
    const uint64_t h2 = tbl.Insert(&t2);
    const uint64_t h3 = tbl.Insert(&t3);
    const uint64_t h4 = tbl.Insert(&t4);
    Check(h1 != 0 && h2 != 0 && h3 != 0 && h4 != 0, "4 inserts succeed");
    Check(tbl.Insert(&t5) == 0, "5th insert refused when full");
    Check(tbl.LiveCount() == 4 && tbl.OccupiedCount() == 4, "counts match");
    Check(tbl.LookupLive(h1) == &t1, "lookup h1 live");

    // Retire h1 -> no longer live, still occupied until destroyed.
    Check(tbl.MarkRetiring(h1) == &t1, "mark h1 retiring");
    Check(tbl.MarkRetiring(h1) == nullptr, "double retire refused");
    Check(tbl.LookupLive(h1) == nullptr, "retiring h1 not live");
    Check(tbl.LiveCount() == 3 && tbl.OccupiedCount() == 4, "counts after retire");

    std::vector<int> reapedIds;
    Check(tbl.Reap([](FakeTex* t) { return t->destroyed; },
                   [&](FakeTex* t) { reapedIds.push_back(t->id); }) == 0,
          "reap skips non-destroyed");

    t1.destroyed = true;
    Check(tbl.Reap([](FakeTex* t) { return t->destroyed; },
                   [&](FakeTex* t) { reapedIds.push_back(t->id); }) == 1,
          "reap frees destroyed h1");
    Check(reapedIds.size() == 1 && reapedIds[0] == 1, "reaped id 1");
    Check(tbl.OccupiedCount() == 3, "occupied dropped after reap");

    // Reuse slot 0 for t5 -> generation must advance and stale h1 must NOT alias t5.
    const uint64_t h5 = tbl.Insert(&t5);
    Check(h5 != 0 && h5 != h1, "reused slot gets new generation handle");
    Check(tbl.LookupLive(h1) == nullptr, "stale handle rejected after reuse");
    Check(tbl.MarkRetiring(h1) == nullptr, "stale retire rejected after reuse");
    Check(tbl.LookupLive(h5) == &t5, "new handle resolves t5");

    // Drain all remaining (both live and retiring).
    Check(tbl.MarkRetiring(h2) == &t2, "mark h2 retiring before drain");
    std::vector<int> drainedIds;
    const size_t drained = tbl.DrainAll([&](FakeTex* t) { drainedIds.push_back(t->id); });
    Check(drained == 4, "drain clears all 4 occupied slots");
    Check(tbl.LiveCount() == 0 && tbl.OccupiedCount() == 0, "empty after drain");
    Check(tbl.LookupLive(h2) == nullptr && tbl.LookupLive(h3) == nullptr &&
              tbl.LookupLive(h4) == nullptr && tbl.LookupLive(h5) == nullptr,
          "all drained handles rejected");
}

}  // namespace

int main(int argc, char** argv) {
    const std::string name = argc > 1 ? argv[1] : "";
    if (name == "b031-dir-scan") TestDirScan();
    else if (name == "b033-loop-guard") TestLoopGuard();
    else if (name == "b034-object-aba") TestObjectAba();
    else if (name == "b035-overlay-textures") TestOverlayTextures();
    else {
        std::fprintf(stderr, "unknown test: %s\n", name.c_str());
        return 2;
    }
    return g_failures == 0 ? 0 : 1;
}
