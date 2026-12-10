#include "Selection.h"
#include "common/I18n.h"
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>
namespace sat {
namespace {
RECT DeflateSafe(RECT r, int pad) {
    return {r.left + pad, r.top + pad, r.right - pad, r.bottom - pad};
}
bool SystemUsesLightTheme() {
    DWORD value = 1;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS) {
        return value != 0;
    }
    return true;
}
float RoundedRectSdf(float px, float py, float left, float top, float right, float bottom, float radius) {
    const float cx = (left + right) * 0.5f;
    const float cy = (top + bottom) * 0.5f;
    const float hx = std::max(0.f, (right - left) * 0.5f - radius);
    const float hy = std::max(0.f, (bottom - top) * 0.5f - radius);
    const float dx = std::max(0.f, std::abs(px - cx) - hx);
    const float dy = std::max(0.f, std::abs(py - cy) - hy);
    return std::sqrt(dx * dx + dy * dy) - radius;
}
void PremultiplyTextIntoAlpha(unsigned char* bgra, int w, int h, int x0, int y0, int x1, int y1,
                              COLORREF fillCol) {
    // GDI DrawText clears alpha to 0 on DIB pixels it touches; restore solid alpha on card interior.
    const int left = std::max(0, x0), top = std::max(0, y0);
    const int right = std::min(w, x1), bottom = std::min(h, y1);
    (void)fillCol;
    for (int y = top; y < bottom; ++y) {
        unsigned char* row = bgra + static_cast<size_t>(y) * w * 4;
        for (int x = left; x < right; ++x) {
            row[x * 4 + 3] = 255;
        }
    }
}
} // namespace

bool Selection::Surface::Create(HDC refDc, int w, int h) {
    Reset();
    if (!refDc || w <= 0 || h <= 0)
        return false;
    dc = CreateCompatibleDC(refDc);
    if (!dc)
        return false;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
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
    width = w;
    height = h;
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
    width = 0;
    height = 0;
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
                            Tr(L"拖动选择截图翻译区域 · Esc 取消", L"Drag to select screenshot area · Esc to cancel"),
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
    return std::max(8, MulDiv(10, monitor_.dpi, 96));
}

RECT Selection::ExpandClamped(RECT r, int pad) const {
    const LONG maxW = width_ > 0 ? width_ : Width(monitor_.rect);
    const LONG maxH = height_ > 0 ? height_ : Height(monitor_.rect);
    return {std::max<LONG>(0, r.left - pad), std::max<LONG>(0, r.top - pad),
            std::min<LONG>(maxW, r.right + pad), std::min<LONG>(maxH, r.bottom + pad)};
}

RECT Selection::SizeBadgeRect(RECT sel) const {
    if (!Valid(sel) || Width(sel) < 8 || Height(sel) < 8)
        return {};
    const int dpi = monitor_.dpi ? int(monitor_.dpi) : 96;
    const int bw = MulDiv(92, dpi, 96);
    const int bh = MulDiv(24, dpi, 96);
    const int gap = MulDiv(8, dpi, 96);
    int left = sel.left;
    int top = sel.top - bh - gap;
    if (top < gap)
        top = sel.top + gap;
    if (left + bw > width_ - gap)
        left = std::max(gap, width_ - bw - gap);
    return {left, top, std::min(width_, left + bw), std::min(height_, top + bh)};
}

