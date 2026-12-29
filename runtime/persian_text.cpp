// Persian localization dictionary, frame snapshot, and future text-hook bridge.
#include "persian_text.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>

namespace
{
    std::shared_mutex g_dictLock;
    std::unordered_map<std::string, std::string> g_dict;

    std::atomic<bool>     g_enabled{ true };
    std::atomic<uint32_t> g_frameW{ 1280 };
    std::atomic<uint32_t> g_frameH{ 720 };
    std::atomic<int32_t>  g_lbFromX{ 0 };
    std::atomic<int32_t>  g_lbFromY{ 0 };
    std::atomic<int32_t>  g_lbToX{ 0 };
    std::atomic<int32_t>  g_lbToY{ 0 };
    std::atomic<uint32_t> g_swapW{ 0 };
    std::atomic<uint32_t> g_swapH{ 0 };

    std::atomic<bool>     g_pendingNonEmpty{ false };
    std::atomic<bool>     g_committedNonEmpty{ false };
    std::atomic<bool>     g_geomDirty{ false };
    std::atomic<uint64_t> g_generation{ 0 };

    std::mutex g_stateLock;
    std::vector<persian::TextItem> g_pending;
    std::vector<persian::TextItem> g_committed;
    uint64_t g_lastHash = 0;

    bool IsColorEscapeChar(unsigned char c)
    {
        return (c >= '0' && c <= '9') || c == ':' || c == ';' ||
               c == '<' || c == '=' || c == '>' || c == '?' || c == '@';
    }

    // Strips UTF-8 BOM, IW4 ^0-^9 color codes, normalizes CRLF -> LF, and trims ASCII whitespace.
    std::string NormalizeKey(const char* raw, size_t maxChars)
    {
        if (!raw || maxChars == 0) return {};

        size_t len = 0;
        while (len < maxChars && raw[len] != '\0') ++len;
        if (len == 0) return {};

        size_t pos = 0;
        if (len >= 3 &&
            static_cast<unsigned char>(raw[0]) == 0xEF &&
            static_cast<unsigned char>(raw[1]) == 0xBB &&
            static_cast<unsigned char>(raw[2]) == 0xBF)
        {
            pos = 3;
        }

        std::string out;
        out.reserve(len - pos);
        for (size_t i = pos; i < len; ++i)
        {
            const unsigned char c = static_cast<unsigned char>(raw[i]);
            if (c == '^' && i + 1 < len)
            {
                const unsigned char next = static_cast<unsigned char>(raw[i + 1]);
                if (IsColorEscapeChar(next))
                {
                    ++i;
                    continue;
                }
            }
            if (c == '\r')
            {
                if (i + 1 < len && raw[i + 1] == '\n') ++i;
                out.push_back('\n');
                continue;
            }
            out.push_back(static_cast<char>(c));
        }

        auto isSpace = [](unsigned char ch) {
            return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
        };
        size_t start = 0;
        while (start < out.size() && isSpace(static_cast<unsigned char>(out[start]))) ++start;
        size_t end = out.size();
        while (end > start && isSpace(static_cast<unsigned char>(out[end - 1]))) --end;

        if (start == 0 && end == out.size()) return out;
        return out.substr(start, end - start);
    }

