#pragma once

#include <QByteArray>
#include <QCoreApplication>
#include <QHash>
#include <QIcon>

// Toolbar and menu icons: assets/icons/<name>.svg, embedded as Qt resources (24×24 line icons,
// rendered sharp at any scale factor). Cached per app lifetime to keep overlay startup fast.
inline QIcon toolIcon(const char *name)
{
    static QHash<QByteArray, QIcon> cache;
    static bool cleanupHooked = false;
    if (!cleanupHooked) {
        if (QCoreApplication *app = QCoreApplication::instance()) {
            cleanupHooked = true;
            QObject::connect(app, &QCoreApplication::aboutToQuit, app, [] { cache.clear(); });
        }
    }
    const QByteArray key(name);
    auto it = cache.constFind(key);
    if (it != cache.constEnd())
        return *it;
    QIcon icon(QStringLiteral(":/icons/%1.svg").arg(QLatin1String(name)));
    cache.insert(key, icon);
    return icon;
}
