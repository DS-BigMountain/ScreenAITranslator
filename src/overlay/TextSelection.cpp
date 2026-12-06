#include "TextSelection.h"
#include "SpatialLayout.h"
#include "common/TextMetrics.h"
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <dwrite_1.h>
#include <limits>

namespace sat {
namespace {

ComPtr<IDWriteFactory> WriteFactory() {
    ComPtr<IDWriteFactory> f;
    CheckHR(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                reinterpret_cast<IUnknown**>(f.GetAddressOf())),
            "layout");
    return f;
}

bool IsRotatedObb(const OrientedBox& obb) {
    return obb.valid() && std::abs(obb.angleDeg) > 4.f;
}

bool IsHighSurrogate(wchar_t ch) {
    return ch >= 0xD800 && ch <= 0xDBFF;
}

bool IsLowSurrogate(wchar_t ch) {
    return ch >= 0xDC00 && ch <= 0xDFFF;
}

UINT32 SnapToClusterStart(const std::wstring& text, UINT32 offset) {
    const UINT32 len = UINT32(text.size());
    if (offset >= len)
        return len;
    if (offset > 0 && IsLowSurrogate(text[offset]) && IsHighSurrogate(text[offset - 1]))
        return offset - 1;
    return offset;
}

UINT32 NextCluster(const std::wstring& text, UINT32 offset) {
    const UINT32 len = UINT32(text.size());
    offset = SnapToClusterStart(text, offset);
    if (offset >= len)
        return len;
    const UINT32 step = (IsHighSurrogate(text[offset]) && offset + 1 < len && IsLowSurrogate(text[offset + 1])) ? 2u : 1u;
    return std::min(len, offset + step);
}

UINT32 PrevCluster(const std::wstring& text, UINT32 offset) {
    offset = SnapToClusterStart(text, offset);
    if (offset == 0)
        return 0;
    if (offset >= 2 && IsLowSurrogate(text[offset - 1]) && IsHighSurrogate(text[offset - 2]))
        return offset - 2;
    return offset - 1;
}

char32_t DecodeCluster(const std::wstring& text, UINT32 offset) {
    if (offset >= text.size())
        return 0;
    const wchar_t c0 = text[offset];
    if (IsHighSurrogate(c0) && offset + 1 < text.size() && IsLowSurrogate(text[offset + 1])) {
        const char32_t hi = char32_t(c0 - 0xD800);
        const char32_t lo = char32_t(text[offset + 1] - 0xDC00);
        return 0x10000 + ((hi << 10) | lo);
    }
    return char32_t(c0);
}

enum class CharClass { Space, Newline, Word, Hanzi, Hiragana, Katakana, Hangul, Punct };

CharClass ClassifyCodePoint(char32_t cp) {
    if (cp == U'\r' || cp == U'\n')
        return CharClass::Newline;
    if (cp == U' ' || cp == U'\t' || cp == 0x00A0 || cp == 0x3000)
        return CharClass::Space;
    if ((cp >= 0x3040 && cp <= 0x309F) || cp == 0x30FC)
        return CharClass::Hiragana;
    if (cp >= 0x30A0 && cp <= 0x30FF)
        return CharClass::Katakana;
    if ((cp >= 0xAC00 && cp <= 0xD7AF) || (cp >= 0x1100 && cp <= 0x11FF) || (cp >= 0x3130 && cp <= 0x318F))
        return CharClass::Hangul;
    if ((cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF) ||
        (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0x20000 && cp <= 0x2FA1F))
        return CharClass::Hanzi;
    if (cp == U'_' || IsCombiningMark(cp) || IsRtlCodePoint(cp) ||
        (cp >= U'0' && cp <= U'9') || (cp >= U'A' && cp <= U'Z') || (cp >= U'a' && cp <= U'z') ||
        (cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x0370 && cp <= 0x052F) ||
        (cp >= 0x0900 && cp <= 0x0E7F) || (cp >= 0x1E00 && cp <= 0x1EFF))
        return CharClass::Word;
    if (cp <= 0xFFFF && std::iswalnum(static_cast<wint_t>(cp)))
        return CharClass::Word;
    return CharClass::Punct;
}

bool IsAsciiAlnum(wchar_t ch) {
    return (ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
}

std::vector<UINT32> BuildVerticalMap(const std::wstring& logical, const std::wstring& layoutText) {
    std::vector<UINT32> map(logical.size() + 1, 0);
    size_t li = 0, ri = 0;
    while (li < logical.size()) {
        while (ri < layoutText.size() && layoutText[ri] == L'\n' && logical[li] != L'\n')
            ++ri;
        map[li] = UINT32(std::min(ri, layoutText.size()));
        const size_t step = (IsHighSurrogate(logical[li]) && li + 1 < logical.size() && IsLowSurrogate(logical[li + 1])) ? 2 : 1;
        for (size_t k = 1; k < step; ++k)
            map[li + k] = UINT32(std::min(ri + k, layoutText.size()));
        li += step;
        ri += step;
    }
    map[logical.size()] = UINT32(layoutText.size());
    return map;
}

TextRange OrderedRange(TextPos a, TextPos b) {
    return a <= b ? TextRange{a, b} : TextRange{b, a};
}

void NormalizeRanges(std::vector<TextRange>& ranges) {
    std::erase_if(ranges, [](const TextRange& r) { return r.empty(); });
    if (ranges.size() <= 1)
        return;
    std::sort(ranges.begin(), ranges.end(), [](const TextRange& a, const TextRange& b) {
        return a.start != b.start ? a.start < b.start : a.end < b.end;
    });
    std::vector<TextRange> merged;
    merged.reserve(ranges.size());
    for (const auto& r : ranges) {
        if (!merged.empty() && !(merged.back().end < r.start)) {
            if (merged.back().end < r.end)
                merged.back().end = r.end;
        } else {
            merged.push_back(r);
        }
    }
    ranges.swap(merged);
}

std::vector<TextRange> UnionRange(std::vector<TextRange> base, TextRange added) {
    if (!added.empty()) {
        base.push_back(added);
        NormalizeRanges(base);
    }
    return base;
}

std::vector<TextRange> SubtractRange(const std::vector<TextRange>& base, TextRange cut) {
    if (cut.empty())
        return base;
    std::vector<TextRange> out;
    out.reserve(base.size() + 1);
    for (const auto& r : base) {
        if (r.end <= cut.start || cut.end <= r.start) {
            out.push_back(r);
        } else {
            if (r.start < cut.start)
                out.push_back({r.start, cut.start});
            if (cut.end < r.end)
                out.push_back({cut.end, r.end});
        }
    }
    NormalizeRanges(out);
    return out;
}

RECT MapModelBox(const Box& b, int width, int height) {
    const int x = std::clamp(b.x, 0, 999), y = std::clamp(b.y, 0, 999);
    const int right =
        int(std::clamp(static_cast<long long>(b.x) + b.width, static_cast<long long>(x + 1), 1000LL));
    const int bottom =
        int(std::clamp(static_cast<long long>(b.y) + b.height, static_cast<long long>(y + 1), 1000LL));
    RECT r{MulDiv(x, width, 1000), MulDiv(y, height, 1000), MulDiv(right, width, 1000),
           MulDiv(bottom, height, 1000)};
    r.left = std::min<LONG>(r.left, std::max(0, width - 1));
    r.top = std::min<LONG>(r.top, std::max(0, height - 1));
    r.right = std::min<LONG>(width, std::max(r.left + 1, r.right));
    r.bottom = std::min<LONG>(height, std::max(r.top + 1, r.bottom));
    return r;
}

bool IsVerticalBoxLines(const std::vector<RECT>& lines, const RECT& box) {
    if (lines.empty())
        return Width(box) > 0 && Height(box) > Width(box) * 6 / 5;
    if (lines.size() == 1)
        return Width(lines[0]) > 0 && Height(lines[0]) * 5 > Width(lines[0]) * 6;
    size_t tall = 0;
    LONG maxH = 0;
    for (const auto& line : lines) {
        if (Width(line) > 0 && Height(line) * 5 > Width(line) * 6)
            ++tall;
        maxH = std::max(maxH, LONG(Height(line)));
    }
    return tall >= 1 && tall * 2 >= lines.size() && maxH * 10 >= Height(box) * 6;
}

std::vector<std::wstring> SplitLines(const std::wstring& text) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= text.size()) {
        size_t pos = text.find(L'\n', start);
        std::wstring line = pos == std::wstring::npos ? text.substr(start) : text.substr(start, pos - start);
        if (!line.empty() && line.back() == L'\r')
            line.pop_back();
        out.push_back(std::move(line));
        if (pos == std::wstring::npos)
            break;
        start = pos + 1;
    }
    return out;
}

std::vector<std::wstring> SplitNonEmptyTokens(const std::wstring& text) {
    std::vector<std::wstring> out;
    size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == L' ' || text[i] == L'\t' || text[i] == L'\r' || text[i] == L'\n'))
            ++i;
        const size_t start = i;
        while (i < text.size() && text[i] != L' ' && text[i] != L'\t' && text[i] != L'\r' && text[i] != L'\n')
            ++i;
        if (i > start)
            out.push_back(text.substr(start, i - start));
    }
    return out;
}

std::vector<std::wstring> SplitClusters(const std::wstring& text) {
    std::vector<std::wstring> out;
    for (size_t i = 0; i < text.size();) {
        if (text[i] == L'\r' || text[i] == L'\n' || text[i] == L' ' || text[i] == L'\t') {
            ++i;
            continue;
        }
        const size_t step = (IsHighSurrogate(text[i]) && i + 1 < text.size() && IsLowSurrogate(text[i + 1])) ? 2 : 1;
        out.push_back(text.substr(i, step));
        i += step;
    }
    return out;
}

