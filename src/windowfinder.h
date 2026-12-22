#pragma once

#include <QList>
#include <QRect>
#include <QString>

// A visible top-level window (or panel) and its visible children in Z-order (topmost first),
// in global physical pixels.
struct WindowNode
{
    QRect rect;
    QList<WindowNode> children;
};

// Visible top-level windows of other processes, topmost first.
QList<WindowNode> snapshotWindows();

// The foreground window's visible frame (global physical pixels); empty if it is the
// desktop, the taskbar or one of ours.
QRect foregroundWindowRect();

// Whether another application fills its monitor, including the taskbar area.
bool foregroundAppIsFullscreen();

// Topmost visible region under pos (respecting window and child Z-order); empty if none does.
QRect smallestRegionAt(const QList<WindowNode> &windows, const QPoint &pos);

// Candidate regions under pos from topmost/innermost outward to parent and underlying windows.
QList<QRect> regionsAt(const QList<WindowNode> &windows, const QPoint &pos);

// Clusters visible UI elements inside a transparent full-work-area shell overlay (such as the
// Windows 11 Start menu and its companion panel) into separate cards, ignoring backdrop fillers.
QList<WindowNode> groupOverlayRegions(const QList<QRect> &elements, const QRect &container);

struct CaptureWindow
{
    quintptr handle = 0;
    quint32 processId = 0;
    quint32 threadId = 0;
    QString title;
};

enum class CaptureWindowState { Available, Minimized, Unavailable, Closed };

// The chooser only shows visible, titled external windows. A selected window's
// identity is checked again while capturing because Windows can recycle HWNDs.
QList<CaptureWindow> snapshotCaptureWindows();
CaptureWindowState captureWindowState(const CaptureWindow &window);
