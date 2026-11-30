#include <QtTest>

#include "Rdp/RdpSession.h"

using namespace vindauga;

namespace {
QString readFixture(const char* name) {
    QFile f(QString::fromUtf8(FIXTURES_DIR "/%1").arg(QString::fromLatin1(name)));
    const bool opened = f.open(QIODevice::ReadOnly | QIODevice::Text);
    Q_ASSERT(opened);
    return QString::fromUtf8(f.readAll());
}
} // namespace

// Verifies FreeRDP context creation and .rdp settings parsing; no connection or callbacks.
class RdpSessionTest : public QObject {
    Q_OBJECT
private slots:
    void parsesSampleRdpWithoutCrashing() {
        const QString rdpText = readFixture("sample.rdp");
        RdpSession session(rdpText, QStringLiteral("dummy-token"));

        QVERIFY(session.contextValid());
        // FreeRDP splits "host:port" from the .rdp file and stores the port separately;
        // gatewayHostname() returns only the host name.
        QCOMPARE(session.gatewayHostname(), QStringLiteral("afdfp-rdgateway-r0.wvd.microsoft.com"));
        QVERIFY(session.isArmTransport());
    }

    void handlesGarbageRdpWithoutCrashing() {
        RdpSession session(QStringLiteral("not a valid rdp file\n\x01\x02"),
                            QStringLiteral("dummy-token"));
        // Must not crash. The context may end up valid (empty settings) or invalid
        // depending on how tolerant FreeRDP's parser is; both are acceptable.
        Q_UNUSED(session);
    }

    void encodesWheelRotation_data() {
        QTest::addColumn<int>("deltaY");
        QTest::addColumn<QList<quint16>>("flags");

        QTest::newRow("zero") << 0 << QList<quint16>{};
        QTest::newRow("notch up") << 120 << QList<quint16>{0x0278};
        QTest::newRow("notch down") << -120 << QList<quint16>{0x0388};
        QTest::newRow("small up") << 15 << QList<quint16>{0x020F};
        QTest::newRow("small down") << -15 << QList<quint16>{0x03F1};
        QTest::newRow("max up") << 255 << QList<quint16>{0x02FF};
        QTest::newRow("max down") << -255 << QList<quint16>{0x0301};
        QTest::newRow("split up") << 600 << QList<quint16>{0x02FF, 0x02FF, 0x025A};
        QTest::newRow("split down") << -600 << QList<quint16>{0x0301, 0x0301, 0x03A6};
    }

    void encodesWheelRotation() {
        QFETCH(int, deltaY);
        QFETCH(QList<quint16>, flags);
        QCOMPARE(RdpSession::wheelEventFlags(deltaY), flags);
    }
};

QTEST_MAIN(RdpSessionTest)
#include "test_rdpsession.moc"