    inline void HashBytes(uint64_t& h, const void* data, size_t len)
    {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i)
        {
            h ^= bytes[i];
            h *= 1099511628211ull;
        }
    }

    template <typename T>
    inline void HashValue(uint64_t& h, const T& v)
    {
        HashBytes(h, &v, sizeof(T));
    }

    uint64_t ComputeHash(const std::vector<persian::TextItem>& items,
                         uint32_t frameW, uint32_t frameH,
                         int32_t lbFromX, int32_t lbFromY,
                         int32_t lbToX, int32_t lbToY,
                         uint32_t swapW, uint32_t swapH)
    {
        uint64_t h = 14695981039346656037ull;
        HashValue(h, frameW);
        HashValue(h, frameH);
        HashValue(h, lbFromX);
        HashValue(h, lbFromY);
        HashValue(h, lbToX);
        HashValue(h, lbToY);
        HashValue(h, swapW);
        HashValue(h, swapH);
        const uint32_t count = static_cast<uint32_t>(items.size());
        HashValue(h, count);
        for (const auto& item : items)
        {
            HashValue(h, item.x);
            HashValue(h, item.y);
            HashValue(h, item.xScale);
            HashValue(h, item.yScale);
            HashValue(h, item.rotation);
            HashValue(h, item.fontHeight);
            HashValue(h, item.rgba);
            HashValue(h, item.style);
            const uint32_t len = static_cast<uint32_t>(item.text.size());
            HashValue(h, len);
            if (len > 0) HashBytes(h, item.text.data(), len);
        }
        return h;
    }

    void AppendU32(std::vector<uint8_t>& buf, uint32_t v)
    {
        const size_t at = buf.size();
        buf.resize(at + 4);
        buf[at + 0] = static_cast<uint8_t>(v & 0xFFu);
        buf[at + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        buf[at + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        buf[at + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    }

    void AppendI32(std::vector<uint8_t>& buf, int32_t v)
    {
        uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        AppendU32(buf, u);
    }

    void AppendF32(std::vector<uint8_t>& buf, float v)
    {
        uint32_t u = 0;
        std::memcpy(&u, &v, sizeof(u));
        AppendU32(buf, u);
    }
}

uint32_t persian::LoadDict(const std::string& path)
{
    std::unordered_map<std::string, std::string> loaded;
    if (path.empty())
    {
        std::unique_lock lock(g_dictLock);
        g_dict.clear();
        return 0;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open())
    {
        LOGW("persian: dictionary not found at %s", path.c_str());
        return 0;
    }

    std::string line;
    bool firstLine = true;
    while (std::getline(in, line))
    {
        if (firstLine)
        {
            firstLine = false;
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF)
            {
                line.erase(0, 3);
            }
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;

        const size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0) continue;

        std::string key = NormalizeKey(line.data(), tab);
        if (key.empty()) continue;

        std::string value = line.substr(tab + 1);
        // If there is a trailing third column (e.g. notes), keep only column 2.
        const size_t nextTab = value.find('\t');
        if (nextTab != std::string::npos) value.resize(nextTab);
        if (value.empty()) continue;

        loaded[std::move(key)] = std::move(value);
    }

    const uint32_t count = static_cast<uint32_t>(loaded.size());
    {
        std::unique_lock lock(g_dictLock);
        g_dict = std::move(loaded);
    }
    LOGI("persian: loaded %u entries from %s", count, path.c_str());
    return count;
}

void persian::SetEnabled(bool enabled)
{
    const bool prev = g_enabled.exchange(enabled, std::memory_order_acq_rel);
    if (prev != enabled)
    {
        if (!enabled)
        {
            std::lock_guard lock(g_stateLock);
            g_pending.clear();
            g_pendingNonEmpty.store(false, std::memory_order_release);
            if (!g_committed.empty())
            {
                g_committed.clear();
                g_committedNonEmpty.store(false, std::memory_order_release);
                g_lastHash = 0;
                g_generation.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        else
        {
            g_geomDirty.store(true, std::memory_order_release);
        }
    }
}

bool persian::IsEnabled()
{
    return g_enabled.load(std::memory_order_acquire);
}

void persian::SetLetterbox(int32_t fromX, int32_t fromY, int32_t toX, int32_t toY,
                           uint32_t swapW, uint32_t swapH)
{
    const bool changed =
        g_lbFromX.load(std::memory_order_relaxed) != fromX ||
        g_lbFromY.load(std::memory_order_relaxed) != fromY ||
        g_lbToX.load(std::memory_order_relaxed) != toX ||
        g_lbToY.load(std::memory_order_relaxed) != toY ||
        g_swapW.load(std::memory_order_relaxed) != swapW ||
        g_swapH.load(std::memory_order_relaxed) != swapH;
    if (!changed) return;

    g_lbFromX.store(fromX, std::memory_order_relaxed);
    g_lbFromY.store(fromY, std::memory_order_relaxed);
    g_lbToX.store(toX, std::memory_order_relaxed);
    g_lbToY.store(toY, std::memory_order_relaxed);
    g_swapW.store(swapW, std::memory_order_relaxed);
    g_swapH.store(swapH, std::memory_order_relaxed);
    if (g_committedNonEmpty.load(std::memory_order_acquire))
    {
        g_geomDirty.store(true, std::memory_order_release);
    }
}

void persian::SetFrameSize(uint32_t frameW, uint32_t frameH)
{
    if (!frameW || !frameH) return;
    if (g_frameW.load(std::memory_order_relaxed) == frameW &&
        g_frameH.load(std::memory_order_relaxed) == frameH)
    {
        return;
    }
    g_frameW.store(frameW, std::memory_order_relaxed);
    g_frameH.store(frameH, std::memory_order_relaxed);
    if (g_committedNonEmpty.load(std::memory_order_acquire))
    {
        g_geomDirty.store(true, std::memory_order_release);
    }
}

bool persian::Lookup(const char* rawText, size_t maxChars, std::string& out)
{
    if (!g_enabled.load(std::memory_order_acquire)) return false;
    if (!rawText || maxChars == 0) return false;

    const std::string key = NormalizeKey(rawText, maxChars);
    if (key.empty()) return false;

    std::shared_lock lock(g_dictLock);
    const auto it = g_dict.find(key);
    if (it == g_dict.end()) return false;
    out = it->second;
    return true;
}

void persian::Submit(TextItem item)
{
    if (!g_enabled.load(std::memory_order_acquire)) return;
    if (item.text.empty()) return;

    std::lock_guard lock(g_stateLock);
    if (g_pending.size() >= kMaxItemsPerFrame) return;
    g_pending.push_back(std::move(item));
    g_pendingNonEmpty.store(true, std::memory_order_release);
}

void persian::CommitFrame()
{
    // Lock-free fast path when no text was submitted and nothing is visible.
    if (!g_pendingNonEmpty.load(std::memory_order_acquire) &&
        !g_committedNonEmpty.load(std::memory_order_acquire) &&
        !g_geomDirty.load(std::memory_order_acquire))
    {
        return;
    }

    const uint32_t frameW = g_frameW.load(std::memory_order_relaxed);
    const uint32_t frameH = g_frameH.load(std::memory_order_relaxed);
    const int32_t  lbFromX = g_lbFromX.load(std::memory_order_relaxed);
    const int32_t  lbFromY = g_lbFromY.load(std::memory_order_relaxed);
    const int32_t  lbToX = g_lbToX.load(std::memory_order_relaxed);
    const int32_t  lbToY = g_lbToY.load(std::memory_order_relaxed);
    const uint32_t swapW = g_swapW.load(std::memory_order_relaxed);
    const uint32_t swapH = g_swapH.load(std::memory_order_relaxed);

    std::lock_guard lock(g_stateLock);
    g_geomDirty.store(false, std::memory_order_relaxed);

    if (!g_enabled.load(std::memory_order_acquire))
    {
        g_pending.clear();
        g_pendingNonEmpty.store(false, std::memory_order_release);
        if (!g_committed.empty())
        {
            g_committed.clear();
            g_committedNonEmpty.store(false, std::memory_order_release);
            g_lastHash = 0;
            g_generation.fetch_add(1, std::memory_order_acq_rel);
        }
        return;
    }

    const uint64_t nextHash = ComputeHash(g_pending, frameW, frameH,
                                          lbFromX, lbFromY, lbToX, lbToY, swapW, swapH);
    if (nextHash != g_lastHash || g_pending.size() != g_committed.size())
    {
        g_committed.swap(g_pending);
        g_committedNonEmpty.store(!g_committed.empty(), std::memory_order_release);
        g_lastHash = nextHash;
        g_generation.fetch_add(1, std::memory_order_acq_rel);
    }
    g_pending.clear();
    g_pendingNonEmpty.store(false, std::memory_order_release);
}

uint64_t persian::Generation()
{
    return g_generation.load(std::memory_order_acquire);
}

void persian::SerializeSnapshot(std::vector<uint8_t>& out)
{
    out.clear();

    const uint32_t frameW = g_frameW.load(std::memory_order_relaxed);
    const uint32_t frameH = g_frameH.load(std::memory_order_relaxed);
    const int32_t  lbFromX = g_lbFromX.load(std::memory_order_relaxed);
    const int32_t  lbFromY = g_lbFromY.load(std::memory_order_relaxed);
    const int32_t  lbToX = g_lbToX.load(std::memory_order_relaxed);
    const int32_t  lbToY = g_lbToY.load(std::memory_order_relaxed);
    const uint32_t swapW = g_swapW.load(std::memory_order_relaxed);
    const uint32_t swapH = g_swapH.load(std::memory_order_relaxed);

    std::lock_guard lock(g_stateLock);
    const bool enabled = g_enabled.load(std::memory_order_acquire);
    const uint32_t count = enabled ? static_cast<uint32_t>(g_committed.size()) : 0u;

    out.reserve(44 + size_t(count) * 64);
    AppendU32(out, kSnapshotMagic);
    AppendU32(out, kSnapshotVersion);
    AppendU32(out, frameW);
    AppendU32(out, frameH);
    AppendI32(out, lbFromX);
    AppendI32(out, lbFromY);
    AppendI32(out, lbToX);
    AppendI32(out, lbToY);
    AppendU32(out, swapW);
    AppendU32(out, swapH);
    AppendU32(out, count);

    if (!enabled) return;

    for (const auto& item : g_committed)
    {
        AppendF32(out, item.x);
        AppendF32(out, item.y);
        AppendF32(out, item.xScale);
        AppendF32(out, item.yScale);
        AppendF32(out, item.rotation);
        AppendF32(out, item.fontHeight);
        AppendU32(out, item.rgba);
        AppendI32(out, item.style);
        const uint32_t len = static_cast<uint32_t>(item.text.size());
        AppendU32(out, len);
        if (len > 0)
        {
            const size_t at = out.size();
            out.resize(at + len);
            std::memcpy(out.data() + at, item.text.data(), len);
        }
    }
}

// ---- Guest text-draw hook (TODO: TU0 SP/MP addresses pending disc dump) ----
//
// Known MW2 MP TU6 symbol from config/mw2mp_symbols.txt:235:
//   R_AddCmdDrawText = 0x823C7690 (MP TU6 ONLY; NOT valid for Android TU0 SP/MP!)
//
// Do NOT guess or fabricate TU0 SP/MP addresses. Once TU0 default.xex /
// default_mp.xex are dumped via tools/xexdump.py and matched with
// tools/port_hooks.py / tools/find_in_title.py (see PLAN.md section 1.4):
//   1. Add verified #define T_R_AddCmdDrawText <HEX> to runtime/title.h.
//   2. Confirm the exact PPC argument register / stack-spill offsets for
//      (text, maxChars, font, x, y, xScale, yScale, rotation, color, style)
//      from the recompiled ppc_tu0 / ppc_mp_tu0 function prologue.
//   3. Enable GUEST_HOOK(T_R_AddCmdDrawText) below to look up via
//      persian::Lookup(...), submit a persian::TextItem on hit, and fall
//      through to GUEST_ORIG(T_R_AddCmdDrawText)(ctx, base) on miss.
#if defined(MW2_PERSIAN_ENABLE_MP_TU6_HOOK) && defined(MW2_TITLE_MP) && !defined(MW2_VERSION_TU0)
// Intentionally uncompiled unless explicitly opted in for MP TU6 experiments.
// Known MP TU6 address: 0x823C7690 (config/mw2mp_symbols.txt:235).
#endif
