#include "LogonIdentity.h"

#include <QRegularExpression>

namespace vindauga {

TargetJoin targetJoinFromRdp(const QString& rdpText) {
    static const QRegularExpression kProperty(
        QStringLiteral(R"RX(^[ \t]*targetisaadjoined[ \t]*:[ \t]*i[ \t]*:[ \t]*(\d+)[ \t]*\r?$)RX"),
        QRegularExpression::CaseInsensitiveOption | QRegularExpression::MultilineOption);
    TargetJoin join = TargetJoin::Unknown;
    auto it = kProperty.globalMatch(rdpText);
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        join = match.captured(1).toInt() != 0 ? TargetJoin::EntraJoined
                                               : TargetJoin::NotEntraJoined;
    }
    return join;
}

LogonIdentity resolveLogonIdentity(const QString& typedUsername, TargetJoin join, bool alternate) {
    const QString typed = typedUsername.trimmed();

    // DOMAIN\user, including the ".\AzureAD\user" spelling some guides use for
    // Entra-joined machines.
    QString rest = typed;
    if (rest.startsWith(QStringLiteral(".\\")))
        rest = rest.mid(2);
    const qsizetype slash = rest.indexOf(QLatin1Char('\\'));
    if (slash > 0 && slash < rest.size() - 1)
        return { rest.mid(slash + 1), rest.left(slash), true };

    const bool entraFirst = join != TargetJoin::NotEntraJoined;
    const bool useAzureAd = entraFirst != alternate;
    return { typed, useAzureAd ? QStringLiteral("AzureAD") : QString(), false };
}

} // namespace vindauga