ComPtr<IDWriteTextLayout> CreateFittedSingleLineLayout(IDWriteFactory* factory, const std::wstring& font,
                                                       const std::wstring& text, float targetW, float targetH,
                                                       DWRITE_TEXT_METRICS& outMetrics) {
    auto build = [&](float fontSize, float charSpacing, ComPtr<IDWriteTextLayout>& layout) -> DWRITE_TEXT_METRICS {
        ComPtr<IDWriteTextFormat> fmt;
        CheckHR(factory->CreateTextFormat(font.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fontSize,
                                          L"zh-CN", &fmt),
                "layout");
        CheckHR(fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP), "layout");
        if (HasRtlScript(text))
            CheckHR(fmt->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT), "layout");
        layout.Reset();
        CheckHR(factory->CreateTextLayout(text.c_str(), UINT32(text.size()), fmt.Get(),
                                          std::max(16.f, targetW * 4.f), std::max(16.f, targetH * 2.f),
                                          &layout),
                "layout");
        if (std::abs(charSpacing) > 0.05f && !HasRtlScript(text) && !HasComplexVerticalScript(text)) {
            ComPtr<IDWriteTextLayout1> spaced;
            if (SUCCEEDED(layout.As(&spaced)))
                spaced->SetCharacterSpacing(0.f, charSpacing, 0.f, DWRITE_TEXT_RANGE{0, UINT32(text.size())});
        }
        DWRITE_TEXT_METRICS m{};
        CheckHR(layout->GetMetrics(&m), "layout");
        return m;
    };

    float fontSize = std::clamp(targetH * .82f, 8.f, 144.f);
    ComPtr<IDWriteTextLayout> layout;
    outMetrics = build(fontSize, 0.f, layout);
    const float w0 = std::max(1.f, outMetrics.widthIncludingTrailingWhitespace);
    if (targetW > 4.f && std::abs(w0 - targetW) > targetW * .12f) {
        const float ratio = targetW / w0;
        fontSize = std::clamp(fontSize * ratio, std::max(7.f, targetH * .45f), std::min(144.f, targetH * 1.05f));
        outMetrics = build(fontSize, 0.f, layout);
    }
    const float w1 = outMetrics.widthIncludingTrailingWhitespace;
    size_t clusters = 0;
    for (UINT32 off = 0; off < text.size(); off = NextCluster(text, off))
        ++clusters;
    if (clusters >= 2 && targetW > 4.f && std::abs(w1 - targetW) > 3.f) {
        const float spacing =
            std::clamp((targetW - w1) / float(clusters), -fontSize * .22f, fontSize * .85f);
        outMetrics = build(fontSize, spacing, layout);
    }
    return layout;
}

ComPtr<IDWriteTextLayout> CreateFittedBoxLayout(IDWriteFactory* factory, const std::wstring& font,
                                                const std::wstring& text, float boxW, float boxH,
                                                DWRITE_TEXT_METRICS& outMetrics) {
    auto build = [&](float fontSize, ComPtr<IDWriteTextLayout>& layout) -> DWRITE_TEXT_METRICS {
        ComPtr<IDWriteTextFormat> fmt;
        CheckHR(factory->CreateTextFormat(font.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fontSize,
                                          L"zh-CN", &fmt),
                "layout");
        CheckHR(fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP), "layout");
        if (HasRtlScript(text))
            CheckHR(fmt->SetReadingDirection(DWRITE_READING_DIRECTION_RIGHT_TO_LEFT), "layout");
        CheckHR(fmt->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, fontSize * 1.18f, fontSize * .82f),
                "layout");
        layout.Reset();
        CheckHR(factory->CreateTextLayout(text.c_str(), UINT32(text.size()), fmt.Get(),
                                          std::max(8.f, boxW), 100000.f, &layout),
                "layout");
        DWRITE_TEXT_METRICS m{};
        CheckHR(layout->GetMetrics(&m), "layout");
        return m;
    };

    float low = 8.f;
    float high = std::clamp(boxH * .95f, 10.f, 144.f);
    ComPtr<IDWriteTextLayout> bestLayout;
    DWRITE_TEXT_METRICS bestMetrics{};
    for (int step = 0; step < 11; ++step) {
        const float mid = (low + high) * .5f;
        ComPtr<IDWriteTextLayout> trial;
        const auto m = build(mid, trial);
        if (m.height <= boxH + 1.f && m.widthIncludingTrailingWhitespace <= boxW + 2.f) {
            low = mid;
            bestLayout = std::move(trial);
            bestMetrics = m;
        } else {
            high = mid;
        }
    }
    if (!bestLayout) {
        bestMetrics = build(low, bestLayout);
    }
    outMetrics = bestMetrics;
    return bestLayout;
}

void AppendOriginalSpanItems(IDWriteFactory* factory, const std::wstring& font, const std::wstring& rawText,
                             RECT boxRect, const std::vector<RECT>& sourceLines, const OrientedBox& obb,
                             int groupId, int positionedIndex, std::vector<SelectableItem>& out) {
    if (rawText.empty() || !Valid(boxRect))
        return;
    const bool rotated = IsRotatedObb(obb);
    const bool vertical = !rotated && IsVerticalBoxLines(sourceLines, boxRect);

    if (vertical) {
        std::vector<RECT> strips;
        for (const auto& line : sourceLines)
            if (Valid(line))
                strips.push_back(line);
        if (strips.empty())
            strips.push_back(boxRect);
        std::sort(strips.begin(), strips.end(),
                  [](const RECT& a, const RECT& b) { return (a.left + a.right) > (b.left + b.right); });

        auto parts = SplitNonEmptyTokens(rawText);
        std::vector<std::wstring> stripTexts(strips.size());
        if (parts.size() == strips.size()) {
            for (size_t k = 0; k < strips.size(); ++k)
                stripTexts[k] = std::move(parts[k]);
        } else {
            auto clusters = SplitClusters(rawText);
            if (clusters.empty())
                return;
            double totalH = 0.;
            for (const auto& s : strips)
                totalH += std::max(1, int(Height(s)));
            size_t at = 0;
            for (size_t k = 0; k < strips.size() && at < clusters.size(); ++k) {
                size_t want = (k + 1 == strips.size())
                                  ? (clusters.size() - at)
                                  : std::max<size_t>(
                                        1, size_t(std::llround(double(clusters.size()) *
                                                               double(std::max(1, int(Height(strips[k])))) /
                                                               std::max(1., totalH))));
                want = std::min(want, clusters.size() - at);
                for (size_t c = 0; c < want; ++c, ++at)
                    stripTexts[k] += clusters[at];
            }
        }

        bool firstCol = true;
        for (size_t k = 0; k < strips.size(); ++k) {
            auto clusters = SplitClusters(stripTexts[k]);
            if (clusters.empty())
                continue;
            std::wstring logical, body;
            for (size_t c = 0; c < clusters.size(); ++c) {
                if (c > 0)
                    body += L'\n';
                body += clusters[c];
                logical += clusters[c];
            }
            const float stripW = float(std::max(4, int(Width(strips[k]))));
            const float stripH = float(std::max(8, int(Height(strips[k]))));
            const float pitch = std::max(8.f, stripH / float(clusters.size()));
            const float fontSize = std::clamp(std::min(stripW * .92f, pitch * .90f), 8.f, 128.f);
            ComPtr<IDWriteTextFormat> fmt;
            CheckHR(factory->CreateTextFormat(font.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, fontSize,
                                              L"zh-CN", &fmt),
                    "layout");
            CheckHR(fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP), "layout");
            CheckHR(fmt->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, pitch, fontSize * .8f), "layout");
            CheckHR(fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER), "layout");
            ComPtr<IDWriteTextLayout> layout;
            CheckHR(factory->CreateTextLayout(body.c_str(), UINT32(body.size()), fmt.Get(), stripW + 4.f,
                                              100000.f, &layout),
                    "layout");
            SelectableItem item;
            item.groupId = groupId;
            item.positionedIndex = positionedIndex;
            item.columnIndex = int(k);
            item.verticalColumn = true;
            item.overlayOnImage = true;
            item.joinNoSeparatorWithPrev = !firstCol;
            item.text = logical;
            item.layout = std::move(layout);
            item.logicalToLayout = BuildVerticalMap(logical, body);
            item.baseOrigin = D2D1::Point2F(float(strips[k].left) - 2.f, float(strips[k].top));
            item.origin = item.baseOrigin;
            item.baseBounds = D2D1::RectF(float(strips[k].left), float(strips[k].top), float(strips[k].right),
                                          float(strips[k].bottom));
            item.bounds = item.baseBounds;
            out.push_back(std::move(item));
            firstCol = false;
        }
        return;
    }

    if (!rotated && !sourceLines.empty()) {
        auto lineTexts = SplitLines(rawText);
        if (lineTexts.size() == sourceLines.size()) {
            for (size_t k = 0; k < sourceLines.size(); ++k) {
                if (lineTexts[k].empty() || !Valid(sourceLines[k]))
                    continue;
                DWRITE_TEXT_METRICS m{};
                auto layout = CreateFittedSingleLineLayout(factory, font, lineTexts[k],
                                                           float(Width(sourceLines[k])),
                                                           float(Height(sourceLines[k])), m);
                SelectableItem item;
                item.groupId = groupId;
                item.positionedIndex = positionedIndex;
                item.overlayOnImage = true;
                item.text = lineTexts[k];
                item.layout = std::move(layout);
                const float y = float(sourceLines[k].top) + (float(Height(sourceLines[k])) - m.height) * .5f;
                item.baseOrigin = D2D1::Point2F(float(sourceLines[k].left), y);
                item.origin = item.baseOrigin;
                item.baseBounds = D2D1::RectF(float(sourceLines[k].left), float(sourceLines[k].top),
                                              std::max(float(sourceLines[k].right), float(sourceLines[k].left) + m.widthIncludingTrailingWhitespace),
                                              float(sourceLines[k].bottom));
                item.bounds = item.baseBounds;
                out.push_back(std::move(item));
            }
            return;
        }
    }

    const float boxW = rotated ? std::max(8.f, obb.width) : float(std::max(8, int(Width(boxRect))));
    const float boxH = rotated ? std::max(8.f, obb.height) : float(std::max(8, int(Height(boxRect))));
    const double approxWidth = EstimatedEm(Utf8(rawText)) * std::max(12.f, boxH * .65f);
    const bool singleLine =
        rawText.find(L'\n') == std::wstring::npos &&
        (sourceLines.size() == 1 || (sourceLines.empty() && approxWidth <= double(boxW) * 1.35));
    DWRITE_TEXT_METRICS m{};
    ComPtr<IDWriteTextLayout> layout =
        singleLine ? CreateFittedSingleLineLayout(factory, font, rawText, boxW, boxH, m)
                   : CreateFittedBoxLayout(factory, font, rawText, boxW, boxH, m);
    SelectableItem item;
    item.groupId = groupId;
    item.positionedIndex = positionedIndex;
    item.overlayOnImage = true;
    item.text = rawText;
    item.layout = std::move(layout);
    if (rotated) {
        const float left = obb.centerX - obb.width * .5f;
        const float top = obb.centerY - obb.height * .5f;
        item.obb = obb;
        item.baseOrigin = D2D1::Point2F(left, top + (obb.height - m.height) * .5f);
        item.origin = item.baseOrigin;
        item.baseBounds = D2D1::RectF(left, top, left + obb.width, top + obb.height);
        item.bounds = item.baseBounds;
    } else {
        item.baseOrigin = D2D1::Point2F(float(boxRect.left),
                                        float(boxRect.top) + std::max(0.f, (boxH - m.height) * .5f));
        item.origin = item.baseOrigin;
        item.baseBounds = D2D1::RectF(float(boxRect.left), float(boxRect.top),
                                      std::max(float(boxRect.right), float(boxRect.left) + m.widthIncludingTrailingWhitespace),
                                      std::max(float(boxRect.bottom), item.baseOrigin.y + m.height));
        item.bounds = item.baseBounds;
    }
    out.push_back(std::move(item));
}

