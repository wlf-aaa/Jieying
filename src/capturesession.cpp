#include "capturesession.h"

#include "windowfinder.h"

#include <QCursor>
#include <QFutureWatcher>
#include <QGuiApplication>
#include <QScreen>
#include <QtConcurrent>

#include <windows.h>

namespace {

QRect screenPhysicalRect(QScreen *screen)
{
    const QPoint origin = screen->geometry().topLeft();
    const POINT pt{origin.x(), origin.y()};
    if (const HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL)) {
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info))
            return QRect(QPoint(info.rcMonitor.left, info.rcMonitor.top),
                         QPoint(info.rcMonitor.right - 1, info.rcMonitor.bottom - 1));
    }
    return QRect(origin, (QSizeF(screen->geometry().size()) * screen->devicePixelRatio()).toSize());
}

// Ensures the capture overlay becomes the real foreground topmost window, even when started from
// a delayed timer or while a Windows 10/11 Immersive Shell flyout (Start menu, Search, Quick
// Settings) is open in a higher Z-order band. Taking foreground focus makes Windows dismiss the
// live flyout immediately while its frozen image remains painted on our overlay.
void bringOverlayToFront(QWidget *overlay)
{
    if (!overlay)
        return;
    const HWND hwnd = reinterpret_cast<HWND>(overlay->winId());
    if (!hwnd || !IsWindow(hwnd))
        return;

    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);

    if (GetForegroundWindow() != hwnd) {
        const HWND fg = GetForegroundWindow();
        const DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        const DWORD ourTid = GetCurrentThreadId();
        const bool attached = fgTid && fgTid != ourTid && AttachThreadInput(ourTid, fgTid, TRUE);

        if (!SetForegroundWindow(hwnd)) {
            // A synthetic Alt tap lifts Windows' foreground lock when triggered from a timer.
            INPUT alt[2]{};
            alt[0].type = INPUT_KEYBOARD;
            alt[0].ki.wVk = VK_MENU;
            alt[1].type = INPUT_KEYBOARD;
            alt[1].ki.wVk = VK_MENU;
            alt[1].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(2, alt, sizeof(INPUT));
            SetForegroundWindow(hwnd);
        }
        if (GetForegroundWindow() != hwnd)
            SwitchToThisWindow(hwnd, TRUE);
        BringWindowToTop(hwnd);
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        if (attached)
            AttachThreadInput(ourTid, fgTid, FALSE);
    }
    overlay->activateWindow();
    overlay->setFocus();
}

} // namespace

CaptureSession::CaptureSession(std::optional<CaptureAction> autoAction, QObject *parent)
    : QObject(parent)
    , m_autoAction(autoAction)
{
}

void CaptureSession::setFreeform(bool on)
{
    m_freeform = on;
    for (const auto &overlay : std::as_const(m_overlays)) {
        if (overlay)
            overlay->setFreeform(on);
    }
}

SelectionOverlay *CaptureSession::createOverlay(QScreen *screen, const QPixmap &shot, const QList<WindowNode> &windows)
{
    auto *overlay = new SelectionOverlay(screen, shot, windows);
    overlay->setAutoAction(m_autoAction);
    if (m_freeform)
        overlay->setFreeform(true);
    connect(overlay, &SelectionOverlay::selectionStarted, this, [this, overlay] {
        m_selectionActive = true;
        for (const auto &other : std::as_const(m_overlays)) {
            if (other && other != overlay)
                other->setPassive(true);
        }
    });
    connect(overlay, &SelectionOverlay::selectionCleared, this, [this] {
        m_selectionActive = false;
        for (const auto &other : std::as_const(m_overlays)) {
            if (other)
                other->setPassive(false);
        }
    });
    connect(overlay, &SelectionOverlay::cancelled, this, &CaptureSession::finish);
    // Overlays are topmost, so they go before any dialog, pin or capture panel appears.
    connect(overlay, &SelectionOverlay::actionTriggered, this,
            [this, overlay, screen](CaptureAction action, const QPixmap &image, const QPoint &globalTopLeft) {
                const ScreenshotArea area = overlay->captureArea();
                closeOverlays();
                emit imageAction(action, image, globalTopLeft, screen, area);
                finish();
            });
    connect(overlay, &SelectionOverlay::regionActionTriggered, this,
            [this](CaptureAction action, QScreen *screen, const QRect &region) {
                closeOverlays();
                emit regionRequested(action, screen, region);
                finish();
            });
    m_overlays.append(overlay);
    return overlay;
}

void CaptureSession::start()
{
    const QList<QScreen *> screens = QGuiApplication::screens();
    if (screens.isEmpty()) {
        finish();
        return;
    }

    // Pick the active screen first (preselection target, or the monitor under the cursor) so it
    // freezes and appears immediately instead of waiting on slow/high-res secondary displays.
    QScreen *primary = nullptr;
    if (!m_preselection.isEmpty()) {
        for (QScreen *screen : screens) {
            const QRect physical(screen->geometry().topLeft(), screen->geometry().size() * screen->devicePixelRatio());
            if (physical.contains(m_preselection.center())) {
                primary = screen;
                break;
            }
        }
    }
    if (!primary)
        primary = QGuiApplication::screenAt(QCursor::pos());
    if (!primary)
        primary = screens.first();

    // Overlap window/UIA enumeration with grabbing the active monitor.
    auto windowsFuture = QtConcurrent::run(&snapshotWindows);
    const QPixmap primaryShot = primary->grabWindow(0);
    const QList<WindowNode> windows = windowsFuture.result();

    SelectionOverlay *primaryOverlay = createOverlay(primary, primaryShot, windows);
    if (!m_preselection.isEmpty()) {
        const QPoint origin = primary->geometry().topLeft();
        primaryOverlay->preselect(m_preselection.translated(-origin));
        m_selectionActive = true;
    }
    primaryOverlay->show();
    bringOverlayToFront(primaryOverlay);
    primaryOverlay->repaint();

    QList<QPointer<QScreen>> others;
    for (QScreen *screen : screens) {
        if (screen != primary)
            others.append(screen);
    }
    if (others.isEmpty())
        return;

    // Grab remaining monitors off the GUI thread so the active monitor stays 100% responsive
    // immediately after appearing (~35 ms from hotkey press).
    for (const QPointer<QScreen> &screen : others) {
        const QRect physicalRect = screenPhysicalRect(screen);
        const qreal dpr = screen->devicePixelRatio();
        auto *watcher = new QFutureWatcher<QImage>(this);
        connect(watcher, &QFutureWatcherBase::finished, this, [this, watcher, screen, dpr, windows] {
            const QImage image = watcher->result();
            watcher->deleteLater();
            if (m_finished || !screen || image.isNull())
                return;
            QPixmap shot = QPixmap::fromImage(image);
            shot.setDevicePixelRatio(dpr);
            SelectionOverlay *overlay = createOverlay(screen, shot, windows);
            overlay->setAttribute(Qt::WA_ShowWithoutActivating, true);
            if (m_selectionActive)
                overlay->setPassive(true);
            overlay->show();
            const HWND hwnd = reinterpret_cast<HWND>(overlay->winId());
            if (hwnd && IsWindow(hwnd))
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        });
        watcher->setFuture(QtConcurrent::run([physicalRect] { return grabScreenRect(physicalRect, false); }));
    }
}

void CaptureSession::closeOverlays()
{
    for (const auto &overlay : std::as_const(m_overlays)) {
        if (overlay)
            overlay->close();
    }
    m_overlays.clear();
}

void CaptureSession::finish()
{
    if (m_finished)
        return;
    m_finished = true;
    closeOverlays();
    emit finished();
}
