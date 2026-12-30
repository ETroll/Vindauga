#include <QtTest>

#include <QRegularExpression>

#include "Rdp/GatewayUrlEscape.h"

using vindauga::escapeGatewayUrlForFreeRdp;

class GatewayUrlEscapeTest : public QObject {
    Q_OBJECT
private slots:
    void escapesWhatFreeRdpRejects() {
        QCOMPARE(escapeGatewayUrlForFreeRdp(
                     "https://gw-host.example.com/api/arm/v2/connections/a-b/c?Token=Ab-_c~d"),
                 QByteArray("https://gw-host.example.com/api/arm/v2/connections/a-b/c?Token=Ab-%5Fc%7Ed"));
    }

    void leavesAcceptedUrlsAlone() {
        const QByteArray url = "wss://gw.example.com:443/api/x?a=b&c=d%5Fe";
        QCOMPARE(escapeGatewayUrlForFreeRdp(url), url);
    }

    void leavesSchemeHostAndPortAlone() {
        // Nothing after the host: nothing to do, and the host is never rewritten.
        QCOMPARE(escapeGatewayUrlForFreeRdp("https://gw_host.example.com"),
                 QByteArray("https://gw_host.example.com"));
        QCOMPARE(escapeGatewayUrlForFreeRdp("https://gw.example.com:8443/p_q"),
                 QByteArray("https://gw.example.com:8443/p%5Fq"));
        QCOMPARE(escapeGatewayUrlForFreeRdp(QByteArray()), QByteArray());
    }

    // The regex of the affected FreeRDP versions (winpr_str_is_valid_url, 3.34.0-3.35.1).
    void resultPassesTheAffectedFreeRdpCheck() {
        const QRegularExpression affected(
            QStringLiteral("^([a-z]+://)?([a-zA-Z0-9.-]+)(:[0-9]+)?(/[a-zA-Z0-9./?=&%-]*)?$"));
        const QByteArray url = "https://rdgateway-host-green-c226-eus-r1.wvd.microsoft.com/api/arm/"
                               "v2/connections/d8f335e8-54fd/9c268e17?RDmiGatewayToken=CfDJ8-_uSx+a:b@c";
        QVERIFY(!affected.match(QString::fromLatin1(url)).hasMatch());
        QVERIFY(affected.match(QString::fromLatin1(escapeGatewayUrlForFreeRdp(url))).hasMatch());
    }
};

QTEST_MAIN(GatewayUrlEscapeTest)
#include "test_gatewayurlescape.moc"
