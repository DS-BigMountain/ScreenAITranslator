#include "Overlay.h"
#include "SpatialLayout.h"
#include "TextSelection.h"
#include "common/I18n.h"
#include "common/OcrLanguage.h"
#include "providers/ContentTranslation.h"
#include <commctrl.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <d2d1.h>
#include <windowsx.h>
namespace sat {
namespace {
constexpr int ActionCount = 6;
constexpr int ReselectAction = 4;
constexpr int CloseAction = 5;
constexpr int SourceLangAction = 6;
constexpr int TargetLangAction = 7;
constexpr int TotalItemCount = 8;

constexpr int CardActionRow = 44;
constexpr int CardStatusRow = 26;
constexpr int ShadowPadX = 12;
constexpr int ShadowPadTop = 8;
constexpr int ShadowPadBottom = 14;
constexpr int CopyButtonCardWidth = 76;
constexpr int CopyButtonCardHeight = 32;
constexpr int CopyShadowPad = 8;
constexpr UINT_PTR CopyFeedbackTimerId = 1;
constexpr UINT_PTR GlowAnimTimerId = 2;
constexpr UINT GlowTimerIntervalMs = 20;
constexpr double GlowCycleMs = 2200.0;
constexpr DWORD ExcludeFromCapture = 0x00000011;

const wchar_t* ToolbarShortLabel(int index) {
    switch (index) {
    case 0: return Tr(L"译文", L"Overlay");
    case 1: return Tr(L"原图", L"Original");
    case 2: return Tr(L"阅读", L"Reader");
    case 3: return Tr(L"AI识图", L"AI Vision");
    default: return L"";
    }
}
std::wstring ToolbarTooltipLabel(int index, const std::vector<std::string>* detectedLangs) {
    switch (index) {
    case 0: return Tr(L"原位译文", L"In-place translation overlay");
    case 1: return Tr(L"查看原图", L"View original screenshot");
    case 2: return Tr(L"全文阅读", L"Reading view");
    case 3: return Tr(L"AI 识图翻译（直接视觉识别）", L"AI Vision translate");
    case 4: return Tr(L"重新框选区域", L"Select region again");
    case 5: return Tr(L"关闭 (Esc)", L"Close (Esc)");
    case SourceLangAction: {
        std::wstring tip = Tr(L"切换截图识别语种", L"Switch OCR source language");
        if (detectedLangs && !detectedLangs->empty()) {
            tip += Tr(L" · 已识别：", L" · Detected: ");
            for (size_t i = 0; i < detectedLangs->size(); ++i) {
                if (i)
                    tip += L", ";
                tip += Wide((*detectedLangs)[i]);
            }
        }
        return tip;
    }
    case TargetLangAction:
        return Tr(L"切换翻译目标语言", L"Switch target language");
    default:
        return {};
    }
}
std::wstring CompactSourceLabel(const Settings& s, const std::vector<std::string>* detected) {
    if (s.ocrMode == OcrLocalAuto && detected && !detected->empty()) {
        std::wstring first = Wide(detected->front());
        return std::wstring(Tr(L"自动·", L"Auto·")) + first;
    }
    return OcrLanguageShortLabel(s.ocrMode);
}
D2D1_COLOR_F ToolbarColor(COLORREF c, float a = 1.f) {
    return D2D1::ColorF(GetRValue(c) / 255.f, GetGValue(c) / 255.f, GetBValue(c) / 255.f, a);
}
RECT Fit(RECT r, RECT work) {
    int w = std::min(Width(r), Width(work)), h = std::min(Height(r), Height(work));
    r.left = std::clamp(r.left, work.left, work.right - w);
    r.top = std::clamp(r.top, work.top, work.bottom - h);
    r.right = r.left + w;
    r.bottom = r.top + h;
    return r;
}
RECT WorkAreaForAnchor(RECT anchor, const Monitor& monitor) {
    RECT workArea = monitor.rect;
    MONITORINFO info{sizeof(info)};
    if (auto handle = MonitorFromRect(&anchor, MONITOR_DEFAULTTONULL);
        handle && GetMonitorInfoW(handle, &info))
        workArea = info.rcWork;
    return workArea;
}
// Centers the visible floating card horizontally beneath the selection (Windows 11 Snipping Tool style),
// then expands by the drop-shadow margin so the card edge aligns cleanly at `gap` px from the selection.
RECT PlaceCenteredCardWindow(RECT anchor, RECT workArea, int cardW, int cardH, int gap, int dpi) {
    const int sx = MulDiv(ShadowPadX, dpi, 96);
    const int st = MulDiv(ShadowPadTop, dpi, 96);
    const int sb = MulDiv(ShadowPadBottom, dpi, 96);
    const int w = std::min(cardW, std::max(120, Width(workArea) - MulDiv(16, dpi, 96)));
    const int h = std::min(cardH, std::max(40, Height(workArea) - MulDiv(16, dpi, 96)));
    const int centerX = (anchor.left + anchor.right) / 2;
    const int desiredLeft = centerX - w / 2;

    RECT card{};
    RECT below{desiredLeft, anchor.bottom + gap, desiredLeft + w, anchor.bottom + gap + h};
    if (below.top >= workArea.top && below.bottom <= workArea.bottom) {
        card = Fit(below, workArea);
    } else {
        RECT above{desiredLeft, anchor.top - gap - h, desiredLeft + w, anchor.top - gap};
        if (above.top >= workArea.top && above.bottom <= workArea.bottom) {
            card = Fit(above, workArea);
        } else {
            const LONG bottom = std::min<LONG>(anchor.bottom - gap, workArea.bottom - gap);
            const LONG top = std::max<LONG>(workArea.top, bottom - h);
            card = Fit(RECT{desiredLeft, top, desiredLeft + w, top + h}, workArea);
        }
    }
    return {card.left - sx, card.top - st, card.right + sx, card.bottom + sb};
}
struct ToolbarGeometry {
    D2D1_RECT_F card{};
    std::array<D2D1_RECT_F, TotalItemCount> items{};
    float divider1X{};
    float divider2X{};
    float langArrowCenterX{};
    float actionRowBottom{};
    int totalCardW{};
    int totalCardH{};
};
float MeasureTextWidth(IDWriteFactory* wf, IDWriteTextFormat* fmt, const std::wstring& text) {
    if (!wf || !fmt || text.empty())
        return 0.f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(wf->CreateTextLayout(text.c_str(), UINT32(text.size()), fmt, 400.f, 40.f, &layout)))
        return float(text.size()) * 11.f;
    DWRITE_TEXT_METRICS m{};
    if (FAILED(layout->GetMetrics(&m)))
        return float(text.size()) * 11.f;
    return m.widthIncludingTrailingWhitespace;
}
ToolbarGeometry ComputeToolbarLayout(const Settings& settings, const std::vector<std::string>* detected,
                                     int dpi, bool hasStatus, int maxCardW) {
    ToolbarGeometry g;
    const float scale = dpi / 96.f;
    const float sx = float(MulDiv(ShadowPadX, dpi, 96));
    const float st = float(MulDiv(ShadowPadTop, dpi, 96));
    const float padX = 6.f * scale;
    const float padY = 6.f * scale;
    const float btnH = 32.f * scale;
    const float gap = 4.f * scale;
    const float langArrowGap = 18.f * scale;
    const float divGap = 11.f * scale;
    const float iconBtnW = 32.f * scale;

    ComPtr<IDWriteFactory> wf;
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(wf.GetAddressOf()));
    ComPtr<IDWriteTextFormat> fmt;
    if (wf) {
        wf->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.5f * scale, L"zh-CN",
                             &fmt);
    }

    const std::wstring srcTxt = CompactSourceLabel(settings, detected);
    const std::wstring dstTxt = TargetLanguageLabel(FindTextTarget(settings.screenTargetLanguage));

    std::array<float, TotalItemCount> widths{};
    for (int i = 0; i < 4; ++i) {
        const float tw = MeasureTextWidth(wf.Get(), fmt.Get(), ToolbarShortLabel(i));
        widths[size_t(i)] = std::clamp(tw + 34.f * scale, 56.f * scale, 108.f * scale);
    }
    widths[SourceLangAction] = std::clamp(MeasureTextWidth(wf.Get(), fmt.Get(), srcTxt) + 30.f * scale,
                                          64.f * scale, 148.f * scale);
    widths[TargetLangAction] = std::clamp(MeasureTextWidth(wf.Get(), fmt.Get(), dstTxt) + 30.f * scale,
                                          68.f * scale, 148.f * scale);
    widths[ReselectAction] = iconBtnW;
    widths[CloseAction] = iconBtnW;

    const float fixedOverhead = padX * 2.f + divGap * 2.f + gap * 4.f + langArrowGap + iconBtnW * 2.f;
    float flexSum = widths[0] + widths[1] + widths[2] + widths[3] + widths[SourceLangAction] +
                    widths[TargetLangAction];
    float cardW = std::ceil(fixedOverhead + flexSum);
    const float minW = hasStatus ? 400.f * scale : 320.f * scale;
    if (cardW < minW) {
        const float extra = (minW - cardW) / 6.f;
        for (int id : {0, 1, 2, 3, SourceLangAction, TargetLangAction})
            widths[size_t(id)] += extra;
        cardW = std::ceil(minW);
    }
    if (maxCardW > 0 && cardW > float(maxCardW)) {
        const float availFlex = std::max(140.f * scale, float(maxCardW) - fixedOverhead);
        const float ratio = availFlex / std::max(1.f, flexSum);
        for (int id : {0, 1, 2, 3, SourceLangAction, TargetLangAction})
            widths[size_t(id)] *= ratio;
        cardW = float(maxCardW);
    }

    const float actionH = float(MulDiv(CardActionRow, dpi, 96));
    const float statusH = hasStatus ? float(MulDiv(CardStatusRow, dpi, 96)) : 0.f;
    const float cardH = actionH + statusH;

    g.card = D2D1::RectF(sx, st, sx + cardW, st + cardH);
    g.actionRowBottom = st + actionH;
    g.totalCardW = int(std::ceil(cardW));
    g.totalCardH = int(std::ceil(cardH));

    float x = g.card.left + padX;
    const float top = g.card.top + padY;
    const float bottom = top + btnH;

    // Group 1: View modes (0..3)
    for (int i = 0; i < 4; ++i) {
        g.items[size_t(i)] = D2D1::RectF(x, top, x + widths[size_t(i)], bottom);
        x += widths[size_t(i)];
        if (i < 3)
            x += gap;
    }
    g.divider1X = x + divGap * 0.5f;
    x += divGap;

    // Group 2: Source & Target language pickers with Fluent right arrow between them
    g.items[SourceLangAction] = D2D1::RectF(x, top, x + widths[SourceLangAction], bottom);
    x += widths[SourceLangAction];
    g.langArrowCenterX = x + langArrowGap * 0.5f;
    x += langArrowGap;
    g.items[TargetLangAction] = D2D1::RectF(x, top, x + widths[TargetLangAction], bottom);
    x += widths[TargetLangAction];

    g.divider2X = x + divGap * 0.5f;
    x += divGap;

    // Group 3: Reselect & Close icon buttons
    g.items[ReselectAction] = D2D1::RectF(x, top, x + widths[ReselectAction], bottom);
    x += widths[ReselectAction] + gap;
    g.items[CloseAction] = D2D1::RectF(x, top, x + widths[CloseAction], bottom);
    return g;
}
void DrawElevationShadow(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, D2D1_RECT_F card,
                         float radius, float scale, float peakAlpha) {
    struct Layer {
        float spread;
        float offsetY;
        float weight;
    };
    constexpr Layer layers[]{
        {8.0f, 4.0f, 0.16f},
        {5.5f, 3.0f, 0.24f},
        {3.5f, 2.0f, 0.34f},
        {1.8f, 1.2f, 0.42f},
        {0.6f, 0.5f, 0.52f},
    };
    for (const auto& l : layers) {
        const float sp = l.spread * scale;
        const float oy = l.offsetY * scale;
        brush->SetColor(D2D1::ColorF(0.f, 0.f, 0.f, peakAlpha * l.weight));
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(card.left - sp, card.top - sp * 0.4f + oy, card.right + sp, card.bottom + sp + oy),
                radius + sp * 0.5f, radius + sp * 0.5f),
            brush);
    }
}
COLORREF BlendRgb(COLORREF a, COLORREF b, float t) {
    auto lerp = [t](int x, int y) -> BYTE {
        return static_cast<BYTE>(std::clamp(int(std::lround(x + (y - x) * t)), 0, 255));
    };
    return RGB(lerp(GetRValue(a), GetRValue(b)), lerp(GetGValue(a), GetGValue(b)),
               lerp(GetBValue(a), GetBValue(b)));
}
D2D1_POINT_2F SampleRoundedRectClockwise(const D2D1_RECT_F& rect, float radius, float dist) {
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kHalfPi = kPi * 0.5f;
    const float w = std::max(0.f, rect.right - rect.left);
    const float h = std::max(0.f, rect.bottom - rect.top);
    const float r = std::clamp(radius, 0.f, std::min(w, h) * 0.5f);
    const float topLen = std::max(0.f, w - 2.f * r);
    const float sideLen = std::max(0.f, h - 2.f * r);
    const float arcLen = kHalfPi * r;
    const float perimeter = 2.f * (topLen + sideLen) + 4.f * arcLen;
    if (perimeter <= 0.001f)
        return D2D1::Point2F(rect.left, rect.top);

    float d = std::fmod(dist, perimeter);
    if (d < 0.f)
        d += perimeter;

    // 1. Top edge (left -> right)
    if (d <= topLen)
        return D2D1::Point2F(rect.left + r + d, rect.top);
    d -= topLen;
    // 2. Top-right arc (-pi/2 -> 0)
    if (d <= arcLen && r > 0.f) {
        const float a = -kHalfPi + d / r;
        return D2D1::Point2F(rect.right - r + r * std::cos(a), rect.top + r + r * std::sin(a));
    }
    d -= arcLen;
    // 3. Right edge (top -> bottom)
    if (d <= sideLen)
        return D2D1::Point2F(rect.right, rect.top + r + d);
    d -= sideLen;
    // 4. Bottom-right arc (0 -> pi/2)
    if (d <= arcLen && r > 0.f) {
        const float a = d / r;
        return D2D1::Point2F(rect.right - r + r * std::cos(a), rect.bottom - r + r * std::sin(a));
    }
    d -= arcLen;
    // 5. Bottom edge (right -> left)
    if (d <= topLen)
        return D2D1::Point2F(rect.right - r - d, rect.bottom);
    d -= topLen;
    // 6. Bottom-left arc (pi/2 -> pi)
    if (d <= arcLen && r > 0.f) {
        const float a = kHalfPi + d / r;
        return D2D1::Point2F(rect.left + r + r * std::cos(a), rect.bottom - r + r * std::sin(a));
    }
    d -= arcLen;
    // 7. Left edge (bottom -> top)
    if (d <= sideLen)
        return D2D1::Point2F(rect.left, rect.bottom - r - d);
    d -= sideLen;
    // 8. Top-left arc (pi -> 3pi/2)
    const float a = kPi + (r > 0.f ? d / r : 0.f);
    return D2D1::Point2F(rect.left + r + r * std::cos(a), rect.top + r + r * std::sin(a));
}
void DrawClockwiseAccentGlow(ID2D1RenderTarget* rt, ID2D1Factory* factory, ID2D1SolidColorBrush* brush,
                             const D2D1_ROUNDED_RECT& panel, const OverlayPalette& palette, float scale,
                             float phase) {
    constexpr float kPi = 3.14159265358979323846f;
    const float w = std::max(0.f, panel.rect.right - panel.rect.left);
    const float h = std::max(0.f, panel.rect.bottom - panel.rect.top);
    const float r = std::clamp(panel.radiusX, 0.f, std::min(w, h) * 0.5f);
    const float perimeter = 2.f * (std::max(0.f, w - 2.f * r) + std::max(0.f, h - 2.f * r)) + 2.f * kPi * r;
    if (perimeter <= 4.f || !factory)
        return;

    ComPtr<ID2D1StrokeStyle> flatJoin;
    {
        const auto props = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                       D2D1_CAP_STYLE_FLAT, D2D1_LINE_JOIN_ROUND);
        factory->CreateStrokeStyle(props, nullptr, 0, &flatJoin);
    }

    // Subtle energized perimeter whisper around the whole toolbar while processing.
    const COLORREF bloomColor =
        BlendRgb(palette.accent, RGB(255, 255, 255), palette.light ? 0.22f : 0.14f);
    const COLORREF coreColor =
        BlendRgb(palette.accent, RGB(255, 255, 255), palette.light ? 0.38f : 0.46f);
    brush->SetColor(ToolbarColor(bloomColor, palette.light ? 0.14f : 0.20f));
    rt->DrawRoundedRectangle(panel, brush, 2.0f * scale);

    // Sweeping clockwise fluorescent comet (~34% of perimeter) built as seamless flat-capped
    // path-geometry chunks with C0-continuous per-chunk linear gradients (zero cap-overlap beading).
    constexpr int kChunks = 24;
    constexpr int kSubSteps = 4;
    const float arcSpan = perimeter * 0.34f;
    const float headDist = phase * perimeter;
    const float tailDist = headDist - arcSpan;

    auto envelope = [](float u) -> float {
        const float cu = std::clamp(u, 0.f, 1.f);
        const float tailFade = std::pow(cu, 1.85f);
        const float headSoft =
            cu > 0.86f ? std::sin(std::clamp((1.f - cu) / 0.14f, 0.f, 1.f) * (kPi * 0.5f)) : 1.f;
        return tailFade * headSoft;
    };

    struct ChunkGeom {
        ComPtr<ID2D1PathGeometry> geom;
        D2D1_POINT_2F startPt{};
        D2D1_POINT_2F endPt{};
        float envStart{};
        float envEnd{};
    };
    std::array<ChunkGeom, kChunks> chunks{};
    for (int c = 0; c < kChunks; ++c) {
        const float u0 = float(c) / float(kChunks);
        const float u1 = float(c + 1) / float(kChunks);
        auto& ch = chunks[size_t(c)];
        ch.envStart = envelope(u0);
        ch.envEnd = envelope(u1);
        if (std::max(ch.envStart, ch.envEnd) < 0.004f)
            continue;
        if (FAILED(factory->CreatePathGeometry(&ch.geom)))
            continue;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(ch.geom->Open(&sink)))
            continue;
        ch.startPt = SampleRoundedRectClockwise(panel.rect, r, tailDist + arcSpan * u0);
        sink->BeginFigure(ch.startPt, D2D1_FIGURE_BEGIN_HOLLOW);
        for (int s = 1; s <= kSubSteps; ++s) {
            const float u = u0 + (u1 - u0) * (float(s) / float(kSubSteps));
            const D2D1_POINT_2F pt = SampleRoundedRectClockwise(panel.rect, r, tailDist + arcSpan * u);
            sink->AddLine(pt);
            if (s == kSubSteps)
                ch.endPt = pt;
        }
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
    }

    struct GlowPass {
        float width;
        COLORREF color;
        float peakAlpha;
    };
    const GlowPass passes[]{
        {6.0f * scale, bloomColor, palette.light ? 0.17f : 0.22f},
        {3.2f * scale, palette.accent, palette.light ? 0.34f : 0.42f},
        {1.5f * scale, coreColor, palette.light ? 0.72f : 0.82f},
    };

    for (const auto& pass : passes) {
        for (const auto& ch : chunks) {
            if (!ch.geom)
                continue;
            const float a0 = pass.peakAlpha * ch.envStart;
            const float a1 = pass.peakAlpha * ch.envEnd;
            if (std::max(a0, a1) < 0.005f)
                continue;
            const D2D1_GRADIENT_STOP stops[2]{
                {0.f, ToolbarColor(pass.color, a0)},
                {1.f, ToolbarColor(pass.color, a1)},
            };
            ComPtr<ID2D1GradientStopCollection> stopCol;
            if (FAILED(rt->CreateGradientStopCollection(stops, 2, &stopCol)))
                continue;
            ComPtr<ID2D1LinearGradientBrush> gradBrush;
            if (FAILED(rt->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(ch.startPt, ch.endPt), stopCol.Get(), &gradBrush)))
                continue;
            rt->DrawGeometry(ch.geom.Get(), gradBrush.Get(), pass.width, flatJoin.Get());
        }
    }
}
void DrawFluentRightArrow(ID2D1RenderTarget* rt, ID2D1Factory* factory, ID2D1SolidColorBrush* brush,
                          float cx, float cy, float scale, COLORREF color, float alpha) {
    ComPtr<ID2D1StrokeStyle> roundStyle;
    if (factory) {
        const auto props = D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                       D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        factory->CreateStrokeStyle(props, nullptr, 0, &roundStyle);
    }
    const float sw = std::max(1.1f, 1.25f * scale);
    const float leftX = cx - 4.8f * scale;
    const float tipX = cx + 4.5f * scale;
    const float wingX = cx + 1.1f * scale;
    const float wingY = 3.2f * scale;
    brush->SetColor(ToolbarColor(color, alpha));
    rt->DrawLine(D2D1::Point2F(leftX, cy), D2D1::Point2F(tipX - 0.3f * scale, cy), brush, sw, roundStyle.Get());
    rt->DrawLine(D2D1::Point2F(wingX, cy - wingY), D2D1::Point2F(tipX, cy), brush, sw, roundStyle.Get());
    rt->DrawLine(D2D1::Point2F(wingX, cy + wingY), D2D1::Point2F(tipX, cy), brush, sw, roundStyle.Get());
}
void DrawActionIcon(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* brush, int action, float cx, float cy,
                    float scale) {
    const float sw = std::max(1.1f, 1.35f * scale);
    const float r = 6.0f * scale;
    switch (action) {
    case 0: {
        // In-place overlay: rounded frame with horizontal translated lines inside.
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx - r, cy - r * 0.85f, cx + r, cy + r * 0.85f), 2.f * scale,
                              2.f * scale),
            brush, sw);
        rt->DrawLine(D2D1::Point2F(cx - r * 0.52f, cy - r * 0.25f),
                     D2D1::Point2F(cx + r * 0.52f, cy - r * 0.25f), brush, sw);
        rt->DrawLine(D2D1::Point2F(cx - r * 0.52f, cy + r * 0.28f),
                     D2D1::Point2F(cx + r * 0.22f, cy + r * 0.28f), brush, sw);
        break;
    }
    case 1: {
        // Original image: frame with mountain polyline and sun dot.
        const D2D1_RECT_F box = D2D1::RectF(cx - r, cy - r * 0.85f, cx + r, cy + r * 0.85f);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 2.f * scale, 2.f * scale), brush, sw);
        rt->DrawLine(D2D1::Point2F(box.left + 1.8f * scale, box.bottom - 2.f * scale),
                     D2D1::Point2F(cx - 1.2f * scale, cy + 0.2f * scale), brush, sw);
        rt->DrawLine(D2D1::Point2F(cx - 1.2f * scale, cy + 0.2f * scale),
                     D2D1::Point2F(cx + 1.4f * scale, box.bottom - 2.6f * scale), brush, sw);
        rt->DrawLine(D2D1::Point2F(cx + 0.6f * scale, box.bottom - 3.2f * scale),
                     D2D1::Point2F(cx + 2.8f * scale, cy - 0.6f * scale), brush, sw);
        rt->DrawLine(D2D1::Point2F(cx + 2.8f * scale, cy - 0.6f * scale),
                     D2D1::Point2F(box.right - 1.5f * scale, box.bottom - 2.f * scale), brush, sw);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(box.left + 3.4f * scale, box.top + 3.2f * scale),
                                      1.1f * scale, 1.1f * scale),
                        brush);
        break;
    }
    case 2: {
        // Reader document: stacked text lines.
        rt->DrawLine(D2D1::Point2F(cx - r * 0.85f, cy - r * 0.55f),
                     D2D1::Point2F(cx + r * 0.85f, cy - r * 0.55f), brush, sw);
        rt->DrawLine(D2D1::Point2F(cx - r * 0.85f, cy), D2D1::Point2F(cx + r * 0.85f, cy), brush, sw);
        rt->DrawLine(D2D1::Point2F(cx - r * 0.85f, cy + r * 0.55f),
                     D2D1::Point2F(cx + r * 0.38f, cy + r * 0.55f), brush, sw);
        break;
    }
    case 3: {
        // AI vision sparkle: crisp 4-point star diamond + small corner dot.
        const float s = r * 0.92f;
        const float mid = s * 0.28f;
        D2D1_POINT_2F pts[8]{
            {cx, cy - s},         {cx + mid, cy - mid}, {cx + s, cy},         {cx + mid, cy + mid},
            {cx, cy + s},         {cx - mid, cy + mid}, {cx - s, cy},         {cx - mid, cy - mid},
        };
        for (int k = 0; k < 8; ++k)
            rt->DrawLine(pts[k], pts[(k + 1) % 8], brush, sw * 0.9f);
        break;
    }
    case ReselectAction: {
        // Windows Snipping Tool crop/reselect brackets.
        const float d = 5.8f * scale;
        const float tick = 2.4f * scale;
        rt->DrawLine(D2D1::Point2F(cx - d, cy - d + tick), D2D1::Point2F(cx + d - tick, cy - d + tick),
                     brush, sw);
        rt->DrawLine(D2D1::Point2F(cx + d - tick, cy - d + tick), D2D1::Point2F(cx + d - tick, cy + d),
                     brush, sw);
        rt->DrawLine(D2D1::Point2F(cx - d + tick, cy - d), D2D1::Point2F(cx - d + tick, cy + d - tick),
                     brush, sw);
        rt->DrawLine(D2D1::Point2F(cx - d + tick, cy + d - tick), D2D1::Point2F(cx + d, cy + d - tick),
                     brush, sw);
        break;
    }
    case CloseAction: {
        const float d = 4.6f * scale;
        rt->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), brush, sw);
        rt->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), brush, sw);
        break;
    }
    default:
        break;
    }
}
} // namespace

