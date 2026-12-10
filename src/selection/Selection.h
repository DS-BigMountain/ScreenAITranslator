#pragma once
#include "common/Types.h"
namespace sat {
class Selection {
    struct Surface {
        HDC dc{};
        HBITMAP bitmap{};
        HGDIOBJ oldBitmap{};
        void* bits{};
        int width{}, height{};
        Surface() = default;
        Surface(const Surface&) = delete;
        Surface& operator=(const Surface&) = delete;
        bool Create(HDC refDc, int width, int height);
        void Reset();
        ~Surface() {
            Reset();
        }
    };

    HWND hwnd_{};
    Monitor monitor_;
    std::shared_ptr<Image> image_;
    POINT start_{}, current_{};
    bool dragging_{};
    bool lightTheme_{true};
    int width_{}, height_{};
    int penWidth_{1};
    Surface bright_, dimmed_, back_, hintCard_;
    HPEN darkOutlinePen_{};
    HPEN whiteDashPen_{};
    HPEN handleBorderPen_{};
    HBRUSH handleFillBrush_{};
    HFONT hintFont_{};
    HFONT badgeFont_{};
    std::wstring hintText_;
    RECT hintBounds_{};
    bool surfacesReady_{};
    std::function<void(std::optional<RECT>)> done_;

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    RECT SelectionRect() const;
    RECT SizeBadgeRect(RECT sel) const;
    int BorderPad() const;
    RECT ExpandClamped(RECT r, int pad) const;
    void BuildHintCard(HDC refDc);
    void PrepareSurfaces();
    void ReleaseSurfaces();
    void InvalidateSelectionChange(bool hadOld, RECT oldRect, bool hasNew, RECT newRect);
    void DrawSelectionChrome(HDC dc, RECT sel);
    void DrawSizeBadge(HDC dc, RECT sel);
    void PaintRect(HDC dc, RECT rc);
    void PaintComplexRegion(HDC dc, HRGN rgn, RECT fallback);
    void Paint();
    void Finish(std::optional<RECT> rect);

public:
    Selection() = default;
    Selection(const Selection&) = delete;
    Selection& operator=(const Selection&) = delete;
    ~Selection();
    void Show(const Monitor&, std::shared_ptr<Image>, std::function<void(std::optional<RECT>)>);
    void Close();
    HWND Window() const {
        return hwnd_;
    }
};
} // namespace sat
