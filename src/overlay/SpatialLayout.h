#pragma once
#include "Overlay.h"
#include "capture/TextDetection.h"
#include <d2d1.h>
#include <functional>
#include <stop_token>
#include <vector>
namespace sat {
struct PrecomputedCoverEntry {
    RECT padded{};
    RECT source{};
    COLORREF surfaceRef{};
    COLORREF glyphColor{};
    bool hasGlyphColor{};
    bool isColumn{};
    bool tiltedObb{};
    TextHaloKind haloKind{TextHaloKind::None};
    int grow{};
    size_t lineCount{};
    std::vector<unsigned char> cover;
};
struct PrecomputedCovers {
    int width{};
    int height{};
    std::vector<PrecomputedCoverEntry> entries;
};
PrecomputedCovers PrecomputeLayoutCovers(const std::vector<TextRegion>& regions,
                                         const std::vector<RECT>& protectedRegions, const Image& image,
                                         const Settings& settings, std::stop_token stop = {});
// Coordinates remain in captured physical pixels; DPI only controls readable font limits.
std::vector<PositionedText> LayoutPositioned(const TranslationResult&, const Image&, const Settings&,
                                             UINT dpi, const PrecomputedCovers* precomputed = nullptr);
D2D1_RECT_F PositionedLocalBox(const PositionedText& item);
D2D1_RECT_F PositionedClipRect(const PositionedText& item);
D2D1_POINT_2F PositionedDrawOrigin(const PositionedText& item);
void DrawPositioned(ID2D1RenderTarget* target, const std::vector<PositionedText>& items, const Image* image,
                    COLORREF textColor, const Settings& settings, UINT dpi, bool diagnostics = false,
                    const std::function<void(ID2D1RenderTarget*)>& drawBehindText = {});
} // namespace sat
namespace sat {
COLORREF ReadableTextColor(COLORREF preferred, COLORREF background, bool preservePolarity = false);
}
