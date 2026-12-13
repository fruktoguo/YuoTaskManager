#include "window.h"
#include <ole2.h>
#include <oleacc.h>
#include <atomic>
#include <new>

#pragma comment(lib, "Oleacc.lib")
#pragma comment(lib, "Oleaut32.lib")
#pragma comment(lib, "Uuid.lib")
#pragma comment(lib, "User32.lib")

namespace tmgr {
namespace {
// The only action is a page request. The receiver validates the page again;
// neither a Command nor a pointer crosses the message boundary.
constexpr UINT pageRequest = WM_APP + 4;

struct Item {
    RECT bounds{}; // client pixels, clipped to the same viewport as the paint code
    LONG role{}, state{};
    Str name, value, shortcut;
    int page = -1;
};

// A display name is not a fallback for a path, command line or session identity.
Str displayName(Str text, const wchar_t* fallback) {
    if (text.empty() || text.size() > 256 || text.find_first_of(L"\\/\"\r\n\t") != Str::npos
        || text.find(L" -") != Str::npos || text.find(L'\0') != Str::npos)
        return fallback;
    return text;
}

bool readable(Field field) {
    switch (field) {
    case Status: case Pid: case CPU: case Memory: case Disk: case Network: case GPU:
    case Architecture: case Priority: case Threads: case Handles: case Working: case Peak:
    case Commit: case CpuTime: case Read: case Written: case PageFaults: case GpuBytes:
    case Parent: case Impact: case NetTotal: return true;
    default: return false;
    }
}

struct View {
    // Simple children use consecutive 1-based IDs; element 0 is CHILDID_SELF.
    std::vector<Item> items;
    LONG focus = -1, selection = -1;

    void add(Item item) {
        RECT clipped{};
        if (!IntersectRect(&clipped, &items.front().bounds, &item.bounds)) return;
        item.bounds = clipped;
        item.state |= items.front().state & STATE_SYSTEM_UNAVAILABLE;
        const auto id = LONG(items.size());
        if (item.state & STATE_SYSTEM_FOCUSED) focus = id;
        if (item.state & STATE_SYSTEM_SELECTED) selection = id;
        items.push_back(std::move(item));
    }

