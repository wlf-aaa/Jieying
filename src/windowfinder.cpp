// Windows / COM headers before Qt so Qt's keyword macros cannot leak into UIAutomationCore.h.
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <dwmapi.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include "windowfinder.h"

#include <string>
#include <unordered_set>

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kMinRegionSide = 8;
constexpr int kMaxChildrenPerWindow = 400;
constexpr int kMaxChildDepth = 8;
constexpr int kMaxTopLevelWindows = 4096;
constexpr qint64 kOverlayBackdropPercent = 85;
constexpr int kVerticalMergeGap = 64;

QRect toQRect(const RECT &r)
{
    if (r.right <= r.left || r.bottom <= r.top)
        return {};
    return QRect(QPoint(r.left, r.top), QPoint(r.right - 1, r.bottom - 1));
}

qint64 area(const QRect &r)
{
    return r.isEmpty() ? 0 : qint64(r.width()) * r.height();
}

bool isCloaked(HWND hwnd)
{
    // UWP apps on other virtual desktops or suspended are "visible" but cloaked by DWM.
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked;
}

bool hasEmptyWindowRegion(HWND hwnd)
{
    RECT box{};
    return GetWindowRgnBox(hwnd, &box) == NULLREGION;
}

bool isTransparentLayered(HWND hwnd, LONG_PTR exStyle)
{
    if (!(exStyle & WS_EX_LAYERED))
        return false;
    BYTE alpha = 255;
    DWORD flags = 0;
    return GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0;
}

bool isDesktopBackground(HWND hwnd)
{
    wchar_t className[64] = {};
    GetClassNameW(hwnd, className, ARRAYSIZE(className));
    return hwnd == GetShellWindow() || wcscmp(className, L"WorkerW") == 0 || wcscmp(className, L"Progman") == 0;
}

bool isShellWindow(HWND window)
{
    wchar_t className[64] = {};
    GetClassNameW(window, className, ARRAYSIZE(className));
    return window == GetShellWindow() || wcscmp(className, L"Shell_TrayWnd") == 0
        || wcscmp(className, L"Shell_SecondaryTrayWnd") == 0 || wcscmp(className, L"WorkerW") == 0
        || wcscmp(className, L"Progman") == 0;
}

bool isGroupBox(HWND hwnd)
{
    wchar_t className[32] = {};
    if (!GetClassNameW(hwnd, className, ARRAYSIZE(className)) || _wcsicmp(className, L"Button") != 0)
        return false;
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & BS_TYPEMASK) == BS_GROUPBOX;
}

bool isCandidate(HWND hwnd, DWORD ownPid)
{
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || isCloaked(hwnd))
        return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ownPid)
        return false;

    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TRANSPARENT) // click-through overlays (GPU/game HUDs) would shadow everything
        return false;
    if (isTransparentLayered(hwnd, exStyle) || hasEmptyWindowRegion(hwnd))
        return false;
    return true;
}

QRect frameBounds(HWND hwnd)
{
    // Extended frame bounds exclude the invisible resize borders/shadow of Win10+ windows.
    RECT r{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
        return toQRect(r);
    if (GetWindowRect(hwnd, &r))
        return toQRect(r);
    return {};
}

// Transparent full-work-area shell hosts (Windows 11 Start menu, Emoji/Clipboard panel) own a
// giant CoreWindow whose margins are transparent; their actual visible cards live in UI Automation.
bool isFullWorkAreaOverlay(HWND hwnd, const QRect &rect)
{
    wchar_t className[64] = {};
    if (!GetClassNameW(hwnd, className, ARRAYSIZE(className)))
        return false;
    if (wcscmp(className, L"Windows.UI.Core.CoreWindow") != 0
        && wcscmp(className, L"XamlExplorerHostIslandWindow_WASDK") != 0)
        return false;

    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!monitor || !GetMonitorInfoW(monitor, &info))
        return false;
    const QRect workArea = toQRect(info.rcWork);
    if (workArea.isEmpty())
        return false;
    return area(rect & workArea) * 100 >= area(workArea) * kOverlayBackdropPercent;
}

// Lazy COM UI Automation session with tight timeouts, only initialized when an uncloaked
// full-work-area shell overlay (such as an open Start menu) is present.
class UiaSession
{
public:
    ~UiaSession()
    {
        m_cacheRequest.Reset();
        m_uia.Reset();
        if (m_comInitialized)
            CoUninitialize();
    }

