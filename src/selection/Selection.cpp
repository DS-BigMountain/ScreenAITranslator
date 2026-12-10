#include "Selection.h"
#include "common/I18n.h"
#include <windowsx.h>
#include <algorithm>
#include <cstring>
#include <vector>
namespace sat {
namespace {
RECT DeflateSafe(RECT r, int pad) {
    return {r.left + pad, r.top + pad, r.right - pad, r.bottom - pad};
}
} // namespace

bool Selection::Surface::Create(HDC refDc, int width, int height) {
    Reset();
    if (!refDc || width <= 0 || height <= 0)
        return false;
    dc = CreateCompatibleDC(refDc);
    if (!dc)
        return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    bitmap = CreateDIBSection(refDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits) {
        Reset();
        return false;
    }
    oldBitmap = SelectObject(dc, bitmap);
    if (!oldBitmap || oldBitmap == HGDI_ERROR) {
        oldBitmap = nullptr;
        Reset();
        return false;
    }
    return true;
}

void Selection::Surface::Reset() {
    if (dc && oldBitmap) {
        SelectObject(dc, oldBitmap);
        oldBitmap = nullptr;
    }
    if (bitmap) {
        DeleteObject(bitmap);
        bitmap = nullptr;
    }
    if (dc) {
        DeleteDC(dc);
        dc = nullptr;
    }
    bits = nullptr;
}

Selection::~Selection() {
    Close();
}

void Selection::Close() {
    done_ = {};
    dragging_ = false;
    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    ReleaseSurfaces();
    image_.reset();
}

void Selection::Show(const Monitor& m, std::shared_ptr<Image> image,
                     std::function<void(std::optional<RECT>)> done) {
    Close();
    monitor_ = m;
    image_ = std::move(image);
    done_ = std::move(done);
    dragging_ = false;
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SAT.Selection";
    wc.lpfnWndProc = Proc;
    wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    RegisterClassW(&wc);
    hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName,
                            Tr(L"拖动选择翻译区域 · Esc 取消", L"Drag to select region · Esc to cancel"),
                            WS_POPUP, m.rect.left, m.rect.top, Width(m.rect),
                            Height(m.rect), nullptr, nullptr, wc.hInstance, this);
    if (!hwnd_)
        throw AppError("selection", TrU8("无法创建框选窗口", "Failed to create selection window"));
    PrepareSurfaces();
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    UpdateWindow(hwnd_);
}

void Selection::Finish(std::optional<RECT> r) {
    auto callback = std::move(done_);
    done_ = {};
    dragging_ = false;
    ReleaseCapture();
    // Let the controller paint the replacement before removing the frozen selection.
    // Close remains safe if the callback already cancelled this selection.
    try {
        if (callback)
            callback(r);
    } catch (...) {
        Close();
        throw;
    }
    Close();
}

RECT Selection::SelectionRect() const {
    return {std::min(start_.x, current_.x), std::min(start_.y, current_.y),
            std::max(start_.x, current_.x), std::max(start_.y, current_.y)};
}

int Selection::BorderPad() const {
    return penWidth_ + 2;
}

RECT Selection::ExpandClamped(RECT r, int pad) const {
    const LONG maxW = width_ > 0 ? width_ : Width(monitor_.rect);
    const LONG maxH = height_ > 0 ? height_ : Height(monitor_.rect);
    return {std::max<LONG>(0, r.left - pad), std::max<LONG>(0, r.top - pad),
            std::min<LONG>(maxW, r.right + pad), std::min<LONG>(maxH, r.bottom + pad)};
}