D2D1_RECT_F ItemWorldBounds(const SelectableItem& item) {
    if (!IsRotatedObb(item.obb))
        return item.bounds;
    const auto mat = D2D1::Matrix3x2F::Rotation(item.obb.angleDeg, D2D1::Point2F(item.obb.centerX, item.obb.centerY));
    const D2D1_POINT_2F corners[4] = {
        mat.TransformPoint(D2D1::Point2F(item.bounds.left, item.bounds.top)),
        mat.TransformPoint(D2D1::Point2F(item.bounds.right, item.bounds.top)),
        mat.TransformPoint(D2D1::Point2F(item.bounds.right, item.bounds.bottom)),
        mat.TransformPoint(D2D1::Point2F(item.bounds.left, item.bounds.bottom)),
    };
    D2D1_RECT_F r{corners[0].x, corners[0].y, corners[0].x, corners[0].y};
    for (int i = 1; i < 4; ++i) {
        r.left = std::min(r.left, corners[i].x);
        r.top = std::min(r.top, corners[i].y);
        r.right = std::max(r.right, corners[i].x);
        r.bottom = std::max(r.bottom, corners[i].y);
    }
    return r;
}

void SortItemsInReadingOrder(std::vector<SelectableItem>& items, bool& outVerticalPage) {
    outVerticalPage = false;
    if (items.size() <= 1) {
        if (items.size() == 1)
            outVerticalPage = items[0].verticalColumn;
        return;
    }
    struct GroupBucket {
        int groupId{};
        bool vertical{};
        D2D1_RECT_F box{};
        std::vector<SelectableItem> entries;
    };
    std::vector<GroupBucket> groups;
    for (auto& item : items) {
        const auto wb = ItemWorldBounds(item);
        auto it = std::find_if(groups.begin(), groups.end(),
                               [&](const GroupBucket& g) { return g.groupId == item.groupId; });
        if (it == groups.end()) {
            GroupBucket g;
            g.groupId = item.groupId;
            g.vertical = item.verticalColumn;
            g.box = wb;
            g.entries.push_back(std::move(item));
            groups.push_back(std::move(g));
        } else {
            it->vertical = it->vertical || item.verticalColumn;
            it->box.left = std::min(it->box.left, wb.left);
            it->box.top = std::min(it->box.top, wb.top);
            it->box.right = std::max(it->box.right, wb.right);
            it->box.bottom = std::max(it->box.bottom, wb.bottom);
            it->entries.push_back(std::move(item));
        }
    }

    size_t verticalGroups = 0;
    for (const auto& g : groups)
        if (g.vertical)
            ++verticalGroups;
    outVerticalPage = verticalGroups * 2 > groups.size();

    std::vector<size_t> order(groups.size());
    for (size_t i = 0; i < order.size(); ++i)
        order[i] = i;

    if (outVerticalPage) {
        // Vertical manga page: partition right-to-left columns, then sort top-to-bottom within each column.
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            const float ca = (groups[a].box.left + groups[a].box.right) * .5f;
            const float cb = (groups[b].box.left + groups[b].box.right) * .5f;
            if (std::abs(ca - cb) > 1.f)
                return ca > cb;
            return groups[a].box.top < groups[b].box.top;
        });
        std::vector<std::vector<size_t>> cols;
        for (size_t idx : order) {
            const auto& gb = groups[idx].box;
            bool placed = false;
            if (!cols.empty()) {
                const auto& anchorBox = groups[cols.back().front()].box;
                const float overlap = std::min(anchorBox.right, gb.right) - std::max(anchorBox.left, gb.left);
                const float minW = std::max(1.f, std::min(anchorBox.right - anchorBox.left, gb.right - gb.left));
                if (overlap >= minW * .45f) {
                    cols.back().push_back(idx);
                    placed = true;
                }
            }
            if (!placed)
                cols.push_back({idx});
        }
        order.clear();
        for (auto& col : cols) {
            std::sort(col.begin(), col.end(), [&](size_t a, size_t b) {
                return groups[a].box.top != groups[b].box.top ? groups[a].box.top < groups[b].box.top
                                                              : groups[a].box.right > groups[b].box.right;
            });
            order.insert(order.end(), col.begin(), col.end());
        }
    } else {
        // Horizontal page: partition top-to-bottom visual rows, then sort left-to-right within each row.
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            if (std::abs(groups[a].box.top - groups[b].box.top) > 1.f)
                return groups[a].box.top < groups[b].box.top;
            return groups[a].box.left < groups[b].box.left;
        });
        std::vector<std::vector<size_t>> rows;
        for (size_t idx : order) {
            const auto& gb = groups[idx].box;
            bool placed = false;
            if (!rows.empty()) {
                const auto& anchorBox = groups[rows.back().front()].box;
                const float overlap = std::min(anchorBox.bottom, gb.bottom) - std::max(anchorBox.top, gb.top);
                const float minH = std::max(1.f, std::min(anchorBox.bottom - anchorBox.top, gb.bottom - gb.top));
                if (overlap >= minH * .5f) {
                    rows.back().push_back(idx);
                    placed = true;
                }
            }
            if (!placed)
                rows.push_back({idx});
        }
        order.clear();
        for (auto& row : rows) {
            std::sort(row.begin(), row.end(), [&](size_t a, size_t b) {
                return groups[a].box.left != groups[b].box.left ? groups[a].box.left < groups[b].box.left
                                                                : groups[a].box.top < groups[b].box.top;
            });
            order.insert(order.end(), row.begin(), row.end());
        }
    }

    items.clear();
    for (size_t idx : order) {
        for (auto& entry : groups[idx].entries)
            items.push_back(std::move(entry));
    }
}

bool RectsOverlapMostly(RECT a, RECT b) {
    RECT inter{};
    if (!IntersectRect(&inter, &a, &b))
        return false;
    const long long areaInter = static_cast<long long>(Width(inter)) * Height(inter);
    const long long areaSmall = std::min(static_cast<long long>(Width(a)) * Height(a),
                                         static_cast<long long>(Width(b)) * Height(b));
    return areaSmall > 0 && areaInter * 2 > areaSmall;
}

float RectDistanceSq(const D2D1_RECT_F& r, D2D1_POINT_2F pt) {
    const float dx = pt.x < r.left ? (r.left - pt.x) : (pt.x > r.right ? (pt.x - r.right) : 0.f);
    const float dy = pt.y < r.top ? (r.top - pt.y) : (pt.y > r.bottom ? (pt.y - r.bottom) : 0.f);
    return dx * dx + dy * dy;
}

