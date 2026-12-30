#pragma once
#include <QString>

// Which username/domain pair to present to the session host. No FreeRDP dependency, so
// it is built (and tested) even without VINDAUGA_WITH_RDP.
namespace vindauga {

// What the .rdp file says about how the session host is joined.
enum class TargetJoin {
    EntraJoined,    // targetisaadjoined:i:1
    NotEntraJoined, // targetisaadjoined:i:0 (AD DS, Entra Domain Services, hybrid)
    Unknown,        // the property is absent
};

// Reads targetisaadjoined from the .rdp text. The last occurrence wins, like FreeRDP's
// own .rdp parser.
TargetJoin targetJoinFromRdp(const QString& rdpText);

struct LogonIdentity {
    QString username;
    QString domain;
    // True when the user wrote DOMAIN\user: the domain is theirs and never second-guessed.
    bool explicitDomain = false;
};

// The session host validates the password itself, and what it accepts as the domain
// depends on how it is joined: an Entra-joined host wants the literal "AzureAD", a host
// joined to a real domain (AD DS, Entra Domain Services, hybrid) rejects that and wants
// the UPN on its own (empty domain) or its own domain name. See FreeRDP issue #11887.
//
// - "DOMAIN\user" is taken literally.
// - Otherwise the domain is guessed from `join`: "AzureAD" for EntraJoined and Unknown
//   (what every release up to 1.7.2 always sent, so setups that work keep working), empty
//   for NotEntraJoined.
// - `alternate` flips the guess to the other of the two. The caller uses it for one
//   retry after the host has rejected the logon, and remembers which one worked.
LogonIdentity resolveLogonIdentity(const QString& typedUsername, TargetJoin join, bool alternate);

} // namespace vindauga