void Selection::PrepareSurfaces() {
    ReleaseSurfaces();
    if (!hwnd_ || !image_ || image_->width <= 0 || image_->height <= 0)
        return;
    const size_t expectedBytes =
        static_cast<size_t>(image_->width) * static_cast<size_t>(image_->height) * 4;
    if (image_->bgra.size() < expectedBytes)
        return;
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int cw = Width(client), ch = Height(client);
    if (cw <= 0 || ch <= 0)
        return;
    HDC windowDc = GetDC(hwnd_);
    if (!windowDc)
        return;
    const bool created = bright_.Create(windowDc, cw, ch) && dimmed_.Create(windowDc, cw, ch) &&
                         back_.Create(windowDc, cw, ch);
    ReleaseDC(hwnd_, windowDc);
    if (!created) {
        ReleaseSurfaces();
        return;
    }

    width_ = cw;
    height_ = ch;
    if (image_->width == cw && image_->height == ch) {
        std::memcpy(bright_.bits, image_->bgra.data(), expectedBytes);
    } else {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = image_->width;
        bi.bmiHeader.biHeight = -image_->height;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        StretchDIBits(bright_.dc, 0, 0, cw, ch, 0, 0, image_->width, image_->height,
                      image_->bgra.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        GdiFlush();
    }

    // Constant alpha darkening (105 / 255 black) keeps selected pixels at original brightness.
    const auto* src = static_cast<const unsigned char*>(bright_.bits);
    auto* dst = static_cast<unsigned char*>(dimmed_.bits);
    const size_t pixelCount = static_cast<size_t>(cw) * static_cast<size_t>(ch);
    for (size_t i = 0; i < pixelCount; ++i) {
        const size_t offset = i * 4;
        dst[offset + 0] = static_cast<unsigned char>((unsigned(src[offset + 0]) * 150u + 127u) / 255u);
        dst[offset + 1] = static_cast<unsigned char>((unsigned(src[offset + 1]) * 150u + 127u) / 255u);
        dst[offset + 2] = static_cast<unsigned char>((unsigned(src[offset + 2]) * 150u + 127u) / 255u);
        dst[offset + 3] = 255;
    }

    penWidth_ = std::max(1, int(monitor_.dpi / 48));
    borderPen_ = CreatePen(PS_SOLID, penWidth_, RGB(76, 141, 246));
    hintFont_ = CreateFontW(-MulDiv(16, monitor_.dpi, 96), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    if (!borderPen_ || !hintFont_) {
        ReleaseSurfaces();
        return;
    }
    backOldPen_ = SelectObject(back_.dc, borderPen_);
    backOldBrush_ = SelectObject(back_.dc, GetStockObject(NULL_BRUSH));
    backOldFont_ = SelectObject(back_.dc, hintFont_);
    SetBkMode(back_.dc, TRANSPARENT);
    SetTextColor(back_.dc, RGB(255, 255, 255));

    hintText_ = Tr(L"拖动框选 · 松开鼠标开始翻译 · Esc 取消",
                   L"Drag to select · Release mouse to translate · Esc to cancel");
    hintRect_ = {24, 24, std::max(24, width_ - 24), 64};
    RECT measured = hintRect_;
    if (Valid(measured) && !hintText_.empty()) {
        DrawTextW(back_.dc, hintText_.c_str(), int(hintText_.size()), &measured,
                  DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
        measured.left = std::max<LONG>(0, measured.left - 2);
        measured.top = std::max<LONG>(0, measured.top - 2);
        measured.right = std::min<LONG>(hintRect_.right, measured.right + 4);
        measured.bottom = std::min<LONG>(hintRect_.bottom, measured.bottom + 2);
        hintBounds_ = measured;
    } else {
        hintBounds_ = {};
    }
    surfacesReady_ = true;
}

void Selection::ReleaseSurfaces() {
    if (back_.dc) {
        if (backOldPen_) {
            SelectObject(back_.dc, backOldPen_);
            backOldPen_ = nullptr;
        }
        if (backOldBrush_) {
            SelectObject(back_.dc, backOldBrush_);
            backOldBrush_ = nullptr;
        }
        if (backOldFont_) {
            SelectObject(back_.dc, backOldFont_);
            backOldFont_ = nullptr;
        }
    }
    if (borderPen_) {
        DeleteObject(borderPen_);
        borderPen_ = nullptr;
    }
    if (hintFont_) {
        DeleteObject(hintFont_);
        hintFont_ = nullptr;
    }
    back_.Reset();
    dimmed_.Reset();
    bright_.Reset();
    width_ = 0;
    height_ = 0;
    hintRect_ = {};
    hintBounds_ = {};
    hintText_.clear();
    surfacesReady_ = false;
}

void Selection::InvalidateSelectionChange(bool hadOld, RECT oldRect, bool hasNew, RECT newRect) {
    if (!hwnd_)
        return;
    const bool oldValid = hadOld && Valid(oldRect);
    const bool newValid = hasNew && Valid(newRect);
    if (!oldValid && !newValid)
        return;
    if (oldValid && newValid && EqualRect(&oldRect, &newRect))
        return;

    const int pad = BorderPad();
    HRGN dirty{};
    if (oldValid) {
        const RECT outerOld = ExpandClamped(oldRect, pad);
        dirty = CreateRectRgnIndirect(&outerOld);
    }
    if (newValid) {
        const RECT outerNew = ExpandClamped(newRect, pad);
        if (HRGN rgnNew = CreateRectRgnIndirect(&outerNew)) {
            if (!dirty) {
                dirty = rgnNew;
            } else {
                CombineRgn(dirty, dirty, rgnNew, RGN_OR);
                DeleteObject(rgnNew);
            }
        }
    }
    if (!dirty) {
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (oldValid && newValid) {
        const RECT innerOld = DeflateSafe(oldRect, pad);
        const RECT innerNew = DeflateSafe(newRect, pad);
        RECT unchanged{};
        if (Valid(innerOld) && Valid(innerNew) && IntersectRect(&unchanged, &innerOld, &innerNew)) {
            if (HRGN core = CreateRectRgnIndirect(&unchanged)) {
                CombineRgn(dirty, dirty, core, RGN_DIFF);
                DeleteObject(core);
            }
        }
    }
    InvalidateRgn(hwnd_, dirty, FALSE);
    DeleteObject(dirty);
}

void Selection::PaintRect(HDC dc, RECT rc) {
    const RECT client{0, 0, width_, height_};
    if (!IntersectRect(&rc, &rc, &client))
        return;
    const int rw = Width(rc), rh = Height(rc);
    if (rw <= 0 || rh <= 0)
        return;

    BitBlt(back_.dc, rc.left, rc.top, rw, rh, dimmed_.dc, rc.left, rc.top, SRCCOPY);

    bool clipped = false;
    auto clipToDirty = [&] {
        if (!clipped) {
            IntersectClipRect(back_.dc, rc.left, rc.top, rc.right, rc.bottom);
            clipped = true;
        }
    };

    if (dragging_) {
        const RECT sel = SelectionRect();
        RECT bright{};
        if (IntersectRect(&bright, &rc, &sel)) {
            BitBlt(back_.dc, bright.left, bright.top, Width(bright), Height(bright), bright_.dc,
                   bright.left, bright.top, SRCCOPY);
        }
        if (Valid(sel)) {
            const int pad = BorderPad();
            const RECT outer = ExpandClamped(sel, pad);
            const RECT inner = DeflateSafe(sel, pad);
            RECT dummy{};
            const bool insideCleanCore = Valid(inner) && rc.left >= inner.left && rc.top >= inner.top &&
                                         rc.right <= inner.right && rc.bottom <= inner.bottom;
            if (!insideCleanCore && IntersectRect(&dummy, &rc, &outer)) {
                clipToDirty();
                Rectangle(back_.dc, sel.left, sel.top, sel.right, sel.bottom);
            }
        }
    }

    RECT dummy{};
    if (!hintText_.empty() && Valid(hintBounds_) && IntersectRect(&dummy, &rc, &hintBounds_)) {
        clipToDirty();
        RECT hint = hintRect_;
        DrawTextW(back_.dc, hintText_.c_str(), int(hintText_.size()), &hint,
                  DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
    }

    if (clipped)
        SelectClipRgn(back_.dc, nullptr);

    BitBlt(dc, rc.left, rc.top, rw, rh, back_.dc, rc.left, rc.top, SRCCOPY);
}

void Selection::PaintComplexRegion(HDC dc, HRGN rgn, RECT fallback) {
    const DWORD needed = GetRegionData(rgn, 0, nullptr);
    if (needed < sizeof(RGNDATAHEADER)) {
        if (Valid(fallback))
            PaintRect(dc, fallback);
        return;
    }
    alignas(RGNDATA) unsigned char stackBuf[sizeof(RGNDATAHEADER) + 32 * sizeof(RECT)];
    std::vector<unsigned char> heapBuf;
    unsigned char* raw = stackBuf;
    if (needed > sizeof(stackBuf)) {
        heapBuf.resize(needed);
        raw = heapBuf.data();
    }
    auto* data = reinterpret_cast<RGNDATA*>(raw);
    if (GetRegionData(rgn, needed, data) == 0 || data->rdh.nCount == 0 ||
        sizeof(RGNDATAHEADER) + static_cast<size_t>(data->rdh.nCount) * sizeof(RECT) > needed) {
        if (Valid(fallback))
            PaintRect(dc, fallback);
        return;
    }
    const auto* rects = reinterpret_cast<const RECT*>(data->Buffer);
    for (DWORD i = 0; i < data->rdh.nCount; ++i)
        PaintRect(dc, rects[i]);
}

void Selection::Paint() {
    HRGN updateRgn = CreateRectRgn(0, 0, 0, 0);
    const int rgnType = updateRgn ? GetUpdateRgn(hwnd_, updateRgn, FALSE) : ERROR;

    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd_, &ps);
    RECT client{};
    GetClientRect(hwnd_, &client);
    const int cw = Width(client), ch = Height(client);
    if (image_ && cw > 0 && ch > 0) {
        if (!surfacesReady_ || cw != width_ || ch != height_)
            PrepareSurfaces();
        if (surfacesReady_) {
            if (rgnType == COMPLEXREGION && updateRgn) {
                PaintComplexRegion(dc, updateRgn, ps.rcPaint);
            } else if (Valid(ps.rcPaint)) {
                PaintRect(dc, ps.rcPaint);
            }
        }
    }
    EndPaint(hwnd_, &ps);
    if (updateRgn)
        DeleteObject(updateRgn);
}

LRESULT CALLBACK Selection::Proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto self = reinterpret_cast<Selection*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        self = static_cast<Selection*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        self->hwnd_ = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
        return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        self->Paint();
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            self->Finish({});
            return 0;
        }
        break;
    case WM_RBUTTONUP:
    case WM_CLOSE:
        self->Finish({});
        return 0;
    case WM_LBUTTONDOWN: {
        const bool hadOld = self->dragging_;
        const RECT oldRect = hadOld ? self->SelectionRect() : RECT{};
        self->start_ = {std::clamp(GET_X_LPARAM(lp), 0, Width(self->monitor_.rect)),
                        std::clamp(GET_Y_LPARAM(lp), 0, Height(self->monitor_.rect))};
        self->current_ = self->start_;
        self->dragging_ = true;
        SetCapture(h);
        if (hadOld)
            self->InvalidateSelectionChange(true, oldRect, false, {});
        return 0;
    }
    case WM_MOUSEMOVE:
        if (self->dragging_) {
            const POINT next{std::clamp(GET_X_LPARAM(lp), 0, Width(self->monitor_.rect)),
                             std::clamp(GET_Y_LPARAM(lp), 0, Height(self->monitor_.rect))};
            if (next.x == self->current_.x && next.y == self->current_.y)
                return 0;
            const RECT oldRect = self->SelectionRect();
            self->current_ = next;
            const RECT newRect = self->SelectionRect();
            self->InvalidateSelectionChange(true, oldRect, true, newRect);
        }
        return 0;
    case WM_LBUTTONUP:
        if (self->dragging_) {
            const RECT oldRect = self->SelectionRect();
            auto a = self->start_;
            POINT b{std::clamp(GET_X_LPARAM(lp), 0, Width(self->monitor_.rect)),
                    std::clamp(GET_Y_LPARAM(lp), 0, Height(self->monitor_.rect))};
            RECT r{std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)};
            if (Width(r) < 3 || Height(r) < 3) {
                self->dragging_ = false;
                ReleaseCapture();
                self->InvalidateSelectionChange(true, oldRect, false, {});
                return 0;
            }
            OffsetRect(&r, self->monitor_.rect.left, self->monitor_.rect.top);
            self->Finish(r);
        }
        return 0;
    case WM_CAPTURECHANGED:
        if (self->dragging_) {
            const RECT oldRect = self->SelectionRect();
            self->dragging_ = false;
            self->InvalidateSelectionChange(true, oldRect, false, {});
        }
        return 0;
    case WM_DISPLAYCHANGE:
        self->Finish({});
        return 0;
    case WM_NCDESTROY:
        self->ReleaseSurfaces();
        self->hwnd_ = nullptr;
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
} // namespace sat