    void controls(const Window& w, HWND focused) {
        // Keep the page IDs first, independent of page-specific buttons and rows.
        for (const Hit& h : w.hits) {
            if (h.cmd < Navigate || h.cmd >= int(Navigate) + PageCount) continue;
            const int page = h.cmd - Navigate;
            LONG state = STATE_SYSTEM_SELECTABLE;
            if (page == w.page()) state |= STATE_SYSTEM_SELECTED;
            if (!h.enabled || w.modal) state |= STATE_SYSTEM_UNAVAILABLE;
            add({h.rect, ROLE_SYSTEM_PAGETAB, state, titles[page], {}, L"Alt+" + std::to_wstring(page + 1), page});
        }
        const int top = w.titleH + w.toolbarH;
        Str title = titles[w.page()];
        if (w.options.rate == 3 && w.page() != Settings) title += L"，已暂停";
        add({{w.side + 1, w.titleH, w.width, top}, ROLE_SYSTEM_TOOLBAR, 0, title + L"，命令栏", {}, L"F5"});
        for (const Hit& h : w.hits) {
            Item item{h.rect, ROLE_SYSTEM_PUSHBUTTON, h.enabled ? 0 : STATE_SYSTEM_UNAVAILABLE};
            if (w.pressed == h.cmd) item.state |= STATE_SYSTEM_PRESSED;
            auto checkbox = [&](const wchar_t* label, bool checked) {
                item.role = ROLE_SYSTEM_CHECKBUTTON;
                item.name = label;
                if (checked) item.state |= STATE_SYSTEM_CHECKED;
            };
            auto combo = [&](const wchar_t* label, const wchar_t* value) {
                item.role = ROLE_SYSTEM_COMBOBOX;
                item.state |= STATE_SYSTEM_HASPOPUP | STATE_SYSTEM_READONLY;
                item.name = label;
                item.value = value;
            };
            // Explicit allowlist. In particular do not export destructive commands,
            // the run dialog, startup/service changes, or the edit control's text.
            switch (h.cmd) {
            case Menu:
                item.name = L"导航窗格";
                item.state |= w.collapsed ? STATE_SYSTEM_COLLAPSED : STATE_SYSTEM_EXPANDED;
                break;
            case Minimize: item.name = L"最小化"; break;
            case Maximize: item.name = IsZoomed(w.hwnd) ? L"还原" : L"最大化"; break;
            case SearchBox:
                if (!(w.grid() || w.page() == Registry) || !IsWindowVisible(w.search)) continue;
                item.name = L"搜索";
                item.role = ROLE_SYSTEM_TEXT;
                item.shortcut = L"Ctrl+F";
                item.state |= STATE_SYSTEM_FOCUSABLE;
                if (w.search == focused) item.state |= STATE_SYSTEM_FOCUSED;
                break;
            case ClearSearch:
                if (!(w.grid() || w.page() == Registry) || w.table.filter.empty()) continue;
                item.name = L"清除搜索"; item.shortcut = L"Esc"; break;
            case More:
                if (w.page() == Settings) continue;
                item.name = L"更多选项";
                item.role = ROLE_SYSTEM_BUTTONMENU;
                item.state |= STATE_SYSTEM_HASPOPUP;
                break;
            case OpenServices:
                if (w.page() != Services) continue;
                item.name = L"打开服务"; break;
            default:
                if (w.page() != Settings) continue;
                item.bounds.top = std::max<LONG>(item.bounds.top, top);
                switch (h.cmd) {
                case QuickInstall:
                    item.name = w.integration.updateAvailable ? L"更新安装" : L"快速安装";
                    break;
                case UninstallApp:
                    item.name = L"卸载";
                    break;
                case OpenInstallDir:
                    item.name = L"打开安装位置";
                    break;
                case ToggleAutostart:
                    checkbox(L"开机自动启动", w.integration.autostart);
                    break;
                case TogglePreferAdmin:
                    checkbox(L"始终以管理员身份运行", w.options.preferAdmin);
                    break;
                case ToggleReplaceTaskMgr:
                    checkbox(L"替换系统任务管理器 (Ctrl+Shift+Esc)", w.integration.replacedTaskMgr);
                    break;
                case DefaultSelect: combo(L"默认开始页", titles[w.options.initial]); break;
                case SpeedSelect: combo(L"实时更新速度", ratesText[w.options.rate]); break;
                case ThemeSelect: combo(L"应用主题", themes[w.options.theme]); break;
                case Topmost: checkbox(L"置于顶层", w.options.top); break;
                case MinimizeOnUse: checkbox(L"使用时最小化", w.options.minOnUse); break;
                case HideOnMinimize: checkbox(L"最小化时隐藏", w.options.hide); break;
                case PromptEco: checkbox(L"在应用效率模式之前询问", w.options.promptEco); break;
                case Grouping: checkbox(L"按类型分组", w.table.grouped); break;
                case AllHistory: checkbox(L"显示所有进程的历史记录", w.table.allHistory); break;
                default: continue;
                }
            }
            add(std::move(item));
        }
    }

