#pragma once
#include "model.h"
#include "motion.h"
#include <memory>
#include <unordered_map>

namespace tmgr {

struct RegNode {
    HKEY root{};
    Str subPath;
    Str name;
    int depth = 0;
    bool hasChildren = false;
    bool expanded = false;
    bool loaded = false;
    RegNode* parent{};
    std::vector<std::unique_ptr<RegNode>> children;

    Str fullPath() const;
};

struct RegValueItem {
    Str name;
    DWORD type = REG_SZ;
    std::vector<BYTE> data;
    bool isDefault = false;
    bool isSet = true;
    Str typeLabel;
    Str displayData;
};

// Pure helpers (also exercised by self-test).
Str rootNameOf(HKEY root);
bool parseRegistryPath(const Str& input, HKEY& outRoot, Str& outSubPath);
Str formatRegType(DWORD type);
Str formatRegData(DWORD type, const std::vector<BYTE>& data, bool isSet);
Str serializeRegKeyPreview(HKEY root, const Str& subPath, const std::vector<RegValueItem>& values);
bool isHighRiskRegistryPath(HKEY root, const Str& subPath);

struct RegistryView {
    struct ColorsPalette {
        COLORREF bg, panel, fg, muted, dim, line, hover, selected, nav, blue, accent, edit, scroll, green;
        bool dark{};
    };

    RegistryView();
    void ensureInitialized();

    // Navigation & data operations
    bool navigateTo(const Str& path);
    void goParent();
    void refreshCurrent();
    void setFilter(const Str& query);
    Str currentFullPath() const;
    const RegNode* currentNode() const { return selectedNode; }
    const RegValueItem* currentValue() const;

    // CRUD & utilities (all show native dialogs / confirmations as needed)
    Result createSubKeyInteractive(HWND owner);
    Result renameSubKeyInteractive(HWND owner);
    Result deleteSubKeyInteractive(HWND owner);
    Result createValueInteractive(HWND owner, DWORD type);
    Result editSelectedValueInteractive(HWND owner);
    Result renameSelectedValueInteractive(HWND owner);
    Result deleteSelectedValueInteractive(HWND owner);
    Result exportCurrentKey(HWND owner);
    Result openInSystemRegedit(HWND owner);

    // Rendering & interaction
    void draw(HDC dc, RECT area, UINT dpi, const ColorsPalette& pal, HFONT regular, HFONT bold, HFONT caption,
              HFONT symbol, HFONT tinySymbol, POINT mouse, bool animate = true);
    bool step(double dt, POINT mouse, RECT area, UINT dpi);

    // Returns desired cursor (IDC_SIZEWE / IDC_ARROW)
    bool overAnyDivider(POINT pt, RECT area, UINT dpi) const;
    int dividerX(RECT area, UINT dpi) const;
    RECT pathEditRect(RECT area, UINT dpi) const;

    // Input handlers: return true if event was handled
    bool click(HWND owner, POINT pt, RECT area, UINT dpi, bool twice, bool& startedDrag, bool& wantBookmarks,
               bool& wantJumpPath, bool& wantRefresh);
    void dragMove(POINT pt, RECT area, UINT dpi);
    void endDrag();
    bool isDragging() const { return dragMode != DragNone; }
    void wheel(POINT pt, double steps, RECT area, UINT dpi);
    bool key(HWND owner, int vk);

    // Context menu target inspection: 0 = none, 1 = tree pane, 2 = values pane
    int contextPaneAt(POINT pt, RECT area, UINT dpi);

    // Bookmarks catalog
    struct Bookmark {
        const wchar_t* label;
        const wchar_t* path;
    };
    static const std::vector<Bookmark>& bookmarks();

    bool treeFocused = true;
    Str statusMessage;
    Str filter;
    Str savedPath;

    int splitWidthDip() const { return int(std::lround(splitDip)); }
    int col0WidthDip() const { return int(std::lround(col0Dip)); }
    int col1WidthDip() const { return int(std::lround(col1Dip)); }
    void setSavedLayout(int split, int c0, int c1, const Str& path);

  private:
    enum DragMode { DragNone, DragSplit, DragCol0, DragCol1, DragTreeBar, DragValBar };

    std::vector<std::unique_ptr<RegNode>> roots;
    std::vector<RegNode*> visibleNodes;
    RegNode* selectedNode{};
    std::vector<RegValueItem> values;
    std::vector<int> filteredIndices;
    int selectedVal = -1;
    bool initialized = false;
    bool accessDenied = false;

    // Layout geometry cache (client coordinates)
    RECT lastArea{};
    RECT addrBar{}, treeRect{}, valHeaderRect{}, valBodyRect{}, statusRect{};
    RECT upBtn{}, refreshBtn{}, bookmarkBtn{}, goBtn{};
    int rowH = 26;
    int valCol0Px = 220, valCol1Px = 128;
    double splitDip = 290.0;
    Spring splitSpring{290.0, 290.0, 0.0, 24.0, 1.0, 0.25, true};
    double col0Dip = 220.0, col1Dip = 124.0;

    // Scrolling & dragging
    int treeScroll = 0, treeScrollMax = 0;
    int valScroll = 0, valScrollMax = 0;
    Spring treeScrollSpring{0.0, 0.0, 0.0, 22.0, 1.0, 0.3, true};
    Spring valScrollSpring{0.0, 0.0, 0.0, 22.0, 1.0, 0.3, true};
    DragMode dragMode = DragNone;
    int dragStart = 0, dragBase = 0, dragOffset = 0, dragRange = 1;

    // Fluent micro-interaction animation state
    float splitHoverT = 0.f;
    float col0HoverT = 0.f, col1HoverT = 0.f;
    float treeBarExpand = 0.f, valBarExpand = 0.f;
    double treeBarAct = 0.0, valBarAct = 0.0;
    Spring treePillY{0.0, 0.0, 0.0, 28.0, 0.85, 0.2, false};
    Spring valPillY{0.0, 0.0, 0.0, 28.0, 0.85, 0.2, false};
    std::unordered_map<int, float> treeHover;
    std::unordered_map<int, float> valHover;
    float btnHover[4]{};

    void loadChildren(RegNode& node);
    void rebuildVisible();
    void loadValues();
    void applyFilter();
    void selectNode(RegNode* node, bool ensure = true);
    void toggleNode(RegNode* node);
    int indexOfNode(const RegNode* node) const;
    void computeLayout(RECT area, UINT dpi);
    int clampSplitDip(double d, RECT area, UINT dpi) const;
    RECT treeBarThumb(UINT dpi) const;
    RECT valBarThumb(UINT dpi) const;
    void ensureTreeVisible(int idx);
    void ensureValVisible(int idx);
};

} // namespace tmgr
