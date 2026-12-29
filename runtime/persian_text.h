#pragma once
// Persian localization runtime bridge (mw2-recomp .fa fork).
//
// Holds the UTF-8 English->Persian dictionary loaded from dict.tsv, tracks the
// active Vulkan letterbox rectangle and guest frame dimensions, and exposes a
// generation-counted binary snapshot for Android's PersianOverlayView (Canvas
// + Vazirmatn + RTL StaticLayout).
//
// When no dictionary is loaded or no draw hooks are active, CommitFrame() is a
// lock-free no-op and SerializeSnapshot() emits a valid empty header so the
// game runs completely unaffected.
#include <cstdint>
#include <string>
#include <vector>

namespace persian
{
    constexpr uint32_t kSnapshotMagic   = 0x41465031u; // "1PFA" little-endian
    constexpr uint32_t kSnapshotVersion = 1u;
    constexpr size_t   kMaxItemsPerFrame = 256;

    struct TextItem
    {
        std::string text;              // UTF-8 Persian string
        float       x = 0.0f;          // IW4 frame-space X
        float       y = 0.0f;          // IW4 frame-space Y
        float       xScale = 1.0f;     // Horizontal scale
        float       yScale = 1.0f;     // Vertical scale
        float       rotation = 0.0f;   // Degrees
        float       fontHeight = 24.0f;
        uint32_t    rgba = 0xFFFFFFFFu; // 0xRRGGBBAA
        int32_t     style = 0;
    };

    // Loads UTF-8 TSV dictionary (english<TAB>persian; '#' comments and blank lines ignored).
    // Replaces any previously loaded entries. Returns the number of entries loaded (0 on error).
    uint32_t LoadDict(const std::string& path);

    // Enables or disables Persian capture and snapshot output.
    void SetEnabled(bool enabled);
    bool IsEnabled();

    // Called by the Vulkan presenter with the active letterbox destination rect
    // in swapchain pixels and the current swapchain extent.
    void SetLetterbox(int32_t fromX, int32_t fromY, int32_t toX, int32_t toY,
                      uint32_t swapW, uint32_t swapH);

    // Updates the guest logical frame size (defaults to 1280x720).
    void SetFrameSize(uint32_t frameW, uint32_t frameH);

    // Normalizes an English string (strips IW4 ^0-^9 color escapes, normalizes CRLF, trims)
    // and looks up its Persian translation. Returns true and populates `out` on hit.
    bool Lookup(const char* rawText, size_t maxChars, std::string& out);

    // Queues a translated text item for the current guest frame.
    void Submit(TextItem item);

    // Commits pending frame items at T_D3D_Present; increments Generation() only on change.
    void CommitFrame();

    // Monotonic counter incremented whenever the committed snapshot changes.
    uint64_t Generation();

    // Serializes the latest committed snapshot into a compact little-endian buffer:
    //   Header (44 bytes):
    //     u32 magic, u32 version, u32 frameW, u32 frameH,
    //     i32 lbFromX, i32 lbFromY, i32 lbToX, i32 lbToY,
    //     u32 swapW, u32 swapH, u32 itemCount
    //   Item (36 + utf8Len bytes each):
    //     f32 x, f32 y, f32 xScale, f32 yScale, f32 rotation, f32 fontHeight,
    //     u32 rgba, i32 style, u32 utf8Len, u8[utf8Len] utf8Bytes
    void SerializeSnapshot(std::vector<uint8_t>& out);
}