    void grid(const Window& w, bool focused) {
        const auto& layout = w.table.layouts[w.page()];
        const RECT viewport{w.side + 1, w.rowTop, w.right, w.bottom};
        if (w.rowH <= 0 || IsRectEmpty(&viewport)) return;
        std::vector<const Column*> columns;
        for (const auto& band : w.bands) {
            if (band.index < 0 || size_t(band.index) >= layout.columns.size()) continue;
            const auto& col = layout.columns[band.index];
            RECT box{std::max<LONG>(viewport.left, band.x), w.headerTop,
                     std::min<LONG>(viewport.right, band.x + band.width), w.rowTop};
            if (!col.visible || IsRectEmpty(&box)) continue;
            Str value;
            if (hasResources(w.page()) && resource(col.id) && w.table.frame.snapshot) {
                const auto& s = *w.table.frame.snapshot;
                const double usage[] = {s.cpu, s.memory, s.disk, s.net, s.gpu};
                const double n = usage[col.id - CPU];
                value = n < 0 ? L"—" : amount(n, 0) + L"%";
            }
            if (col.id == layout.sort) {
                if (!value.empty()) value += L"，";
                value += layout.descending ? L"降序" : L"升序";
            }
            add({box, ROLE_SYSTEM_COLUMNHEADER, 0, col.label, std::move(value)});
            if (readable(col.id)) columns.push_back(&col);
        }
        if (w.table.rows.empty() && !w.table.empty.empty()) {
            add({viewport, ROLE_SYSTEM_STATICTEXT, 0, w.table.filter.empty() ? L"暂无数据" : L"找不到匹配项"});
            return;
        }
        const int scroll = std::max(0, layout.scroll);
        int y = w.rowTop - scroll % w.rowH;
        for (size_t i = scroll / w.rowH; i < w.table.rows.size() && y < w.bottom; ++i, y += w.rowH) {
            const auto& row = w.table.rows[i];
            RECT bounds{viewport.left, std::max(y, w.rowTop), viewport.right, std::min(y + w.rowH, w.bottom)};
            if (row.kind == Section) {
                add({bounds, ROLE_SYSTEM_GROUPING, 0, row.cell(Name)});
                continue;
            }
            Item item{bounds, ROLE_SYSTEM_ROW, STATE_SYSTEM_SELECTABLE | STATE_SYSTEM_FOCUSABLE};
            item.name = row.kind == UserSession ? L"用户会话" : displayName(row.cell(Name), L"项目");
            if (row.kind == UserSession && row.count) item.name += L" (" + std::to_wstring(row.count) + L")";
            if (!layout.selection.empty() && layout.selection == row.key) {
                item.state |= STATE_SYSTEM_SELECTED;
                if (focused) item.state |= STATE_SYSTEM_FOCUSED;
            }
            if (row.count) {
                item.state |= row.expanded ? STATE_SYSTEM_EXPANDED : STATE_SYSTEM_COLLAPSED;
                item.shortcut = row.expanded ? L"Left" : L"Right";
            }
            for (const auto* col : columns) {
                const auto cell = row.cell(col->id);
                if (cell.empty()) continue;
                if (!item.value.empty()) item.value += L"，";
                item.value += col->label;
                item.value += L" ";
                item.value += cell;
            }
            add(std::move(item));
        }
    }

    void devices(const Window& w, bool focused) {
        const auto& hw = w.table.frame.hardware;
        const int selected = w.perf.selected;
        if (!hw || selected < 0 || size_t(selected) >= hw->devices.size()) return;
        RECT area{w.side + 1, w.titleH + w.toolbarH, w.width, w.height};
        const auto& current = hw->devices[selected];
        if (!w.perf.summary) {
            const int divider = w.perf.dividerX(area, w.dpi);
            RECT list{area.left, area.top + w.px(6), divider - 1, area.bottom - w.px(6)};
            const int step = w.px(74);
            if (step <= 0 || IsRectEmpty(&list)) return;
            if (hw->devices.size() * step > size_t(list.bottom - list.top)) list.right -= w.px(8);
            // PerformanceView keeps its pixel scroll private. Its hit calculation
            // on a throwaway copy is local arithmetic, never input to the real view.
            auto indexAt = [&](int y) {
                auto copy = w.perf;
                return copy.click({list.left, y}, *hw) ? copy.selected : -1;
            };
            int index = indexAt(list.top);
            if (index >= 0) {
                // The topmost row can be partially clipped. All later rows have
                // the fixed draw() stride, up to the lower clipping edge.
                int lo = list.top, hi = std::min<int>(list.bottom, list.top + step);
                while (hi - lo > 1) {
                    int mid = (lo + hi) / 2;
                    if (indexAt(mid) == index) lo = mid; else hi = mid;
                }
                for (int y = list.top; y < list.bottom && size_t(index) < hw->devices.size(); ++index) {
                    const auto& device = hw->devices[index];
                    LONG state = STATE_SYSTEM_FOCUSABLE | STATE_SYSTEM_SELECTABLE;
                    if (index == selected) {
                        state |= STATE_SYSTEM_SELECTED;
                        if (focused) state |= STATE_SYSTEM_FOCUSED;
                    }
                    add({{list.left, y, list.right, hi}, ROLE_SYSTEM_LISTITEM, state,
                         displayName(device.name, L"设备"), device.summary});
                    y = hi;
                    hi = std::min<int>(list.bottom, hi + step);
                }
            }
            area.left = divider;
        }
        if (!current.charts.empty()) {
            LONG state = STATE_SYSTEM_READONLY;
            if (w.perf.summary && focused) state |= STATE_SYSTEM_FOCUSED | STATE_SYSTEM_FOCUSABLE;
            add({area, ROLE_SYSTEM_CHART, state, displayName(current.name, L"设备") + L"，性能图",
                 current.summary, L"Enter"});
        }
    }