bool RectsIntersect(const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

bool RectsIntersectWin(RECT a, RECT b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

RECT ClampRectToWork(RECT r, RECT work) {
    const int w = std::min(Width(r), Width(work));
    const int h = std::min(Height(r), Height(work));
    r.left = std::clamp(r.left, work.left, work.right - w);
    r.top = std::clamp(r.top, work.top, work.bottom - h);
    r.right = r.left + w;
    r.bottom = r.top + h;
    return r;
}

} // namespace

std::pair<UINT32, UINT32> WordBoundsAt(const std::wstring& text, UINT32 offset) {
    const UINT32 len = UINT32(text.size());
    if (len == 0)
        return {0, 0};
    UINT32 pos = SnapToClusterStart(text, offset);
    if (pos >= len)
        pos = PrevCluster(text, len);

    const auto clsAt = [&](UINT32 idx) { return ClassifyCodePoint(DecodeCluster(text, idx)); };
    CharClass cls = clsAt(pos);
    // If clicking right at the end of a word (e.g. trailing boundary onto space), try the preceding word.
    if ((cls == CharClass::Space || cls == CharClass::Newline) && pos > 0) {
        const UINT32 prev = PrevCluster(text, pos);
        const CharClass prevCls = clsAt(prev);
        if (prevCls != CharClass::Space && prevCls != CharClass::Newline) {
            pos = prev;
            cls = prevCls;
        }
    }

    if (cls == CharClass::Newline)
        return {pos, NextCluster(text, pos)};

    auto matches = [&](UINT32 idx) -> bool {
        const char32_t cp = DecodeCluster(text, idx);
        const CharClass c = ClassifyCodePoint(cp);
        if (c == cls)
            return true;
        // Keep apostrophe/hyphen inside Latin words (e.g. don't, UTF-8).
        if (cls == CharClass::Word && (cp == U'\'' || cp == 0x2019)) {
            const UINT32 next = NextCluster(text, idx);
            if (idx > 0 && next < len && clsAt(PrevCluster(text, idx)) == CharClass::Word &&
                clsAt(next) == CharClass::Word)
                return true;
        }
        return false;
    };

    UINT32 start = pos;
    UINT32 end = NextCluster(text, pos);
    if (cls == CharClass::Punct) {
        // Group consecutive identical punctuation (e.g. "..." or "——") only.
        const char32_t target = DecodeCluster(text, pos);
        while (start > 0) {
            const UINT32 prev = PrevCluster(text, start);
            if (DecodeCluster(text, prev) != target)
                break;
            start = prev;
        }
        while (end < len && DecodeCluster(text, end) == target)
            end = NextCluster(text, end);
        return {start, end};
    }

    while (start > 0) {
        const UINT32 prev = PrevCluster(text, start);
        if (!matches(prev))
            break;
        start = prev;
    }
    while (end < len && matches(end))
        end = NextCluster(text, end);
    return {start, end};
}

SelectableDocument BuildTranslatedSelectableItems(const OverlayBlock& block, const Settings& settings, UINT) {
    SelectableDocument doc;
    ComPtr<IDWriteFactory> factory;
    int nextGroup = 1;
    for (size_t i = 0; i < block.positioned.size(); ++i) {
        const auto& p = block.positioned[i];
        const int groupId = nextGroup++;
        if (p.suppressed) {
            if (p.keepOriginal && !p.text.empty() && Valid(p.sourceRect)) {
                if (!factory)
                    factory = WriteFactory();
                AppendOriginalSpanItems(factory.Get(), settings.font, p.text, p.sourceRect, p.detectedLines,
                                        p.obb, groupId, int(i), doc.items);
            }
            continue;
        }
        if (!p.columnTexts.empty()) {
            const D2D1_RECT_F clip = PositionedClipRect(p);
            bool firstCol = true;
            for (size_t c = 0; c < p.columnTexts.size(); ++c) {
                const auto& col = p.columnTexts[c];
                if (!col.layout || col.text.empty())
                    continue;
                SelectableItem item;
                item.groupId = groupId;
                item.positionedIndex = int(i);
                item.columnIndex = int(c);
                item.verticalColumn = true;
                item.overlayOnImage = false;
                item.joinNoSeparatorWithPrev = !firstCol;
                item.text = col.text;
                item.layout = col.layout;
                item.logicalToLayout = BuildVerticalMap(col.text, col.layoutText);
                item.baseOrigin = D2D1::Point2F(float(col.rect.left), float(col.rect.top));
                item.origin = D2D1::Point2F(float(col.rect.left), float(col.rect.top) - p.scroll);
                item.baseBounds = D2D1::RectF(float(col.rect.left), float(col.rect.top),
                                              float(col.rect.right), float(col.rect.bottom));
                item.bounds = D2D1::RectF(item.baseBounds.left, item.baseBounds.top - p.scroll,
                                          item.baseBounds.right, item.baseBounds.bottom - p.scroll);
                item.clipRect = clip;
                item.hasClip = true;
                item.obb = p.obb;
                doc.items.push_back(std::move(item));
                firstCol = false;
            }
            continue;
        }
        if (!p.layout || p.text.empty())
            continue;
        DWRITE_TEXT_METRICS m{};
        p.layout->GetMetrics(&m);
        const D2D1_POINT_2F origin = PositionedDrawOrigin(p);
        const D2D1_RECT_F localBox = PositionedLocalBox(p);
        const D2D1_RECT_F clip = PositionedClipRect(p);
        SelectableItem item;
        item.groupId = groupId;
        item.positionedIndex = int(i);
        item.overlayOnImage = false;
        item.text = p.text;
        item.layout = p.layout;
        item.baseOrigin = D2D1::Point2F(origin.x, origin.y + p.scroll);
        item.origin = origin;
        const float left = std::min(localBox.left + p.padding, origin.x + m.left);
        const float right = std::max(localBox.right - p.padding, origin.x + m.left + m.widthIncludingTrailingWhitespace);
        const float top = std::min(localBox.top, origin.y);
        const float bottom = std::max(localBox.bottom, origin.y + m.height);
        item.baseBounds = D2D1::RectF(left, top + p.scroll, right, bottom + p.scroll);
        item.bounds = D2D1::RectF(left, top, right, bottom);
        item.clipRect = clip;
        item.hasClip = true;
        item.obb = p.obb;
        doc.items.push_back(std::move(item));
    }
    SortItemsInReadingOrder(doc.items, doc.verticalPage);
    return doc;
}

SelectableDocument BuildOriginalSelectableItems(const OverlayBlock& block, const Settings& settings, UINT) {
    SelectableDocument doc;
    if (!block.sourceResult)
        return doc;
    const int imgW = block.image ? block.image->width : Width(block.screen);
    const int imgH = block.image ? block.image->height : Height(block.screen);
    if (imgW <= 0 || imgH <= 0)
        return doc;
    const RECT imgBounds{0, 0, imgW, imgH};
    auto factory = WriteFactory();
    std::vector<RECT> coveredRects;
    int nextGroup = 1;

    for (const auto& seg : block.sourceResult->segments) {
        if (seg.positionUnavailable || seg.original.empty())
            continue;
        RECT raw = seg.sourcePixels.value_or(MapModelBox(seg.box, imgW, imgH));
        RECT clipped{};
        if (!IntersectRect(&clipped, &raw, &imgBounds) || !Valid(clipped))
            continue;
        const std::wstring wOrig = Wide(seg.original);
        if (wOrig.empty())
            continue;
        coveredRects.push_back(clipped);
        AppendOriginalSpanItems(factory.Get(), settings.font, wOrig, clipped, seg.sourceLines, seg.obb,
                                nextGroup++, -1, doc.items);
    }

    for (const auto& span : block.sourceResult->ocrSpans) {
        if (span.text.empty() || !Valid(span.rect))
            continue;
        RECT clipped{};
        if (!IntersectRect(&clipped, &span.rect, &imgBounds) || !Valid(clipped))
            continue;
        const bool alreadyCovered = std::any_of(coveredRects.begin(), coveredRects.end(), [&](RECT r) {
            return RectsOverlapMostly(r, clipped);
        });
        if (alreadyCovered)
            continue;
        const std::wstring wText = Wide(span.text);
        if (wText.empty())
            continue;
        coveredRects.push_back(clipped);
        AppendOriginalSpanItems(factory.Get(), settings.font, wText, clipped, span.lines, span.obb,
                                nextGroup++, -1, doc.items);
    }

    SortItemsInReadingOrder(doc.items, doc.verticalPage);
    return doc;
}

SelectableDocument BuildReaderSelectableItems(const OverlayBlock& block) {
    SelectableDocument doc;
    const D2D1_RECT_F clip = D2D1::RectF(float(block.viewport.left), float(block.viewport.top),
                                         float(block.viewport.right), float(block.viewport.bottom));
    if (!block.paragraphs.empty()) {
        int groupId = 1;
        for (size_t i = 0; i < block.paragraphs.size(); ++i) {
            const auto& para = block.paragraphs[i];
            if (!para.layout || para.text.empty())
                continue;
            SelectableItem item;
            item.groupId = groupId++;
            item.readerParagraph = true;
            item.paragraphBreakBefore = (i > 0);
            item.text = para.text;
            item.layout = para.layout;
            item.baseOrigin = D2D1::Point2F(float(para.rect.left), float(para.rect.top));
            item.origin = item.baseOrigin;
            item.baseBounds = D2D1::RectF(float(para.rect.left), float(para.rect.top),
                                          float(para.rect.right), float(para.rect.bottom));
            item.bounds = item.baseBounds;
            item.clipRect = clip;
            item.hasClip = true;
            doc.items.push_back(std::move(item));
        }
        return doc;
    }
    if (block.layout && !block.text.empty()) {
        DWRITE_TEXT_METRICS m{};
        block.layout->GetMetrics(&m);
        SelectableItem item;
        item.groupId = 1;
        item.readerParagraph = true;
        item.text = block.text;
        item.layout = block.layout;
        item.baseOrigin = D2D1::Point2F(float(block.viewport.left), float(block.viewport.top));
        item.origin = item.baseOrigin;
        item.baseBounds = D2D1::RectF(float(block.viewport.left), float(block.viewport.top),
                                      float(block.viewport.right),
                                      float(block.viewport.top) + std::max(float(Height(block.viewport)), m.height));
        item.bounds = item.baseBounds;
        item.clipRect = clip;
        item.hasClip = true;
        doc.items.push_back(std::move(item));
    }
    return doc;
}

RECT PlaceCopyButtonBounds(RECT selectionScreenRect, RECT workArea, std::optional<RECT> toolbarRect,
                           int buttonWidth, int buttonHeight, int gap) {
    const int w = std::min(std::max(1, buttonWidth), std::max(1, int(Width(workArea))));
    const int h = std::min(std::max(1, buttonHeight), std::max(1, int(Height(workArea))));
    auto fitsCleanly = [&](RECT candidate) {
        if (candidate.left < workArea.left || candidate.top < workArea.top ||
            candidate.right > workArea.right || candidate.bottom > workArea.bottom)
            return false;
        if (toolbarRect && RectsIntersectWin(candidate, *toolbarRect))
            return false;
        return true;
    };

    const LONG preferredLeft =
        std::clamp<LONG>(selectionScreenRect.right - w, workArea.left, workArea.right - w);

    // Candidate 1: directly below the selection, right-aligned.
    RECT below{preferredLeft, selectionScreenRect.bottom + gap, preferredLeft + w,
               selectionScreenRect.bottom + gap + h};
    if (fitsCleanly(below))
        return below;

    // Candidate 2: directly above the selection, right-aligned.
    RECT above{preferredLeft, selectionScreenRect.top - gap - h, preferredLeft + w,
               selectionScreenRect.top - gap};
    if (fitsCleanly(above))
        return above;

    // Candidate 3: to the right of the selection, bottom-aligned.
    const LONG sideTop = std::clamp<LONG>(selectionScreenRect.bottom - h, workArea.top, workArea.bottom - h);
    RECT rightOf{selectionScreenRect.right + gap, sideTop, selectionScreenRect.right + gap + w, sideTop + h};
    if (fitsCleanly(rightOf))
        return rightOf;

    // Candidate 4: to the left of the selection, bottom-aligned.
    RECT leftOf{selectionScreenRect.left - gap - w, sideTop, selectionScreenRect.left - gap, sideTop + h};
    if (fitsCleanly(leftOf))
        return leftOf;

    // Fallback: clamp inside workArea near bottom-right of selection, nudged clear of toolbar if possible.
    RECT fallback = ClampRectToWork(
        RECT{preferredLeft, selectionScreenRect.bottom - h - gap, preferredLeft + w, selectionScreenRect.bottom - gap},
        workArea);
    if (toolbarRect && RectsIntersectWin(fallback, *toolbarRect)) {
        RECT aboveBar{fallback.left, toolbarRect->top - gap - h, fallback.right, toolbarRect->top - gap};
        if (aboveBar.top >= workArea.top)
            return ClampRectToWork(aboveBar, workArea);
        RECT belowBar{fallback.left, toolbarRect->bottom + gap, fallback.right, toolbarRect->bottom + gap + h};
        if (belowBar.bottom <= workArea.bottom)
            return ClampRectToWork(belowBar, workArea);
    }
    return fallback;
}

void TextSelection::SetDocument(SelectableDocument doc) {
    items_ = std::move(doc.items);
    verticalPage_ = doc.verticalPage;
    Clear();
}

void TextSelection::SyncScroll(const OverlayBlock& block, int mode, float readerScroll) {
    if (mode == 2) {
        const D2D1_RECT_F clip = D2D1::RectF(float(block.viewport.left), float(block.viewport.top),
                                             float(block.viewport.right), float(block.viewport.bottom));
        for (auto& item : items_) {
            item.origin = D2D1::Point2F(item.baseOrigin.x, item.baseOrigin.y - readerScroll);
            item.bounds = D2D1::RectF(item.baseBounds.left, item.baseBounds.top - readerScroll,
                                      item.baseBounds.right, item.baseBounds.bottom - readerScroll);
            item.clipRect = clip;
            item.hasClip = true;
        }
        return;
    }
    if (mode == 0 || mode == 3) {
        for (auto& item : items_) {
            if (item.positionedIndex < 0 || size_t(item.positionedIndex) >= block.positioned.size())
                continue;
            const auto& p = block.positioned[size_t(item.positionedIndex)];
            if (p.suppressed)
                continue;
            if (item.columnIndex >= 0 && size_t(item.columnIndex) < p.columnTexts.size()) {
                item.origin = D2D1::Point2F(item.baseOrigin.x, item.baseOrigin.y - p.scroll);
                item.bounds = D2D1::RectF(item.baseBounds.left, item.baseBounds.top - p.scroll,
                                          item.baseBounds.right, item.baseBounds.bottom - p.scroll);
            } else {
                const D2D1_POINT_2F origin = PositionedDrawOrigin(p);
                const float dy = origin.y - item.origin.y;
                item.origin = origin;
                item.bounds.top += dy;
                item.bounds.bottom += dy;
            }
        }
    }
}

void TextSelection::Clear() {
    ranges_.clear();
    anchor_.reset();
    active_.reset();
    pointerDown_ = false;
    dragging_ = false;
    downPos_.reset();
    downDirectHit_.reset();
    downUnitRange_.reset();
    preDragRanges_.clear();
    ctrlShiftBase_.clear();
    preDragAnchor_.reset();
    preDragActive_.reset();
    lastCtrlSingleAdded_.reset();
}

bool TextSelection::SelectAll() {
    if (items_.empty())
        return false;
    const int lastIdx = int(items_.size()) - 1;
    const TextPos start{0, 0};
    const TextPos end{lastIdx, UINT32(items_[size_t(lastIdx)].text.size())};
    if (!(start < end))
        return false;
    ranges_ = {{start, end}};
    anchor_ = start;
    active_ = end;
    pointerDown_ = false;
    dragging_ = false;
    lastCtrlSingleAdded_.reset();
    return true;
}

bool TextSelection::IsItemVisible(const SelectableItem& item) const {
    if (item.text.empty() || !item.layout)
        return false;
    if (!item.hasClip)
        return true;
    return RectsIntersect(item.bounds, item.clipRect);
}

D2D1_POINT_2F TextSelection::ToItemLocal(const SelectableItem& item, D2D1_POINT_2F clientPt) const {
    if (!IsRotatedObb(item.obb))
        return clientPt;
    return D2D1::Matrix3x2F::Rotation(-item.obb.angleDeg, D2D1::Point2F(item.obb.centerX, item.obb.centerY))
        .TransformPoint(clientPt);
}

D2D1_POINT_2F TextSelection::FromItemLocal(const SelectableItem& item, D2D1_POINT_2F localPt) const {
    if (!IsRotatedObb(item.obb))
        return localPt;
    return D2D1::Matrix3x2F::Rotation(item.obb.angleDeg, D2D1::Point2F(item.obb.centerX, item.obb.centerY))
        .TransformPoint(localPt);
}

TextSelection::HitDetail TextSelection::HitTestItem(int index, D2D1_POINT_2F clientPt) const {
    const auto& item = items_[size_t(index)];
    const D2D1_POINT_2F local = ToItemLocal(item, clientPt);
    const float relX = local.x - item.origin.x;
    const float relY = local.y - item.origin.y;
    BOOL isTrailing = FALSE, isInside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    item.layout->HitTestPoint(relX, relY, &isTrailing, &isInside, &m);

    if (item.verticalColumn && item.logicalToLayout.size() == item.text.size() + 1) {
        // In vertical columns, trailing is determined along the vertical axis (top half vs bottom half
        // of the glyph row) rather than horizontal left/right.
        const bool verticalTrailing = relY >= (m.top + m.height * .5f);
        UINT32 cStart = 0;
        UINT32 cEnd = NextCluster(item.text, 0);
        for (UINT32 off = 0; off < item.text.size();) {
            const UINT32 next = NextCluster(item.text, off);
            const UINT32 lStart = item.logicalToLayout[off];
            const UINT32 lNext = (next < item.text.size()) ? item.logicalToLayout[next]
                                                           : item.logicalToLayout[item.text.size()];
            cStart = off;
            cEnd = next;
            if (m.textPosition >= lStart && m.textPosition < lNext)
                break;
            if (m.textPosition < lStart)
                break;
            off = next;
        }
        const UINT32 caret = verticalTrailing ? cEnd : cStart;
        return {{index, caret}, {index, cStart}, {index, cEnd}};
    }

    const UINT32 len = UINT32(item.text.size());
    UINT32 charStart = SnapToClusterStart(item.text, std::min(len, m.textPosition));
    if (charStart >= len && len > 0)
        charStart = PrevCluster(item.text, len);
    const UINT32 charEnd = std::min(len, NextCluster(item.text, charStart));
    UINT32 caret = m.textPosition + (isTrailing ? m.length : 0u);
    caret = SnapToClusterStart(item.text, std::min(len, caret));
    if (isTrailing && caret == charStart && charEnd > charStart)
        caret = charEnd;
    return {{index, caret}, {index, charStart}, {index, charEnd}};
}

std::optional<TextSelection::HitDetail> TextSelection::HitTestDirectDetailed(D2D1_POINT_2F clientPt) const {
    int bestIndex = -1;
    float bestArea = std::numeric_limits<float>::max();
    constexpr float kPad = 2.5f;
    for (int i = 0; i < int(items_.size()); ++i) {
        const auto& item = items_[size_t(i)];
        if (!IsItemVisible(item))
            continue;
        const D2D1_POINT_2F local = ToItemLocal(item, clientPt);
        if (item.hasClip) {
            if (local.x < item.clipRect.left - kPad || local.x > item.clipRect.right + kPad ||
                local.y < item.clipRect.top - kPad || local.y > item.clipRect.bottom + kPad)
                continue;
        }
        if (local.x < item.bounds.left - kPad || local.x > item.bounds.right + kPad ||
            local.y < item.bounds.top - kPad || local.y > item.bounds.bottom + kPad)
            continue;
        const float area = (item.bounds.right - item.bounds.left) * (item.bounds.bottom - item.bounds.top);
        if (area < bestArea) {
            bestArea = area;
            bestIndex = i;
        }
    }
    if (bestIndex < 0)
        return std::nullopt;
    return HitTestItem(bestIndex, clientPt);
}

std::optional<TextPos> TextSelection::HitTestDirect(D2D1_POINT_2F clientPt) const {
    if (auto hit = HitTestDirectDetailed(clientPt))
        return hit->caret;
    return std::nullopt;
}

std::optional<TextPos> TextSelection::HitTestNearest(D2D1_POINT_2F clientPt) const {
    if (auto direct = HitTestDirectDetailed(clientPt))
        return direct->caret;
    if (items_.empty())
        return std::nullopt;

    std::vector<int> visible;
    visible.reserve(items_.size());
    for (int i = 0; i < int(items_.size()); ++i)
        if (IsItemVisible(items_[size_t(i)]))
            visible.push_back(i);
    if (visible.empty())
        return std::nullopt;

    if (!verticalPage_) {
        float minTop = std::numeric_limits<float>::max();
        float maxBottom = -std::numeric_limits<float>::max();
        std::vector<int> sameBand;
        for (int idx : visible) {
            const auto wb = ItemWorldBounds(items_[size_t(idx)]);
            minTop = std::min(minTop, wb.top);
            maxBottom = std::max(maxBottom, wb.bottom);
            if (clientPt.y >= wb.top - 2.f && clientPt.y <= wb.bottom + 2.f)
                sameBand.push_back(idx);
        }
        if (clientPt.y < minTop - 2.f)
            return TextPos{visible.front(), 0u};
        if (clientPt.y > maxBottom + 2.f) {
            const int last = visible.back();
            return TextPos{last, UINT32(items_[size_t(last)].text.size())};
        }
        if (!sameBand.empty()) {
            const int first = sameBand.front();
            const int last = sameBand.back();
            const auto firstWb = ItemWorldBounds(items_[size_t(first)]);
            const auto lastWb = ItemWorldBounds(items_[size_t(last)]);
            if (clientPt.x <= firstWb.left)
                return TextPos{first, 0u};
            if (clientPt.x >= lastWb.right)
                return TextPos{last, UINT32(items_[size_t(last)].text.size())};
            for (size_t k = 0; k + 1 < sameBand.size(); ++k) {
                const auto wbA = ItemWorldBounds(items_[size_t(sameBand[k])]);
                const auto wbB = ItemWorldBounds(items_[size_t(sameBand[k + 1])]);
                if (clientPt.x >= wbA.right && clientPt.x <= wbB.left) {
                    if (clientPt.x - wbA.right <= wbB.left - clientPt.x)
                        return TextPos{sameBand[k], UINT32(items_[size_t(sameBand[k])].text.size())};
                    return TextPos{sameBand[k + 1], 0u};
                }
            }
        }
    }

    int bestIdx = visible.front();
    float bestScore = std::numeric_limits<float>::max();
    for (int idx : visible) {
        const auto& item = items_[size_t(idx)];
        const D2D1_POINT_2F local = ToItemLocal(item, clientPt);
        const float dx = local.x < item.bounds.left    ? (item.bounds.left - local.x)
                         : local.x > item.bounds.right ? (local.x - item.bounds.right)
                                                       : 0.f;
        const float dy = local.y < item.bounds.top      ? (item.bounds.top - local.y)
                         : local.y > item.bounds.bottom ? (local.y - item.bounds.bottom)
                                                        : 0.f;
        // Favor vertical row alignment slightly on horizontal pages so inter-row drags feel natural.
        const float score = verticalPage_ ? (dx * dx + dy * dy) : (dx * dx + dy * dy * 4.f);
        if (score < bestScore) {
            bestScore = score;
            bestIdx = idx;
        }
    }
    return HitTestItem(bestIdx, clientPt).caret;
}

TextRange TextSelection::WordRangeAt(TextPos pos) const {
    if (pos.item < 0 || pos.item >= int(items_.size()))
        return {};
    const auto& text = items_[size_t(pos.item)].text;
    const auto [s, e] = WordBoundsAt(text, pos.offset);
    return {{pos.item, s}, {pos.item, e}};
}

TextRange TextSelection::LineRangeAt(TextPos pos) const {
    if (pos.item < 0 || pos.item >= int(items_.size()))
        return {};
    const auto& item = items_[size_t(pos.item)];
    if (item.text.empty())
        return {};
    if (item.verticalColumn || !item.layout) {
        // Vertical column: triple-click selects all columns belonging to the same speech balloon/group.
        int first = pos.item;
        int last = pos.item;
        while (first > 0 && items_[size_t(first - 1)].groupId == item.groupId)
            --first;
        while (last + 1 < int(items_.size()) && items_[size_t(last + 1)].groupId == item.groupId)
            ++last;
        return {{first, 0u}, {last, UINT32(items_[size_t(last)].text.size())}};
    }
    // Horizontal item: select the visual line containing pos.offset (or whole item if single-line).
    UINT32 lineCount = 0;
    item.layout->GetLineMetrics(nullptr, 0, &lineCount);
    if (lineCount <= 1)
        return {{pos.item, 0u}, {pos.item, UINT32(item.text.size())}};
    std::vector<DWRITE_LINE_METRICS> lines(lineCount);
    if (FAILED(item.layout->GetLineMetrics(lines.data(), lineCount, &lineCount)))
        return {{pos.item, 0u}, {pos.item, UINT32(item.text.size())}};
    UINT32 start = 0;
    const UINT32 clamped = std::min<UINT32>(pos.offset, UINT32(item.text.size()));
    for (UINT32 i = 0; i < lineCount; ++i) {
        const UINT32 next = start + lines[i].length;
        const bool isLast = (i + 1 == lineCount);
        if (clamped < next || isLast) {
            UINT32 end = std::min<UINT32>(UINT32(item.text.size()), next);
            // Strip trailing line break from single visual-line triple click.
            while (end > start && (item.text[end - 1] == L'\n' || item.text[end - 1] == L'\r'))
                --end;
            if (end == start)
                end = std::min<UINT32>(UINT32(item.text.size()), next);
            return {{pos.item, start}, {pos.item, end}};
        }
        start = next;
    }
    return {{pos.item, 0u}, {pos.item, UINT32(item.text.size())}};
}

bool TextSelection::DragTouchesAnyItem(D2D1_POINT_2F a, D2D1_POINT_2F b) const {
    const D2D1_RECT_F sweep = D2D1::RectF(std::min(a.x, b.x) - 4.f, std::min(a.y, b.y) - 4.f,
                                          std::max(a.x, b.x) + 4.f, std::max(a.y, b.y) + 4.f);
    for (const auto& item : items_) {
        if (!IsItemVisible(item))
            continue;
        if (RectsIntersect(sweep, ItemWorldBounds(item)))
            return true;
    }
    return false;
}

bool TextSelection::BeginPointer(D2D1_POINT_2F clientPt, bool shift, bool ctrl, int clickCount) {
    const auto oldRanges = ranges_;
    preDragRanges_ = ranges_;
    preDragAnchor_ = anchor_;
    preDragActive_ = active_;

    pointerDown_ = true;
    dragging_ = false;
    dragShift_ = shift;
    dragCtrl_ = ctrl;
    dragClickCount_ = std::clamp(clickCount, 1, 3);
    downPt_ = clientPt;
    downDirectHit_ = HitTestDirectDetailed(clientPt);
    startedOnText_ = downDirectHit_.has_value();
    downPos_ = downDirectHit_ ? std::optional<TextPos>(downDirectHit_->caret) : HitTestNearest(clientPt);
    downUnitRange_.reset();
    ctrlShiftBase_.clear();

    if (dragClickCount_ == 1)
        lastCtrlSingleAdded_.reset();

    if (items_.empty() || !downPos_) {
        if (!ctrl && !shift) {
            ranges_.clear();
            anchor_.reset();
            active_.reset();
        }
        return ranges_ != oldRanges;
    }

    const TextPos unitPivot = downDirectHit_ ? downDirectHit_->charStart : *downPos_;
    TextRange unitRange{};
    if (dragClickCount_ == 2)
        unitRange = WordRangeAt(unitPivot);
    else if (dragClickCount_ == 3)
        unitRange = LineRangeAt(unitPivot);
    if (!unitRange.empty())
        downUnitRange_ = unitRange;

    if (shift && !ctrl) {
        if (!anchor_) {
            if (!ranges_.empty())
                anchor_ = ranges_.front().start;
            else
                anchor_ = (dragClickCount_ >= 2 && !unitRange.empty()) ? unitRange.start : *downPos_;
        }
        TextRange nextRange{};
        if (dragClickCount_ >= 2 && !unitRange.empty()) {
            const TextPos s = std::min(*anchor_, unitRange.start);
            const TextPos e = std::max(*anchor_, unitRange.end);
            nextRange = {s, e};
            active_ = (*anchor_ <= unitRange.start) ? unitRange.end : unitRange.start;
        } else {
            nextRange = OrderedRange(*anchor_, *downPos_);
            active_ = *downPos_;
        }
        ranges_.clear();
        if (!nextRange.empty())
            ranges_.push_back(nextRange);
        return ranges_ != oldRanges;
    }

    if (shift && ctrl) {
        if (!anchor_)
            anchor_ = *downPos_;
        if (preDragAnchor_ && preDragActive_)
            ctrlShiftBase_ = SubtractRange(preDragRanges_, OrderedRange(*preDragAnchor_, *preDragActive_));
        else
            ctrlShiftBase_ = preDragRanges_;
        TextRange nextRange{};
        if (dragClickCount_ >= 2 && !unitRange.empty()) {
            nextRange = {std::min(*anchor_, unitRange.start), std::max(*anchor_, unitRange.end)};
            active_ = (*anchor_ <= unitRange.start) ? unitRange.end : unitRange.start;
        } else {
            nextRange = OrderedRange(*anchor_, *downPos_);
            active_ = *downPos_;
        }
        ranges_ = UnionRange(ctrlShiftBase_, nextRange);
        return ranges_ != oldRanges;
    }

    if (ctrl && !shift) {
        if (dragClickCount_ == 1) {
            // Defer toggle/add until EndPointer so Ctrl+Drag adds a brand-new range cleanly.
            return false;
        }
        if (downDirectHit_ && !unitRange.empty()) {
            ranges_ = UnionRange(preDragRanges_, unitRange);
            anchor_ = unitRange.start;
            active_ = unitRange.end;
        }
        return ranges_ != oldRanges;
    }

    // Normal (no Shift, no Ctrl).
    ranges_.clear();
    if (dragClickCount_ == 1) {
        if (downDirectHit_) {
            anchor_ = downDirectHit_->caret;
            active_ = downDirectHit_->caret;
        } else {
            anchor_.reset();
            active_.reset();
        }
    } else if (downDirectHit_ && !unitRange.empty()) {
        ranges_.push_back(unitRange);
        anchor_ = unitRange.start;
        active_ = unitRange.end;
    } else {
        anchor_.reset();
        active_.reset();
    }
    return ranges_ != oldRanges;
}

bool TextSelection::MovePointer(D2D1_POINT_2F clientPt, float dragThreshold) {
    if (!pointerDown_ || items_.empty())
        return false;

    const float dx = clientPt.x - downPt_.x;
    const float dy = clientPt.y - downPt_.y;
    const float dist = std::hypot(dx, dy);

    if (!dragging_) {
        if (dragClickCount_ == 1 && !startedOnText_ && !dragShift_) {
            if (dist < dragThreshold || !DragTouchesAnyItem(downPt_, clientPt))
                return false;
            downPos_ = HitTestNearest(downPt_);
            if (!downPos_)
                return false;
            if (!dragCtrl_)
                anchor_ = downPos_;
            dragging_ = true;
        } else {
            const auto cur = HitTestNearest(clientPt);
            if (dist < dragThreshold && (!cur || !downPos_ || *cur == *downPos_))
                return false;
            dragging_ = true;
        }
    }

    const auto curPos = HitTestNearest(clientPt);
    if (!curPos || !downPos_)
        return false;

    TextRange dragged{};
    if (dragClickCount_ == 2 && downUnitRange_) {
        const auto curDirect = HitTestDirectDetailed(clientPt);
        const TextRange curWord = WordRangeAt(curDirect ? curDirect->charStart : *curPos);
        if (!curWord.empty())
            dragged = {std::min(downUnitRange_->start, curWord.start), std::max(downUnitRange_->end, curWord.end)};
        else
            dragged = {std::min(downUnitRange_->start, *curPos), std::max(downUnitRange_->end, *curPos)};
        active_ = (*curPos >= downUnitRange_->start) ? dragged.end : dragged.start;
    } else if (dragClickCount_ == 3 && downUnitRange_) {
        const TextRange curLine = LineRangeAt(*curPos);
        if (!curLine.empty())
            dragged = {std::min(downUnitRange_->start, curLine.start), std::max(downUnitRange_->end, curLine.end)};
        else
            dragged = {std::min(downUnitRange_->start, *curPos), std::max(downUnitRange_->end, *curPos)};
        active_ = (*curPos >= downUnitRange_->start) ? dragged.end : dragged.start;
    } else {
        const TextPos baseAnchor = (dragShift_ && anchor_) ? *anchor_ : *downPos_;
        dragged = OrderedRange(baseAnchor, *curPos);
        if (!dragShift_)
            anchor_ = *downPos_;
        active_ = *curPos;
    }

    const auto oldRanges = ranges_;
    if (dragCtrl_) {
        const auto& base = dragShift_ ? ctrlShiftBase_ : preDragRanges_;
        ranges_ = UnionRange(base, dragged);
    } else {
        ranges_.clear();
        if (!dragged.empty())
            ranges_.push_back(dragged);
    }
    return ranges_ != oldRanges;
}

bool TextSelection::EndPointer(D2D1_POINT_2F clientPt) {
    if (!pointerDown_)
        return false;
    const auto oldRanges = ranges_;
    if (dragging_) {
        MovePointer(clientPt, 0.f);
    } else if (dragCtrl_ && !dragShift_ && dragClickCount_ == 1 && downDirectHit_) {
        // Ctrl+Click without drag: toggle off if clicking an existing selected range; otherwise add word.
        const auto hit = *downDirectHit_;
        int hitRangeIdx = -1;
        for (int i = 0; i < int(preDragRanges_.size()); ++i) {
            const auto& r = preDragRanges_[size_t(i)];
            if (hit.charStart < r.end && r.start < hit.charEnd) {
                hitRangeIdx = i;
                break;
            }
        }
        if (hitRangeIdx >= 0) {
            ranges_ = preDragRanges_;
            ranges_.erase(ranges_.begin() + hitRangeIdx);
            lastCtrlSingleAdded_.reset();
        } else {
            TextRange word = WordRangeAt(hit.charStart);
            if (word.empty())
                word = {hit.charStart, hit.charEnd};
            if (!word.empty()) {
                ranges_ = UnionRange(preDragRanges_, word);
                anchor_ = word.start;
                active_ = word.end;
                lastCtrlSingleAdded_ = word;
            }
        }
    }
    pointerDown_ = false;
    dragging_ = false;
    return ranges_ != oldRanges;
}

bool TextSelection::CancelDrag() {
    if (!pointerDown_ && !dragging_)
        return false;
    const auto oldRanges = ranges_;
    ranges_ = preDragRanges_;
    anchor_ = preDragAnchor_;
    active_ = preDragActive_;
    pointerDown_ = false;
    dragging_ = false;
    return ranges_ != oldRanges;
}

bool TextSelection::ExtendByKey(WPARAM vk, bool shift) {
    if (items_.empty() || !shift)
        return false;
    if (!anchor_ && !ranges_.empty()) {
        anchor_ = ranges_.front().start;
        active_ = ranges_.back().end;
    }
    if (!anchor_)
        return false;
    TextPos cur = active_.value_or(*anchor_);
    if (cur.item < 0 || cur.item >= int(items_.size()))
        return false;

    auto stepRight = [&](TextPos p) -> TextPos {
        const auto& txt = items_[size_t(p.item)].text;
        if (p.offset < txt.size())
            return {p.item, NextCluster(txt, p.offset)};
        if (p.item + 1 < int(items_.size()))
            return {p.item + 1, 0u};
        return p;
    };
    auto stepLeft = [&](TextPos p) -> TextPos {
        const auto& txt = items_[size_t(p.item)].text;
        if (p.offset > 0)
            return {p.item, PrevCluster(txt, p.offset)};
        if (p.item > 0)
            return {p.item - 1, UINT32(items_[size_t(p.item - 1)].text.size())};
        return p;
    };

    TextPos next = cur;
    switch (vk) {
    case VK_RIGHT:
        next = stepRight(cur);
        break;
    case VK_LEFT:
        next = stepLeft(cur);
        break;
    case VK_HOME:
        next = {cur.item, 0u};
        break;
    case VK_END:
        next = {cur.item, UINT32(items_[size_t(cur.item)].text.size())};
        break;
    default:
        return false;
    }
    if (next == cur)
        return false;
    active_ = next;
    const TextRange r = OrderedRange(*anchor_, next);
    ranges_.clear();
    if (!r.empty())
        ranges_.push_back(r);
    return true;
}

std::wstring TextSelection::SelectedText() const {
    if (ranges_.empty() || items_.empty())
        return {};
    std::wstring out;
    for (size_t rIdx = 0; rIdx < ranges_.size(); ++rIdx) {
        const auto& r = ranges_[rIdx];
        if (r.empty())
            continue;
        std::wstring piece;
        for (int i = r.start.item; i <= r.end.item && i < int(items_.size()); ++i) {
            const auto& item = items_[size_t(i)];
            const UINT32 from = (i == r.start.item) ? std::min<UINT32>(r.start.offset, UINT32(item.text.size())) : 0u;
            const UINT32 to = (i == r.end.item) ? std::min<UINT32>(r.end.offset, UINT32(item.text.size())) : UINT32(item.text.size());
            if (to <= from)
                continue;
            const std::wstring seg = item.text.substr(from, to - from);
            if (!piece.empty()) {
                if (item.joinNoSeparatorWithPrev && i > r.start.item &&
                    items_[size_t(i - 1)].groupId == item.groupId) {
                    if (IsAsciiAlnum(piece.back()) && IsAsciiAlnum(seg.front()))
                        piece += L' ';
                } else if (item.readerParagraph && item.paragraphBreakBefore) {
                    piece += L"\n\n";
                } else {
                    piece += L'\n';
                }
            }
            piece += seg;
        }
        if (piece.empty())
            continue;
        if (!out.empty())
            out += L'\n';
        out += piece;
    }
    return out;
}

size_t TextSelection::SelectedCharCount() const {
    size_t count = 0;
    const std::wstring text = SelectedText();
    for (UINT32 off = 0; off < text.size(); off = NextCluster(text, off)) {
        if (text[off] != L'\r' && text[off] != L'\n')
            ++count;
    }
    return count;
}

std::vector<HighlightRun> TextSelection::ComputeHighlights(bool overlayOnImageLayer) const {
    std::vector<HighlightRun> runs;
    if (ranges_.empty() || items_.empty())
        return runs;

    for (const auto& r : ranges_) {
        if (r.empty())
            continue;
        for (int i = r.start.item; i <= r.end.item && i < int(items_.size()); ++i) {
            const auto& item = items_[size_t(i)];
            if (item.overlayOnImage != overlayOnImageLayer || !item.layout || item.text.empty())
                continue;
            const UINT32 from = (i == r.start.item) ? std::min<UINT32>(r.start.offset, UINT32(item.text.size())) : 0u;
            const UINT32 to = (i == r.end.item) ? std::min<UINT32>(r.end.offset, UINT32(item.text.size())) : UINT32(item.text.size());
            if (to <= from)
                continue;

            HighlightRun run;
            run.clipRect = item.clipRect;
            run.hasClip = item.hasClip;
            run.obb = item.obb;
            run.overlayOnImage = item.overlayOnImage;

            if (item.verticalColumn && item.logicalToLayout.size() == item.text.size() + 1) {
                // Merge contiguous glyph boxes in the column into a clean vertical selection bar.
                bool hasBar = false;
                D2D1_RECT_F bar{};
                for (UINT32 off = from; off < to;) {
                    const UINT32 next = std::min(to, NextCluster(item.text, off));
                    const UINT32 lStart = item.logicalToLayout[off];
                    const UINT32 lLen = std::max(1u, next - off);
                    UINT32 actual = 0;
                    item.layout->HitTestTextRange(lStart, lLen, item.origin.x, item.origin.y, nullptr, 0, &actual);
                    if (actual > 0) {
                        std::vector<DWRITE_HIT_TEST_METRICS> metrics(actual);
                        if (SUCCEEDED(item.layout->HitTestTextRange(lStart, lLen, item.origin.x, item.origin.y,
                                                                    metrics.data(), actual, &actual))) {
                            for (UINT32 k = 0; k < actual; ++k) {
                                const auto& m = metrics[k];
                                if (m.height <= 0.f)
                                    continue;
                                const float w = std::max(4.f, m.width);
                                const D2D1_RECT_F rc = D2D1::RectF(m.left, m.top, m.left + w, m.top + m.height);
                                if (!hasBar) {
                                    bar = rc;
                                    hasBar = true;
                                } else {
                                    bar.left = std::min(bar.left, rc.left);
                                    bar.top = std::min(bar.top, rc.top);
                                    bar.right = std::max(bar.right, rc.right);
                                    bar.bottom = std::max(bar.bottom, rc.bottom);
                                }
                            }
                        }
                    }
                    off = next;
                }
                if (hasBar)
                    run.rects.push_back(bar);
            } else {
                UINT32 actual = 0;
                item.layout->HitTestTextRange(from, to - from, item.origin.x, item.origin.y, nullptr, 0, &actual);
                if (actual > 0) {
                    std::vector<DWRITE_HIT_TEST_METRICS> metrics(actual);
                    if (SUCCEEDED(item.layout->HitTestTextRange(from, to - from, item.origin.x, item.origin.y,
                                                                metrics.data(), actual, &actual))) {
                        for (UINT32 k = 0; k < actual; ++k) {
                            const auto& m = metrics[k];
                            if (m.height <= 0.f)
                                continue;
                            const float w = std::max(m.width, 3.f);
                            run.rects.push_back(D2D1::RectF(m.left, m.top, m.left + w, m.top + m.height));
                        }
                    }
                }
            }
            if (!run.rects.empty())
                runs.push_back(std::move(run));
        }
    }
    return runs;
}

std::optional<D2D1_RECT_F> TextSelection::SelectionClientBounds() const {
    if (ranges_.empty())
        return std::nullopt;
    // Prefer anchoring the Copy button to the range containing the latest active cursor position so
    // multi-range Ctrl selection places the button right beside the user's pointer.
    int preferredRangeIdx = -1;
    if (active_) {
        for (int idx = 0; idx < int(ranges_.size()); ++idx) {
            const auto& r = ranges_[size_t(idx)];
            if (!(active_.value() < r.start) && !(r.end < active_.value())) {
                preferredRangeIdx = idx;
                break;
            }
        }
    }

    auto boundsForRange = [&](const TextRange& r) -> std::optional<D2D1_RECT_F> {
        bool found = false;
        D2D1_RECT_F total{};
        for (int i = r.start.item; i <= r.end.item && i < int(items_.size()); ++i) {
            const auto& item = items_[size_t(i)];
            if (!item.layout || item.text.empty())
                continue;
            const UINT32 from = (i == r.start.item) ? std::min<UINT32>(r.start.offset, UINT32(item.text.size())) : 0u;
            const UINT32 to = (i == r.end.item) ? std::min<UINT32>(r.end.offset, UINT32(item.text.size())) : UINT32(item.text.size());
            if (to <= from)
                continue;

            const bool rotated = IsRotatedObb(item.obb);
            const auto mat = rotated
                                 ? D2D1::Matrix3x2F::Rotation(item.obb.angleDeg,
                                                              D2D1::Point2F(item.obb.centerX, item.obb.centerY))
                                 : D2D1::Matrix3x2F::Identity();
            auto accumulate = [&](D2D1_RECT_F rc) {
                if (item.hasClip) {
                    rc.left = std::max(rc.left, item.clipRect.left);
                    rc.top = std::max(rc.top, item.clipRect.top);
                    rc.right = std::min(rc.right, item.clipRect.right);
                    rc.bottom = std::min(rc.bottom, item.clipRect.bottom);
                    if (rc.right <= rc.left || rc.bottom <= rc.top)
                        return;
                }
                D2D1_RECT_F world = rc;
                if (rotated) {
                    const D2D1_POINT_2F corners[4] = {
                        mat.TransformPoint(D2D1::Point2F(rc.left, rc.top)),
                        mat.TransformPoint(D2D1::Point2F(rc.right, rc.top)),
                        mat.TransformPoint(D2D1::Point2F(rc.right, rc.bottom)),
                        mat.TransformPoint(D2D1::Point2F(rc.left, rc.bottom)),
                    };
                    world = {corners[0].x, corners[0].y, corners[0].x, corners[0].y};
                    for (int k = 1; k < 4; ++k) {
                        world.left = std::min(world.left, corners[k].x);
                        world.top = std::min(world.top, corners[k].y);
                        world.right = std::max(world.right, corners[k].x);
                        world.bottom = std::max(world.bottom, corners[k].y);
                    }
                }
                if (!found) {
                    total = world;
                    found = true;
                } else {
                    total.left = std::min(total.left, world.left);
                    total.top = std::min(total.top, world.top);
                    total.right = std::max(total.right, world.right);
                    total.bottom = std::max(total.bottom, world.bottom);
                }
            };

            if (item.verticalColumn && item.logicalToLayout.size() == item.text.size() + 1) {
                for (UINT32 off = from; off < to;) {
                    const UINT32 next = std::min(to, NextCluster(item.text, off));
                    const UINT32 lStart = item.logicalToLayout[off];
                    const UINT32 lLen = std::max(1u, next - off);
                    UINT32 actual = 0;
                    item.layout->HitTestTextRange(lStart, lLen, item.origin.x, item.origin.y, nullptr, 0, &actual);
                    if (actual > 0) {
                        std::vector<DWRITE_HIT_TEST_METRICS> metrics(actual);
                        if (SUCCEEDED(item.layout->HitTestTextRange(lStart, lLen, item.origin.x, item.origin.y,
                                                                    metrics.data(), actual, &actual))) {
                            for (UINT32 k = 0; k < actual; ++k) {
                                if (metrics[k].height > 0.f)
                                    accumulate(D2D1::RectF(metrics[k].left, metrics[k].top,
                                                           metrics[k].left + std::max(4.f, metrics[k].width),
                                                           metrics[k].top + metrics[k].height));
                            }
                        }
                    }
                    off = next;
                }
            } else {
                UINT32 actual = 0;
                item.layout->HitTestTextRange(from, to - from, item.origin.x, item.origin.y, nullptr, 0, &actual);
                if (actual > 0) {
                    std::vector<DWRITE_HIT_TEST_METRICS> metrics(actual);
                    if (SUCCEEDED(item.layout->HitTestTextRange(from, to - from, item.origin.x, item.origin.y,
                                                                metrics.data(), actual, &actual))) {
                        for (UINT32 k = 0; k < actual; ++k) {
                            if (metrics[k].height > 0.f)
                                accumulate(D2D1::RectF(metrics[k].left, metrics[k].top,
                                                       metrics[k].left + std::max(3.f, metrics[k].width),
                                                       metrics[k].top + metrics[k].height));
                        }
                    }
                }
            }
        }
        return found ? std::optional<D2D1_RECT_F>(total) : std::nullopt;
    };

    if (preferredRangeIdx >= 0) {
        if (auto preferred = boundsForRange(ranges_[size_t(preferredRangeIdx)]))
            return preferred;
    }
    bool found = false;
    D2D1_RECT_F total{};
    for (const auto& r : ranges_) {
        if (auto b = boundsForRange(r)) {
            if (!found) {
                total = *b;
                found = true;
            } else {
                total.left = std::min(total.left, b->left);
                total.top = std::min(total.top, b->top);
                total.right = std::max(total.right, b->right);
                total.bottom = std::max(total.bottom, b->bottom);
            }
        }
    }
    return found ? std::optional<D2D1_RECT_F>(total) : std::nullopt;
}

} // namespace sat
