// ui/overlay_texture_table.h -- generation-stamped slot table for overlay user textures.
//
// Callers receive an opaque 64-bit handle (encoded as void*) rather than a raw ImTextureData*.
// Releasing a texture marks it retiring while the GPU/ImGui finishes in-flight frames; once
// destroyed it is reaped and its slot generation advances, so any stale handle held by a panel
// is rejected instead of aliasing a newly allocated texture in the same slot.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace ui::overlay_backend {

template <typename T, size_t Capacity>
class OverlayTextureTable {
public:
    static constexpr uint64_t kInvalidHandle = 0;

    static constexpr uint64_t EncodeHandle(uint32_t slotIdx, uint32_t gen) {
        return (static_cast<uint64_t>(gen) << 32) | static_cast<uint64_t>(slotIdx + 1u);
    }

    static bool DecodeHandle(uint64_t handle, uint32_t& outSlotIdx, uint32_t& outGen) {
        if (handle == kInvalidHandle) return false;
        const uint32_t low = static_cast<uint32_t>(handle & 0xFFFFFFFFu);
        const uint32_t gen = static_cast<uint32_t>(handle >> 32);
        if (low == 0 || gen == 0) return false;
        const uint32_t idx = low - 1u;
        if (idx >= Capacity) return false;
        outSlotIdx = idx;
        outGen = gen;
        return true;
    }

    // Reserve a free slot for `ptr` and return its generation-stamped handle, or 0 if full/null.
    uint64_t Insert(T* ptr) {
        if (!ptr) return kInvalidHandle;
        for (uint32_t i = 0; i < static_cast<uint32_t>(Capacity); ++i) {
            Slot& s = slots_[i];
            if (s.ptr) continue;
            if (s.gen == 0) s.gen = 1;
            s.ptr = ptr;
            s.retiring = false;
            return EncodeHandle(i, s.gen);
        }
        return kInvalidHandle;
    }

    // Return the live pointer iff the handle matches the slot's current generation and is not retiring.
    T* LookupLive(uint64_t handle) const {
        uint32_t idx = 0, gen = 0;
        if (!DecodeHandle(handle, idx, gen)) return nullptr;
        const Slot& s = slots_[idx];
        if (!s.ptr || s.retiring || s.gen != gen) return nullptr;
        return s.ptr;
    }

    // Mark a live handle as retiring; returns its pointer so the backend can schedule destruction.
    T* MarkRetiring(uint64_t handle) {
        uint32_t idx = 0, gen = 0;
        if (!DecodeHandle(handle, idx, gen)) return nullptr;
        Slot& s = slots_[idx];
        if (!s.ptr || s.retiring || s.gen != gen) return nullptr;
        s.retiring = true;
        return s.ptr;
    }

    // Destroy and free every retiring entry where readyToDestroy(ptr) returns true.
    template <typename Pred, typename DestroyFn>
    size_t Reap(Pred&& readyToDestroy, DestroyFn&& destroyFn) {
        size_t reaped = 0;
        for (Slot& s : slots_) {
            if (!s.ptr || !s.retiring || !readyToDestroy(s.ptr)) continue;
            T* p = s.ptr;
            s.ptr = nullptr;
            s.retiring = false;
            s.gen = NextGen(s.gen);
            destroyFn(p);
            ++reaped;
        }
        return reaped;
    }

    // Destroy and free every occupied entry (live and retiring), advancing generations so stale handles fail.
    template <typename DestroyFn>
    size_t DrainAll(DestroyFn&& destroyFn) {
        size_t drained = 0;
        for (Slot& s : slots_) {
            if (!s.ptr) continue;
            T* p = s.ptr;
            s.ptr = nullptr;
            s.retiring = false;
            s.gen = NextGen(s.gen);
            destroyFn(p);
            ++drained;
        }
        return drained;
    }

    size_t LiveCount() const {
        size_t n = 0;
        for (const Slot& s : slots_)
            if (s.ptr && !s.retiring) ++n;
        return n;
    }

    size_t OccupiedCount() const {
        size_t n = 0;
        for (const Slot& s : slots_)
            if (s.ptr) ++n;
        return n;
    }

private:
    static uint32_t NextGen(uint32_t gen) {
        const uint32_t next = gen + 1u;
        return next == 0 ? 1u : next;
    }

    struct Slot {
        T* ptr = nullptr;
        uint32_t gen = 1;
        bool retiring = false;
    };

    std::array<Slot, Capacity> slots_{};
};

}  // namespace ui::overlay_backend