std::wstring Overlay::ToolbarStatusText() const {
    if (!warning_.empty())
        return warning_;
    if (noticeActive_ && !noticeText_.empty())
        return noticeText_;
    if (aiPending_)
        return Tr(L"AI 识图翻译中 · 请稍候…", L"AI vision translating · Please wait...");
    if (!copyFeedback_.empty())
        return copyFeedback_;
    if (!windows_.empty() && windows_.front()->selection && windows_.front()->selection->HasSelection()) {
        const size_t chars = windows_.front()->selection->SelectedCharCount();
        return std::wstring(Tr(L"已选中 ", L"Selected ")) + std::to_wstring(chars) +
               Tr(L" 个字符 · Ctrl+C 复制", L" char(s) · Ctrl+C to copy");
    }
    return {};
}
const std::vector<std::string>* Overlay::ActiveDetectedLanguages() const {
    if (toolbarBusy_ || windows_.empty())
        return nullptr;
    const auto& block = Active(*windows_.front());
    if (block.sourceResult && !block.sourceResult->detectedLanguages.empty())
        return &block.sourceResult->detectedLanguages;
    if (windows_.front()->block.sourceResult && !windows_.front()->block.sourceResult->detectedLanguages.empty())
        return &windows_.front()->block.sourceResult->detectedLanguages;
    return nullptr;
}
bool Overlay::HasToolbarStatusRow() const {
    return !ToolbarStatusText().empty();
}
UINT Overlay::ActiveToolbarDpi() const {
    if (!toolbarStandby_ && !windows_.empty())
        return windows_.front()->dpi;
    return toolbarDpi_ ? toolbarDpi_ : 96;
}
RECT Overlay::ActiveToolbarAnchor() const {
    if (!toolbarStandby_ && !windows_.empty()) {
        const auto& data = *windows_.front();
        return data.mode == 2 && data.reading ? data.reading->screen : data.block.screen;
    }
    return toolbarAnchor_;
}
RECT Overlay::ActiveToolbarWorkArea() const {
    if (!toolbarStandby_ && !windows_.empty())
        return windows_.front()->block.workArea;
    return Valid(toolbarWorkArea_) ? toolbarWorkArea_
                                   : RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}