void Selection::BuildHintCard(HDC refDc) {
    hintCard_.Reset();
    hintBounds_ = {};
    if (!refDc || !hintFont_ || hintText_.empty() || width_ <= 0 || height_ <= 0)
        return;

    const int dpi = monitor_.dpi ? int(monitor_.dpi) : 96;
    const float scale = dpi / 96.f;
    const int padX = MulDiv(16, dpi, 96);
    const int cardH = MulDiv(36, dpi, 96);
    const int shadowPad = MulDiv(12, dpi, 96);
    const float radius = 8.f * scale;

    RECT measured{0, 0, std::max(100, width_ - MulDiv(80, dpi, 96)), cardH};
    auto prevFont = SelectObject(back_.dc, hintFont_);
    DrawTextW(back_.dc, hintText_.c_str(), int(hintText_.size()), &measured,
              DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
    SelectObject(back_.dc, prevFont);

    const int cardW = std::min(width_ - MulDiv(32, dpi, 96), Width(measured) + padX * 2);
    if (cardW <= 0)
        return;
    const int surfW = cardW + shadowPad * 2;
    const int surfH = cardH + shadowPad * 2;
    if (!hintCard_.Create(refDc, surfW, surfH))
        return;

    const COLORREF surfCol = lightTheme_ ? RGB(251, 251, 251) : RGB(44, 44, 44);
    const COLORREF borderCol = lightTheme_ ? RGB(214, 214, 214) : RGB(76, 76, 76);
    const COLORREF textCol = lightTheme_ ? RGB(27, 27, 27) : RGB(244, 244, 244);
    const float shadowPeak = lightTheme_ ? 0.16f : 0.34f;
    const float shadowOffsetY = 3.f * scale;
    const float shadowBlur = 8.f * scale;

    const float cLeft = float(shadowPad);
    const float cTop = float(shadowPad);
    const float cRight = float(shadowPad + cardW);
    const float cBottom = float(shadowPad + cardH);

    auto* px = static_cast<unsigned char*>(hintCard_.bits);
    for (int y = 0; y < surfH; ++y) {
        for (int x = 0; x < surfW; ++x) {
            const float fx = float(x) + 0.5f;
            const float fy = float(y) + 0.5f;
            const float d = RoundedRectSdf(fx, fy, cLeft, cTop, cRight, cBottom, radius);
            float outR = 0.f, outG = 0.f, outB = 0.f, outA = 0.f;
            if (d <= 0.5f) {
                const float cov = std::clamp(0.5f - d, 0.f, 1.f);
                const float borderMix = (d > -1.25f) ? std::clamp((d + 1.25f) / 1.25f, 0.f, 1.f) : 0.f;
                const float r = GetRValue(surfCol) * (1.f - borderMix) + GetRValue(borderCol) * borderMix;
                const float g = GetGValue(surfCol) * (1.f - borderMix) + GetGValue(borderCol) * borderMix;
                const float b = GetBValue(surfCol) * (1.f - borderMix) + GetBValue(borderCol) * borderMix;
                outA = cov * 0.96f;
                outR = r * outA;
                outG = g * outA;
                outB = b * outA;
            } else {
                const float sd =
                    RoundedRectSdf(fx, fy - shadowOffsetY, cLeft, cTop, cRight, cBottom, radius);
                if (sd > -1.f && sd < shadowBlur) {
                    const float t = std::clamp(1.f - std::max(0.f, sd) / shadowBlur, 0.f, 1.f);
                    outA = shadowPeak * t * t;
                }
            }
            const size_t idx = (static_cast<size_t>(y) * surfW + x) * 4;
            px[idx + 0] = static_cast<unsigned char>(std::clamp(outB, 0.f, 255.f));
            px[idx + 1] = static_cast<unsigned char>(std::clamp(outG, 0.f, 255.f));
            px[idx + 2] = static_cast<unsigned char>(std::clamp(outR, 0.f, 255.f));
            px[idx + 3] = static_cast<unsigned char>(std::clamp(outA * 255.f, 0.f, 255.f));
        }
    }

    auto oldF = SelectObject(hintCard_.dc, hintFont_);
    SetBkMode(hintCard_.dc, TRANSPARENT);
    SetTextColor(hintCard_.dc, textCol);
    RECT textRect{shadowPad + padX, shadowPad, shadowPad + cardW - padX, shadowPad + cardH};
    DrawTextW(hintCard_.dc, hintText_.c_str(), int(hintText_.size()), &textRect,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hintCard_.dc, oldF);
    GdiFlush();
    PremultiplyTextIntoAlpha(px, surfW, surfH, shadowPad + int(radius), shadowPad + 2,
                             shadowPad + cardW - int(radius), shadowPad + cardH - 2, surfCol);

    const int destLeft = std::max(0, (width_ - surfW) / 2);
    const int destTop = std::max(0, MulDiv(16, dpi, 96) - shadowPad);
    hintBounds_ = {destLeft, destTop, std::min(width_, destLeft + surfW), std::min(height_, destTop + surfH)};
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
    if (!created) {
        ReleaseDC(hwnd_, windowDc);
        ReleaseSurfaces();
        return;
    }

    lightTheme_ = SystemUsesLightTheme();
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

    // Neutral Windows 11 Snipping Tool veil (~43% dimming) keeps underlying content legible.
    const auto* src = static_cast<const unsigned char*>(bright_.bits);
    auto* dst = static_cast<unsigned char*>(dimmed_.bits);
    const size_t pixelCount = static_cast<size_t>(cw) * static_cast<size_t>(ch);
    for (size_t i = 0; i < pixelCount; ++i) {
        const size_t offset = i * 4;
        dst[offset + 0] = static_cast<unsigned char>((unsigned(src[offset + 0]) * 146u + 127u) / 255u);
        dst[offset + 1] = static_cast<unsigned char>((unsigned(src[offset + 1]) * 146u + 127u) / 255u);
        dst[offset + 2] = static_cast<unsigned char>((unsigned(src[offset + 2]) * 146u + 127u) / 255u);
        dst[offset + 3] = 255;
    }

    const int dpi = monitor_.dpi ? int(monitor_.dpi) : 96;
    penWidth_ = std::max(1, MulDiv(2, dpi, 96));
    darkOutlinePen_ = CreatePen(PS_SOLID, 1, RGB(96, 96, 96));
    LOGBRUSH whiteBrush{BS_SOLID, RGB(255, 255, 255), 0};
    DWORD dashPattern[2]{static_cast<DWORD>(std::max(3, MulDiv(4, dpi, 96))),
                         static_cast<DWORD>(std::max(2, MulDiv(3, dpi, 96)))};
    whiteDashPen_ = ExtCreatePen(PS_GEOMETRIC | PS_USERSTYLE | PS_ENDCAP_FLAT, static_cast<DWORD>(penWidth_),
                                 &whiteBrush, 2, dashPattern);
    handleBorderPen_ = CreatePen(PS_SOLID, 1, RGB(152, 152, 152));
    handleFillBrush_ = CreateSolidBrush(RGB(255, 255, 255));
    hintFont_ = CreateFontW(-MulDiv(13, dpi, 96), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    badgeFont_ = CreateFontW(-MulDiv(11, dpi, 96), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    if (!darkOutlinePen_ || !whiteDashPen_ || !handleBorderPen_ || !handleFillBrush_ || !hintFont_ ||
        !badgeFont_) {
        ReleaseDC(hwnd_, windowDc);
        ReleaseSurfaces();
        return;
    }

    hintText_ = Tr(L"拖动选择截图翻译区域 · 松开鼠标开始翻译 · 按 Esc 或右键取消",
                   L"Drag to select screenshot area · Release to translate · Press Esc or right-click to cancel");
    BuildHintCard(windowDc);
    ReleaseDC(hwnd_, windowDc);
    surfacesReady_ = true;
}

void Selection::ReleaseSurfaces() {
    auto drop = [](auto& obj) {
        if (obj) {
            DeleteObject(obj);
            obj = nullptr;
        }
    };
    drop(darkOutlinePen_);
    drop(whiteDashPen_);
    drop(handleBorderPen_);
    drop(handleFillBrush_);
    drop(hintFont_);
    drop(badgeFont_);
    hintCard_.Reset();
    back_.Reset();
    dimmed_.Reset();
    bright_.Reset();
    width_ = 0;
    height_ = 0;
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
    auto addRect = [&](RECT r) {
        if (!Valid(r))
            return;
        if (HRGN part = CreateRectRgnIndirect(&r)) {
            if (!dirty) {
                dirty = part;
            } else {
                CombineRgn(dirty, dirty, part, RGN_OR);
                DeleteObject(part);
            }
        }
    };
    if (oldValid) {
        addRect(ExpandClamped(oldRect, pad));
        addRect(ExpandClamped(SizeBadgeRect(oldRect), 2));
    }
    if (newValid) {
        addRect(ExpandClamped(newRect, pad));
        addRect(ExpandClamped(SizeBadgeRect(newRect), 2));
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
            // Keep interior badge areas in the dirty region so embedded badges never smear.
            const RECT oldBadge = ExpandClamped(SizeBadgeRect(oldRect), 2);
            const RECT newBadge = ExpandClamped(SizeBadgeRect(newRect), 2);
            if (HRGN core = CreateRectRgnIndirect(&unchanged)) {
                CombineRgn(dirty, dirty, core, RGN_DIFF);
                DeleteObject(core);
            }
            addRect(oldBadge);
            addRect(newBadge);
        }
    }
    InvalidateRgn(hwnd_, dirty, FALSE);
    DeleteObject(dirty);
}

void Selection::DrawSelectionChrome(HDC dc, RECT sel) {
    if (!Valid(sel))
        return;
    const int dpi = monitor_.dpi ? int(monitor_.dpi) : 96;
    auto oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    // Subtle dark hairline backing keeps the white Snipping Tool dashes crisp on bright white pages.
    auto oldPen = SelectObject(dc, darkOutlinePen_);
    Rectangle(dc, sel.left - 1, sel.top - 1, sel.right + 1, sel.bottom + 1);
    SelectObject(dc, whiteDashPen_);
    Rectangle(dc, sel.left, sel.top, sel.right, sel.bottom);

    // Windows 11 Snipping Tool 8 white rounded grab handles (4 L-corners + 4 midpoint bars).
    const int w = Width(sel), h = Height(sel);
    const int thick = std::max(3, MulDiv(4, dpi, 96));
    const int cornerLen = std::min(std::max(8, MulDiv(13, dpi, 96)), std::max(4, std::min(w, h) / 2));
    const int edgeLen = std::min(std::max(10, MulDiv(16, dpi, 96)), std::max(6, std::min(w, h) / 3));
    const int out = std::max(1, thick / 2);
    const int rad = std::max(2, MulDiv(3, dpi, 96));

    SelectObject(dc, handleBorderPen_);
    SelectObject(dc, handleFillBrush_);

    auto pill = [&](int l, int t, int r, int b) {
        RoundRect(dc, l, t, r, b, rad, rad);
    };
    auto drawCorner = [&](int cx, int cy, int dx, int dy) {
        // Horizontal arm + vertical arm joined smoothly with solid white interior.
        const int hl = dx > 0 ? cx - out : cx + out - cornerLen;
        const int hr = dx > 0 ? cx - out + cornerLen : cx + out;
        const int ht = dy > 0 ? cy - out : cy + out - thick;
        const int hb = dy > 0 ? cy - out + thick : cy + out;
        const int vl = dx > 0 ? cx - out : cx + out - thick;
        const int vr = dx > 0 ? cx - out + thick : cx + out;
        const int vt = dy > 0 ? cy - out : cy + out - cornerLen;
        const int vb = dy > 0 ? cy - out + cornerLen : cy + out;
        pill(hl, ht, hr, hb);
        pill(vl, vt, vr, vb);
        // Clean interior merge so the inner corner seam stays pure white.
        RECT joinH{hl + 1, ht + 1, hr - 1, hb - 1};
        RECT joinV{vl + 1, vt + 1, vr - 1, vb - 1};
        FillRect(dc, &joinH, handleFillBrush_);
        FillRect(dc, &joinV, handleFillBrush_);
    };

    if (w >= 10 && h >= 10) {
        drawCorner(sel.left, sel.top, +1, +1);
        drawCorner(sel.right, sel.top, -1, +1);
        drawCorner(sel.left, sel.bottom, +1, -1);
        drawCorner(sel.right, sel.bottom, -1, -1);
    }
    const int midThreshold = MulDiv(54, dpi, 96);
    if (w >= midThreshold) {
        const int mx = (sel.left + sel.right) / 2;
        pill(mx - edgeLen / 2, sel.top - out, mx + edgeLen / 2, sel.top - out + thick);
        pill(mx - edgeLen / 2, sel.bottom + out - thick, mx + edgeLen / 2, sel.bottom + out);
    }
    if (h >= midThreshold) {
        const int my = (sel.top + sel.bottom) / 2;
        pill(sel.left - out, my - edgeLen / 2, sel.left - out + thick, my + edgeLen / 2);
        pill(sel.right + out - thick, my - edgeLen / 2, sel.right + out, my + edgeLen / 2);
    }

    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
}

void Selection::DrawSizeBadge(HDC dc, RECT sel) {
    const RECT badge = SizeBadgeRect(sel);
    if (!Valid(badge))
        return;
    const int dpi = monitor_.dpi ? int(monitor_.dpi) : 96;
    const int rad = std::max(4, MulDiv(6, dpi, 96));
    const COLORREF bgCol = lightTheme_ ? RGB(251, 251, 251) : RGB(44, 44, 44);
    const COLORREF borderCol = lightTheme_ ? RGB(214, 214, 214) : RGB(78, 78, 78);
    const COLORREF fgCol = lightTheme_ ? RGB(27, 27, 27) : RGB(242, 242, 242);

    HBRUSH fill = CreateSolidBrush(bgCol);
    HPEN border = CreatePen(PS_SOLID, 1, borderCol);
    auto oldBrush = SelectObject(dc, fill);
    auto oldPen = SelectObject(dc, border);
    RoundRect(dc, badge.left, badge.top, badge.right, badge.bottom, rad, rad);
    SelectObject(dc, oldPen);
    SelectObject(dc, oldBrush);
    DeleteObject(fill);
    DeleteObject(border);

    wchar_t label[48]{};
    swprintf_s(label, L"%d \u00D7 %d", Width(sel), Height(sel));
    auto oldFont = SelectObject(dc, badgeFont_);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, fgCol);
    RECT tr = badge;
    DrawTextW(dc, label, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, oldFont);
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
                DrawSelectionChrome(back_.dc, sel);
            }
            const RECT badge = SizeBadgeRect(sel);
            if (Valid(badge) && IntersectRect(&dummy, &rc, &badge)) {
                clipToDirty();
                DrawSizeBadge(back_.dc, sel);
            }
        }
    }

    RECT hintHit{};
    if (hintCard_.dc && Valid(hintBounds_) && IntersectRect(&hintHit, &rc, &hintBounds_)) {
        clipToDirty();
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        AlphaBlend(back_.dc, hintBounds_.left, hintBounds_.top, Width(hintBounds_), Height(hintBounds_),
                   hintCard_.dc, 0, 0, hintCard_.width, hintCard_.height, blend);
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
