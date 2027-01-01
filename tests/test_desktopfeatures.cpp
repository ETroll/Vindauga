#include <QtTest>

#include "DesktopFeatures.h"

using namespace vindauga;

class DesktopFeaturesTest : public QObject {
    Q_OBJECT
private slots:
    void minimize() {
        QVERIFY(desktopSupportsMinimize(QStringLiteral("KDE")));
        QVERIFY(desktopSupportsMinimize(QStringLiteral("ubuntu:GNOME")));
        QVERIFY(desktopSupportsMinimize(QString()));
        QVERIFY(!desktopSupportsMinimize(QStringLiteral("Hyprland")));
        QVERIFY(!desktopSupportsMinimize(QStringLiteral("sway:wlroots")));
    }
};

QTEST_GUILESS_MAIN(DesktopFeaturesTest)
#include "test_desktopfeatures.moc"
