#pragma once
#include "common/Types.h"
namespace sat {
class Selection {
    struct Surface {
        HDC dc{};
        HBITMAP bitmap{};
        HGDIOBJ oldBitmap{};
        void* bits{};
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
    int width_{}, height_{};
    int penWidth_{1};
    Surface bright_, dimmed_, back_;
    HPEN borderPen_{};
    HGDIOBJ backOldPen_{};
    HGDIOBJ backOldBrush_{};
    HFONT hintFont_{};
    HGDIOBJ backOldFont_{};
    std::wstring hintText_;
    RECT hintRect_{}, hintBounds_{};
    bool surfacesReady_{};
    std::function<void(std::optional<RECT>)> done_;

    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    RECT SelectionRect() const;
    int BorderPad() const;
    RECT ExpandClamped(RECT r, int pad) const;
    void PrepareSurfaces();
    void ReleaseSurfaces();
    void InvalidateSelectionChange(bool hadOld, RECT oldRect, bool hasNew, RECT newRect);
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