    QList<QRect> directVisibleChildren(HWND hwnd, const QRect &container)
    {
        if (IsHungAppWindow(hwnd) || !ensureReady())
            return {};

        ComPtr<IUIAutomationElement> root;
        if (FAILED(m_uia->ElementFromHandleBuildCache(hwnd, m_cacheRequest.Get(), &root)) || !root)
            return {};

        QList<QRect> rects;
        collectCachedChildren(root.Get(), container, rects, 0);
        return rects;
    }

private:
    void collectCachedChildren(IUIAutomationElement *parent, const QRect &container, QList<QRect> &rects, int depth)
    {
        ComPtr<IUIAutomationElementArray> children;
        if (FAILED(parent->GetCachedChildren(&children)) || !children)
            return;

        int count = 0;
        if (FAILED(children->get_Length(&count)) || count <= 0)
            return;

        const qint64 containerArea = area(container);
        rects.reserve(rects.size() + qMin(count, 64));
        for (int i = 0; i < count && i < 128; ++i) {
            ComPtr<IUIAutomationElement> child;
            if (FAILED(children->GetElement(i, &child)) || !child)
                continue;
            BOOL offscreen = FALSE;
            if (SUCCEEDED(child->get_CachedIsOffscreen(&offscreen)) && offscreen)
                continue;
            BSTR aid = nullptr;
            if (SUCCEEDED(child->get_CachedAutomationId(&aid)) && aid) {
                const bool backdrop = wcscmp(aid, L"CloseStartAccessibleButton") == 0;
                SysFreeString(aid);
                if (backdrop)
                    continue;
            }
            RECT r{};
            if (SUCCEEDED(child->get_CachedBoundingRectangle(&r))) {
                const QRect rect = toQRect(r) & container;
                if (rect.width() < kMinRegionSide || rect.height() < kMinRegionSide)
                    continue;
                if (depth < 2 && area(rect) * 100 >= containerArea * kOverlayBackdropPercent) {
                    // Full-container layout wrapper: unwrap one level to reach the visible cards inside.
                    ComPtr<IUIAutomationElement> unwrapped;
                    if (SUCCEEDED(child->BuildUpdatedCache(m_cacheRequest.Get(), &unwrapped)) && unwrapped)
                        collectCachedChildren(unwrapped.Get(), container, rects, depth + 1);
                    continue;
                }
                rects.append(rect);
            }
        }
    }

    bool ensureReady()
    {
        if (m_uia)
            return true;
        if (m_failed)
            return false;

        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(comHr))
            m_comInitialized = true;
        else if (comHr != RPC_E_CHANGED_MODE) {
            m_failed = true;
            return false;
        }

        if (FAILED(CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_uia)))
            || !m_uia) {
            m_failed = true;
            return false;
        }

        ComPtr<IUIAutomation2> uia2;
        if (SUCCEEDED(m_uia.As(&uia2)) && uia2) {
            uia2->put_ConnectionTimeout(200);
            uia2->put_TransactionTimeout(300);
        }

        ComPtr<IUIAutomationCondition> rawCondition;
        if (FAILED(m_uia->get_RawViewCondition(&rawCondition))
            || FAILED(m_uia->CreateCacheRequest(&m_cacheRequest)) || !m_cacheRequest) {
            m_uia.Reset();
            m_failed = true;
            return false;
        }
        m_cacheRequest->put_TreeFilter(rawCondition.Get());
        m_cacheRequest->AddProperty(UIA_BoundingRectanglePropertyId);
        m_cacheRequest->AddProperty(UIA_IsOffscreenPropertyId);
        m_cacheRequest->AddProperty(UIA_AutomationIdPropertyId);
        m_cacheRequest->put_TreeScope(TreeScope(TreeScope_Element | TreeScope_Children));
        return true;
    }

    bool m_comInitialized = false;
    bool m_failed = false;
    ComPtr<IUIAutomation> m_uia;
    ComPtr<IUIAutomationCacheRequest> m_cacheRequest;
};