    void build(const Window& w) {
        const bool visible = IsWindowVisible(w.hwnd) && !IsIconic(w.hwnd);
        const auto focused = visible ? GetFocus() : nullptr;
        LONG state = STATE_SYSTEM_FOCUSABLE;
        if (!visible) state |= STATE_SYSTEM_OFFSCREEN | STATE_SYSTEM_INVISIBLE;
        if (!IsWindowEnabled(w.hwnd)) state |= STATE_SYSTEM_UNAVAILABLE;
        if (w.busy) state |= STATE_SYSTEM_BUSY;
        items.push_back({{0, 0, w.width, w.height}, ROLE_SYSTEM_CLIENT, state,
                         Str(L"YuoTaskManager，") + titles[w.page()], {}, L"Ctrl+Tab"});
        if (!visible) return;
        controls(w, focused);
        if (w.grid()) grid(w, focused == w.hwnd);
        else if (w.page() == Performance) devices(w, focused == w.hwnd);
        if (focus < 0 && focused == w.hwnd) {
            focus = CHILDID_SELF;
            items.front().state |= STATE_SYSTEM_FOCUSED;
        }
    }
};

HRESULT integer(VARIANT* result, LONG n) {
    result->vt = VT_I4;
    result->lVal = n;
    return S_OK;
}

// OleInitialize in wWinMain puts this provider in the window STA. A retained
// proxy may re-enumerate after a page change. Rebuild only on client queries;
// no polling, retained Window*, frame, row, or process pointers.
class Accessible final : public IAccessible, public IOleWindow {
    std::atomic<ULONG> refs{1};
    const DWORD owner = GetCurrentThreadId();
    HWND hwnd;
    View view;