const Settings& Overlay::ActiveToolbarSettings() const {
    if (!toolbarStandby_ && !windows_.empty())
        return windows_.front()->settings;
    return toolbarSettings_;
}
bool Overlay::ToolbarActionEnabled(int action) const {
    if (action == CloseAction)
        return true;
    if (action == ReselectAction)
        return bool(reselect_);
    return !toolbarBusy_ && !toolbarStandby_ && !windows_.empty() && !windows_.front()->progressFrame;
}
void Overlay::UpdateToolbarTooltip(int action) {
    if (!toolbar_ || !tooltip_ || action == tooltipAction_)
        return;
    tooltipAction_ = action;
    std::wstring text = action >= 0 ? ToolbarTooltipLabel(action, ActiveDetectedLanguages()) : std::wstring{};
    TOOLINFOW ti{sizeof(ti)};
    ti.hwnd = toolbar_;
    ti.uId = 1;
    ti.lpszText = text.empty() ? const_cast<wchar_t*>(L"") : text.data();
    SendMessageW(tooltip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
    SendMessageW(tooltip_, TTM_ACTIVATE, text.empty() ? FALSE : TRUE, 0);
}
void Overlay::SyncToolbarGlow() {
    const bool active = toolbarGlowActive_ || aiPending_;
    if (toolbar_ && active) {
        if (toolbarGlowStart_ == 0)
            toolbarGlowStart_ = GetTickCount64();
        SetTimer(toolbar_, GlowAnimTimerId, GlowTimerIntervalMs, nullptr);
    } else {
        if (toolbar_)
            KillTimer(toolbar_, GlowAnimTimerId);
        toolbarGlowStart_ = 0;
    }
}
void Overlay::ShowToolbar() {
    if (toolbar_) {
        PositionToolbar();
        SyncToolbarGlow();
        PaintToolbar();
        ShowWindow(toolbar_, SW_SHOWNOACTIVATE);
        return;
    }
    const UINT dpi = ActiveToolbarDpi();
    const RECT anchor = ActiveToolbarAnchor();
    const RECT workArea = ActiveToolbarWorkArea();
    const auto geom = ComputeToolbarLayout(ActiveToolbarSettings(), ActiveDetectedLanguages(), int(dpi),
                                           HasToolbarStatusRow(), Width(workArea) - MulDiv(24, dpi, 96));
    const RECT bounds = PlaceCenteredCardWindow(anchor, workArea, geom.totalCardW, geom.totalCardH,
                                                MulDiv(10, dpi, 96), int(dpi));
    HWND ownerHwnd = !windows_.empty() ? windows_.front()->hwnd : nullptr;
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SAT.TranslationToolbar";
    wc.lpfnWndProc = ToolbarProc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    toolbar_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                               wc.lpszClassName, Tr(L"翻译操作", L"Translation Toolbar"), WS_POPUP,
                               bounds.left, bounds.top, Width(bounds), Height(bounds), ownerHwnd, nullptr,
                               wc.hInstance, this);
    if (!toolbar_)
        throw AppError("overlay", TrU8("无法创建翻译工具条", "Failed to create translation toolbar"));
    if (passthrough_)
        SetWindowDisplayAffinity(toolbar_, ExcludeFromCapture);

    tooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                               WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
                               CW_USEDEFAULT, CW_USEDEFAULT, toolbar_, nullptr, wc.hInstance, nullptr);
    if (tooltip_) {
        TOOLINFOW ti{sizeof(ti)};
        ti.uFlags = TTF_TRANSPARENT;
        ti.hwnd = toolbar_;
        ti.uId = 1;
        ti.lpszText = const_cast<wchar_t*>(L"");
        GetClientRect(toolbar_, &ti.rect);
        SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
        SendMessageW(tooltip_, TTM_SETDELAYTIME, TTDT_INITIAL, 350);
        SendMessageW(tooltip_, TTM_SETDELAYTIME, TTDT_RESHOW, 100);
        tooltipAction_ = -1;
    }

    SyncToolbarGlow();
    PaintToolbar();
    ShowWindow(toolbar_, SW_SHOWNOACTIVATE);
}
void Overlay::PositionToolbar() {
    if (!toolbar_ || (!toolbarStandby_ && windows_.empty()))
        return;
    const UINT dpi = ActiveToolbarDpi();
    const RECT anchor = ActiveToolbarAnchor();
    const RECT workArea = ActiveToolbarWorkArea();
    const auto geom = ComputeToolbarLayout(ActiveToolbarSettings(), ActiveDetectedLanguages(), int(dpi),
                                           HasToolbarStatusRow(), Width(workArea) - MulDiv(24, dpi, 96));
    const RECT bounds = PlaceCenteredCardWindow(anchor, workArea, geom.totalCardW, geom.totalCardH,
                                                MulDiv(10, dpi, 96), int(dpi));
    SetWindowPos(toolbar_, HWND_TOPMOST, bounds.left, bounds.top, Width(bounds), Height(bounds),
                 SWP_NOACTIVATE);
    if (tooltip_) {
        TOOLINFOW ti{sizeof(ti)};
        ti.hwnd = toolbar_;
        ti.uId = 1;
        GetClientRect(toolbar_, &ti.rect);
        SendMessageW(tooltip_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
}
void Overlay::RefreshToolbar() {
    if (!toolbar_)
        return;
    PositionToolbar();
    UpdateShadeHole();
    PaintToolbar();
}
void Overlay::PaintToolbar() {
    if (!toolbar_ || (!toolbarStandby_ && windows_.empty()))
        return;
    RECT wndRect{};
    GetWindowRect(toolbar_, &wndRect);
    const int w = Width(wndRect), h = Height(wndRect);
    if (w <= 0 || h <= 0)
        return;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!dc || !bmp) {
        if (dc)
            DeleteDC(dc);
        if (bmp)
            DeleteObject(bmp);
        return;
    }
    auto previous = SelectObject(dc, bmp);
    try {
        ComPtr<ID2D1Factory> factory;
        CheckHR(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf()), "overlay");
        ComPtr<ID2D1DCRenderTarget> rt;
        auto props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        CheckHR(factory->CreateDCRenderTarget(&props, &rt), "overlay");
        RECT client{0, 0, w, h};
        CheckHR(rt->BindDC(dc, &client), "overlay");
        ComPtr<IDWriteFactory> writeFactory;
        CheckHR(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                    reinterpret_cast<IUnknown**>(writeFactory.GetAddressOf())),
                "overlay");

        const auto palette = ResolveOverlayPalette();
        const int dpi = int(ActiveToolbarDpi());
        const float scale = dpi / 96.f;
        const bool hasStatus = HasToolbarStatusRow();
        const int sx = MulDiv(ShadowPadX, dpi, 96);
        const int cardMaxW = std::max(120, w - sx * 2);
        const auto* detectedLangs = ActiveDetectedLanguages();
        const auto& activeSettings = ActiveToolbarSettings();
        const auto geom = ComputeToolbarLayout(activeSettings, detectedLangs, dpi, hasStatus, cardMaxW);

        const float outerRadius = 8.f * scale;
        const float pillRadius = 4.f * scale;
        const float stroke = std::max(1.f, 1.f * scale);

        ComPtr<ID2D1SolidColorBrush> brush;
        CheckHR(rt->CreateSolidColorBrush(ToolbarColor(palette.surface, palette.surfaceAlpha), &brush),
                "overlay");

        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0, 0.f));
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        // Soft multi-layer Windows 11 Flyout elevation drop shadow.
        DrawElevationShadow(rt.Get(), brush.Get(), geom.card, outerRadius, scale, palette.shadowAlpha);

        // Main floating surface card.
        const D2D1_ROUNDED_RECT panel = D2D1::RoundedRect(
            D2D1::RectF(geom.card.left + stroke * 0.5f, geom.card.top + stroke * 0.5f,
                        geom.card.right - stroke * 0.5f, geom.card.bottom - stroke * 0.5f),
            outerRadius, outerRadius);
        brush->SetColor(ToolbarColor(palette.surface, palette.surfaceAlpha));
        rt->FillRoundedRectangle(panel, brush.Get());

        const int mode = (!toolbarBusy_ && !toolbarStandby_ && !windows_.empty()) ? windows_.front()->mode : -1;
        const int highlighted = aiPending_ && aiHighlight_ ? 3 : mode;
        const int pressed = pressedAction_;
        const int hovered = hoverAction_;

        ComPtr<IDWriteTextFormat> buttonFormat;
        CheckHR(writeFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_MEDIUM,
                                               DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                               12.5f * scale, L"zh-CN", &buttonFormat),
                "overlay");
        CheckHR(buttonFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING), "overlay");
        CheckHR(buttonFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER), "overlay");
        CheckHR(buttonFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP), "overlay");
        DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ellipsisObj;
        if (SUCCEEDED(writeFactory->CreateEllipsisTrimmingSign(buttonFormat.Get(), &ellipsisObj)))
            buttonFormat->SetTrimming(&trim, ellipsisObj.Get());

        // Group 1: View mode toggle pills (active pill uses Windows system Accent blue like Snipping Tool).
        for (int i = 0; i < 4; ++i) {
            const auto& r = geom.items[size_t(i)];
            const bool enabled = ToolbarActionEnabled(i);
            const bool active = enabled && i == highlighted;
            const bool held = enabled && i == pressed;
            const bool hover = enabled && i == hovered;
            const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(r, pillRadius, pillRadius);

            COLORREF fg = enabled ? palette.textPrimary : palette.textSecondary;
            float fgAlpha = enabled ? 1.f : 0.42f;
            if (active) {
                const COLORREF bg = held ? palette.accentPressed : (hover ? palette.accentHover : palette.accent);
                brush->SetColor(ToolbarColor(bg));
                rt->FillRoundedRectangle(pill, brush.Get());
                fg = palette.accentLabel;
                fgAlpha = 1.f;
            } else if (held || hover) {
                brush->SetColor(ToolbarColor(held ? palette.pressed : palette.hover));
                rt->FillRoundedRectangle(pill, brush.Get());
            }

            brush->SetColor(ToolbarColor(fg, fgAlpha));
            const float iconCx = r.left + 14.f * scale;
            const float iconCy = (r.top + r.bottom) * 0.5f;
            DrawActionIcon(rt.Get(), brush.Get(), i, iconCx, iconCy, scale);

            const wchar_t* labelText = ToolbarShortLabel(i);
            const D2D1_RECT_F textRect = D2D1::RectF(r.left + 25.f * scale, r.top, r.right - 6.f * scale, r.bottom);
            rt->DrawText(labelText, UINT32(wcslen(labelText)), buttonFormat.Get(), textRect, brush.Get(),
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Divider 1
        brush->SetColor(ToolbarColor(palette.divider));
        rt->DrawLine(D2D1::Point2F(geom.divider1X, geom.card.top + 11.f * scale),
                     D2D1::Point2F(geom.divider1X, geom.actionRowBottom - 11.f * scale), brush.Get(),
                     std::max(1.f, scale));

        // Group 2: Compact Source & Target Language Dropdowns
        const std::wstring sourceLabel = CompactSourceLabel(activeSettings, detectedLangs);
        const std::wstring targetLabel =
            TargetLanguageLabel(FindTextTarget(activeSettings.screenTargetLanguage));
        auto drawChevron = [&](float cx, float cy, float sz, COLORREF col, float alpha) {
            brush->SetColor(ToolbarColor(col, alpha));
            rt->DrawLine(D2D1::Point2F(cx - sz, cy - sz * 0.42f), D2D1::Point2F(cx, cy + sz * 0.48f),
                         brush.Get(), std::max(1.1f, 1.25f * scale));
            rt->DrawLine(D2D1::Point2F(cx, cy + sz * 0.48f), D2D1::Point2F(cx + sz, cy - sz * 0.42f),
                         brush.Get(), std::max(1.1f, 1.25f * scale));
        };
        for (int id : {SourceLangAction, TargetLangAction}) {
            const auto& r = geom.items[size_t(id)];
            const bool enabled = ToolbarActionEnabled(id);
            const bool held = enabled && id == pressed;
            const bool hover = enabled && id == hovered;
            const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(r, pillRadius, pillRadius);
            if (held || hover) {
                brush->SetColor(ToolbarColor(held ? palette.pressed : palette.hover));
                rt->FillRoundedRectangle(pill, brush.Get());
            }
            const std::wstring& txt = id == SourceLangAction ? sourceLabel : targetLabel;
            const D2D1_RECT_F textRect =
                D2D1::RectF(r.left + 8.f * scale, r.top, r.right - 17.f * scale, r.bottom);
            brush->SetColor(ToolbarColor(enabled ? palette.textPrimary : palette.textSecondary,
                                         enabled ? 1.f : 0.42f));
            rt->DrawText(txt.c_str(), UINT32(txt.size()), buttonFormat.Get(), textRect, brush.Get(),
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
            drawChevron(r.right - 10.f * scale, (r.top + r.bottom) * 0.5f, 3.2f * scale, palette.textSecondary,
                        enabled ? 1.f : 0.42f);
        }
        {
            const bool langEnabled = ToolbarActionEnabled(SourceLangAction) || ToolbarActionEnabled(TargetLangAction);
            const auto& srcBox = geom.items[SourceLangAction];
            DrawFluentRightArrow(rt.Get(), factory.Get(), brush.Get(), geom.langArrowCenterX,
                                 (srcBox.top + srcBox.bottom) * 0.5f, scale, palette.textSecondary,
                                 langEnabled ? 0.85f : 0.36f);
        }

        // Divider 2
        brush->SetColor(ToolbarColor(palette.divider));
        rt->DrawLine(D2D1::Point2F(geom.divider2X, geom.card.top + 11.f * scale),
                     D2D1::Point2F(geom.divider2X, geom.actionRowBottom - 11.f * scale), brush.Get(),
                     std::max(1.f, scale));

        // Group 3: Reselect & Close crisp icon buttons
        for (int id : {ReselectAction, CloseAction}) {
            const auto& r = geom.items[size_t(id)];
            const bool enabled = ToolbarActionEnabled(id);
            const bool held = enabled && id == pressed;
            const bool hover = enabled && id == hovered;
            const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(r, pillRadius, pillRadius);
            COLORREF fg = enabled ? palette.textPrimary : palette.textSecondary;
            float fgAlpha = enabled ? 1.f : 0.42f;
            if (id == CloseAction && (held || hover)) {
                brush->SetColor(ToolbarColor(held ? palette.closePressed : palette.closeHover));
                rt->FillRoundedRectangle(pill, brush.Get());
                fg = palette.closeHoverLabel;
                fgAlpha = 1.f;
            } else if (held || hover) {
                brush->SetColor(ToolbarColor(held ? palette.pressed : palette.hover));
                rt->FillRoundedRectangle(pill, brush.Get());
            }
            brush->SetColor(ToolbarColor(fg, fgAlpha));
            DrawActionIcon(rt.Get(), brush.Get(), id, (r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f,
                           scale);
        }

        // Optional transient status row (shown only during progress, warning, selection, copy feedback, or continuous mode).
        if (hasStatus) {
            const std::wstring statusText = ToolbarStatusText();
            brush->SetColor(ToolbarColor(palette.divider));
            rt->DrawLine(D2D1::Point2F(geom.card.left + 10.f * scale, geom.actionRowBottom),
                         D2D1::Point2F(geom.card.right - 10.f * scale, geom.actionRowBottom), brush.Get(),
                         std::max(1.f, scale));
            ComPtr<IDWriteTextFormat> statusFormat;
            CheckHR(writeFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                   DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                   11.5f * scale, L"zh-CN", &statusFormat),
                    "overlay");
            CheckHR(statusFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER), "overlay");
            CheckHR(statusFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP), "overlay");
            ComPtr<IDWriteInlineObject> statusEllipsis;
            if (SUCCEEDED(writeFactory->CreateEllipsisTrimmingSign(statusFormat.Get(), &statusEllipsis)))
                statusFormat->SetTrimming(&trim, statusEllipsis.Get());
            const COLORREF statusColor = !warning_.empty() ? palette.warningText : palette.accent;
            brush->SetColor(ToolbarColor(statusColor));
            const D2D1_RECT_F statusRect = D2D1::RectF(geom.card.left + 12.f * scale, geom.actionRowBottom,
                                                       geom.card.right - 12.f * scale, geom.card.bottom - 2.f * scale);
            rt->DrawText(statusText.c_str(), UINT32(statusText.size()), statusFormat.Get(), statusRect,
                         brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }

        // Crisp 1px Fluent surface border around the floating card.
        brush->SetColor(ToolbarColor(palette.border, 0.90f));
        rt->DrawRoundedRectangle(panel, brush.Get(), stroke);

        // Subtle clockwise Windows system accent glow during recognition & translation phases.
        if (toolbarGlowActive_ || aiPending_) {
            const double elapsed = toolbarGlowStart_ ? double(GetTickCount64() - toolbarGlowStart_) : 0.0;
            const float phase = static_cast<float>(std::fmod(elapsed / GlowCycleMs, 1.0));
            DrawClockwiseAccentGlow(rt.Get(), factory.Get(), brush.Get(), panel, palette, scale, phase);
        }

        CheckHR(rt->EndDraw(), "overlay");
        POINT position{wndRect.left, wndRect.top}, origin{};
        SIZE size{w, h};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(toolbar_, nullptr, &position, &size, dc, &origin, 0, &blend, ULW_ALPHA);
    } catch (...) {
    }
    SelectObject(dc, previous);
    DeleteObject(bmp);
    DeleteDC(dc);
}
int Overlay::ToolbarHitTest(POINT clientPt) const {
    if (!toolbar_ || (!toolbarStandby_ && windows_.empty()))
        return -1;
    RECT r{};
    GetClientRect(toolbar_, &r);
    const int dpi = int(ActiveToolbarDpi());
    const int sx = MulDiv(ShadowPadX, dpi, 96);
    const int cardMaxW = std::max(120, Width(r) - sx * 2);
    const auto geom = ComputeToolbarLayout(ActiveToolbarSettings(), ActiveDetectedLanguages(), dpi,
                                           HasToolbarStatusRow(), cardMaxW);
    const float px = float(clientPt.x), py = float(clientPt.y);
    for (int id = 0; id < TotalItemCount; ++id) {
        if (!ToolbarActionEnabled(id))
            continue;
        const auto& box = geom.items[size_t(id)];
        if (px >= box.left && px <= box.right && py >= box.top && py <= box.bottom)
            return id;
    }
    return -1;
}
void Overlay::ShowLanguageMenu(bool sourceMenu) {
    if (!toolbar_ || windows_.empty())
        return;
    auto& data = *windows_.front();
    RECT wndRect{};
    GetWindowRect(toolbar_, &wndRect);
    const int dpi = int(data.dpi);
    const int sx = MulDiv(ShadowPadX, dpi, 96);
    const auto geom = ComputeToolbarLayout(ActiveToolbarSettings(), ActiveDetectedLanguages(), dpi,
                                           HasToolbarStatusRow(), std::max(120, Width(wndRect) - sx * 2));
    const auto& pill = geom.items[size_t(sourceMenu ? SourceLangAction : TargetLangAction)];
    const int anchorX = wndRect.left + int(std::lround(pill.left));
    const int cardTopY = wndRect.top + int(std::lround(geom.card.top));
    const int cardBottomY = wndRect.top + int(std::lround(geom.card.bottom));
    const bool above = cardBottomY + 240 > data.block.workArea.bottom;
    const int anchorY = above ? cardTopY : cardBottomY;
    HMENU menu = CreatePopupMenu();
    if (!menu)
        return;
    if (sourceMenu) {
        for (size_t i = 0; i < kOcrSelectionModes.size(); ++i) {
            const int m = kOcrSelectionModes[i];
            const UINT flags = MF_STRING | (data.settings.ocrMode == m ? MF_CHECKED : MF_UNCHECKED);
            AppendMenuW(menu, flags, UINT_PTR(100 + i), OcrLanguageMenuLabel(m));
        }
    } else {
        const auto& targets = TextTargetLanguages();
        const std::string& activeId = data.settings.screenTargetLanguage;
        constexpr const char* kCommonIds[]{"zh-Hans", "zh-Hant", "en", "ja", "ko", "ru", "fr", "de", "es"};
        for (const char* cid : kCommonIds) {
            for (size_t i = 0; i < targets.size(); ++i) {
                if (std::string_view(targets[i].id) == cid) {
                    const UINT flags = MF_STRING | (activeId == targets[i].id ? MF_CHECKED : MF_UNCHECKED);
                    AppendMenuW(menu, flags, UINT_PTR(200 + i), TargetLanguageLabel(targets[i]).c_str());
                    break;
                }
            }
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        struct GroupRange {
            const wchar_t* title;
            char first;
            char last;
        };
        constexpr GroupRange kGroups[]{{L"A - F", 'A', 'F'},
                                       {L"G - L", 'G', 'L'},
                                       {L"M - R", 'M', 'R'},
                                       {L"S - Z", 'S', 'Z'}};
        for (const auto& grp : kGroups) {
            HMENU sub = CreatePopupMenu();
            if (!sub)
                continue;
            for (size_t i = 0; i < targets.size(); ++i) {
                const char groupKey =
                    IsEnglishUi()
                        ? static_cast<char>(std::toupper(static_cast<unsigned char>(targets[i].english[0])))
                        : targets[i].group;
                if (groupKey >= grp.first && groupKey <= grp.last) {
                    const UINT flags = MF_STRING | (activeId == targets[i].id ? MF_CHECKED : MF_UNCHECKED);
                    AppendMenuW(sub, flags, UINT_PTR(200 + i), TargetLanguageLabel(targets[i]).c_str());
                }
            }
            AppendMenuW(menu, MF_POPUP, UINT_PTR(sub), grp.title);
        }
    }
    SetForegroundWindow(toolbar_);
    const UINT cmd = TrackPopupMenuEx(
        menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | (above ? TPM_BOTTOMALIGN : TPM_TOPALIGN),
        anchorX, anchorY, toolbar_, nullptr);
    DestroyMenu(menu);
    PostMessageW(toolbar_, WM_NULL, 0, 0);
    RaiseOverlayWindows();
    if (!cmd || !languageChanged_)
        return;
    if (sourceMenu && cmd >= 100 && cmd < 100 + UINT(kOcrSelectionModes.size())) {
        const int nextMode = kOcrSelectionModes[size_t(cmd - 100)];
        if (nextMode != data.settings.ocrMode) {
            auto cb = languageChanged_;
            cb(nextMode, data.settings.screenTargetLanguage);
        }
    } else if (!sourceMenu && cmd >= 200 && cmd < 200 + UINT(TextTargetLanguages().size())) {
        const std::string chosenId = TextTargetLanguages()[size_t(cmd - 200)].id;
        if (chosenId != data.settings.screenTargetLanguage) {
            auto cb = languageChanged_;
            cb(data.settings.ocrMode, chosenId);
        }
    }
}
void Overlay::ToolbarAction(int action) {
    if (!ToolbarActionEnabled(action))
        return;
    if (action == CloseAction) {
        auto cb = dismissed_;
        if (cb)
            cb();
        return;
    }
    if (action == ReselectAction) {
        auto cb = reselect_;
        if (cb)
            cb();
        return;
    }
    if (windows_.empty())
        return;
    auto& data = *windows_.front();
    if (data.drag)
        CancelDrag(data);
    if (action == SourceLangAction) {
        ShowLanguageMenu(true);
        return;
    }
    if (action == TargetLangAction) {
        ShowLanguageMenu(false);
        return;
    }
    if (action >= 0 && action <= 3) {
        if (action == 3 && !data.ai) {
            auto showOriginalWhilePending = [&] {
                if (data.mode != 1 || data.scroll != 0) {
                    data.mode = 1;
                    data.scroll = 0;
                    copyFeedback_.clear();
                    RebuildSelection(data);
                    Render(data);
                }
            };
            if (aiPending_) {
                aiHighlight_ = true;
                warning_.clear();
                showOriginalWhilePending();
                RefreshToolbar();
                return;
            }
            if (!aiRequest_) {
                warning_ = Tr(L"当前连接无法读取图片", L"Current connection cannot read images");
                RefreshToolbar();
                return;
            }
            aiPending_ = true;
            aiHighlight_ = true;
            warning_.clear();
            showOriginalWhilePending();
            SyncToolbarGlow();
            RefreshToolbar();
            auto cb = aiRequest_;
            cb();
            return;
        }
        aiHighlight_ = false;
        const int sourceMode = (data.mode == 3 && data.ai) ? 3 : (data.mode == 1 ? data.lastTranslationMode : 0);
        const auto& sourceBlock = (sourceMode == 3 && data.ai) ? *data.ai : data.block;
        if (action == 0 && data.block.positioned.empty() && data.block.sourceResult && data.block.image) {
            data.block.positioned =
                LayoutPositioned(*data.block.sourceResult, *data.block.image, data.settings, data.dpi);
        }
        if (action == 2 && (!data.reading || data.readingSourceMode != sourceMode)) {
            const auto palette = ResolveOverlayPalette();
            auto rect = data.block.screen;
            rect.right = rect.left + std::max(Width(rect), MulDiv(560, data.dpi, 96));
            rect.bottom = rect.top + std::max(Height(rect), MulDiv(420, data.dpi, 96));
            auto readingWork = data.block.workArea;
            readingWork.bottom -= std::min(MulDiv(72, data.dpi, 96), Height(readingWork) / 4);
            rect = Fit(rect, readingWork);
            auto options = data.settings;
            options.spatialOverlay = false;
            options.outlineWidth = 0;
            options.textColor = palette.textPrimary;
            options.autoFont = false;
            options.fontSize = data.settings.autoFont ? 16 : data.settings.fontSize;
            Image paper{1, 1,
                        {static_cast<unsigned char>((palette.surface >> 16) & 0xFF),
                         static_cast<unsigned char>((palette.surface >> 8) & 0xFF),
                         static_cast<unsigned char>((palette.surface & 0xFF)), 255}};
            TranslationResult result;
            if (sourceBlock.sourceResult) {
                result = *sourceBlock.sourceResult;
            } else {
                result.segments.push_back({"", Utf8(sourceBlock.text), {0, 0, 1000, 1000}});
            }
            Monitor monitor{L"reading", data.block.workArea, data.dpi};
            data.reading = BuildOverlay(result, paper, rect, monitor, options, false).front();
            data.readingSourceMode = sourceMode;
        }
        data.mode = action;
        if (action == 0 || action == 3)
            data.lastTranslationMode = action;
        data.scroll = 0;
        warning_.clear();
        copyFeedback_.clear();
        RebuildSelection(data);
        Render(data);
    }
    RefreshToolbar();
}
void Overlay::SetWarning(const std::wstring& text) {
    aiPending_ = false;
    aiHighlight_ = false;
    warning_ = text;
    SyncToolbarGlow();
    RefreshToolbar();
}
void Overlay::ShowAiResult(OverlayBlock block) {
    if (windows_.empty())
        return;
    auto& data = *windows_.front();
    aiPending_ = false;
    aiHighlight_ = false;
    warning_.clear();
    copyFeedback_.clear();
    data.ai = std::move(block);
    data.reading.reset();
    data.readingSourceMode = -1;
    data.mode = 3;
    data.lastTranslationMode = 3;
    data.scroll = 0;
    RebuildSelection(data);
    Render(data);
    SyncToolbarGlow();
    RefreshToolbar();
}
void Overlay::RaiseOverlayWindows() {
    for (auto& window : windows_)
        if (window->hwnd)
            SetWindowPos(window->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (toolbar_)
        SetWindowPos(toolbar_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (copyButton_ && IsWindowVisible(copyButton_))
        SetWindowPos(copyButton_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}
void Overlay::EnsureKeyboardFocus(HWND fallbackHwnd) {
    HWND target = focusShade_ ? focusShade_ : fallbackHwnd;
    if (!target)
        return;
    HWND fg = GetForegroundWindow();
    const bool ours = fg && (fg == focusShade_ || fg == toolbar_ || fg == copyButton_ ||
                             std::any_of(windows_.begin(), windows_.end(),
                                         [fg](const auto& w) { return w->hwnd == fg; }));
    if (!ours && focusShade_) {
        SetForegroundWindow(focusShade_);
        SetFocus(focusShade_);
        RaiseOverlayWindows();
    } else if (focusShade_ && GetFocus() != focusShade_) {
        SetFocus(focusShade_);
    }
}
bool Overlay::CopySelectedText() {
    const std::wstring text = SelectedText();
    if (text.empty())
        return false;
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    auto memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) {
        warning_ = Tr(L"复制失败，请重试", L"Copy failed, please retry");
        RefreshToolbar();
        return false;
    }
    auto target = GlobalLock(memory);
    bool copied = false;
    if (target) {
        memcpy(target, text.c_str(), bytes);
        GlobalUnlock(memory);
        HWND clipOwner = toolbar_ ? toolbar_ : (copyButton_ ? copyButton_ : OverlayWindow());
        if (OpenClipboard(clipOwner)) {
            if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory))
                copied = true;
            CloseClipboard();
        }
    }
    if (!copied) {
        GlobalFree(memory);
        warning_ = Tr(L"剪贴板忙，请重试", L"Clipboard busy, please retry");
        RefreshToolbar();
        return false;
    }
    warning_.clear();
    copyFeedback_ = Tr(L"已复制选中文字", L"Copied selected text");
    if (toolbar_)
        SetTimer(toolbar_, CopyFeedbackTimerId, 2200, nullptr);
    RefreshToolbar();
    return true;
}
bool Overlay::HandleKeyDown(WPARAM vk) {
    if (vk == VK_ESCAPE) {
        if (!windows_.empty()) {
            auto& data = *windows_.front();
            if (data.drag) {
                CancelDrag(data);
                return true;
            }
            if (data.selection && data.selection->IsPointerDown()) {
                data.selection->CancelDrag();
                if (GetCapture() == data.hwnd)
                    ReleaseCapture();
                Render(data);
                UpdateCopyButton();
                RefreshToolbar();
                return true;
            }
        }
        auto cb = dismissed_;
        if (cb)
            cb();
        return true;
    }
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    if (ctrl && !alt) {
        if (vk == 'C' || vk == 'X') {
            if (HasSelection())
                CopySelectedText();
            return true;
        }
        if (vk == 'A' && !windows_.empty() && !passthrough_ && !noticeActive_) {
            auto& data = *windows_.front();
            if (!data.progressFrame && data.selection && data.selection->SelectAll()) {
                copyFeedback_.clear();
                Render(data);
                UpdateCopyButton();
                RefreshToolbar();
            }
            return true;
        }
    }
    if (shift && !ctrl && !alt && !windows_.empty() && !passthrough_ && !noticeActive_) {
        auto& data = *windows_.front();
        if (!data.progressFrame && data.selection && data.selection->ExtendByKey(vk, true)) {
            copyFeedback_.clear();
            Render(data);
            UpdateCopyButton();
            RefreshToolbar();
            return true;
        }
    }
    return false;
}
void Overlay::HideCopyButton() {
    copyHover_ = false;
    copyPressed_ = false;
    if (copyButton_)
        ShowWindow(copyButton_, SW_HIDE);
}
void Overlay::UpdateCopyButton() {
    if (windows_.empty() || passthrough_ || noticeActive_) {
        HideCopyButton();
        return;
    }
    const auto& data = *windows_.front();
    if (data.progressFrame || data.dragPreview || data.drag || !data.selection ||
        !data.selection->HasSelection() || data.selection->IsPointerDown() || data.selection->IsDragging()) {
        HideCopyButton();
        return;
    }
    const auto clientBounds = data.selection->SelectionClientBounds();
    if (!clientBounds) {
        HideCopyButton();
        return;
    }
    const auto& active = Active(data);
    RECT selScreen{active.screen.left + LONG(std::floor(clientBounds->left)),
                   active.screen.top + LONG(std::floor(clientBounds->top)),
                   active.screen.left + LONG(std::ceil(clientBounds->right)),
                   active.screen.top + LONG(std::ceil(clientBounds->bottom))};
    std::optional<RECT> toolbarRect;
    if (toolbar_ && IsWindowVisible(toolbar_)) {
        RECT tr{};
        if (GetWindowRect(toolbar_, &tr))
            toolbarRect = tr;
    }
    const UINT dpi = data.dpi ? data.dpi : 96;
    const int sp = MulDiv(CopyShadowPad, dpi, 96);
    const RECT workArea = Valid(active.workArea) ? active.workArea : ActiveToolbarWorkArea();
    const RECT cardBounds = PlaceCopyButtonBounds(selScreen, workArea, toolbarRect,
                                                  MulDiv(CopyButtonCardWidth, dpi, 96),
                                                  MulDiv(CopyButtonCardHeight, dpi, 96), MulDiv(8, dpi, 96));
    const RECT bounds{cardBounds.left - sp, cardBounds.top - sp, cardBounds.right + sp, cardBounds.bottom + sp};
    if (!copyButton_) {
        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"SAT.CopyButton";
        wc.lpfnWndProc = CopyButtonProc;
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        RegisterClassW(&wc);
        copyButton_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                      wc.lpszClassName, Tr(L"复制", L"Copy"), WS_POPUP, bounds.left,
                                      bounds.top, Width(bounds), Height(bounds), data.hwnd, nullptr,
                                      wc.hInstance, this);
        if (!copyButton_)
            return;
    } else {
        SetWindowPos(copyButton_, HWND_TOPMOST, bounds.left, bounds.top, Width(bounds), Height(bounds),
                     SWP_NOACTIVATE);
    }
    PaintCopyButton();
    ShowWindow(copyButton_, SW_SHOWNOACTIVATE);
    SetWindowPos(copyButton_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}
void Overlay::PaintCopyButton() {
    if (!copyButton_)
        return;
    RECT wndRect{};
    GetWindowRect(copyButton_, &wndRect);
    const int w = Width(wndRect), h = Height(wndRect);
    if (w <= 0 || h <= 0)
        return;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen);
    if (!dc || !bmp) {
        if (dc)
            DeleteDC(dc);
        if (bmp)
            DeleteObject(bmp);
        return;
    }
    auto previous = SelectObject(dc, bmp);
    try {
        ComPtr<ID2D1Factory> factory;
        CheckHR(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf()), "overlay");
        ComPtr<ID2D1DCRenderTarget> rt;
        auto props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        CheckHR(factory->CreateDCRenderTarget(&props, &rt), "overlay");
        RECT client{0, 0, w, h};
        CheckHR(rt->BindDC(dc, &client), "overlay");
        ComPtr<IDWriteFactory> writeFactory;
        CheckHR(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                    reinterpret_cast<IUnknown**>(writeFactory.GetAddressOf())),
                "overlay");

        const auto palette = ResolveOverlayPalette();
        const UINT dpi = ActiveToolbarDpi();
        const float scale = dpi / 96.f;
        const float sp = float(MulDiv(CopyShadowPad, dpi, 96));
        const float radius = 6.f * scale;
        const D2D1_RECT_F card = D2D1::RectF(sp, sp, float(w) - sp, float(h) - sp);

        ComPtr<ID2D1SolidColorBrush> brush;
        CheckHR(rt->CreateSolidColorBrush(ToolbarColor(palette.accent), &brush), "overlay");

        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0, 0.f));
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        DrawElevationShadow(rt.Get(), brush.Get(), card, radius, scale, palette.shadowAlpha);
        const D2D1_ROUNDED_RECT outer = D2D1::RoundedRect(card, radius, radius);
        const COLORREF fillCol = copyPressed_ ? palette.accentPressed
                                 : copyHover_ ? palette.accentHover
                                              : palette.accent;
        brush->SetColor(ToolbarColor(fillCol));
        rt->FillRoundedRectangle(outer, brush.Get());

        // Crisp two-sheet copy glyph on the left side of the pill.
        const float iconSize = 11.f * scale;
        const float iconLeft = card.left + 11.f * scale;
        const float iconTop = (card.top + card.bottom - iconSize) * 0.5f;
        const float iconStroke = std::max(1.f, 1.2f * scale);
        brush->SetColor(ToolbarColor(palette.accentLabel));
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(iconLeft + 2.5f * scale, iconTop, iconLeft + iconSize,
                                          iconTop + iconSize - 2.5f * scale),
                              1.5f * scale, 1.5f * scale),
            brush.Get(), iconStroke);
        brush->SetColor(ToolbarColor(fillCol));
        const D2D1_ROUNDED_RECT frontSheet = D2D1::RoundedRect(
            D2D1::RectF(iconLeft, iconTop + 2.5f * scale, iconLeft + iconSize - 2.5f * scale,
                        iconTop + iconSize),
            1.5f * scale, 1.5f * scale);
        rt->FillRoundedRectangle(frontSheet, brush.Get());
        brush->SetColor(ToolbarColor(palette.accentLabel));
        rt->DrawRoundedRectangle(frontSheet, brush.Get(), iconStroke);

        ComPtr<IDWriteTextFormat> textFormat;
        CheckHR(writeFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                               DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                               12.5f * scale, L"zh-CN", &textFormat),
                "overlay");
        CheckHR(textFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER), "overlay");
        CheckHR(textFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER), "overlay");
        CheckHR(textFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP), "overlay");
        const wchar_t* label = Tr(L"复制", L"Copy");
        brush->SetColor(ToolbarColor(palette.accentLabel));
        rt->DrawText(label, UINT32(wcslen(label)), textFormat.Get(),
                     D2D1::RectF(iconLeft + iconSize + 2.f * scale, card.top, card.right - 6.f * scale,
                                 card.bottom),
                     brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

        CheckHR(rt->EndDraw(), "overlay");
        POINT position{wndRect.left, wndRect.top}, origin{};
        SIZE size{w, h};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(copyButton_, nullptr, &position, &size, dc, &origin, 0, &blend, ULW_ALPHA);
    } catch (...) {
    }
    SelectObject(dc, previous);
    DeleteObject(bmp);
    DeleteDC(dc);
}
LRESULT CALLBACK Overlay::CopyButtonProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<Overlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
        self = static_cast<Overlay*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
        return DefWindowProcW(h, m, w, l);
    try {
        switch (m) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            ValidateRect(h, nullptr);
            self->PaintCopyButton();
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE:
            if (!self->copyHover_) {
                self->copyHover_ = true;
                self->PaintCopyButton();
            }
            {
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, h, 0};
                TrackMouseEvent(&track);
            }
            return 0;
        case WM_MOUSELEAVE:
            if (self->copyHover_) {
                self->copyHover_ = false;
                self->PaintCopyButton();
            }
            return 0;
        case WM_LBUTTONDOWN:
            self->copyPressed_ = true;
            SetCapture(h);
            self->PaintCopyButton();
            return 0;
        case WM_LBUTTONUP: {
            RECT r{};
            GetClientRect(h, &r);
            POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            const bool run = self->copyPressed_ && PtInRect(&r, pt) != FALSE;
            self->copyPressed_ = false;
            if (GetCapture() == h)
                ReleaseCapture();
            self->PaintCopyButton();
            if (run)
                self->CopySelectedText();
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (self->copyPressed_) {
                self->copyPressed_ = false;
                self->PaintCopyButton();
            }
            return 0;
        case WM_KEYDOWN:
            if (self->HandleKeyDown(w))
                return 0;
            break;
        case WM_NCDESTROY:
            self->copyButton_ = nullptr;
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            return 0;
        }
    } catch (...) {
    }
    return DefWindowProcW(h, m, w, l);
}
void Overlay::UpdateShadeHole() {
    if (!focusShade_ || windows_.empty())
        return;
    RECT screen{};
    GetWindowRect(focusShade_, &screen);
    const int width = Width(screen), height = Height(screen);
    if (width <= 0 || height <= 0)
        return;
    HRGN region = CreateRectRgn(0, 0, width, height);
    for (const auto& window : windows_) {
        if (window->progressFrame)
            continue;
        const auto& active = Active(*window);
        const bool sharpRect = active.image && window->mode != 2;
        if (!sharpRect && !window->dragPreview && active.opacity >= 1.f)
            continue;
        RECT hole = active.screen;
        OffsetRect(&hole, -screen.left, -screen.top);
        HRGN cut = CreateRectRgn(hole.left, hole.top, hole.right, hole.bottom);
        CombineRgn(region, region, cut, RGN_DIFF);
        DeleteObject(cut);
    }
    SetWindowRgn(focusShade_, region, TRUE);
}
void Overlay::ShowFocusShade() {
    if (windows_.empty() || focusShade_)
        return;
    auto& data = *windows_.front();
    const RECT area = data.block.monitorArea;
    if (!Valid(area))
        return;
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SAT.FocusShade";
    wc.lpfnWndProc = ShadeProc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    focusShade_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName,
                                  Tr(L"聚焦遮罩", L"Focus Shade"), WS_POPUP, area.left, area.top,
                                  Width(area), Height(area), nullptr, nullptr, wc.hInstance, this);
    if (!focusShade_)
        return;
    // Match the ~42% Snipping Tool veil so brightness transitions seamlessly from selection to overlay.
    SetLayeredWindowAttributes(focusShade_, 0, 108, LWA_ALPHA);
    UpdateShadeHole();
    ShowWindow(focusShade_, SW_SHOW);
    RaiseOverlayWindows();
    SetForegroundWindow(focusShade_);
    SetFocus(focusShade_);
}
LRESULT CALLBACK Overlay::ShadeProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<Overlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
        self = static_cast<Overlay*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    switch (m) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        auto dc = BeginPaint(h, &ps);
        RECT r{};
        GetClientRect(h, &r);
        auto black = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(dc, &r, black);
        DeleteObject(black);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_KEYDOWN:
        if (self && self->HandleKeyDown(w))
            return 0;
        break;
    case WM_ACTIVATE:
        if (LOWORD(w) != WA_INACTIVE && self)
            self->RaiseOverlayWindows();
        break;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        SetFocus(h);
        if (self)
            self->RaiseOverlayWindows();
        return 0;
    case WM_NCDESTROY:
        if (self)
            self->focusShade_ = nullptr;
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
LRESULT CALLBACK Overlay::ToolbarProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<Overlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
        self = static_cast<Overlay*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
        return DefWindowProcW(h, m, w, l);
    try {
        if (self->tooltip_ && (m == WM_MOUSEMOVE || m == WM_LBUTTONDOWN || m == WM_LBUTTONUP)) {
            MSG relay{h, m, w, l, static_cast<DWORD>(GetMessageTime()), {GET_X_LPARAM(l), GET_Y_LPARAM(l)}};
            SendMessageW(self->tooltip_, TTM_RELAYEVENT, 0, reinterpret_cast<LPARAM>(&relay));
        }
        switch (m) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            ValidateRect(h, nullptr);
            self->PaintToolbar();
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(h, &pt);
                SetCursor(LoadCursorW(nullptr, self->ToolbarHitTest(pt) >= 0 ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE: {
            if (!self->toolbarStandby_ && self->windows_.empty())
                return 0;
            const int action = self->ToolbarHitTest({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
            if (action != self->hoverAction_) {
                self->hoverAction_ = action;
                self->UpdateToolbarTooltip(action);
                self->PaintToolbar();
            }
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, h, 0};
            TrackMouseEvent(&track);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (self->hoverAction_ != -1) {
                self->hoverAction_ = -1;
                self->UpdateToolbarTooltip(-1);
                self->PaintToolbar();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            if (!self->toolbarStandby_ && self->windows_.empty())
                return 0;
            const int action = self->ToolbarHitTest({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
            if (action >= 0) {
                self->pressedAction_ = action;
                SetCapture(h);
                self->PaintToolbar();
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (!self->toolbarStandby_ && self->windows_.empty()) {
                self->pressedAction_ = -1;
                if (GetCapture() == h)
                    ReleaseCapture();
                return 0;
            }
            const int action = self->ToolbarHitTest({GET_X_LPARAM(l), GET_Y_LPARAM(l)});
            const bool run = action >= 0 && action == self->pressedAction_;
            self->pressedAction_ = -1;
            if (GetCapture() == h)
                ReleaseCapture();
            self->PaintToolbar();
            if (run)
                self->ToolbarAction(action);
            return 0;
        }
        case WM_COMMAND:
            self->ToolbarAction(LOWORD(w));
            return 0;
        case WM_TIMER:
            if (w == CopyFeedbackTimerId) {
                KillTimer(h, CopyFeedbackTimerId);
                if (!self->copyFeedback_.empty()) {
                    self->copyFeedback_.clear();
                    self->RefreshToolbar();
                }
                return 0;
            }
            if (w == GlowAnimTimerId) {
                if (self->toolbarGlowActive_ || self->aiPending_) {
                    self->PaintToolbar();
                } else {
                    KillTimer(h, GlowAnimTimerId);
                }
                return 0;
            }
            break;
        case WM_KEYDOWN:
            if (self->HandleKeyDown(w))
                return 0;
            break;
        case WM_CAPTURECHANGED:
            self->pressedAction_ = -1;
            self->PaintToolbar();
            return 0;
        case WM_CLOSE: {
            auto cb = self->dismissed_;
            if (cb)
                cb();
            return 0;
        }
        case WM_NCDESTROY:
            KillTimer(h, CopyFeedbackTimerId);
            KillTimer(h, GlowAnimTimerId);
            self->toolbarGlowStart_ = 0;
            if (self->tooltip_) {
                DestroyWindow(self->tooltip_);
                self->tooltip_ = nullptr;
            }
            self->tooltipAction_ = -1;
            self->toolbar_ = nullptr;
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            return 0;
        }
    } catch (...) {
        self->aiPending_ = false;
        self->aiHighlight_ = false;
        self->SyncToolbarGlow();
        self->warning_ = Tr(L"操作未完成，请重试", L"Action failed, please retry");
        self->RefreshToolbar();
    }
    return DefWindowProcW(h, m, w, l);
}
void Overlay::ShowContinuousBadge(RECT anchor, const Monitor& monitor, const std::wstring& text,
                                  std::function<void()> dismissed, const Settings& settings,
                                  std::function<void()> reselect) {
    toolbarStandby_ = true;
    toolbarBusy_ = true;
    toolbarGlowActive_ = false;
    toolbarGlowStart_ = 0;
    toolbarAnchor_ = anchor;
    toolbarWorkArea_ = WorkAreaForAnchor(anchor, monitor);
    toolbarDpi_ = monitor.dpi;
    toolbarSettings_ = settings;
    noticeActive_ = true;
    noticeText_ = text;
    passthrough_ = true;
    dismissed_ = std::move(dismissed);
    if (reselect)
        reselect_ = std::move(reselect);
    hoverAction_ = -1;
    pressedAction_ = -1;
    ShowToolbar();
}
void Overlay::CloseContinuousBadge() {
    if (!toolbarStandby_)
        return;
    toolbarStandby_ = false;
    toolbarBusy_ = false;
    toolbarGlowActive_ = false;
    toolbarGlowStart_ = 0;
    noticeActive_ = false;
    noticeText_.clear();
    toolbarAnchor_ = {};
    toolbarWorkArea_ = {};
    if (tooltip_) {
        DestroyWindow(tooltip_);
        tooltip_ = nullptr;
    }
    tooltipAction_ = -1;
    if (toolbar_) {
        DestroyWindow(toolbar_);
        toolbar_ = nullptr;
    }
}
bool Overlay::IsControlPoint(POINT screenPt) const {
    auto hits = [screenPt](HWND hwnd, int insetX = 0, int insetTop = 0, int insetBottom = 0) {
        if (!hwnd || !IsWindowVisible(hwnd))
            return false;
        RECT r{};
        if (!GetWindowRect(hwnd, &r))
            return false;
        r.left += insetX;
        r.right -= insetX;
        r.top += insetTop;
        r.bottom -= insetBottom;
        return PtInRect(&r, screenPt) != FALSE;
    };
    const UINT dpi = ActiveToolbarDpi();
    if (hits(toolbar_, MulDiv(ShadowPadX, dpi, 96), MulDiv(ShadowPadTop, dpi, 96),
             MulDiv(ShadowPadBottom, dpi, 96)) ||
        hits(copyButton_, MulDiv(CopyShadowPad, dpi, 96), MulDiv(CopyShadowPad, dpi, 96),
             MulDiv(CopyShadowPad, dpi, 96)))
        return true;
    for (const auto& w : windows_) {
        if (!w->progressFrame && !(GetWindowLongPtrW(w->hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) &&
            hits(w->hwnd))
            return true;
    }
    return false;
}
} // namespace sat
