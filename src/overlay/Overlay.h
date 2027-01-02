#pragma once
#include "common/Platform.h"
#include <dwrite.h>
namespace sat {
struct OverlayPalette {
    bool light{true};
    COLORREF surface{RGB(251, 251, 251)};
    COLORREF header{RGB(243, 243, 243)};
    COLORREF elevated{RGB(240, 240, 240)};
    COLORREF hover{RGB(236, 236, 236)};
    COLORREF pressed{RGB(226, 226, 226)};
    COLORREF border{RGB(216, 216, 216)};
    COLORREF divider{RGB(224, 224, 224)};
    COLORREF accent{RGB(0, 103, 192)};
    COLORREF accentHover{RGB(25, 117, 197)};
    COLORREF accentPressed{RGB(0, 86, 163)};
    COLORREF accentLabel{RGB(255, 255, 255)};
    COLORREF textPrimary{RGB(27, 27, 27)};
    COLORREF textSecondary{RGB(95, 95, 95)};
    COLORREF warningText{RGB(157, 93, 0)};
    COLORREF closeHover{RGB(196, 43, 28)};
    COLORREF closePressed{RGB(178, 39, 25)};
    COLORREF closeHoverLabel{RGB(255, 255, 255)};
    float surfaceAlpha{0.97f};
    float shadowAlpha{0.16f};
};
OverlayPalette ResolveOverlayPalette();
struct EraseRow {
    RECT rect{};
    COLORREF start{}, end{};
    COLORREF top{}, bottom{};
    bool vertical{};
    RECT spread{};
    std::vector<unsigned char> cover{};
};
struct ColumnText {
    RECT rect{};
    ComPtr<IDWriteTextLayout> layout;
    std::wstring text;
    std::wstring layoutText;
};
struct PositionedText {
    RECT rect{}, sourceRect{};
    COLORREF background{};
    float fontSize{}, padding{}, contentHeight{}, lineHeight{}, eraseHeight{}, scroll{};
    float bandHeight{};
    float coreHeight{};
    bool overflow{};
    bool centerAligned{};
    bool bold{};
    float maxOverhang{24.f};
    OrientedBox obb{};
    std::wstring text;
    ComPtr<IDWriteTextLayout> layout;
    std::vector<ColumnText> columnTexts;
    bool suppressed{};
    bool keepOriginal{};
    std::optional<COLORREF> sourceColor;
    std::optional<COLORREF> sourceOutlineColor;
    float sourceOutlineWidth{};
    std::vector<RECT> detectedLines;
    std::vector<EraseRow> eraseLines{};
};
struct OverlayBlock {
    RECT screen{};
    COLORREF background{};
    float opacity{1};
    float fontSize{};
    std::wstring text;
    ComPtr<IDWriteTextLayout> layout;
    RECT viewport{}, closeButton{};
    float contentHeight{};
    std::shared_ptr<const Image> image;
    std::shared_ptr<const TranslationResult> sourceResult;
    std::vector<PositionedText> positioned;
    RECT monitorArea{}, workArea{};
};
struct PrecomputedCovers;
std::vector<OverlayBlock> BuildOverlay(const TranslationResult&, Image roi, RECT screenRoi, const Monitor&,
                                       const Settings&, bool retainSource = true,
                                       const PrecomputedCovers* precomputed = nullptr);
class TextSelection;
class Overlay {
    struct DragState {
        POINT start{};
        RECT region{}, view{};
        bool moved{};
    };
    struct WindowData {
        WindowData();
        ~WindowData();
        Overlay* owner{};
        HWND hwnd{};
        bool pressed{}, closeHover{}, dragPreview{}, progressFrame{};
        OverlayBlock block;
        Settings settings;
        UINT dpi{96};
        float scroll{};
        // 0 = OCR overlay translation, 1 = Original image, 2 = AI Vision translation
        int mode{};
        int lastTranslationMode{};
        std::optional<OverlayBlock> ai;
        std::optional<DragState> drag;
        std::unique_ptr<TextSelection> selection;
        ULONGLONG lastClickTime{};
        POINT lastClickPt{};
        int clickCount{};
    };
    std::vector<std::unique_ptr<WindowData>> windows_;
    std::function<void()> dismissed_;
    std::function<void()> reselect_;
    std::function<void(RECT)> moved_;
    std::function<void()> aiRequest_;
    std::function<void(int, std::string)> languageChanged_;
    HWND toolbar_{};
    HWND tooltip_{};
    int tooltipAction_{-1};
    HWND copyButton_{};
    bool copyHover_{};
    bool copyPressed_{};
    std::wstring copyFeedback_;
    HWND focusShade_{};
    static LRESULT CALLBACK ShadeProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK CopyButtonProc(HWND, UINT, WPARAM, LPARAM);
    void UpdateShadeHole();
    void RaiseOverlayWindows();
    int pressedAction_{-1};
    int hoverAction_{-1};
    bool aiPending_{};
    bool aiHighlight_{};
    bool passthrough_{};
    bool continuousSession_{};
    bool captureExcluded_{true};
    std::wstring warning_;
    std::wstring continuousStatus_;
    bool toolbarStandby_{};
    bool toolbarBusy_{};
    bool toolbarGlowActive_{};
    ULONGLONG toolbarGlowStart_{};
    RECT toolbarAnchor_{};
    RECT toolbarWorkArea_{};
    UINT toolbarDpi_{96};
    Settings toolbarSettings_{};
    bool noticeActive_{};
    std::wstring noticeText_;
    Image noticeBackdrop_;
    Monitor noticeMonitor_{};
    static LRESULT CALLBACK ToolbarProc(HWND, UINT, WPARAM, LPARAM);
    std::wstring ToolbarStatusText() const;
    bool HasToolbarStatusRow() const;
    const std::vector<std::string>* ActiveDetectedLanguages() const;
    UINT ActiveToolbarDpi() const;
    RECT ActiveToolbarAnchor() const;
    RECT ActiveToolbarWorkArea() const;
    const Settings& ActiveToolbarSettings() const;
    bool ToolbarActionEnabled(int action) const;
    void PositionToolbar();
    void RefreshToolbar();
    void ShowToolbar();
    void SyncToolbarGlow();
    void UpdateToolbarTooltip(int action);
    void ToolbarAction(int);
    void ShowLanguageMenu(bool sourceMenu);
    int ToolbarHitTest(POINT clientPt) const;
    void PaintToolbar();
    void RebuildSelection(WindowData&);
    void UpdateCopyButton();
    void HideCopyButton();
    void PaintCopyButton();
    bool CopySelectedText();
    bool HandleKeyDown(WPARAM vk);
    void EnsureKeyboardFocus(HWND fallbackHwnd);
    static LRESULT CALLBACK Proc(HWND, UINT, WPARAM, LPARAM);
    OverlayBlock& Active(WindowData&);
    const OverlayBlock& Active(const WindowData&) const;
    void Render(WindowData&);
    bool DragBorder(const WindowData&, POINT) const;
    void MoveDrag(WindowData&, POINT);
    void CancelDrag(WindowData&);
    void RestoreContents(WindowData&);

public:
    Overlay();
    ~Overlay();
    void Show(const std::vector<OverlayBlock>&, const Settings&, UINT dpi, std::function<void()> dismissed,
              std::function<void()> reselect = {}, std::function<void(RECT)> moved = {},
              bool passthrough = false);
    void BeginContinuousSession(RECT anchor, const Monitor&, const std::wstring& statusText, bool busy,
                                bool glow, std::function<void()> dismissed, const Settings& settings = {},
                                std::function<void()> reselect = {});
    void SetContinuousStatus(const std::wstring& text, bool busy, bool glow);
    void SetContinuousWaiting(const std::wstring& text, bool clearOverlay = true);
    void ShowContinuousResult(const std::vector<OverlayBlock>&, const Settings&, UINT dpi,
                              std::function<void()> dismissed, std::function<void()> reselect = {});
    void ShowContinuousBadge(RECT anchor, const Monitor&, const std::wstring& text,
                             std::function<void()> dismissed, const Settings& settings = {},
                             std::function<void()> reselect = {});
    void CloseContinuousBadge();
    bool IsControlPoint(POINT screenPt) const;
    void Notice(const std::wstring& text, RECT anchor, const Monitor&, std::function<void()> dismissed,
                bool excludeFromCapture = false);
    void SetProgressText(const std::wstring& text);
    void Progress(RECT region, const Monitor&, Image frozen, std::function<void()> dismissed,
                  const Settings& settings = {}, bool continuous = false,
                  std::function<void()> reselect = {});
    bool CaptureExcluded() const {
        return captureExcluded_;
    }
    void Close();
    void SetWarning(const std::wstring& text);
    void SetAiRequest(std::function<void()> request) {
        aiRequest_ = std::move(request);
    }
    void SetLanguageHandler(std::function<void(int, std::string)> handler) {
        languageChanged_ = std::move(handler);
    }
    void ShowAiResult(OverlayBlock block);
    std::shared_ptr<const Image> SourceImage() const;
    void ShowFocusShade();
    size_t Count() const {
        return windows_.size();
    }
    bool Dragging() const;
    bool HasSelection() const;
    std::wstring SelectedText() const;
    bool CopyButtonVisible() const;
    HWND OverlayWindow() const;
    HWND ToolbarWindow() const {
        return toolbar_;
    }
    HWND CopyButtonWindow() const {
        return copyButton_;
    }
    int ActiveMode() const;
};
} // namespace sat