    HRESULT status() const {
        if (GetCurrentThreadId() != owner) return RPC_E_WRONG_THREAD;
        return hwnd ? S_OK : CO_E_OBJNOTCONNECTED;
    }
    HRESULT check(VARIANT id) const {
        if (auto hr = status(); FAILED(hr)) return hr;
        return id.vt == VT_I4 && id.lVal >= 0 && size_t(id.lVal) < view.items.size() ? S_OK : E_INVALIDARG;
    }
    HRESULT string(VARIANT id, BSTR* result, Str Item::*field) const {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (auto hr = check(id); FAILED(hr)) return hr;
        if (!field) return S_FALSE;
        const auto& s = view.items[id.lVal].*field;
        if (s.empty()) return S_FALSE;
        *result = SysAllocStringLen(s.data(), UINT(s.size()));
        return *result ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT selected(VARIANT* out, bool focus) {
        if (!out) return E_POINTER;
        VariantInit(out);
        if (auto hr = refresh(); FAILED(hr)) return hr;
        const LONG id = focus ? view.focus : view.selection;
        if (id < 0) return focus ? S_FALSE : S_OK;
        return integer(out, id);
    }
public:
    explicit Accessible(HWND window) : hwnd(window) {}
    void close() {
        hwnd = nullptr;
        view = {};
    }
    HRESULT refresh() {
        if (auto hr = status(); FAILED(hr)) return hr;
        auto* w = reinterpret_cast<Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!w || w->hwnd != hwnd || !w->regular) return CO_E_OBJNOTCONNECTED;
        try {
            View current;
            current.build(*w);
            view = std::move(current);
            return S_OK;
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
          catch (...) { return E_FAIL; }
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == IID_IDispatch || iid == IID_IAccessible)
            *out = static_cast<IAccessible*>(this);
        else if (iid == IID_IOleWindow) *out = static_cast<IOleWindow*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        auto left = --refs;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE GetWindow(HWND* out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (auto hr = status(); FAILED(hr)) return hr;
        *out = hwnd;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ContextSensitiveHelp(BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* out) override {
        if (!out) return E_POINTER;
        *out = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT i, LCID, ITypeInfo** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (i) return DISP_E_BADINDEX;
        ITypeLib* lib = nullptr;
        auto hr = LoadRegTypeLib(LIBID_Accessibility, 1, 1, LOCALE_NEUTRAL, &lib);
        if (FAILED(hr)) return hr;
        hr = lib->GetTypeInfoOfGuid(IID_IAccessible, out);
        lib->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID iid, LPOLESTR* names, UINT count, LCID lc, DISPID* ids) override {
        if (iid != IID_NULL) return DISP_E_UNKNOWNINTERFACE;
        if (!names || !ids || !count) return E_INVALIDARG;
        ITypeInfo* type = nullptr;
        auto hr = GetTypeInfo(0, lc, &type);
        if (FAILED(hr)) return hr;
        hr = DispGetIDsOfNames(type, names, count, ids);
        type->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID iid, LCID lc, WORD flags, DISPPARAMS* args,
                                     VARIANT* result, EXCEPINFO* error, UINT* bad) override {
        if (iid != IID_NULL) return DISP_E_UNKNOWNINTERFACE;
        if (!args || (args->cArgs && !args->rgvarg) || (args->cNamedArgs && !args->rgdispidNamedArgs))
            return E_INVALIDARG;
        ITypeInfo* type = nullptr;
        auto hr = GetTypeInfo(0, lc, &type);
        if (FAILED(hr)) return hr;
        hr = DispInvoke(static_cast<IAccessible*>(this), type, id, flags, args, result, error, bad);
        type->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE get_accParent(IDispatch** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (auto hr = status(); FAILED(hr)) return hr;
        return AccessibleObjectFromWindow(hwnd, OBJID_WINDOW, IID_IDispatch, reinterpret_cast<void**>(out));
    }
    HRESULT STDMETHODCALLTYPE get_accChildCount(LONG* count) override {
        if (!count) return E_POINTER;
        *count = 0;
        if (auto hr = refresh(); FAILED(hr)) return hr;
        *count = LONG(view.items.size()) - 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_accChild(VARIANT id, IDispatch** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (auto hr = check(id); FAILED(hr)) return hr;
        return id.lVal == CHILDID_SELF ? E_INVALIDARG : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_accName(VARIANT id, BSTR* out) override { return string(id, out, &Item::name); }
    HRESULT STDMETHODCALLTYPE get_accValue(VARIANT id, BSTR* out) override { return string(id, out, &Item::value); }
    HRESULT STDMETHODCALLTYPE get_accDescription(VARIANT id, BSTR* out) override { return string(id, out, nullptr); }
    HRESULT STDMETHODCALLTYPE get_accHelp(VARIANT id, BSTR* out) override { return string(id, out, nullptr); }
    HRESULT STDMETHODCALLTYPE get_accKeyboardShortcut(VARIANT id, BSTR* out) override { return string(id, out, &Item::shortcut); }
    HRESULT STDMETHODCALLTYPE get_accHelpTopic(BSTR* file, VARIANT id, LONG* topic) override {
        if (!file || !topic) return E_POINTER;
        *file = nullptr; *topic = 0;
        if (auto hr = check(id); FAILED(hr)) return hr;
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE get_accRole(VARIANT id, VARIANT* out) override {
        if (!out) return E_POINTER;
        VariantInit(out);
        if (auto hr = check(id); FAILED(hr)) return hr;
        return integer(out, view.items[id.lVal].role);
    }
    HRESULT STDMETHODCALLTYPE get_accState(VARIANT id, VARIANT* out) override {
        if (!out) return E_POINTER;
        VariantInit(out);
        if (auto hr = check(id); FAILED(hr)) return hr;
        return integer(out, view.items[id.lVal].state);
    }
    HRESULT STDMETHODCALLTYPE get_accFocus(VARIANT* out) override { return selected(out, true); }
    HRESULT STDMETHODCALLTYPE get_accSelection(VARIANT* out) override { return selected(out, false); }
    HRESULT STDMETHODCALLTYPE accLocation(LONG* x, LONG* y, LONG* width, LONG* height, VARIANT id) override {
        if (!x || !y || !width || !height) return E_POINTER;
        *x = *y = *width = *height = 0;
        if (auto hr = check(id); FAILED(hr)) return hr;
        const auto& item = view.items[id.lVal];
        if (item.state & STATE_SYSTEM_INVISIBLE) return S_FALSE;
        RECT r = item.bounds;
        POINT pt{r.left, r.top};
        if (!ClientToScreen(hwnd, &pt)) return E_FAIL;
        *x = pt.x; *y = pt.y; *width = r.right - r.left; *height = r.bottom - r.top;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE accHitTest(LONG x, LONG y, VARIANT* out) override {
        if (!out) return E_POINTER;
        VariantInit(out);
        if (auto hr = refresh(); FAILED(hr)) return hr;
        POINT pt{x, y};
        if (!ScreenToClient(hwnd, &pt)) return E_FAIL;
        if (view.items.front().state & STATE_SYSTEM_INVISIBLE) return S_FALSE;
        for (size_t i = view.items.size(); i-- > 0; )
            if (PtInRect(&view.items[i].bounds, pt)) return integer(out, LONG(i));
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE accNavigate(LONG dir, VARIANT from, VARIANT* out) override {
        if (!out) return E_POINTER;
        VariantInit(out);
        if (auto hr = check(from); FAILED(hr)) return hr;
        LONG last = LONG(view.items.size()) - 1, id = from.lVal;
        switch (dir) {
        case NAVDIR_FIRSTCHILD: case NAVDIR_LASTCHILD:
            if (id || !last) return S_FALSE;
            return integer(out, dir == NAVDIR_FIRSTCHILD ? 1 : last);
        case NAVDIR_NEXT: return id && id < last ? integer(out, id + 1) : S_FALSE;
        case NAVDIR_PREVIOUS: return id > 1 ? integer(out, id - 1) : S_FALSE;
        default: return E_NOTIMPL;
        }
    }
    HRESULT STDMETHODCALLTYPE get_accDefaultAction(VARIANT id, BSTR* out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (auto hr = check(id); FAILED(hr)) return hr;
        const auto& item = view.items[id.lVal];
        if (item.page < 0 || item.state & STATE_SYSTEM_UNAVAILABLE) return S_FALSE;
        *out = SysAllocString(L"切换页面");
        return *out ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE accDoDefaultAction(VARIANT id) override {
        if (auto hr = check(id); FAILED(hr)) return hr;
        const auto& item = view.items[id.lVal];
        if (item.page < 0 || item.page >= PageCount) return E_NOTIMPL;
        if ((item.state & STATE_SYSTEM_UNAVAILABLE) || !IsWindowEnabled(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd))
            return E_ACCESSDENIED;
        return PostMessageW(hwnd, pageRequest, WPARAM(item.page), 0) ? S_OK : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE accSelect(LONG flags, VARIANT id) override {
        return flags == SELFLAG_TAKESELECTION ? accDoDefaultAction(id) : E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE put_accName(VARIANT, BSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_accValue(VARIANT, BSTR) override { return E_NOTIMPL; }
};

// One initial reference per queried HWND. No provider is created for idle windows.
thread_local std::unordered_map<HWND, Accessible*> clients;
} // namespace

LRESULT accessibleWindow(Window& window, WPARAM wp, LPARAM lp) {
    if (DWORD(lp) != DWORD(OBJID_CLIENT)) return DefWindowProcW(window.hwnd, WM_GETOBJECT, wp, lp);
    if (!window.hwnd || !window.regular) return 0;
    Accessible* client = nullptr;
    try {
        auto& slot = clients[window.hwnd];
        if (!slot) slot = new Accessible(window.hwnd);
        client = slot;
    } catch (...) { return 0; }
    if (FAILED(client->refresh())) return 0;
    client->AddRef(); // COM marshaling can re-enter the window procedure.
    const auto result = LresultFromObject(IID_IAccessible, wp, static_cast<IAccessible*>(client));
    client->Release();
    return result;
}

void accessibleClosed(Window& window) {
    const auto it = clients.find(window.hwnd);
    if (it == clients.end()) return;
    auto* client = it->second;
    clients.erase(it);
    if (client) {
        client->close();
        client->Release();
    }
}
} // namespace tmgr
