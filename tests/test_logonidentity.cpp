#include <QtTest>

#include "Rdp/LogonIdentity.h"

using vindauga::LogonIdentity;
using vindauga::TargetJoin;

Q_DECLARE_METATYPE(vindauga::TargetJoin)

class LogonIdentityTest : public QObject {
    Q_OBJECT
private slots:
    void readsJoinTypeFromRdp() {
        using vindauga::targetJoinFromRdp;
        QCOMPARE(targetJoinFromRdp(QStringLiteral("full address:s:x\ntargetisaadjoined:i:1\n")),
                 TargetJoin::EntraJoined);
        QCOMPARE(targetJoinFromRdp(QStringLiteral("TargetIsAadJoined:i:0\r\nfoo:i:1\r\n")),
                 TargetJoin::NotEntraJoined);
        QCOMPARE(targetJoinFromRdp(QStringLiteral("full address:s:x\nenablecredsspsupport:i:1\n")),
                 TargetJoin::Unknown);
        // Not fooled by the name appearing inside another property (signscope lists names).
        QCOMPARE(targetJoinFromRdp(QStringLiteral("signscope:s:Full Address,targetisaadjoined:i:1\n")),
                 TargetJoin::Unknown);
        // Last occurrence wins.
        QCOMPARE(targetJoinFromRdp(
                     QStringLiteral("targetisaadjoined:i:1\ntargetisaadjoined:i:0\n")),
                 TargetJoin::NotEntraJoined);
    }

    void guessesDomainFromJoinType_data() {
        QTest::addColumn<TargetJoin>("join");
        QTest::addColumn<bool>("alternate");
        QTest::addColumn<QString>("domain");
        QTest::newRow("entra") << TargetJoin::EntraJoined << false << "AzureAD";
        QTest::newRow("entra, alternate") << TargetJoin::EntraJoined << true << "";
        QTest::newRow("unknown keeps the old default") << TargetJoin::Unknown << false << "AzureAD";
        QTest::newRow("unknown, alternate") << TargetJoin::Unknown << true << "";
        QTest::newRow("domain joined") << TargetJoin::NotEntraJoined << false << "";
        QTest::newRow("domain joined, alternate") << TargetJoin::NotEntraJoined << true
                                                  << "AzureAD";
    }

    void guessesDomainFromJoinType() {
        QFETCH(TargetJoin, join);
        QFETCH(bool, alternate);
        QFETCH(QString, domain);
        const LogonIdentity id =
            vindauga::resolveLogonIdentity(QStringLiteral(" name@company.com "), join, alternate);
        QCOMPARE(id.username, QStringLiteral("name@company.com"));
        QCOMPARE(id.domain, domain);
        QVERIFY(!id.explicitDomain);
    }

    void explicitDomainIsTakenLiterally() {
        for (const bool alternate : { false, true }) {
            const LogonIdentity id = vindauga::resolveLogonIdentity(
                QStringLiteral("CORP\\alice"), TargetJoin::EntraJoined, alternate);
            QCOMPARE(id.username, QStringLiteral("alice"));
            QCOMPARE(id.domain, QStringLiteral("CORP"));
            QVERIFY(id.explicitDomain);
        }
        const LogonIdentity dotted = vindauga::resolveLogonIdentity(
            QStringLiteral(".\\AzureAD\\name@company.com"), TargetJoin::NotEntraJoined, false);
        QCOMPARE(dotted.username, QStringLiteral("name@company.com"));
        QCOMPARE(dotted.domain, QStringLiteral("AzureAD"));
        QVERIFY(dotted.explicitDomain);
    }

    void strayBackslashIsNotADomain() {
        const LogonIdentity leading = vindauga::resolveLogonIdentity(
            QStringLiteral("\\alice"), TargetJoin::NotEntraJoined, false);
        QVERIFY(!leading.explicitDomain);
        QCOMPARE(leading.username, QStringLiteral("\\alice"));
        const LogonIdentity trailing = vindauga::resolveLogonIdentity(
            QStringLiteral("CORP\\"), TargetJoin::NotEntraJoined, false);
        QVERIFY(!trailing.explicitDomain);
    }
};

QTEST_MAIN(LogonIdentityTest)
#include "test_logonidentity.moc"