void collectChildren(HWND parent, const QRect &parentRect, QList<WindowNode> &out, int &budget, int depth)
{
    if (budget <= 0 || depth > kMaxChildDepth)
        return;

    std::unordered_set<HWND> visited;
    for (HWND child = GetWindow(parent, GW_CHILD); child && budget > 0; child = GetWindow(child, GW_HWNDNEXT)) {
        if (!visited.insert(child).second)
            break;
        if (!IsWindowVisible(child))
            continue;
        const LONG_PTR exStyle = GetWindowLongPtrW(child, GWL_EXSTYLE);
        if ((exStyle & WS_EX_TRANSPARENT) || isTransparentLayered(child, exStyle) || hasEmptyWindowRegion(child)
            || isGroupBox(child))
            continue;

        RECT r{};
        if (!GetWindowRect(child, &r))
            continue;
        const QRect rect = toQRect(r) & parentRect;
        if (rect.width() < kMinRegionSide || rect.height() < kMinRegionSide)
            continue;

        --budget;
        WindowNode node;
        node.rect = rect;
        collectChildren(child, rect, node.children, budget, depth + 1);
        if (rect == parentRect) {
            // Keep grandchildren of a full-client container without adding a duplicate wrapper rect.
            for (WindowNode &grandchild : node.children)
                out.append(std::move(grandchild));
        } else {
            out.append(std::move(node));
        }
    }
}

void collectTopLevel(HWND hwnd, DWORD ownPid, QList<WindowNode> &nodes, UiaSession &uia)
{
    if (!isCandidate(hwnd, ownPid) || isDesktopBackground(hwnd))
        return;

    const QRect rect = frameBounds(hwnd);
    if (rect.width() < kMinRegionSide || rect.height() < kMinRegionSide)
        return;

    if (isFullWorkAreaOverlay(hwnd, rect)) {
        // Expose only the visible floating cards (e.g. Start menu + Phone Link companion),
        // letting clicks/hover on the transparent margins fall through to windows underneath.
        const QList<WindowNode> cards = groupOverlayRegions(uia.directVisibleChildren(hwnd, rect), rect);
        for (const WindowNode &card : cards)
            nodes.append(card);
        return;
    }

    WindowNode node;
    node.rect = rect;
    int budget = kMaxChildrenPerWindow;
    collectChildren(hwnd, rect, node.children, budget, 0);
    nodes.append(std::move(node));
}

HWND foregroundAppWindow()
{
    HWND window = GetForegroundWindow();
    if (!window || isShellWindow(window))
        return nullptr;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == GetCurrentProcessId() || IsIconic(window))
        return nullptr;
    return window;
}

BOOL CALLBACK collectCaptureWindow(HWND hwnd, LPARAM data)
{
    if (!isCandidate(hwnd, GetCurrentProcessId()) || isShellWindow(hwnd))
        return TRUE;
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW))
        return TRUE;
    const int titleLength = GetWindowTextLengthW(hwnd);
    if (titleLength == 0 || frameBounds(hwnd).isEmpty())
        return TRUE;

    std::wstring title(size_t(titleLength) + 1, L'\0');
    const int length = GetWindowTextW(hwnd, title.data(), int(title.size()));
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (length > 0 && tid && pid != GetCurrentProcessId()) {
        auto *windows = reinterpret_cast<QList<CaptureWindow> *>(data);
        windows->append({reinterpret_cast<quintptr>(hwnd), quint32(pid), quint32(tid),
                         QString::fromWCharArray(title.data(), length)});
    }
    return TRUE;
}

void appendUnique(QList<QRect> &list, const QRect &rect)
{
    if (!rect.isEmpty() && !list.contains(rect))
        list.append(rect);
}

void collectHitChain(const WindowNode &node, const QPoint &pos, QList<QRect> &out)
{
    for (const WindowNode &child : node.children) {
        if (child.rect.contains(pos)) {
            collectHitChain(child, pos, out);
            break; // topmost sibling in Z-order owns this point
        }
    }
    appendUnique(out, node.rect);
}

bool shouldMergeOverlayParts(const QRect &a, const QRect &b)
{
    const bool horizontalOverlap = qMin(a.right(), b.right()) >= qMax(a.left(), b.left());
    if (!horizontalOverlap)
        return false;
    const int verticalGap = qMax(a.top(), b.top()) - qMin(a.bottom(), b.bottom());
    return verticalGap <= kVerticalMergeGap;
}

} // namespace

