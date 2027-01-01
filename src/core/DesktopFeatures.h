#pragma once
#include <QString>
#include <QStringList>

namespace vindauga {

// Whether minimizing a window does anything on the desktop named by XDG_CURRENT_DESKTOP (a
// colon-separated list). Tiling compositors without minimized windows ignore the request.
// They do say so in xdg_toplevel's wm_capabilities event, but Qt does not pass that on, so
// this goes by name; an unknown desktop is assumed to support it.
inline bool desktopSupportsMinimize(const QString& currentDesktop) {
    static const QStringList kWithout = {
        QStringLiteral("hyprland"), QStringLiteral("sway"), QStringLiteral("niri"),
        QStringLiteral("river"),    QStringLiteral("i3"),
    };
    for (const QString& name : currentDesktop.split(QLatin1Char(':'))) {
        if (kWithout.contains(name.trimmed(), Qt::CaseInsensitive))
            return false;
    }
    return true;
}

} // namespace vindauga
