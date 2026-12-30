#pragma once
#include <QByteArray>

// Workaround for a FreeRDP regression. No FreeRDP dependency, so it is built (and tested)
// even without VINDAUGA_WITH_RDP.
namespace vindauga {

// FreeRDP 3.34.0-3.35.1 built without uriparser (as on Arch) validate the AVD gateway URL
// with a regex that only allows [a-zA-Z0-9./?=&%-] after the host. The URL carries a
// base64url token (RDmiGatewayToken=...), which nearly always contains '_', so the
// connection fails with "The connection failed at negotiating security settings" before
// anything is sent to the gateway. Fixed upstream in FreeRDP PR #14790.
//
// Returns the same URL with every other byte of the path and query percent-encoded
// ('_' becomes "%5F"), which that regex accepts and which means the same to the gateway.
// Scheme, host and port are left alone, and so are existing %XX sequences.
QByteArray escapeGatewayUrlForFreeRdp(const QByteArray& url);

} // namespace vindauga