QList<WindowNode> groupOverlayRegions(const QList<QRect> &elements, const QRect &container)
{
    if (container.isEmpty())
        return {};
    const qint64 containerArea = area(container);
    QList<QRect> clusters;
    for (const QRect &raw : elements) {
        const QRect clipped = raw & container;
        if (clipped.width() < kMinRegionSide || clipped.height() < kMinRegionSide)
            continue;
        if (area(clipped) * 100 >= containerArea * kOverlayBackdropPercent)
            continue;
        clusters.append(clipped);
    }

    bool merged = true;
    while (merged) {
        merged = false;
        for (qsizetype i = 0; i < clusters.size(); ++i) {
            for (qsizetype j = i + 1; j < clusters.size(); ++j) {
                if (shouldMergeOverlayParts(clusters[i], clusters[j])) {
                    clusters[i] |= clusters[j];
                    clusters.removeAt(j);
                    merged = true;
                    break;
                }
            }
            if (merged)
                break;
        }
    }

    QList<WindowNode> result;
    result.reserve(clusters.size());
    for (const QRect &card : std::as_const(clusters))
        result.append(WindowNode{card, {}});
    return result;
}

QRect foregroundWindowRect()
{
    const HWND window = foregroundAppWindow();
    if (!window)
        return {};
    const QRect rect = frameBounds(window);
    if (isFullWorkAreaOverlay(window, rect)) {
        UiaSession uia;
        const QList<WindowNode> cards = groupOverlayRegions(uia.directVisibleChildren(window, rect), rect);
        if (!cards.isEmpty()) {
            QRect combined;
            for (const WindowNode &card : cards)
                combined |= card.rect;
            return combined;
        }
    }
    return rect;
}

bool foregroundAppIsFullscreen()
{
    const HWND window = foregroundAppWindow();
    if (!window || !IsWindowVisible(window) || isCloaked(window))
        return false;
    // A normal maximized window can fill the whole monitor when the taskbar auto-hides.
    const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
    if (IsZoomed(window) && (style & WS_CAPTION) == WS_CAPTION)
        return false;

    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!monitor || !GetMonitorInfoW(monitor, &info))
        return false;
    return frameBounds(window).contains(toQRect(info.rcMonitor));
}

QList<WindowNode> snapshotWindows()
{
    QList<WindowNode> nodes;
    const DWORD ownPid = GetCurrentProcessId();
    UiaSession uia;
    std::unordered_set<HWND> visited;

    // FindWindowExW walks desktop top-level windows in true Z-order (topmost first), including
    // Windows 10/11 Immersive Shell bands (Start menu, Search, Notification Center, Clipboard)
    // that EnumWindows omits.
    int count = 0;
    for (HWND hwnd = FindWindowExW(nullptr, nullptr, nullptr, nullptr);
         hwnd && count < kMaxTopLevelWindows;
         hwnd = FindWindowExW(nullptr, hwnd, nullptr, nullptr), ++count) {
        if (!visited.insert(hwnd).second)
            break;
        collectTopLevel(hwnd, ownPid, nodes, uia);
    }
    return nodes;
}

QList<QRect> regionsAt(const QList<WindowNode> &windows, const QPoint &pos)
{
    QList<QRect> regions;
    for (const WindowNode &node : windows) {
        if (node.rect.contains(pos))
            collectHitChain(node, pos, regions);
    }
    return regions;
}

QRect smallestRegionAt(const QList<WindowNode> &windows, const QPoint &pos)
{
    const QList<QRect> regions = regionsAt(windows, pos);
    return regions.isEmpty() ? QRect() : regions.first();
}

QList<CaptureWindow> snapshotCaptureWindows()
{
    QList<CaptureWindow> windows;
    EnumWindows(collectCaptureWindow, reinterpret_cast<LPARAM>(&windows));
    return windows;
}

CaptureWindowState captureWindowState(const CaptureWindow &window)
{
    const HWND hwnd = reinterpret_cast<HWND>(window.handle);
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (!tid || tid != window.threadId || pid != window.processId
        || pid == GetCurrentProcessId())
        return CaptureWindowState::Closed;
    if (IsIconic(hwnd))
        return CaptureWindowState::Minimized;
    if (!IsWindowVisible(hwnd) || isCloaked(hwnd))
        return CaptureWindowState::Unavailable;
    return CaptureWindowState::Available;
}
