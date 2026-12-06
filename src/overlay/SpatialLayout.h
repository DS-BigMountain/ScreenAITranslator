#pragma once
#include "Overlay.h"
#include <d2d1.h>
#include <functional>
namespace sat {
// Coordinates remain in captured physical pixels; DPI only controls readable font limits.
std::vector<PositionedText> LayoutPositioned(const TranslationResult&, const Image&, const Settings&,
                                             UINT dpi);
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
