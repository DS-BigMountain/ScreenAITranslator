#pragma once
#include "Overlay.h"
#include <d2d1.h>
#include <optional>
#include <string>
#include <vector>

namespace sat {

struct TextPos {
    int item{};
    UINT32 offset{};
    auto operator<=>(const TextPos&) const = default;
};

struct TextRange {
    TextPos start{};
    TextPos end{};
    bool empty() const {
        return !(start < end);
    }
    bool operator==(const TextRange&) const = default;
};

struct SelectableItem {
    int groupId{};
    int positionedIndex{-1};
    int columnIndex{-1};
    bool verticalColumn{};
    // True when the underlying glyphs belong to the captured screenshot (Mode 1 original view or
    // Mode 0/3 kept-original tokens) so highlights paint translucently over the image.
    bool overlayOnImage{};
    bool readerParagraph{};
    bool joinNoSeparatorWithPrev{};
    bool paragraphBreakBefore{};
    std::wstring text;
    ComPtr<IDWriteTextLayout> layout;
    // For vertical columns whose DirectWrite layout inserts '\n' between glyphs, maps each logical
    // UTF-16 offset [0..text.size()] to its corresponding layout UTF-16 offset.
    std::vector<UINT32> logicalToLayout;
    D2D1_POINT_2F baseOrigin{};
    D2D1_POINT_2F origin{};
    D2D1_RECT_F baseBounds{};
    D2D1_RECT_F bounds{};
    D2D1_RECT_F clipRect{};
    bool hasClip{};
    OrientedBox obb{};
};

struct HighlightRun {
    std::vector<D2D1_RECT_F> rects;
    D2D1_RECT_F clipRect{};
    bool hasClip{};
    OrientedBox obb{};
    bool overlayOnImage{};
};

struct SelectableDocument {
    std::vector<SelectableItem> items;
    bool verticalPage{};
};

// Build selectable items for each overlay view mode.
SelectableDocument BuildTranslatedSelectableItems(const OverlayBlock& block, const Settings& settings, UINT dpi);
SelectableDocument BuildOriginalSelectableItems(const OverlayBlock& block, const Settings& settings, UINT dpi);
SelectableDocument BuildReaderSelectableItems(const OverlayBlock& block);

// Pure placement geometry for the dynamic floating "Copy" button in screen coordinates.
RECT PlaceCopyButtonBounds(RECT selectionScreenRect, RECT workArea, std::optional<RECT> toolbarRect,
                           int buttonWidth, int buttonHeight, int gap);

// UTF-16 surrogate-safe word boundary detection (English, digits, CJK/Japanese/Korean scripts, punctuation).
std::pair<UINT32, UINT32> WordBoundsAt(const std::wstring& text, UINT32 offset);

class TextSelection {
    struct HitDetail {
        TextPos caret{};
        TextPos charStart{};
        TextPos charEnd{};
    };

    std::vector<SelectableItem> items_;
    bool verticalPage_{};
    std::vector<TextRange> ranges_;
    std::optional<TextPos> anchor_;
    std::optional<TextPos> active_;

    bool pointerDown_{};
    bool dragging_{};
    bool dragShift_{};
    bool dragCtrl_{};
    int dragClickCount_{1};
    bool startedOnText_{};
    D2D1_POINT_2F downPt_{};
    std::optional<TextPos> downPos_;
    std::optional<HitDetail> downDirectHit_;
    std::optional<TextRange> downUnitRange_;
    std::vector<TextRange> preDragRanges_;
    std::vector<TextRange> ctrlShiftBase_;
    std::optional<TextPos> preDragAnchor_;
    std::optional<TextPos> preDragActive_;
    std::optional<TextRange> lastCtrlSingleAdded_;

    bool IsItemVisible(const SelectableItem& item) const;
    D2D1_POINT_2F ToItemLocal(const SelectableItem& item, D2D1_POINT_2F clientPt) const;
    D2D1_POINT_2F FromItemLocal(const SelectableItem& item, D2D1_POINT_2F localPt) const;
    HitDetail HitTestItem(int index, D2D1_POINT_2F clientPt) const;
    std::optional<HitDetail> HitTestDirectDetailed(D2D1_POINT_2F clientPt) const;
    TextRange WordRangeAt(TextPos pos) const;
    TextRange LineRangeAt(TextPos pos) const;
    bool DragTouchesAnyItem(D2D1_POINT_2F a, D2D1_POINT_2F b) const;

public:
    void SetDocument(SelectableDocument doc);
    void SyncScroll(const OverlayBlock& block, int mode, float readerScroll);
    void Clear();
    bool SelectAll();

    bool Empty() const {
        return items_.empty();
    }
    const std::vector<SelectableItem>& Items() const {
        return items_;
    }
    bool HasSelection() const {
        return !ranges_.empty();
    }
    bool IsDragging() const {
        return dragging_;
    }
    bool IsPointerDown() const {
        return pointerDown_;
    }
    const std::vector<TextRange>& Ranges() const {
        return ranges_;
    }
    std::optional<TextPos> Anchor() const {
        return anchor_;
    }
    std::optional<TextPos> Active() const {
        return active_;
    }

    std::optional<TextPos> HitTestDirect(D2D1_POINT_2F clientPt) const;
    std::optional<TextPos> HitTestNearest(D2D1_POINT_2F clientPt) const;

    bool BeginPointer(D2D1_POINT_2F clientPt, bool shift, bool ctrl, int clickCount = 1);
    bool MovePointer(D2D1_POINT_2F clientPt, float dragThreshold = 3.f);
    bool EndPointer(D2D1_POINT_2F clientPt);
    bool CancelDrag();
    bool ExtendByKey(WPARAM vk, bool shift);

    std::wstring SelectedText() const;
    size_t SelectedCharCount() const;
    std::vector<HighlightRun> ComputeHighlights(bool overlayOnImageLayer) const;
    std::optional<D2D1_RECT_F> SelectionClientBounds() const;
};

} // namespace sat
