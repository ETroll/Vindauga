#include "RdpSession.h"

#include <QBuffer>
#include <QClipboard>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QGuiApplication>
#include <QMimeData>
#include <QPointer>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>

#include <freerdp/channels/disp.h>
#include <freerdp/client.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/disp.h>
#include <freerdp/client/file.h>
#include <freerdp/codec/color.h>
#include <freerdp/error.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/graphics.h>
#include <freerdp/input.h>
#include <freerdp/locale/keyboard.h>
#include <freerdp/settings.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/user.h>
#include <freerdp/channels/cliprdr.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#include <dlfcn.h>

#include "../Logging.h"
#include "GatewayUrlEscape.h"
#include "LogonIdentity.h"

namespace vindauga {

namespace {

// The context struct must begin with rdpClientContext (not just rdpContext): the FreeRDP
// helpers reused for AAD (client_cli_get_access_token, freerdp_client_get_aad_url) cast
// instance->context to rdpClientContext* internally. `self` gives the free C callbacks
// access to the owning RdpSession.
struct VindaugaRdpContext {
    rdpClientContext client;
    void* self = nullptr;
    // Set by vindaugaOnChannelConnected when the "disp" (Display Control) channel
    // connects; used by RdpSession::requestResize. Stays nullptr (and requestResize is a
    // no-op) if the server does not negotiate the channel.
    DispClientContext* disp = nullptr;
    // "Channel connected" only means the DVC tunnel is open, not that the server will
    // honour a DISPLAY_CONTROL_MONITOR_LAYOUT yet: MS-RDPEDISP requires the server's
    // DISPLAYCONTROL_CAPS_PDU (DispClientContext::DisplayControlCaps) to arrive first,
    // and a layout sent before that is silently ignored (SendMonitorLayout still returns
    // CHANNEL_RC_OK). Equivalent to the `activated` flag in FreeRDP's X11 client
    // (xf_disp.c).
    bool dispCapsReceived = false;
    // Set by vindaugaOnChannelConnected when the "cliprdr" (clipboard) channel connects.
    // Stays nullptr (and clipboard sync is a no-op) if the server does not negotiate the
    // channel (e.g. redirectclipboard:i:0 in the .rdp file).
    CliprdrClientContext* cliprdr = nullptr;
};

BOOL vindaugaGlobalInit() {
    return TRUE;
}

void vindaugaGlobalUninit() {}

// Builds https://<AzureActiveDirectory-host>/<tenantid>/oauth2/nativeclient, the same
// string FreeRDP's non-exported get_redirect_uri() builds internally when
// FreeRDP_UseCommonStdioCallbacks is TRUE (without it FreeRDP builds a Windows-specific
// ms-appx-web:// broker URI). Reconstructed here because the function is not exported.
QString vindaugaBuildRedirectPrefix(const rdpSettings* settings) {
    const char* adHost = freerdp_settings_get_string(settings, FreeRDP_GatewayAzureActiveDirectory);
    QString tenantId = QStringLiteral("common");
    if (freerdp_settings_get_bool(settings, FreeRDP_GatewayAvdUseTenantid)) {
        const char* t = freerdp_settings_get_string(settings, FreeRDP_GatewayAvdAadtenantid);
        if (t && *t)
            tenantId = QString::fromUtf8(t);
    }
    return QStringLiteral("https://%1/%2/oauth2/nativeclient")
        .arg(QString::fromUtf8(adHost && *adHost ? adHost : "login.microsoftonline.com"),
             tenantId);
}

// Replaces FreeRDP's manual "print URL / read stdin" step with a registered
// AadInteractiveAuth. URL construction and the token exchange (including PoP/req_cnf)
// remain FreeRDP's own logic via the exported freerdp_client_get_aad_url() /
// client_common_get_access_token(); nothing is generated or signed here.
//
// Without a registered AadInteractiveAuth (e.g. headless CLI testing) this falls back
// to FreeRDP's client_cli_get_access_token() (manual URL paste via stdin).
BOOL vindaugaGetCommonAccessToken(rdpContext* context, AccessTokenType tokenType, char** token,
                                  size_t count, ...) {
    auto* self = static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(context)->self);
    AadInteractiveAuth* auth = self ? self->aadInteractiveAuth() : nullptr;

    va_list ap;
    va_start(ap, count);
    QByteArray scope, reqCnf;
    if (tokenType == ACCESS_TOKEN_TYPE_AAD) {
        if (count < 2) {
            va_end(ap);
            qCWarning(lcRdp) << "ACCESS_TOKEN_TYPE_AAD with too few arguments:" << count;
            return FALSE;
        }
        scope = QByteArray(va_arg(ap, const char*));
        reqCnf = QByteArray(va_arg(ap, const char*));
    } else if (tokenType != ACCESS_TOKEN_TYPE_AVD) {
        va_end(ap);
        qCWarning(lcRdp) << "Unknown AccessTokenType:" << static_cast<int>(tokenType);
        return FALSE;
    }
    va_end(ap);

    // Silent path first: a registered AadTokenProvider (AuthManager's refresh token from
    // the feed sign-in) mints the token without a browser. The gateway (AVD) token uses
    // FreeRDP's own scope setting, which matches the feed sign-in's client ID and
    // resource; the RDSTLS (AAD) token passes FreeRDP's scope and proof-of-possession key
    // through unchanged.
    if (AadTokenProvider* provider = self ? self->aadTokenProvider() : nullptr) {
        QString providerScope;
        if (tokenType == ACCESS_TOKEN_TYPE_AAD) {
            providerScope = QString::fromUtf8(scope);
        } else {
            const char* avdScope =
                freerdp_settings_get_string(context->settings, FreeRDP_GatewayAvdScope);
            providerScope = QString::fromUtf8(avdScope ? avdScope : "");
        }
        if (!providerScope.isEmpty()) {
            const QString silentToken = provider->acquireAccessToken(
                providerScope, tokenType == ACCESS_TOKEN_TYPE_AAD ? QString::fromUtf8(reqCnf)
                                                                   : QString());
            if (!silentToken.isEmpty()) {
                qCInfo(lcRdp) << "Access token (type" << static_cast<int>(tokenType)
                              << ") obtained silently, length" << silentToken.size();
                *token = _strdup(silentToken.toUtf8().constData());
                return *token != nullptr;
            }
            qCInfo(lcRdp) << "Silent token acquisition failed for type"
                          << static_cast<int>(tokenType) << "— falling back to interactive";
        }
    }

    if (!auth) {
        qCDebug(lcRdp) << "No AadInteractiveAuth registered — using FreeRDP's manual "
                          "URL paste (fallback)";
        if (tokenType == ACCESS_TOKEN_TYPE_AAD)
            return client_cli_get_access_token(context->instance, tokenType, token, 2,
                                               scope.constData(), reqCnf.constData());
        return client_cli_get_access_token(context->instance, tokenType, token, 0);
    }

    // Force FreeRDP's internal redirect construction to the real "nativeclient" HTTPS
    // page (not the Windows broker URI); see vindaugaBuildRedirectPrefix.
    freerdp_settings_set_bool(context->settings, FreeRDP_UseCommonStdioCallbacks, TRUE);

    auto* cctx = reinterpret_cast<rdpClientContext*>(context);
    const freerdp_client_aad_type authReqType =
        tokenType == ACCESS_TOKEN_TYPE_AAD ? FREERDP_CLIENT_AAD_AUTH_REQUEST
                                            : FREERDP_CLIENT_AAD_AVD_AUTH_REQUEST;
    char* authUrlRaw = tokenType == ACCESS_TOKEN_TYPE_AAD
                            ? freerdp_client_get_aad_url(cctx, authReqType, scope.constData())
                            : freerdp_client_get_aad_url(cctx, authReqType);
    if (!authUrlRaw) {
        qCWarning(lcRdp) << "freerdp_client_get_aad_url (auth request) failed";
        return FALSE;
    }
    const QUrl authUrl(QString::fromUtf8(authUrlRaw));
    free(authUrlRaw);

    const QString redirectPrefix = vindaugaBuildRedirectPrefix(context->settings);
    qCDebug(lcRdp) << "Opening AAD capture view, redirectPrefix=" << redirectPrefix;
    const QString code = auth->captureAuthorizationCode(authUrl, redirectPrefix);
    if (code.isEmpty()) {
        qCWarning(lcRdp) << "No authorization code captured (cancelled/failed/timed out)";
        return FALSE;
    }
    const QByteArray codeUtf8 = code.toUtf8();

    const freerdp_client_aad_type tokenReqType =
        tokenType == ACCESS_TOKEN_TYPE_AAD ? FREERDP_CLIENT_AAD_TOKEN_REQUEST
                                            : FREERDP_CLIENT_AAD_AVD_TOKEN_REQUEST;
    char* tokenRequestRaw =
        tokenType == ACCESS_TOKEN_TYPE_AAD
            ? freerdp_client_get_aad_url(cctx, tokenReqType, scope.constData(),
                                         codeUtf8.constData(), reqCnf.constData())
            : freerdp_client_get_aad_url(cctx, tokenReqType, codeUtf8.constData());
    if (!tokenRequestRaw) {
        qCWarning(lcRdp) << "freerdp_client_get_aad_url (token request) failed";
        return FALSE;
    }

    char* tokenRaw = nullptr;
    const BOOL rc = client_common_get_access_token(context->instance, tokenRequestRaw, &tokenRaw);
    free(tokenRequestRaw);
    if (rc && tokenRaw) {
        *token = tokenRaw; // ownership passes to aad.c, which frees it
    } else {
        qCWarning(lcRdp) << "client_common_get_access_token failed";
    }
    return rc;
}

// See escapeGatewayUrlForFreeRdp(). Called from vindaugaAuthenticateEx because that is the
// one callback FreeRDP makes between storing the gateway URL from the ARM response
// (arm_fill_gateway_parameters) and validating it (wst_parse_url). The library's own
// check is looked up at run time and asked, so nothing is touched on a FreeRDP that has
// no such check (before 3.34.0, where the symbol does not exist) or that accepts the URL.
void escapeGatewayUrlIfFreeRdpRejectsIt(rdpSettings* settings) {
    using IsValidUrl = BOOL (*)(const char*);
    static const auto isValidUrl =
        reinterpret_cast<IsValidUrl>(dlsym(RTLD_DEFAULT, "winpr_str_is_valid_url"));
    const char* url = freerdp_settings_get_string(settings, FreeRDP_GatewayUrl);
    if (!isValidUrl || !url || !*url || isValidUrl(url))
        return;
    const QByteArray escaped = escapeGatewayUrlForFreeRdp(QByteArray(url));
    if (!isValidUrl(escaped.constData())) {
        qCWarning(lcRdp) << "FreeRDP rejects the gateway URL, also after escaping it";
        return;
    }
    if (freerdp_settings_set_string(settings, FreeRDP_GatewayUrl, escaped.constData()))
        qCInfo(lcRdp) << "Escaped the gateway URL to get past FreeRDP's URL check (FreeRDP PR #14790)";
}

BOOL vindaugaAuthenticateEx(freerdp* instance, char** username, char** password, char** domain,
                            rdp_auth_reason reason) {
    // pAuthenticateEx is documented as "return TRUE and empty (as in empty string)
    // credentials", but "on input the CURRENT value" means FreeRDP may already have set a
    // default (arm.c sets Domain to "AzureAD" if null before the AUTH_RDSTLS call). Only
    // fill in empty strings where the input is actually null; keep existing values
    // otherwise.
    qCDebug(lcRdp) << "AuthenticateEx called, reason=" << static_cast<int>(reason)
                    << "username(in) set=" << (*username != nullptr)
                    << "domain(in) set=" << (*domain != nullptr);

    if (reason == AUTH_RDSTLS)
        escapeGatewayUrlIfFreeRdpRejectsIt(instance->context->settings);

    // The session host validates a real username and password, whichever protocol
    // carries them: RDSTLS (what FreeRDP's ARM gateway code selects; the password goes
    // encrypted to the host's own certificate) or CredSSP/NLA. Neither an empty password
    // nor the AAD access token used as password is accepted, and without a WAM broker
    // this client cannot do the passwordless SSO Windows clients get. So ask for the
    // credentials through the registered RdstlsCredentialPrompt (a Qt Quick dialog backed
    // by the keychain, not the terminal). The gateway reasons (GW_AUTH_*) are not handled
    // here: the AVD gateway takes a token, see vindaugaGetCommonAccessToken.
    const bool hostLogon = reason == AUTH_RDSTLS || reason == AUTH_NLA || reason == AUTH_TLS ||
                           reason == AUTH_RDP;
    if (hostLogon && (!*password || !**password)) {
        auto* self = static_cast<RdpSession*>(
            reinterpret_cast<VindaugaRdpContext*>(instance->context)->self);
        RdstlsCredentialPrompt* prompt = self ? self->rdstlsCredentialPrompt() : nullptr;
        if (prompt) {
            const QString suggestedUsername = *username ? QString::fromUtf8(*username) : QString();
            const QString suggestedDomain = *domain ? QString::fromUtf8(*domain) : QString();
            const QStringList creds = prompt->requestCredentials(suggestedUsername, suggestedDomain);
            if (creds.size() != 3) {
                qCWarning(lcRdp) << "Desktop sign-in cancelled by user";
                return FALSE;
            }
            // The prompt's own domain value is ignored: which domain the host accepts
            // depends on how it is joined, see resolveLogonIdentity().
            const LogonIdentity identity = self->resolveLogon(creds.at(0));
            qCInfo(lcRdp) << "Desktop sign-in: domain"
                          << (identity.domain.isEmpty() ? QStringLiteral("<empty>")
                                                         : identity.domain)
                          << (identity.explicitDomain ? "(typed by the user)" : "(chosen automatically)");
            free(*username);
            free(*domain);
            free(*password);
            *username = _strdup(identity.username.toUtf8().constData());
            *domain = _strdup(identity.domain.toUtf8().constData());
            *password = _strdup(creds.at(2).toUtf8().constData());
        } else {
            qCDebug(lcRdp) << "No RdstlsCredentialPrompt registered — falling back to "
                              "empty credentials (confirmed insufficient)";
        }
    }

    if (!*username)
        *username = static_cast<char*>(calloc(1, 1));
    if (!*password)
        *password = static_cast<char*>(calloc(1, 1));
    if (!*domain)
        *domain = static_cast<char*>(calloc(1, 1));
    return *username && *password && *domain;
}

// FreeRDP already tried to validate the certificate itself before ever calling this (see
// tls_verify_certificate in libfreerdp/crypto/tls.c): it does a real X.509 chain
// verification via OpenSSL against the system trust store (X509_STORE_set_default_paths,
// i.e. the same CA bundle a browser would use) plus FreeRDP's own certs directory, and
// checks the hostname against the certificate's CN/SAN. For an ordinary publicly-CA-signed
// gateway certificate that succeeds and this callback is never invoked — nothing changes
// for the common case. Only when that chain/hostname check fails does FreeRDP fall back to
// its own known_hosts-style local cache (freerdp_certificate_store_contains_data): a
// fingerprint that matches a previously-accepted entry for this host is accepted silently,
// again without reaching here. This callback therefore only runs for a certificate FreeRDP
// could neither verify via the CA chain nor recognize from a prior manual acceptance — new
// (first connection to this host, no matching entry) or changed (a stored entry exists but
// the fingerprint differs, flags & VERIFY_CERT_FLAG_CHANGED, handled by
// vindaugaVerifyChangedCertificateEx instead) — so the only safe default without a
// registered CertificatePrompt is to reject; silently accepting here is exactly the MITM
// exposure this callback exists to prevent.
DWORD vindaugaVerifyCertificateEx(freerdp* instance, const char* host, UINT16 port,
                                  const char* commonName, const char* subject,
                                  const char* issuer, const char* fingerprint, DWORD flags) {
    auto* self =
        static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(instance->context)->self);
    CertificatePrompt* prompt = self ? self->certificatePrompt() : nullptr;
    if (!prompt) {
        qCWarning(lcRdp) << "No CertificatePrompt registered — rejecting unverified TLS "
                             "certificate for"
                          << host;
        return 0;
    }

    CertificateInfo info;
    info.host = QString::fromUtf8(host ? host : "");
    info.port = port;
    info.commonName = QString::fromUtf8(commonName ? commonName : "");
    info.subject = QString::fromUtf8(subject ? subject : "");
    info.issuer = QString::fromUtf8(issuer ? issuer : "");
    info.fingerprint = QString::fromUtf8(fingerprint ? fingerprint : "");
    info.hostMismatch = (flags & VERIFY_CERT_FLAG_MISMATCH) != 0;

    switch (prompt->promptForCertificate(info)) {
    case CertificatePrompt::Decision::AcceptAlways:
        return 1;
    case CertificatePrompt::Decision::AcceptOnce:
        return 2;
    case CertificatePrompt::Decision::Reject:
    default:
        return 0;
    }
}

// Counterpart of vindaugaVerifyCertificateEx for a certificate that differs from the one
// previously stored for this host (FreeRDP calls this instead of VerifyCertificateEx in
// that case). Same accept/reject contract; additionally surfaces the previously-trusted
// certificate's details so the user can tell a legitimate renewal from a substitution.
DWORD vindaugaVerifyChangedCertificateEx(freerdp* instance, const char* host, UINT16 port,
                                         const char* commonName, const char* subject,
                                         const char* issuer, const char* fingerprint,
                                         const char* oldSubject, const char* oldIssuer,
                                         const char* oldFingerprint, DWORD flags) {
    auto* self =
        static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(instance->context)->self);
    CertificatePrompt* prompt = self ? self->certificatePrompt() : nullptr;
    if (!prompt) {
        qCWarning(lcRdp) << "No CertificatePrompt registered — rejecting changed TLS "
                             "certificate for"
                          << host;
        return 0;
    }

    CertificateInfo info;
    info.host = QString::fromUtf8(host ? host : "");
    info.port = port;
    info.commonName = QString::fromUtf8(commonName ? commonName : "");
    info.subject = QString::fromUtf8(subject ? subject : "");
    info.issuer = QString::fromUtf8(issuer ? issuer : "");
    info.fingerprint = QString::fromUtf8(fingerprint ? fingerprint : "");
    info.isChanged = true;
    info.hostMismatch = (flags & VERIFY_CERT_FLAG_MISMATCH) != 0;
    info.oldSubject = QString::fromUtf8(oldSubject ? oldSubject : "");
    info.oldIssuer = QString::fromUtf8(oldIssuer ? oldIssuer : "");
    info.oldFingerprint = QString::fromUtf8(oldFingerprint ? oldFingerprint : "");

    switch (prompt->promptForCertificate(info)) {
    case CertificatePrompt::Decision::AcceptAlways:
        return 1;
    case CertificatePrompt::Decision::AcceptOnce:
        return 2;
    case CertificatePrompt::Decision::Reject:
    default:
        return 0;
    }
}

// Upper bound for a clipboard image in either direction; cliprdr itself allows much more,
// but a runaway paste would only stall the session and exhaust memory.
constexpr qsizetype kMaxClipboardImageBytes = 64 * 1024 * 1024;

// CF_DIB is a BITMAPINFO followed by the pixel data, i.e. a BMP file without its 14-byte
// BITMAPFILEHEADER. Qt's BMP reader needs that header, so rebuild it: the pixel data
// offset is the info header plus any BI_BITFIELDS masks and colour table.
QImage vindaugaImageFromDib(const QByteArray& dib) {
    constexpr qsizetype kFileHeaderSize = 14;
    constexpr quint32 kBiBitfields = 3;
    if (dib.size() < 40 || dib.size() > kMaxClipboardImageBytes)
        return {};

    const auto* d = reinterpret_cast<const uchar*>(dib.constData());
    auto u32 = [d](int off) {
        return quint32(d[off]) | quint32(d[off + 1]) << 8 | quint32(d[off + 2]) << 16 |
               quint32(d[off + 3]) << 24;
    };
    const quint32 headerSize = u32(0);
    if (headerSize < 40 || headerSize > 124 || qsizetype(headerSize) > dib.size())
        return {};
    const qint32 width = qint32(u32(4));
    const qint32 height = qint32(u32(8));
    const quint32 bitCount = quint32(d[14]) | quint32(d[15]) << 8;
    const quint32 compression = u32(16);
    // Only uncompressed pixels: an RLE/JPEG/PNG DIB could decode to far more than its wire
    // size, so the byte cap above would no longer bound the decoded raster.
    constexpr quint32 kBiRgb = 0;
    if (compression != kBiRgb && compression != kBiBitfields)
        return {};
    if (width <= 0 || height == 0 || height == std::numeric_limits<qint32>::min() ||
        (bitCount != 1 && bitCount != 4 && bitCount != 8 && bitCount != 16 && bitCount != 24 &&
         bitCount != 32))
        return {};
    const quint64 absHeight = quint64(height < 0 ? -qint64(height) : height);
    if (quint64(width) * absHeight * 4 > quint64(kMaxClipboardImageBytes))
        return {};
    quint32 colorsUsed = u32(32);
    if (colorsUsed == 0 && bitCount <= 8)
        colorsUsed = 1u << bitCount;

    // Only the 40-byte header is followed by separate masks; V4/V5 headers embed them.
    const quint32 masks = (compression == kBiBitfields && headerSize == 40) ? 12 : 0;
    // A packed DIB carries any V5 colour profile after the pixels (as in a BMP file), so it
    // does not move the pixel offset.
    const quint64 pixelOffset =
        quint64(kFileHeaderSize) + headerSize + masks + quint64(colorsUsed) * 4;
    if (pixelOffset > quint64(dib.size()) + kFileHeaderSize)
        return {};

    QByteArray bmp;
    bmp.reserve(kFileHeaderSize + dib.size());
    const quint32 fileSize = quint32(kFileHeaderSize + dib.size());
    bmp.append("BM", 2);
    for (quint32 v : {fileSize, 0u, quint32(pixelOffset)})
        for (int i = 0; i < 4; ++i)
            bmp.append(char((v >> (8 * i)) & 0xff));
    bmp.append(dib);

    QImage image;
    image.loadFromData(bmp, "BMP");
    return image;
}

// Inverse of the above: Qt writes a bottom-up 24-bit BITMAPINFOHEADER BMP for opaque
// images, whose file header is dropped. Alpha is flattened, which is what Windows
// applications expect from CF_DIB anyway.
QByteArray vindaugaDibFromImage(const QImage& image) {
    if (image.isNull())
        return {};
    QByteArray bmp;
    QBuffer buffer(&bmp);
    buffer.open(QIODevice::WriteOnly);
    if (!image.convertToFormat(QImage::Format_RGB32).save(&buffer, "BMP"))
        return {};
    if (bmp.size() <= 14 || bmp.size() - 14 > kMaxClipboardImageBytes)
        return {};
    return bmp.mid(14);
}

// Registered clipboard format "HTML Format" (CF_HTML). The id is only meaningful per peer:
// the server announces it by name in its format list, and for what we announce any id in
// the registered range works as long as we answer requests for it.
constexpr char kHtmlFormatName[] = "HTML Format";
constexpr uint32_t kLocalHtmlFormatId = 0xC100;

// A fully fetched server clipboard, applied to QClipboard in one go so text and HTML end up
// in the same QMimeData.
struct RemoteClipboardData {
    bool hasText = false;
    bool hasHtml = false;
    bool hasImage = false;
    QString text;
    QString html;
    QImage image;
};

// CF_HTML is an ASCII header (Version, StartHTML, EndHTML, StartFragment, EndFragment as byte
// offsets into the payload) followed by UTF-8 markup. Returns the whole markup document, or
// the fragment if the document range is unusable, or empty if the header cannot be trusted.
QString vindaugaHtmlFromCfHtml(const QByteArray& data) {
    // The header is a handful of short lines at the start; never scan further than that.
    constexpr qsizetype kMaxHeaderBytes = 1024;
    const QByteArray header = data.left(kMaxHeaderBytes);
    qsizetype headerEnd = 0; // end of the last header line we recognised
    auto readOffset = [&](const char* key) -> qsizetype {
        const qsizetype at = header.indexOf(key);
        if (at < 0)
            return -1;
        const qsizetype start = at + qsizetype(std::strlen(key));
        const qsizetype end = header.indexOf('\n', start);
        if (end < 0)
            return -1;
        bool ok = false;
        const qint64 v = header.mid(start, end - start).trimmed().toLongLong(&ok);
        headerEnd = std::max(headerEnd, end + 1);
        return ok && v >= 0 && v <= data.size() ? qsizetype(v) : -1;
    };
    const qsizetype startHtml = readOffset("StartHTML:");
    const qsizetype endHtml = readOffset("EndHTML:");
    const qsizetype startFragment = readOffset("StartFragment:");
    const qsizetype endFragment = readOffset("EndFragment:");
    auto slice = [&data](qsizetype from, qsizetype to) {
        return QString::fromUtf8(data.constData() + from, to - from);
    };
    // Ranges must start after the header; the fragment, when both are given, lies inside the
    // document. StartHTML may legitimately be -1 (no context), then only the fragment counts.
    const bool htmlOk = startHtml >= headerEnd && endHtml > startHtml;
    const bool fragmentOk = startFragment >= headerEnd && endFragment > startFragment &&
                            (!htmlOk || (startFragment >= startHtml && endFragment <= endHtml));
    if (htmlOk && (startFragment < 0 || fragmentOk))
        return slice(startHtml, endHtml);
    if (fragmentOk)
        return slice(startFragment, endFragment);
    return {};
}

// Wraps Qt's HTML in a CF_HTML payload with the Start/EndFragment markers Windows
// applications look for.
QByteArray vindaugaCfHtmlFromHtml(const QString& html) {
    static const QByteArray kStart = "<!--StartFragment-->";
    static const QByteArray kEnd = "<!--EndFragment-->";
    QByteArray doc = html.toUtf8();
    if (doc.isEmpty() || doc.size() > kMaxClipboardImageBytes)
        return {};
    // Reuse existing markers only as one ordered pair; anything else is stripped and replaced,
    // otherwise the advertised fragment offsets would not match the text.
    const qsizetype existingStart = doc.indexOf(kStart);
    if (existingStart < 0 || doc.indexOf(kEnd, existingStart + kStart.size()) < 0) {
        doc.replace(kStart, "");
        doc.replace(kEnd, "");
        const QByteArray lower = doc.toLower(); // ASCII lowering keeps byte offsets intact
        const qsizetype bodyOpen = lower.indexOf("<body");
        const qsizetype bodyOpenEnd = bodyOpen >= 0 ? lower.indexOf('>', bodyOpen) : -1;
        const qsizetype bodyClose = lower.lastIndexOf("</body");
        if (bodyOpenEnd >= 0 && bodyClose > bodyOpenEnd) {
            doc.insert(bodyClose, kEnd);
            doc.insert(bodyOpenEnd + 1, kStart);
        } else {
            doc = "<html><body>" + kStart + doc + kEnd + "</body></html>";
        }
    }
    const auto header = [](qsizetype a, qsizetype b, qsizetype c, qsizetype d) {
        return QByteArray("Version:0.9\r\nStartHTML:") + QByteArray::number(a).rightJustified(10, '0') +
               "\r\nEndHTML:" + QByteArray::number(b).rightJustified(10, '0') +
               "\r\nStartFragment:" + QByteArray::number(c).rightJustified(10, '0') +
               "\r\nEndFragment:" + QByteArray::number(d).rightJustified(10, '0') + "\r\n";
    };
    const qsizetype headerSize = header(0, 0, 0, 0).size(); // fixed width
    const qsizetype fragStart = doc.indexOf(kStart) + kStart.size();
    const qsizetype fragEnd = doc.indexOf(kEnd, fragStart);
    if (fragStart < kStart.size() || fragEnd < fragStart)
        return {};
    QByteArray out = header(headerSize, headerSize + doc.size(), headerSize + fragStart,
                            headerSize + fragEnd);
    out += doc;
    out.append('\0');
    return out;
}

// cliprdr (clipboard) channel callbacks. All run on cliprdr's own dedicated channel
// thread (channel_client_thread_proc), not on the session's worker thread, unlike
// disp/RDPGFX; see RdpSession.h at requestRemoteClipboard /
// respondWithLocalClipboard for why that matters. QClipboard access (a GUI-thread
// API) happens inside RdpSession::setLocalClipboard*/localClipboard*, not
// here.
UINT vindaugaCliprdrMonitorReady(CliprdrClientContext* context,
                                 const CLIPRDR_MONITOR_READY* /*monitorReady*/) {
    // Channel is ready: send our capabilities and announce any existing local clipboard
    // content right away so pasting into the session works even if it was copied before
    // connecting (same behaviour as mstsc/xfreerdp). Queued onto the worker thread: the
    // announcement needs a blocking GUI-thread hop to inspect the clipboard.
    auto* self = static_cast<RdpSession*>(
        reinterpret_cast<VindaugaRdpContext*>(context->rdpcontext)->self);
    if (self)
        QMetaObject::invokeMethod(self, "onClipboardMonitorReady", Qt::QueuedConnection);
    return CHANNEL_RC_OK;
}

UINT vindaugaCliprdrServerFormatList(CliprdrClientContext* context,
                                     const CLIPRDR_FORMAT_LIST* formatList) {
    // The protocol requires a response regardless of whether we use any of the offered
    // formats. Safe synchronously: it is only a reply to what we just received, not a new
    // outgoing request (matches xfreerdp's reference implementation).
    CLIPRDR_FORMAT_LIST_RESPONSE response = {};
    response.common.msgType = CB_FORMAT_LIST_RESPONSE;
    response.common.msgFlags = CB_RESPONSE_OK;
    context->ClientFormatListResponse(context, &response);

    // Pick what to fetch. Text comes first and brings HTML along when offered (a spreadsheet
    // range, a web page), so both land on the local clipboard together; without text an image
    // beats HTML, which for images only references files we could not serve anyway.
    bool hasText = false;
    bool hasDib = false;
    uint32_t htmlId = 0;
    for (UINT32 i = 0; i < formatList->numFormats; ++i) {
        const CLIPRDR_FORMAT& f = formatList->formats[i];
        if (f.formatId == CF_UNICODETEXT)
            hasText = true;
        else if (f.formatId == CF_DIB)
            hasDib = true;
        else if (f.formatName && std::strcmp(f.formatName, kHtmlFormatName) == 0)
            htmlId = f.formatId;
    }
    std::vector<uint32_t> wanted;
    if (hasText) {
        wanted.push_back(CF_UNICODETEXT);
        if (htmlId)
            wanted.push_back(htmlId);
    } else if (hasDib) {
        wanted.push_back(CF_DIB);
    } else if (htmlId) {
        wanted.push_back(htmlId);
    }
    if (wanted.empty())
        return CHANNEL_RC_OK;

    // Lazy fetch: the protocol only announces formats here; the content is requested
    // separately (the reply arrives in vindaugaCliprdrServerFormatDataResponse). Never
    // call ClientFormatDataRequest synchronously from here; see RdpSession.h at
    // requestRemoteClipboard.
    auto* self = static_cast<RdpSession*>(
        reinterpret_cast<VindaugaRdpContext*>(context->rdpcontext)->self);
    if (self)
        QMetaObject::invokeMethod(
            self, [self, wanted = std::move(wanted)]() { self->requestRemoteClipboard(wanted); },
            Qt::QueuedConnection);
    return CHANNEL_RC_OK;
}

UINT vindaugaCliprdrServerFormatDataResponse(CliprdrClientContext* context,
                                             const CLIPRDR_FORMAT_DATA_RESPONSE* response) {
    auto* self = static_cast<RdpSession*>(
        reinterpret_cast<VindaugaRdpContext*>(context->rdpcontext)->self);
    if (!self)
        return CHANNEL_RC_OK;

    // Always completes the outstanding request, whether or not it carries data, so a failed
    // response cannot stall the next one. dataLen is an untrusted 32-bit value: bounded
    // before anything is copied.
    const bool ok = (response->common.msgFlags & CB_RESPONSE_OK) && response->requestedFormatData &&
                    response->common.dataLen != 0 &&
                    response->common.dataLen <= kMaxClipboardImageBytes;
    self->onRemoteClipboardResponse(response->requestedFormatData, response->common.dataLen, ok);
    return CHANNEL_RC_OK;
}

UINT vindaugaCliprdrServerFormatDataRequest(CliprdrClientContext* context,
                                            const CLIPRDR_FORMAT_DATA_REQUEST* request) {
    if (request->requestedFormatId != CF_UNICODETEXT && request->requestedFormatId != CF_DIB &&
        request->requestedFormatId != kLocalHtmlFormatId) {
        // Fast rejection: nothing to fetch for an unsupported format. Safe synchronously
        // (no GUI-thread access involved; matches xfreerdp's "format not found" fast path
        // in xf_cliprdr_server_format_data_request).
        CLIPRDR_FORMAT_DATA_RESPONSE response = {};
        response.common.msgType = CB_FORMAT_DATA_RESPONSE;
        response.common.msgFlags = CB_RESPONSE_FAIL;
        return context->ClientFormatDataResponse(context, &response);
    }

    // Do not call ClientFormatDataResponse synchronously from here when real data must
    // be fetched (that also needs a blocking GUI-thread hop for QClipboard); see
    // RdpSession.h at respondWithLocalClipboard.
    auto* self = static_cast<RdpSession*>(
        reinterpret_cast<VindaugaRdpContext*>(context->rdpcontext)->self);
    if (!self) {
        // RdpSession is gone (session shutting down): answer FAIL synchronously rather
        // than nothing, otherwise the server waits for a reply that never comes.
        CLIPRDR_FORMAT_DATA_RESPONSE response = {};
        response.common.msgType = CB_FORMAT_DATA_RESPONSE;
        response.common.msgFlags = CB_RESPONSE_FAIL;
        return context->ClientFormatDataResponse(context, &response);
    }
    const uint32_t formatId = request->requestedFormatId;
    QMetaObject::invokeMethod(self, [self, formatId]() { self->respondWithLocalClipboard(formatId); },
                              Qt::QueuedConnection);
    return CHANNEL_RC_OK;
}

// Called by FreeRDP when the server's DISPLAYCONTROL_CAPS_PDU arrives; this, not
// "channel connected", is the real "you may now send DISPLAY_CONTROL_MONITOR_LAYOUT"
// signal (see dispCapsReceived). Registered on vctx->disp->DisplayControlCaps in
// vindaugaOnChannelConnected, where vctx->disp->custom is pointed back at the
// rdpContext so `self` is reachable from here.
UINT vindaugaDispCaps(DispClientContext* context, UINT32 /*maxNumMonitors*/,
                      UINT32 /*maxMonitorAreaFactorA*/, UINT32 /*maxMonitorAreaFactorB*/) {
    auto* vctx = reinterpret_cast<VindaugaRdpContext*>(context->custom);
    if (!vctx)
        return CHANNEL_RC_OK;
    vctx->dispCapsReceived = true;
    qCInfo(lcRdp) << "Display Control channel reported ready (DisplayControlCaps)";

    auto* self = static_cast<RdpSession*>(vctx->self);
    if (self && self->lastRequestedResize().isValid()) {
        qCInfo(lcRdp) << "Re-sending stored resize (disp channel now ACTUALLY ready):"
                      << self->lastRequestedResize() << "scale=" << self->lastRequestedScale();
        self->requestResize(self->lastRequestedResize(), self->lastRequestedScale());
    }
    return CHANNEL_RC_OK;
}

// Thin wrapper around freerdp_client_OnChannelConnectedEventHandler (still needed
// unchanged for RDPGFX, see vindaugaPreConnect) that additionally captures the "disp"
// channel's DispClientContext* for requestResize() and the "cliprdr" channel's
// CliprdrClientContext*, registering the callbacks above on the latter. e->pInterface is
// the client context pointer for the named channel (ChannelConnectedEventArgs,
// freerdp/event.h).
void vindaugaOnChannelConnected(void* context, const ChannelConnectedEventArgs* e) {
    freerdp_client_OnChannelConnectedEventHandler(context, e);
    if (!e->name)
        return;
    if (std::strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0) {
        auto* disp = reinterpret_cast<DispClientContext*>(e->pInterface);
        reinterpret_cast<VindaugaRdpContext*>(context)->disp = disp;
        // Do not send a resize from here: the channel is only "connected" (DVC tunnel
        // open), not necessarily ready to accept a layout yet; see vindaugaDispCaps.
        disp->custom = context; // lets vindaugaDispCaps reach vctx/self
        disp->DisplayControlCaps = vindaugaDispCaps;
        qCInfo(lcRdp) << "Display Control channel connected (dynamic resolution available, "
                         "waiting for DisplayControlCaps before sending resize)";
    } else if (std::strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
        auto* cliprdr = reinterpret_cast<CliprdrClientContext*>(e->pInterface);
        reinterpret_cast<VindaugaRdpContext*>(context)->cliprdr = cliprdr;
        // A fresh channel (e.g. after auto-reconnect) cannot answer a request from the old one.
        if (auto* self = reinterpret_cast<VindaugaRdpContext*>(context)->self)
            static_cast<RdpSession*>(self)->resetRemoteClipboardRequests();
        cliprdr->MonitorReady = vindaugaCliprdrMonitorReady;
        cliprdr->ServerFormatList = vindaugaCliprdrServerFormatList;
        cliprdr->ServerFormatDataRequest = vindaugaCliprdrServerFormatDataRequest;
        cliprdr->ServerFormatDataResponse = vindaugaCliprdrServerFormatDataResponse;
        qCDebug(lcRdp) << "Clipboard channel (cliprdr) connected";
    }
}

// Thin wrapper around freerdp_client_OnChannelDisconnectedEventHandler that also clears
// VindaugaRdpContext::cliprdr/disp when the channel disconnects. Without this, an
// already-queued requestRemoteClipboard/respondWithLocalClipboard (or a late
// requestResize) could run after FreeRDP has freed the channel context (use after
// free). The null checks in those methods only protect if the pointer is cleared here.
void vindaugaOnChannelDisconnected(void* context, const ChannelDisconnectedEventArgs* e) {
    freerdp_client_OnChannelDisconnectedEventHandler(context, e);
    if (!e->name)
        return;
    if (std::strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0) {
        auto* vctx = reinterpret_cast<VindaugaRdpContext*>(context);
        vctx->disp = nullptr;
        vctx->dispCapsReceived = false; // symmetric with disp above
    } else if (std::strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
        reinterpret_cast<VindaugaRdpContext*>(context)->cliprdr = nullptr;
    }
}

BOOL vindaugaPreConnect(freerdp* instance) {
    if (!freerdp_client_load_channels(instance)) {
        qCWarning(lcRdp) << "freerdp_client_load_channels failed";
        return FALSE;
    }
    // AVD session hosts render via the RDPGFX (Graphics Pipeline) channel, not the legacy
    // GDI bitmap-update path that the EndPaint hook alone covers. Without this
    // subscription the connection stays "connected" but frameReady is never emitted:
    // freerdp_client_OnChannelConnectedEventHandler calls gdi_graphics_pipeline_init()
    // when the rdpgfx channel connects, which routes RDPGFX updates into the same
    // gdi->primary_buffer that EndPaint reads.
    if (PubSub_SubscribeChannelConnected(instance->context->pubSub,
                                         vindaugaOnChannelConnected) < 0) {
        qCWarning(lcRdp) << "PubSub_SubscribeChannelConnected failed";
        return FALSE;
    }
    if (PubSub_SubscribeChannelDisconnected(instance->context->pubSub,
                                            vindaugaOnChannelDisconnected) < 0) {
        qCWarning(lcRdp) << "PubSub_SubscribeChannelDisconnected failed";
        return FALSE;
    }
    return TRUE;
}

// Reads hwnd->cinvalid/ninvalid, the list of disjoint dirty rectangles FreeRDP's GDI
// already builds per EndPaint (gdi_InvalidateRegion appends every rect to this
// unbounded, realloc-grown array while also growing hwnd->invalid to the bounding box).
// The bounding box alone is often a coarse overapproximation (e.g. a video window in one
// corner plus a blinking cursor elsewhere merge into one huge rect covering everything
// in between), so using the rect list copies less pixel data per EndPaint.
//
// gdi_init has set the local framebuffer format to PIXEL_FORMAT_BGRA32, which in memory
// (little-endian) is byte-for-byte identical to QImage::Format_ARGB32; no conversion.
BOOL vindaugaEndPaint(rdpContext* context) {
    rdpGdi* gdi = context->gdi;
    if (!gdi || gdi->suppressOutput)
        return TRUE;

    HGDI_WND hwnd = gdi->primary->hdc->hwnd;
    if (!hwnd || !hwnd->invalid || hwnd->invalid->null)
        return TRUE;

    auto* self = static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(context)->self);
    if (self) {
        // QImage wrapper over the GDI buffer, copied per region below because GDI reuses
        // the buffer on the next update (otherwise the frame data could change under the
        // UI thread, which paints asynchronously via Qt::QueuedConnection).
        const QImage frame(gdi->primary_buffer, gdi->width, gdi->height, gdi->stride,
                           QImage::Format_ARGB32);

        QList<std::pair<QImage, QRect>> regions;
        if (hwnd->cinvalid && hwnd->ninvalid > 0) {
            regions.reserve(static_cast<qsizetype>(hwnd->ninvalid));
            for (INT32 i = 0; i < hwnd->ninvalid; ++i) {
                const GDI_RGN& rgn = hwnd->cinvalid[i];
                if (rgn.null || rgn.w <= 0 || rgn.h <= 0)
                    continue;
                const QRect rect(rgn.x, rgn.y, rgn.w, rgn.h);
                regions.append({frame.copy(rect), rect});
            }
        }
        if (regions.isEmpty()) {
            // Defensive fallback: every known FreeRDP code path fills hwnd->cinvalid
            // together with hwnd->invalid (via gdi_InvalidateRegion), so this branch
            // should never be hit, but it guards against an unknown path that only sets
            // hwnd->invalid directly.
            const GDI_RGN* rgn = hwnd->invalid;
            const QRect damage(rgn->x, rgn->y, rgn->w, rgn->h);
            regions.append({frame.copy(damage), damage});
        }
        self->notifyFrameReady(regions);
    }

    hwnd->invalid->null = TRUE;
    hwnd->ninvalid = 0;
    return TRUE;
}

BOOL vindaugaDesktopResize(rdpContext* context) {
    rdpGdi* gdi = context->gdi;
    if (!gdi)
        return TRUE;

    const UINT32 width = freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopWidth);
    const UINT32 height = freerdp_settings_get_uint32(context->settings, FreeRDP_DesktopHeight);
    if (!gdi_resize(gdi, width, height)) {
        qCWarning(lcRdp) << "gdi_resize failed";
        return FALSE;
    }

    auto* self = static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(context)->self);
    if (self)
        self->notifyDesktopResized(QSize(static_cast<int>(width), static_cast<int>(height)));
    return TRUE;
}

// Mouse pointer shape. The server sends Pointer_New/Set/SetNull/SetDefault (via the
// rdpPointer prototype registered with graphics_register_pointer in vindaugaClientNew)
// on the same thread as BeginPaint/EndPaint/DesktopResize: the session's worker thread,
// inside freerdp_check_event_handles(), not cliprdr's dedicated channel thread. Emitting
// directly from here is safe; Qt::AutoConnection queues to the GUI thread, same as
// notifyFrameReady.
struct VindaugaPointer {
    rdpPointer pointer;         // must be the first member; FreeRDP casts rdpPointer* to this
    BYTE* pixels = nullptr;     // ARGB32, pointer.width*pointer.height*4 bytes, set in New
};

BOOL vindaugaPointerNew(rdpContext* context, rdpPointer* pointer) {
    if (!context->gdi)
        return FALSE;
    auto* vp = reinterpret_cast<VindaugaPointer*>(pointer);
    const size_t size = static_cast<size_t>(pointer->width) * pointer->height * 4;
    vp->pixels = static_cast<BYTE*>(malloc(size));
    if (!vp->pixels)
        return FALSE;
    // PIXEL_FORMAT_BGRA32 is byte-for-byte identical to QImage::Format_ARGB32 in memory
    // (little-endian), so the buffer can be wrapped in a QImage in vindaugaPointerSet
    // without conversion. The FreeRDP helper handles both 32bpp ARGB and legacy 1bpp
    // AND/XOR mask pointers, including transparency.
    if (!freerdp_image_copy_from_pointer_data(vp->pixels, PIXEL_FORMAT_BGRA32, 0, 0, 0,
                                              pointer->width, pointer->height,
                                              pointer->xorMaskData, pointer->lengthXorMask,
                                              pointer->andMaskData, pointer->lengthAndMask,
                                              pointer->xorBpp, &context->gdi->palette)) {
        qCWarning(lcRdp) << "freerdp_image_copy_from_pointer_data failed (pointer shape)";
        free(vp->pixels);
        vp->pixels = nullptr;
        return FALSE;
    }
    return TRUE;
}

void vindaugaPointerFree(rdpContext* /*context*/, rdpPointer* pointer) {
    auto* vp = reinterpret_cast<VindaugaPointer*>(pointer);
    free(vp->pixels);
    vp->pixels = nullptr;
}

BOOL vindaugaPointerSet(rdpContext* context, rdpPointer* pointer) {
    auto* vp = reinterpret_cast<VindaugaPointer*>(pointer);
    auto* self = static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(context)->self);
    if (self && vp->pixels && pointer->width > 0 && pointer->height > 0) {
        // Deep copy (.copy()): vp->pixels is owned by FreeRDP's pointer object and may be
        // freed (vindaugaPointerFree, e.g. on cache eviction) any time after this call
        // returns; a QImage wrapping the raw buffer would not keep the data alive.
        const QImage view(vp->pixels, static_cast<int>(pointer->width),
                          static_cast<int>(pointer->height), static_cast<int>(pointer->width) * 4,
                          QImage::Format_ARGB32);
        self->notifyCursorChanged(
            view.copy(),
            QPoint(static_cast<int>(pointer->xPos), static_cast<int>(pointer->yPos)));
    }
    return TRUE;
}

BOOL vindaugaPointerSetNull(rdpContext* context) {
    auto* self = static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(context)->self);
    if (self)
        self->notifyCursorHidden();
    return TRUE;
}

BOOL vindaugaPointerSetDefault(rdpContext* context) {
    auto* self = static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(context)->self);
    if (self)
        self->notifyCursorReset();
    return TRUE;
}

BOOL vindaugaPostConnect(freerdp* instance) {
    // gdi_init() must run here rather than in the constructor: FreeRDP >= 3.31 requires
    // context->cache, which the core creates during the connect/capability negotiation
    // sequence. PostConnect is FreeRDP's documented point for this call.
    if (!gdi_init(instance, PIXEL_FORMAT_BGRA32)) {
        qCWarning(lcRdp) << "gdi_init failed (in PostConnect)";
        return FALSE;
    }
    instance->context->update->EndPaint = vindaugaEndPaint;
    instance->context->update->DesktopResize = vindaugaDesktopResize;
    return TRUE;
}

// FreeRDP calls this inside freerdp_connect() when a temporary condition blocks the
// connection and a retry may succeed; ERRCONNECT_TARGET_BOOTING (a deallocated AVD
// session host that Azure boots automatically) is exactly that situation. Because the
// retry happens inside the same freerdp_connect() call, the AAD/RDSTLS callbacks (already
// completed earlier in the sequence) are not re-run, so there are no repeated prompts.
// Returns milliseconds to wait before the next attempt, or -1 to give up (FreeRDP then
// treats it as a final failure, as if no callback were registered).
// Mid-session reconnect (see runConnectionLoop): attempts and the pause between them.
// 20 x 5 s = 100 s covers a Wi-Fi roam, a VPN re-key or a laptop resume without being
// so long that a genuinely dead link keeps the spinner up for ages.
constexpr UINT32 kReconnectMaxAttempts = 20;
constexpr DWORD kReconnectDelayMs = 5000;

SSIZE_T vindaugaRetryDialog(freerdp* instance, const char* what, size_t current, void* /*userarg*/) {
    constexpr size_t kMaxAttempts = 20;   // ~20 x 15 s = 5 min, matching Azure's "up to 5 minutes"
    constexpr SSIZE_T kDelayMs = 15000;
    const QString whatRaw = QString::fromUtf8(what ? what : "");
    // FreeRDP's `what` is an internal tag; the only one it uses today is "arm-transport"
    // (libfreerdp/core/gateway/arm.c), which means the session host is being started.
    // Shown to the user as the status line, with "(attempt/max)" appended by the UI.
    const QString whatStr = whatRaw == QLatin1String("arm-transport")
                                ? QStringLiteral("Waiting for the session host to start")
                                : whatRaw;
    if (current >= kMaxAttempts) {
        qCWarning(lcRdp) << "RetryDialog: giving up after" << current << "attempts (" << whatStr
                         << ")";
        return -1;
    }
    qCInfo(lcRdp) << "RetryDialog:" << whatStr << "— attempt" << (current + 1) << "of"
                  << kMaxAttempts << "— waiting" << (kDelayMs / 1000) << "s";
    auto* self =
        static_cast<RdpSession*>(reinterpret_cast<VindaugaRdpContext*>(instance->context)->self);
    if (self)
        self->notifyReconnecting(whatStr, static_cast<int>(current) + 1,
                                 static_cast<int>(kMaxAttempts));
    return kDelayMs;
}

BOOL vindaugaClientNew(freerdp* instance, rdpContext* context) {
    instance->PreConnect = vindaugaPreConnect;
    instance->PostConnect = vindaugaPostConnect;
    instance->AuthenticateEx = vindaugaAuthenticateEx;
    instance->VerifyCertificateEx = vindaugaVerifyCertificateEx;
    instance->VerifyChangedCertificateEx = vindaugaVerifyChangedCertificateEx;
    instance->RetryDialog = vindaugaRetryDialog;

    // Register the rdpPointer prototype for pointer shapes (New/Free/Set/SetNull/
    // SetDefault), following FreeRDP's own clients (xf_graphics_init). context->graphics
    // already exists here (created by freerdp_client_context_new before ClientNew);
    // context->gdi does not yet (gdi_init runs in vindaugaPostConnect), which is fine
    // because the callbacks that use context->gdi->palette only run during a live
    // connection. `size` is how much FreeRDP callocs per pointer object (the whole
    // VindaugaPointer), so the members after `rdpPointer pointer;` must remain plain POD:
    // no C++ constructors run, calloc only zero-initialises.
    rdpPointer pointerPrototype = {};
    pointerPrototype.size = sizeof(VindaugaPointer);
    pointerPrototype.New = vindaugaPointerNew;
    pointerPrototype.Free = vindaugaPointerFree;
    pointerPrototype.Set = vindaugaPointerSet;
    pointerPrototype.SetNull = vindaugaPointerSetNull;
    pointerPrototype.SetDefault = vindaugaPointerSetDefault;
    graphics_register_pointer(context->graphics, &pointerPrototype);

    return freerdp_set_common_access_token(context, vindaugaGetCommonAccessToken);
}

void vindaugaClientFree(freerdp* /*instance*/, rdpContext* /*context*/) {}

int vindaugaClientStart(rdpContext* /*context*/) {
    return 0;
}

int vindaugaClientStop(rdpContext* /*context*/) {
    return 0;
}

} // namespace

struct RdpSession::Impl {
    QString rdpText;
    QString aadToken;
    rdpContext* context = nullptr;
    QThread* thread = nullptr;
    AadInteractiveAuth* aadAuth = nullptr; // not owned by RdpSession
    AadTokenProvider* aadTokenProvider = nullptr; // not owned by RdpSession
    RdstlsCredentialPrompt* rdstlsPrompt = nullptr; // not owned by RdpSession
    CertificatePrompt* certPrompt = nullptr; // not owned by RdpSession

    // Desktop sign-in domain, see resolveLogonIdentity(). targetJoin and
    // alternateLogonDomain are fixed before start(); the rest is written on the worker
    // thread and read on the GUI thread once disconnected() has been delivered.
    TargetJoin targetJoin = TargetJoin::Unknown;
    bool alternateLogonDomain = false;
    std::atomic<bool> logonDomainGuessed{false};
    std::atomic<bool> failedAtLogon{false};
    QMutex failureDetailsMutex;
    QString failureDetails;

    // Snapshot of the local clipboard in the formats that can be sent to the server. It
    // is written only on the GUI thread (QClipboard's thread) and read on the cliprdr and
    // worker threads, so serving the server's data requests never has to block on the GUI
    // thread (which may be joining the worker in stop()).
    QMutex clipboardMutex;
    QString clipboardText;
    QString clipboardHtml;
    QByteArray clipboardDib;
    // What the last server-to-local update put on the clipboard. A dataChanged whose
    // snapshot equals it is our own write and must not be announced back. GUI thread only.
    bool remoteApplied = false;
    QString remoteAppliedText;
    QString remoteAppliedHtml;
    QByteArray remoteAppliedDib;

    // The FORMAT_DATA_RESPONSE PDU does not name its format, so only one request may be
    // outstanding. A fetch is a job of one or more formats requested one after another
    // (remoteJob.front() is the one in flight) and collected into remoteData. A newer job is
    // parked in queuedRemoteJob and replaces the current one as soon as its response is in.
    // Reset when the channel reconnects. There is deliberately no timeout that sends a second
    // request: the protocol has no request id, so a late first response would be decoded as
    // the second request's format.
    QMutex remoteRequestMutex;
    bool remoteRequestInFlight = false;
    std::vector<uint32_t> remoteJob;
    std::vector<uint32_t> queuedRemoteJob;
    // Bumped whenever a job starts, is replaced or is reset. Queued sends and the queued GUI
    // apply carry the value they were created under and are dropped if it moved on.
    std::atomic<uint64_t> remoteGeneration{0};
    RemoteClipboardData remoteData;

    // Connected in the constructor to QGuiApplication::clipboard()->dataChanged with qApp
    // as context, so the listener runs on the GUI thread even though RdpSession itself is
    // moved to the worker thread in start(). Disconnected explicitly in ~Impl() before
    // the rest of the cleanup, otherwise the lambda would keep referencing a dangling
    // `this`.
    QMetaObject::Connection clipboardConnection;

    // Last size requested via requestResize(), whether or not the request was actually
    // sent. Used to re-send the same request when the "disp" channel becomes ready: the
    // channel is negotiated asynchronously, well after the RDP connection (and the
    // connected() signal) is up, so a resize requested right after connected() would
    // otherwise be dropped without any follow-up. A default-constructed QSize
    // (isValid() == false) is the "no resize requested yet" sentinel.
    QSize lastRequestedResize;
    // Same "remember the last request" pattern as lastRequestedResize, for DPI scaling.
    qreal lastRequestedScale = 1.0;

    // The WaitForMultipleObjects in runConnectionLoop() only waits on FreeRDP's own
    // network/channel handles, with a 100 ms timeout as the only other wake-up. Input
    // slots queued from the GUI thread are delivered by processEvents() right after the
    // wait returns, so a click or key press could wait up to 100 ms whenever the server
    // happened to be quiet. This WinPR event (the same CreateEvent/SetEvent family
    // freerdp_abort_connect_context uses for stop()) is added to the handle array so the
    // GUI thread can wake the loop immediately via RdpSession::requestWakeUp().
    // Manual-reset, reset by the loop right after each wake-up. WinPR has no auto-reset
    // events at all (CreateEvent logs "auto-reset events not yet implemented" and the
    // handle's wait cleanup is a no-op), so an "auto-reset" event here stayed signalled
    // after the first SetEvent and every later WaitForMultipleObjects returned at once:
    // the loop spun at full CPU for the rest of the session.
    HANDLE wakeEvent = nullptr;

    // Mouse position coalescing. Move/hover events fire far more often than other input
    // (continuously during a drag); queueing each one as its own QueuedConnection lambda
    // meant a quiet period accumulated a pile of stale positions that were all replayed
    // in order once the wait woke up, visible as a jumpy pointer. queueMouseMove() queues
    // at most one dispatchPendingMouseMove() at a time; a newer position arriving while
    // one is queued just overwrites pendingMousePos, so the last position wins.
    QMutex pendingMouseMutex;
    QPoint pendingMousePos;
    bool pendingMouseQueued = false;

    // Debounce for onDecodeFailureDetected(). Some screen regions freeze permanently
    // after a failed VAAPI/H264 decode because FreeRDP merely "ignores" the update
    // instead of asking the server for a new keyframe. A bad stretch can produce tens of
    // failures per second, and each recovery nudge (performResyncNudge) is a full RDPGFX
    // resync (decoder re-init etc.), so nudging on every one would be as bad as the
    // problem. Starts invalid (isValid() == false) so the first detection always nudges
    // immediately. No lock of its own: onDecodeFailureDetected(), the only reader/writer,
    // is invoked only while the global registration lock in Logging.cpp is held (see
    // DecodeFailureCallback in Logging.h), which serialises this state across threads.
    QElapsedTimer lastResyncNudgeTimer;

    ~Impl() {
        QObject::disconnect(clipboardConnection);
        if (wakeEvent)
            CloseHandle(wakeEvent);
        if (!context)
            return;
        gdi_free(context->instance);
        freerdp_client_context_free(context);
    }
};

RdpSession::RdpSession(QString rdpText, QString aadToken, QObject* parent)
    : QObject(parent), m_impl(std::make_unique<Impl>()) {
    m_impl->rdpText = std::move(rdpText);
    m_impl->aadToken = std::move(aadToken);
    m_impl->targetJoin = targetJoinFromRdp(m_impl->rdpText);

    RDP_CLIENT_ENTRY_POINTS entryPoints = {};
    entryPoints.Version = RDP_CLIENT_INTERFACE_VERSION;
    entryPoints.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
    entryPoints.GlobalInit = vindaugaGlobalInit;
    entryPoints.GlobalUninit = vindaugaGlobalUninit;
    entryPoints.ContextSize = sizeof(VindaugaRdpContext);
    entryPoints.ClientNew = vindaugaClientNew;
    entryPoints.ClientFree = vindaugaClientFree;
    entryPoints.ClientStart = vindaugaClientStart;
    entryPoints.ClientStop = vindaugaClientStop;

    rdpContext* context = freerdp_client_context_new(&entryPoints);
    if (!context) {
        qCWarning(lcRdp) << "freerdp_client_context_new failed";
        return;
    }
    reinterpret_cast<VindaugaRdpContext*>(context)->self = this;

    const QByteArray rdpUtf8 = m_impl->rdpText.toUtf8();
    rdpFile* file = freerdp_client_rdp_file_new();
    if (!file) {
        qCWarning(lcRdp) << "freerdp_client_rdp_file_new failed";
        freerdp_client_context_free(context);
        return;
    }

    const bool parsed = freerdp_client_parse_rdp_file_buffer(
        file, reinterpret_cast<const BYTE*>(rdpUtf8.constData()),
        static_cast<size_t>(rdpUtf8.size()));
    const bool populated =
        parsed && freerdp_client_populate_settings_from_rdp_file(file, context->settings);
    freerdp_client_rdp_file_free(file);

    if (!populated) {
        qCWarning(lcRdp) << "Failed to parse/populate settings from .rdp buffer";
        freerdp_client_context_free(context);
        return;
    }

    // See wakeEvent in Impl. Created here, once the context is known to be valid; ~Impl()
    // closes it regardless of how the constructor ends.
    m_impl->wakeEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    if (!m_impl->wakeEvent)
        qCWarning(lcRdp) << "Failed to create wake event — input may see up to 100ms "
                             "extra latency on a quiet network";

    // Silence SCARD_E_NO_SERVICE spam on machines without pcscd/card reader; smartcard
    // redirection is unrelated to the AAD/RDSTLS authentication used here. Deliberately
    // overrides redirectsmartcards:i:1 from the .rdp file.
    freerdp_settings_set_bool(context->settings, FreeRDP_RedirectSmartCards, FALSE);

    // Drive redirection is not a Vindauga feature, and drivestoredirect:s:* (what AVD feeds
    // serve) makes FreeRDP poll the host's mounts once a second and re-register them as new
    // devices: with the gvfs FUSE mount present that is one leaked device per second, about
    // 4 GB of RSS after seven hours. It would also expose every host mount to the VM.
    freerdp_settings_set_bool(context->settings, FreeRDP_RedirectDrives, FALSE);
    freerdp_settings_set_bool(context->settings, FreeRDP_RedirectHomeDrive, FALSE);
    freerdp_settings_set_string(context->settings, FreeRDP_DrivesToRedirect, nullptr);
    // Same for USB redirection (usbdevicestoredirect:s:* in AVD feeds): urbdrc opens every
    // USB device that is plugged in, and plugging in an Apple MagSafe case crashed FreeRDP's
    // libusb event thread (ArrayList_Count on a null list), taking the whole process down.
    // Camera, microphone and audio use their own channels (rdpecam, audin, rdpsnd) and do
    // not depend on this one.
    (void) freerdp_dynamic_channel_collection_del(context->settings, "urbdrc");
    (void) freerdp_static_channel_collection_del(context->settings, "urbdrc");
    while (RDPDR_DEVICE* drive =
               freerdp_device_collection_find_type(context->settings, RDPDR_DTYP_FILESYSTEM)) {
        if (!freerdp_device_collection_del(context->settings, drive))
            break;
    }

    // CONNECTION_TYPE_LAN is a static capability/Experience hint that may nudge the
    // server towards higher image quality. NetworkAutoDetect must stay enabled: the AVD
    // gateway sends an RTT Measure Request PDU regardless, and with auto-detect disabled
    // the client has not announced RNS_UD_CS_SUPPORT_NETCHAR_AUTODETECT, so autodetect.c
    // fails hard ("support was not enabled") and the whole connection drops.
    // TODO: it is unclear whether CONNECTION_TYPE_LAN alone helps against grainy image
    // quality. The CONNECTION_TYPE_LAN branch of freerdp_set_connection_type_from_file()
    // (unlike the AUTODETECT branch) does not set SupportGraphicsPipeline/RemoteFxCodec/
    // GfxH264/GfxAVC444, so they are set explicitly here to keep the RDPGFX pipeline.
    freerdp_settings_set_uint32(context->settings, FreeRDP_ConnectionType, CONNECTION_TYPE_LAN);
    freerdp_settings_set_bool(context->settings, FreeRDP_SupportGraphicsPipeline, TRUE);
    freerdp_settings_set_bool(context->settings, FreeRDP_RemoteFxCodec, TRUE);
    freerdp_settings_set_bool(context->settings, FreeRDP_GfxH264, TRUE);
    freerdp_settings_set_bool(context->settings, FreeRDP_GfxAVC444, TRUE);
    freerdp_settings_set_bool(context->settings, FreeRDP_GfxAVC444v2, TRUE);

    // Clipboard redirection (text and images) is on unless the .rdp file explicitly turns it
    // off (redirectclipboard:i:0, e.g. a host pool policy). It was disabled while
    // FreeRDP < 3.31 shipped a cliprdr_read_format_list bug that dropped the connection on
    // real Windows format lists; 3.31.x and later parse them correctly.
    const bool clipboardDisabledByFile = m_impl->rdpText.contains(
        QStringLiteral("redirectclipboard:i:0"), Qt::CaseInsensitive);
    freerdp_settings_set_bool(context->settings, FreeRDP_RedirectClipboard,
                              clipboardDisabledByFile ? FALSE : TRUE);

    // Auto-reconnect: announces support for the server's reconnect cookie (the session is
    // resumed rather than logged on again) and lets runConnectionLoop() retry after a
    // network drop instead of ending the session with an error card. The .rdp files the
    // feed serves do not set "autoreconnection enabled", so it is forced on here.
    // Compression (FreeRDP_CompressionEnabled, RDP 6.1 bulk compression) is already on by
    // default in libfreerdp 3 and needs no change.
    freerdp_settings_set_bool(context->settings, FreeRDP_AutoReconnectionEnabled, TRUE);
    freerdp_settings_set_uint32(context->settings, FreeRDP_AutoReconnectMaxRetries,
                                kReconnectMaxAttempts);

    // gdi_init() is deliberately not called here; see vindaugaPostConnect. A session may
    // be constructed without ever connecting (e.g. in tests), and Impl::~Impl()'s
    // gdi_free() is null-safe whether or not gdi_init ever ran.

    // freerdp_keyboard_get_rdp_scancode_from_x11_keycode() (used by sendKeyEvent) reads
    // from an internal lookup table that is not self-initialising; without this call it
    // returns RDP_SCANCODE_UNKNOWN for every X11 keycode. WINPR_DEPRECATED since 3.11.0,
    // like the lookup function itself, but still exported and required.
    freerdp_keyboard_init_ex(freerdp_settings_get_uint32(context->settings, FreeRDP_KeyboardLayout),
                             freerdp_settings_get_string(context->settings,
                                                         FreeRDP_KeyboardRemappingList));

    m_impl->context = context;

    // Listen for local clipboard changes. QClipboard is a GUI-thread API, so the
    // connection uses qApp as context (3rd argument) to run the lambda on the GUI thread
    // regardless of which thread RdpSession is later moved to in start().
    // QGuiApplication::instance() may be absent (headless/Core-only use); clipboard sync
    // is then simply skipped and the rest of the session is unaffected.
    if (QGuiApplication::instance()) {
        m_impl->clipboardConnection = QObject::connect(
            QGuiApplication::clipboard(), &QClipboard::dataChanged, qApp,
            [this]() { onLocalClipboardChanged(); });
        QMetaObject::invokeMethod(qApp, [guard = QPointer<RdpSession>(this)]() {
            if (guard)
                guard->onLocalClipboardChanged(/*announce=*/false);
        });
    }

    qCDebug(lcRdp) << "RdpSession context created. gateway="
                    << freerdp_settings_get_string(context->settings, FreeRDP_GatewayHostname)
                    << "resourceprovider=arm:"
                    << freerdp_settings_get_bool(context->settings, FreeRDP_GatewayArmTransport);
}

RdpSession::~RdpSession() {
    stop();
    if (m_impl->thread) {
        m_impl->thread->quit();
        m_impl->thread->wait();
        delete m_impl->thread;
    }
}

void RdpSession::setAadInteractiveAuth(AadInteractiveAuth* auth) {
    m_impl->aadAuth = auth;
}

AadInteractiveAuth* RdpSession::aadInteractiveAuth() const {
    return m_impl->aadAuth;
}

void RdpSession::setAadTokenProvider(AadTokenProvider* provider) {
    m_impl->aadTokenProvider = provider;
}

void RdpSession::setPreventSessionLockSeconds(int seconds) {
    if (!m_impl->context)
        return;
    const UINT32 interval = seconds > 0 ? static_cast<UINT32>(seconds) : 0;
    freerdp_settings_set_uint32(m_impl->context->settings, FreeRDP_FakeMouseMotionInterval,
                                interval);
    qCDebug(lcRdp) << "FakeMouseMotionInterval set to" << interval << "s";
}

AadTokenProvider* RdpSession::aadTokenProvider() const {
    return m_impl->aadTokenProvider;
}

void RdpSession::setRdstlsCredentialPrompt(RdstlsCredentialPrompt* prompt) {
    m_impl->rdstlsPrompt = prompt;
}

RdstlsCredentialPrompt* RdpSession::rdstlsCredentialPrompt() const {
    return m_impl->rdstlsPrompt;
}

void RdpSession::setUseAlternateLogonDomain(bool alternate) {
    m_impl->alternateLogonDomain = alternate;
}

LogonIdentity RdpSession::resolveLogon(const QString& typedUsername) {
    const LogonIdentity identity =
        resolveLogonIdentity(typedUsername, m_impl->targetJoin, m_impl->alternateLogonDomain);
    m_impl->logonDomainGuessed = !identity.explicitDomain;
    return identity;
}

bool RdpSession::logonDomainWasGuessed() const {
    return m_impl->logonDomainGuessed;
}

bool RdpSession::failedAtLogon() const {
    return m_impl->failedAtLogon;
}

QString RdpSession::failureDetails() const {
    QMutexLocker lock(&m_impl->failureDetailsMutex);
    return m_impl->failureDetails;
}

void RdpSession::setCertificatePrompt(CertificatePrompt* prompt) {
    m_impl->certPrompt = prompt;
}

CertificatePrompt* RdpSession::certificatePrompt() const {
    return m_impl->certPrompt;
}

void RdpSession::start() {
    if (m_impl->thread) {
        qCWarning(lcRdp) << "start() called again while a session is already running/has run";
        return;
    }
    if (!m_impl->context) {
        emit disconnected(QStringLiteral("Invalid context (parsing failed in constructor)"));
        return;
    }

    m_impl->thread = new QThread();
    moveToThread(m_impl->thread);
    connect(m_impl->thread, &QThread::started, this, &RdpSession::runConnectionLoop);
    m_impl->thread->start();
}

void RdpSession::stop() {
    if (!m_impl->context)
        return;
    // Safe to call from a thread other than the worker thread: that is exactly what
    // freerdp_abort_connect_context is for (it signals an event that the
    // WaitForMultipleObjects/freerdp_shall_disconnect_context in runConnectionLoop()
    // reacts to).
    freerdp_abort_connect_context(m_impl->context);
}

// Mirrors the gating in libfreerdp's client_auto_reconnect_ex(): only a network-level
// drop is worth retrying. A server-side logoff/disconnect arrives as an error info PDU
// (freerdp_error_info != 0, apart from the GRAPHICS_SUBSYSTEM_FAILED code that marks a
// server-side crash), credential failures must go back to the user, and a cancel from
// stop() must end the session.
bool RdpSession::shouldAutoReconnect() const {
    rdpContext* context = m_impl->context;
    if (freerdp_shall_disconnect_context(context))
        return false;
    if (!freerdp_settings_get_bool(context->settings, FreeRDP_AutoReconnectionEnabled))
        return false;
    const UINT32 errorInfo = freerdp_error_info(context->instance);
    if (errorInfo != ERRINFO_SUCCESS && errorInfo != ERRINFO_GRAPHICS_SUBSYSTEM_FAILED) {
        qCInfo(lcRdp) << "Not reconnecting: server reported"
                      << freerdp_get_error_info_string(errorInfo);
        return false;
    }
    switch (freerdp_get_last_error(context)) {
    case FREERDP_ERROR_CONNECT_LOGON_FAILURE:
    case FREERDP_ERROR_CONNECT_CLIENT_REVOKED:
    case FREERDP_ERROR_CONNECT_WRONG_PASSWORD:
    case FREERDP_ERROR_CONNECT_ACCESS_DENIED:
    case FREERDP_ERROR_CONNECT_ACCOUNT_RESTRICTION:
    case FREERDP_ERROR_CONNECT_ACCOUNT_LOCKED_OUT:
    case FREERDP_ERROR_CONNECT_ACCOUNT_EXPIRED:
    case FREERDP_ERROR_CONNECT_NO_OR_MISSING_CREDENTIALS:
    case FREERDP_ERROR_CONNECT_CANCELLED:
        qCInfo(lcRdp) << "Not reconnecting:"
                      << freerdp_get_last_error_name(freerdp_get_last_error(context));
        return false;
    default:
        return true;
    }
}

// Our own retry loop rather than client_auto_reconnect_ex(): that helper sleeps through
// its whole retry delay, so an "End session" click during a reconnect would block the
// thread join in ~RdpSession() for the remainder of the delay. Waiting on FreeRDP's own
// abort event instead makes stop() take effect immediately. freerdp_reconnect() re-runs
// the gateway/AAD and RDSTLS callbacks, which are silent when a token provider and the
// keychain are in place, and reuses the server's reconnect cookie so the Windows session
// is resumed, not logged on again.
bool RdpSession::reconnect() {
    rdpContext* context = m_impl->context;
    freerdp* instance = context->instance;
    HANDLE abortEvent = freerdp_abort_event(context);
    for (UINT32 attempt = 1; attempt <= kReconnectMaxAttempts; ++attempt) {
        qCWarning(lcRdp) << "Connection lost; reconnect attempt" << attempt << "of"
                         << kReconnectMaxAttempts;
        notifyReconnecting(QStringLiteral("Connection lost, reconnecting"),
                           static_cast<int>(attempt), static_cast<int>(kReconnectMaxAttempts));
        if (freerdp_reconnect(instance))
            return true;
        if (freerdp_get_last_error(context) == FREERDP_ERROR_CONNECT_CANCELLED ||
            freerdp_shall_disconnect_context(context)) {
            qCInfo(lcRdp) << "Reconnect cancelled";
            return false;
        }
        qCDebug(lcRdp) << "Reconnect attempt failed:"
                       << freerdp_get_last_error_string(freerdp_get_last_error(context));
        // Pause, but wake up at once if stop() signals the abort event meanwhile.
        if (abortEvent && WaitForSingleObject(abortEvent, kReconnectDelayMs) == WAIT_OBJECT_0)
            return false;
        if (!abortEvent)
            Sleep(kReconnectDelayMs);
    }
    qCWarning(lcRdp) << "Giving up reconnecting after" << kReconnectMaxAttempts << "attempts";
    return false;
}

void RdpSession::runConnectionLoop() {
    rdpContext* context = m_impl->context;
    freerdp* instance = context->instance;

    qCInfo(lcRdp) << "Connecting with FreeRDP" << freerdp_get_version_string()
                  << "- targetisaadjoined:"
                  << (m_impl->targetJoin == TargetJoin::EntraJoined      ? "1"
                      : m_impl->targetJoin == TargetJoin::NotEntraJoined ? "0"
                                                                         : "absent");
    clearRecentRdpErrors();
    if (!freerdp_connect(instance)) {
        const UINT32 error = freerdp_get_last_error(context);
        const QString reason = QString::fromUtf8(freerdp_get_last_error_string(error));
        // The host turned the username/password down. Whether that is a wrong password
        // or the wrong domain cannot be told apart from here; RdpItem uses this to retry
        // once with the other domain (see resolveLogonIdentity).
        m_impl->failedAtLogon = error == FREERDP_ERROR_CONNECT_LOGON_FAILURE ||
                                error == FREERDP_ERROR_CONNECT_WRONG_PASSWORD ||
                                error == FREERDP_ERROR_AUTHENTICATION_FAILED;
        // What FreeRDP itself logged on the way to that error code; see recentRdpErrors().
        QString details = QStringLiteral("%1 [0x%2]")
                              .arg(QString::fromUtf8(freerdp_get_last_error_name(error)))
                              .arg(error, 8, 16, QLatin1Char('0'));
        const QStringList logged = recentRdpErrors();
        for (const QString& line : logged)
            details += QLatin1Char('\n') + line;
        // FreeRDP 3.34.0-3.35.1 built without uriparser (as on Arch) reject the AVD gateway
        // URL when its token contains '_' or '~', and fail before anything is sent to the
        // gateway (fixed upstream in FreeRDP PR #14790). Nothing Vindauga can route around,
        // so at least say what it is.
        const bool gatewayNotCreated =
            std::any_of(logged.cbegin(), logged.cend(), [](const QString& line) {
                return line.contains(QLatin1String("WST gateway failed")) ||
                       line.contains(QLatin1String("wst_new failed"));
            });
        if (error == FREERDP_ERROR_SECURITY_NEGO_CONNECT_FAILED && gatewayNotCreated)
            details += QStringLiteral("\nLikely a known FreeRDP bug (3.34.0-3.35.1 reject the "
                                      "gateway URL). Use FreeRDP 3.33.x or a release that "
                                      "includes FreeRDP PR #14790.");
        details += QStringLiteral("\nFreeRDP %1, targetisaadjoined %2")
                       .arg(QString::fromUtf8(freerdp_get_version_string()),
                            m_impl->targetJoin == TargetJoin::EntraJoined      ? QStringLiteral("1")
                            : m_impl->targetJoin == TargetJoin::NotEntraJoined ? QStringLiteral("0")
                                                                               : QStringLiteral("absent"));
        {
            QMutexLocker lock(&m_impl->failureDetailsMutex);
            m_impl->failureDetails = details;
        }
        qCWarning(lcRdp) << "freerdp_connect failed:" << reason;
        emit disconnected(reason);
        thread()->quit();
        return;
    }

    qCInfo(lcRdp) << "Connected.";
    emit connected();

    // Registered for the whole session (removed in the cleanup below).
    // setDecodeFailureCallback is a global single-listener registry; that is fine because
    // only one RdpSession is active at a time and the owner tears down the previous
    // session (joining its thread) before constructing a new one. The lambda captures
    // only `this`, which outlives this runConnectionLoop() call.
    setDecodeFailureCallback([this]() { onDecodeFailureDetected(); });

    for (;;) {
        bool transportFailed = false;
        while (!freerdp_shall_disconnect_context(context)) {
            // WinPR's WaitForMultipleObjects never accepts more than MAXIMUM_WAIT_OBJECTS=64
            // handles (otherwise WAIT_FAILED, and the loop and hence the session dies).
            // Reserve one slot for wakeEvent by asking freerdp_get_event_handles for at
            // most 63.
            HANDLE handles[MAXIMUM_WAIT_OBJECTS];
            DWORD count = freerdp_get_event_handles(context, handles, MAXIMUM_WAIT_OBJECTS - 1);
            if (count == 0) {
                qCWarning(lcRdp) << "freerdp_get_event_handles returned 0 handles";
                break;
            }
            if (m_impl->wakeEvent)
                handles[count++] = m_impl->wakeEvent;
            const DWORD status = WaitForMultipleObjects(count, handles, FALSE, 100);
            if (status == WAIT_FAILED) {
                qCWarning(lcRdp) << "WaitForMultipleObjects failed";
                break;
            }
            // Clear the wake-up before draining the event queue below: a SetEvent that
            // lands after this reset simply wakes the next wait, and one that landed
            // before it belongs to input that processEvents() delivers right away.
            if (m_impl->wakeEvent)
                ResetEvent(m_impl->wakeEvent);
            if (!freerdp_check_event_handles(context)) {
                transportFailed = true;
                break;
            }

            // Input slots and requestResize are delivered as queued slot calls from the
            // UI thread. This loop blocks for the whole session, so Qt's own exec() never
            // runs until we return; pump the event queue here so those calls get
            // delivered.
            QCoreApplication::processEvents(QEventLoop::AllEvents, 0);
        }
        if (!transportFailed || !shouldAutoReconnect())
            break;
        if (!reconnect())
            break;
        qCInfo(lcRdp) << "Reconnected.";
        emit connected();
    }

    // Remove the listener before the rest of the cleanup: a late WLog line from the
    // disconnect sequence must not trigger performResyncNudge() on a session that is
    // already shutting down.
    setDecodeFailureCallback(nullptr);

    const QString reason =
        QString::fromUtf8(freerdp_get_last_error_string(freerdp_get_last_error(context)));
    PubSub_UnsubscribeChannelConnected(context->pubSub, vindaugaOnChannelConnected);
    PubSub_UnsubscribeChannelDisconnected(context->pubSub, vindaugaOnChannelDisconnected);
    freerdp_disconnect(instance);
    qCDebug(lcRdp) << "Disconnected:" << reason;
    emit disconnected(reason);
    thread()->quit();
}

void RdpSession::onDecodeFailureDetected() {
    // May be called from any thread (see DecodeFailureCallback in Logging.h), but never
    // concurrently: Logging.cpp holds its registration lock while invoking it. In
    // practice it fires on the worker thread, deep inside FreeRDP's own call stack while
    // an incoming PDU is being processed. Do not call back into FreeRDP from here (e.g.
    // requestResize()/SendMonitorLayout synchronously): re-entering FreeRDP's channel/
    // transport state from inside one of its own callbacks is not something its API
    // contract promises to be safe. Queue an independent call instead; it runs once the
    // stack has unwound back to the processEvents() pumping in runConnectionLoop(), the
    // same pattern the input slots use.
    //
    // Debounce (see Impl::lastResyncNudgeTimer; safe without a lock here because the
    // Logging.cpp lock already serialises all calls to this method): a bad stretch can
    // produce tens of failures per second, and nudging on every one would spam repeated
    // full RDPGFX resyncs.
    static constexpr qint64 kResyncCooldownMs = 4000;
    if (m_impl->lastResyncNudgeTimer.isValid() &&
        m_impl->lastResyncNudgeTimer.elapsed() < kResyncCooldownMs)
        return;
    m_impl->lastResyncNudgeTimer.restart();

    qCInfo(lcRdp) << "Decode failure detected (VAAPI/H264 — see 'ignoring update' in the log "
                     "just above) — asking the server for a fresh frame via an invisible "
                     "resize nudge";
    QMetaObject::invokeMethod(this, &RdpSession::performResyncNudge, Qt::QueuedConnection);
}

void RdpSession::performResyncNudge() {
    // FreeRDP's RDPGFX client API has no "request a new keyframe" concept (only
    // FrameAcknowledge/CacheImportOffer go client -> server), and h264_context_reset()
    // only resets the client decoder without telling the server, which would keep
    // sending delta frames against a GOP the client just discarded. The only mechanism
    // that involves the server is the same DispClientContext::SendMonitorLayout call (via
    // requestResize()) that a real window resize uses to trigger a full RDPGFX
    // ResetGraphics + CreateSurface + decoder re-init, here with the same size/scale as
    // last requested so there is no visible change. requestResize() has no "skip if
    // unchanged" check, so a request is actually sent each time; whether the server
    // treats an unchanged size as worth a full reset is not guaranteed.
    if (!lastRequestedResize().isValid())
        return; // no earlier resize to repeat; the UI normally sends one right after connected()
    requestResize(lastRequestedResize(), lastRequestedScale());
}

bool RdpSession::contextValid() const {
    return m_impl->context != nullptr;
}

QString RdpSession::gatewayHostname() const {
    if (!m_impl->context)
        return {};
    return QString::fromUtf8(
        freerdp_settings_get_string(m_impl->context->settings, FreeRDP_GatewayHostname));
}

bool RdpSession::isArmTransport() const {
    if (!m_impl->context)
        return false;
    return freerdp_settings_get_bool(m_impl->context->settings, FreeRDP_GatewayArmTransport);
}

// Input. All four share the same precondition: m_impl->context is always valid after a
// successful constructor (otherwise contextValid() == false and there is no session to
// drive); the only thing to guard against is input not being ready before
// freerdp_connect() has run PostConnect. rdpInput is always a valid pointer on the
// context (not lazily allocated), so checking the context is enough.
void RdpSession::sendKeyEvent(quint32 nativeScanCode, bool pressed, bool autoRepeat) {
    if (!m_impl->context)
        return;
    // WINPR_DEPRECATED since FreeRDP 3.11.0 ("implement yourself in client") but still
    // exported and functional; relies on the freerdp_keyboard_init_ex() call in the
    // constructor. X11/XKB keycodes are layout-independent (physical key position).
    // TODO: migrate to a dedicated table if/when FreeRDP removes this entirely.
    const DWORD rdpScancode =
        freerdp_keyboard_get_rdp_scancode_from_x11_keycode(static_cast<DWORD>(nativeScanCode));
    if (rdpScancode == RDP_SCANCODE_UNKNOWN) {
        qCDebug(lcRdp) << "sendKeyEvent: unknown nativeScanCode" << nativeScanCode
                       << "— no RDP scancode found, ignoring";
        return;
    }
    freerdp_input_send_keyboard_event_ex(m_impl->context->input, pressed ? TRUE : FALSE,
                                         autoRepeat ? TRUE : FALSE, rdpScancode);
}

void RdpSession::sendMouseMoveEvent(QPoint pos) {
    if (!m_impl->context)
        return;
    freerdp_input_send_mouse_event(m_impl->context->input, PTR_FLAGS_MOVE,
                                   static_cast<UINT16>(std::clamp(pos.x(), 0, 0xFFFF)),
                                   static_cast<UINT16>(std::clamp(pos.y(), 0, 0xFFFF)));
}

void RdpSession::requestWakeUp() {
    // Safe from any thread (typically the GUI thread right after queueing input). SetEvent
    // is thread-safe; wakeEvent may be nullptr if CreateEvent failed in the constructor,
    // in which case this silently degrades to timeout-only wake-ups.
    if (m_impl->wakeEvent)
        SetEvent(m_impl->wakeEvent);
}

void RdpSession::queueMouseMove(QPoint pos) {
    // See Impl::pendingMouseMutex/pendingMousePos/pendingMouseQueued. Called directly
    // from the GUI thread; not itself a slot, so no Qt::QueuedConnection marshalling here.
    // Only the dispatchPendingMouseMove() call below is queued.
    bool shouldSchedule = false;
    {
        QMutexLocker lock(&m_impl->pendingMouseMutex);
        m_impl->pendingMousePos = pos;
        shouldSchedule = !m_impl->pendingMouseQueued;
        m_impl->pendingMouseQueued = true;
    }
    if (shouldSchedule) {
        QMetaObject::invokeMethod(this, &RdpSession::dispatchPendingMouseMove, Qt::QueuedConnection);
    }
    requestWakeUp();
}

void RdpSession::dispatchPendingMouseMove() {
    // Runs on the worker thread (see queueMouseMove). Reads whatever the newest position
    // is now, not necessarily the one current when this dispatch was queued; that is the
    // point of the coalescing.
    QPoint pos;
    {
        QMutexLocker lock(&m_impl->pendingMouseMutex);
        pos = m_impl->pendingMousePos;
        m_impl->pendingMouseQueued = false;
    }
    sendMouseMoveEvent(pos);
}

void RdpSession::sendMouseButtonEvent(QPoint pos, Qt::MouseButton button, bool pressed) {
    if (!m_impl->context)
        return;
    UINT16 flags = 0;
    switch (button) {
    case Qt::LeftButton:
        flags = PTR_FLAGS_BUTTON1;
        break;
    case Qt::RightButton:
        flags = PTR_FLAGS_BUTTON2;
        break;
    case Qt::MiddleButton:
        flags = PTR_FLAGS_BUTTON3;
        break;
    default:
        return; // other buttons (X1/X2 etc.) are not forwarded
    }
    if (pressed)
        flags |= PTR_FLAGS_DOWN;
    freerdp_input_send_mouse_event(m_impl->context->input, flags,
                                   static_cast<UINT16>(std::clamp(pos.x(), 0, 0xFFFF)),
                                   static_cast<UINT16>(std::clamp(pos.y(), 0, 0xFFFF)));
}

void RdpSession::sendWheelEvent(QPoint pos, int deltaY) {
    if (!m_impl->context)
        return;
    const auto x = static_cast<UINT16>(std::clamp(pos.x(), 0, 0xFFFF));
    const auto y = static_cast<UINT16>(std::clamp(pos.y(), 0, 0xFFFF));
    for (const quint16 flags : wheelEventFlags(deltaY))
        freerdp_input_send_mouse_event(m_impl->context->input, flags, x, y);
}

QList<quint16> RdpSession::wheelEventFlags(int deltaY) {
    // The rotation is a 9-bit two's complement number (MS-RDPBCGR 2.2.8.1.1.3.1.1.3)
    // whose sign bit is PTR_FLAGS_WHEEL_NEGATIVE, so negative values must not be sent as
    // sign + magnitude. Larger deltas are split so no scroll distance is lost.
    constexpr int maxStep = 0xFF;
    QList<quint16> events;
    while (deltaY != 0) {
        const int step = std::clamp(deltaY, -maxStep, maxStep);
        events.append(static_cast<quint16>(PTR_FLAGS_WHEEL
                                           | (static_cast<quint16>(step) & WheelRotationMask)));
        deltaY -= step;
    }
    return events;
}

void RdpSession::requestResize(QSize size, qreal scale) {
    // Remember the last requested size and scale regardless of the outcome below, so
    // vindaugaDispCaps can re-send them once the disp channel is actually ready.
    m_impl->lastRequestedResize = size;
    m_impl->lastRequestedScale = scale;

    auto* vctx = reinterpret_cast<VindaugaRdpContext*>(m_impl->context);
    // vctx->disp alone (channel "connected", DVC tunnel open) is not enough: the server
    // silently ignores a DISPLAY_CONTROL_MONITOR_LAYOUT sent before its own
    // DISPLAYCONTROL_CAPS_PDU has been received (dispCapsReceived). See vindaugaDispCaps.
    if (!vctx || !vctx->disp || !vctx->dispCapsReceived) {
        qCInfo(lcRdp) << "requestResize: Display Control channel not ACTUALLY ready yet for"
                      << size << "(connected=" << (vctx && vctx->disp)
                      << "caps-received=" << (vctx && vctx->dispCapsReceived)
                      << "), ignoring (re-sent when DisplayControlCaps arrives)";
        return;
    }
    qCInfo(lcRdp) << "requestResize: sending" << size << "to the server";
    // DISPLAY_CONTROL_MONITOR_LAYOUT requires even dimensions within
    // [MIN,MAX]_MONITOR_WIDTH/HEIGHT (channels/disp.h).
    auto clampEven = [](int v, int lo, int hi) {
        v = std::clamp(v, lo, hi);
        return v - (v % 2);
    };
    DISPLAY_CONTROL_MONITOR_LAYOUT monitor = {};
    monitor.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
    monitor.Left = 0;
    monitor.Top = 0;
    monitor.Width = static_cast<UINT32>(clampEven(size.width(), DISPLAY_CONTROL_MIN_MONITOR_WIDTH,
                                                   DISPLAY_CONTROL_MAX_MONITOR_WIDTH));
    monitor.Height =
        static_cast<UINT32>(clampEven(size.height(), DISPLAY_CONTROL_MIN_MONITOR_HEIGHT,
                                      DISPLAY_CONTROL_MAX_MONITOR_HEIGHT));
    monitor.Orientation = 0;

    // MS-RDPEDISP requires DeviceScaleFactor to be exactly 100, 140 or 180; otherwise the
    // receiver ignores DesktopScaleFactor entirely. DesktopScaleFactor itself (100-500)
    // carries the actual precision; DeviceScaleFactor is a mandatory "which of three
    // buckets" companion.
    static constexpr std::array<UINT32, 3> kValidDeviceScaleFactors{100, 140, 180};
    const UINT32 desiredPercent = static_cast<UINT32>(std::lround(scale * 100.0));
    UINT32 nearestDeviceScale = kValidDeviceScaleFactors.front();
    UINT32 bestDiff = std::numeric_limits<UINT32>::max();
    for (UINT32 candidate : kValidDeviceScaleFactors) {
        const UINT32 diff = candidate > desiredPercent ? candidate - desiredPercent
                                                        : desiredPercent - candidate;
        if (diff < bestDiff) {
            bestDiff = diff;
            nearestDeviceScale = candidate;
        }
    }
    monitor.DesktopScaleFactor = std::clamp(desiredPercent, 100u, 500u);
    monitor.DeviceScaleFactor = nearestDeviceScale;

    if (vctx->disp->SendMonitorLayout(vctx->disp, 1, &monitor) != CHANNEL_RC_OK)
        qCWarning(lcRdp) << "DispClientContext::SendMonitorLayout failed";
}

QSize RdpSession::lastRequestedResize() const { return m_impl->lastRequestedResize; }

qreal RdpSession::lastRequestedScale() const { return m_impl->lastRequestedScale; }

// Runs on the worker thread, queued from vindaugaCliprdrMonitorReady (which itself runs on
// the cliprdr channel thread).
void RdpSession::onClipboardMonitorReady() {
    auto* vctx = reinterpret_cast<VindaugaRdpContext*>(m_impl->context);
    if (!vctx || !vctx->cliprdr)
        return;

    // Same handshake as xfreerdp's xf_cliprdr_monitor_ready: capabilities first, then the
    // format list. Long format names must be announced, otherwise a modern rdpclip keeps
    // sending short names and FreeRDP's format list parser has to guess which it got.
    CLIPRDR_GENERAL_CAPABILITY_SET general = {};
    general.capabilitySetType = CB_CAPSTYPE_GENERAL;
    general.capabilitySetLength = 12;
    general.version = CB_CAPS_VERSION_2;
    general.generalFlags = CB_USE_LONG_FORMAT_NAMES;

    CLIPRDR_CAPABILITIES caps = {};
    caps.common.msgType = CB_CLIP_CAPS;
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&general);
    if (vctx->cliprdr->ClientCapabilities(vctx->cliprdr, &caps) != CHANNEL_RC_OK)
        qCWarning(lcRdp) << "CliprdrClientContext::ClientCapabilities failed";

    announceLocalClipboard();
}

// Runs on the worker thread (queued from onLocalClipboardChanged and from
// onClipboardMonitorReady). No-op if the server has not negotiated the cliprdr channel.
void RdpSession::announceLocalClipboard() {
    auto* vctx = reinterpret_cast<VindaugaRdpContext*>(m_impl->context);
    if (!vctx || !vctx->cliprdr)
        return;

    bool hasText;
    bool hasHtml;
    bool hasImage;
    {
        QMutexLocker lock(&m_impl->clipboardMutex);
        hasText = !m_impl->clipboardText.isEmpty();
        hasHtml = !m_impl->clipboardHtml.isEmpty();
        hasImage = !m_impl->clipboardDib.isEmpty();
    }

    CLIPRDR_FORMAT formats[3] = {};
    UINT32 count = 0;
    if (hasText)
        formats[count++].formatId = CF_UNICODETEXT;
    if (hasHtml) {
        formats[count].formatId = kLocalHtmlFormatId;
        formats[count++].formatName = const_cast<char*>(kHtmlFormatName);
    }
    if (hasImage)
        formats[count++].formatId = CF_DIB;
    // count == 0 sends an empty list, which clears the server's clipboard: the local one
    // was cleared or now holds something we cannot transfer.

    CLIPRDR_FORMAT_LIST formatList = {};
    formatList.common.msgType = CB_FORMAT_LIST;
    formatList.numFormats = count;
    formatList.formats = formats;

    if (vctx->cliprdr->ClientFormatList(vctx->cliprdr, &formatList) != CHANNEL_RC_OK)
        qCWarning(lcRdp) << "CliprdrClientContext::ClientFormatList failed";
}

// GUI thread. Refreshes the snapshot the worker/cliprdr threads serve from and, unless the
// change is the echo of our own server-to-local update, announces it to the server.
void RdpSession::onLocalClipboardChanged(bool announce) {
    QString text;
    QString html;
    QByteArray dib;
    if (const QMimeData* mime = QGuiApplication::clipboard()->mimeData()) {
        if (mime->hasText())
            text = mime->text();
        if (mime->hasHtml())
            html = mime->html();
        if (mime->hasImage())
            dib = vindaugaDibFromImage(QGuiApplication::clipboard()->image());
    }

    const bool isEcho = m_impl->remoteApplied && text == m_impl->remoteAppliedText &&
                        html == m_impl->remoteAppliedHtml && dib == m_impl->remoteAppliedDib;
    if (!isEcho)
        m_impl->remoteApplied = false; // a genuine local change ends the echo window
    {
        QMutexLocker lock(&m_impl->clipboardMutex);
        m_impl->clipboardText = text;
        m_impl->clipboardHtml = html;
        m_impl->clipboardDib = dib;
    }
    if (announce && !isEcho)
        QMetaObject::invokeMethod(this, "announceLocalClipboard", Qt::QueuedConnection);
}

// Runs on the worker thread; never called synchronously from
// vindaugaCliprdrServerFormatList (which runs on cliprdr's dedicated channel thread). See
// RdpSession.h for why a synchronous ClientFormatDataRequest from there crashes the
// connection.
void RdpSession::requestRemoteClipboard(std::vector<uint32_t> formats) {
    if (formats.empty())
        return;
    uint32_t first;
    uint64_t generation;
    {
        QMutexLocker lock(&m_impl->remoteRequestMutex);
        if (m_impl->remoteRequestInFlight) {
            m_impl->queuedRemoteJob = std::move(formats); // newest wins; started from the response
            return;
        }
        m_impl->remoteRequestInFlight = true;
        m_impl->remoteJob = std::move(formats);
        m_impl->queuedRemoteJob.clear();
        m_impl->remoteData = {};
        first = m_impl->remoteJob.front();
        generation = ++m_impl->remoteGeneration;
    }
    sendRemoteClipboardRequest(first, generation);
}

// Worker thread. Sends one FORMAT_DATA_REQUEST; a failed send counts as a failed response.
void RdpSession::sendRemoteClipboardRequest(uint32_t formatId, uint64_t generation) {
    {
        QMutexLocker lock(&m_impl->remoteRequestMutex);
        if (generation != m_impl->remoteGeneration || !m_impl->remoteRequestInFlight ||
            m_impl->remoteJob.empty() || m_impl->remoteJob.front() != formatId)
            return; // the job this send belonged to was reset or replaced
    }
    auto* vctx = reinterpret_cast<VindaugaRdpContext*>(m_impl->context);
    if (vctx && vctx->cliprdr) {
        CLIPRDR_FORMAT_DATA_REQUEST request = {};
        request.common.msgType = CB_FORMAT_DATA_REQUEST;
        request.requestedFormatId = formatId;
        if (vctx->cliprdr->ClientFormatDataRequest(vctx->cliprdr, &request) == CHANNEL_RC_OK)
            return;
        qCWarning(lcRdp) << "CliprdrClientContext::ClientFormatDataRequest failed";
    }
    onRemoteClipboardResponse(nullptr, 0, false, generation);
}

// Called on the cliprdr channel thread when a response arrives (or on the worker if a send
// failed). Decodes it, then either asks for the job's next format, switches to a newer
// queued job, or applies the finished result to the local clipboard.
void RdpSession::onRemoteClipboardResponse(const uint8_t* data, uint32_t length, bool ok,
                                           uint64_t expectedGeneration) {
    uint32_t id = 0;
    uint64_t entryGeneration = 0;
    {
        QMutexLocker lock(&m_impl->remoteRequestMutex);
        if (!m_impl->remoteRequestInFlight || m_impl->remoteJob.empty())
            return; // nothing outstanding (e.g. a response from before a reconnect)
        if (expectedGeneration && expectedGeneration != m_impl->remoteGeneration)
            return; // a failed send for a job that has since been reset or replaced
        id = m_impl->remoteJob.front();
        entryGeneration = m_impl->remoteGeneration;
    }

    RemoteClipboardData part;
    if (ok && data && length > 0) {
        if (id == CF_DIB) {
            part.image = vindaugaImageFromDib(
                QByteArray(reinterpret_cast<const char*>(data), static_cast<qsizetype>(length)));
            part.hasImage = !part.image.isNull();
            if (!part.hasImage)
                qCWarning(lcRdp) << "Could not decode clipboard CF_DIB from the server";
        } else if (id == CF_UNICODETEXT) {
            // Null-terminated UTF-16 little-endian on the wire, which matches the host's
            // native byte order on x86/x86_64, so no conversion is needed.
            const auto* utf16Data = reinterpret_cast<const char16_t*>(data);
            size_t len = length / 2;
            while (len > 0 && utf16Data[len - 1] == 0)
                --len; // strip trailing null terminator(s)
            part.text = QString::fromUtf16(utf16Data, static_cast<int>(len));
            part.hasText = true;
        } else {
            QByteArray raw(reinterpret_cast<const char*>(data), static_cast<qsizetype>(length));
            while (raw.endsWith('\0'))
                raw.chop(1);
            part.html = vindaugaHtmlFromCfHtml(raw);
            part.hasHtml = !part.html.isEmpty();
        }
    }

    uint32_t sendNext = 0;
    uint64_t generation = 0;
    bool finished = false;
    RemoteClipboardData result;
    {
        QMutexLocker lock(&m_impl->remoteRequestMutex);
        if (!m_impl->remoteRequestInFlight || m_impl->remoteJob.empty() ||
            m_impl->remoteJob.front() != id || m_impl->remoteGeneration != entryGeneration)
            return; // reset or replaced while decoding
        RemoteClipboardData& acc = m_impl->remoteData;
        if (part.hasText) { acc.hasText = true; acc.text = part.text; }
        if (part.hasHtml) { acc.hasHtml = true; acc.html = part.html; }
        if (part.hasImage) { acc.hasImage = true; acc.image = part.image; }
        m_impl->remoteJob.erase(m_impl->remoteJob.begin());

        if (!m_impl->queuedRemoteJob.empty()) {
            // A newer clipboard owner appeared: what we hold is stale, so drop it.
            m_impl->remoteJob = std::move(m_impl->queuedRemoteJob);
            m_impl->queuedRemoteJob.clear();
            m_impl->remoteData = {};
            sendNext = m_impl->remoteJob.front();
            ++m_impl->remoteGeneration;
        } else if (!m_impl->remoteJob.empty()) {
            sendNext = m_impl->remoteJob.front();
        } else {
            m_impl->remoteRequestInFlight = false;
            result = std::move(m_impl->remoteData);
            m_impl->remoteData = {};
            finished = true;
        }
        generation = m_impl->remoteGeneration;
    }

    if (sendNext) {
        // Leave the channel thread's call stack before sending, as everywhere else.
        QMetaObject::invokeMethod(
            this, [this, sendNext, generation]() { sendRemoteClipboardRequest(sendNext, generation); },
            Qt::QueuedConnection);
    }
    if (!finished || !(result.hasText || result.hasHtml || result.hasImage))
        return;

    // QClipboard is a GUI-thread API, so hop there. Non-blocking: nothing to wait for, and
    // a slow GUI-thread event queue must not stall the channel. The QPointer keeps a queued
    // update from touching a session destroyed in the meantime.
    QMetaObject::invokeMethod(qApp, [guard = QPointer<RdpSession>(this), generation,
                                     result = std::move(result)]() {
        if (!guard || guard->m_impl->remoteGeneration != generation)
            return; // a newer fetch started or the channel was reset meanwhile
        auto* mime = new QMimeData;
        Impl& impl = *guard->m_impl;
        impl.remoteApplied = true;
        impl.remoteAppliedText.clear();
        impl.remoteAppliedHtml.clear();
        impl.remoteAppliedDib.clear();
        if (result.hasImage) {
            mime->setImageData(result.image);
            impl.remoteAppliedDib = vindaugaDibFromImage(result.image);
        } else {
            if (result.hasText) {
                mime->setText(result.text);
                impl.remoteAppliedText = result.text;
            }
            if (result.hasHtml) {
                mime->setHtml(result.html);
                impl.remoteAppliedHtml = result.html;
            }
        }
        QGuiApplication::clipboard()->setMimeData(mime);
    });
}

// Drops any outstanding or queued fetch, e.g. when the channel (re)connects: a fresh channel
// cannot answer a request sent on the old one.
void RdpSession::resetRemoteClipboardRequests() {
    QMutexLocker lock(&m_impl->remoteRequestMutex);
    m_impl->remoteRequestInFlight = false;
    m_impl->remoteJob.clear();
    m_impl->queuedRemoteJob.clear();
    m_impl->remoteData = {};
    ++m_impl->remoteGeneration;
}

// Runs on the worker thread; never called synchronously from
// vindaugaCliprdrServerFormatDataRequest, for the same reason as above.
void RdpSession::respondWithLocalClipboard(uint32_t formatId) {
    auto* vctx = reinterpret_cast<VindaugaRdpContext*>(m_impl->context);
    if (!vctx || !vctx->cliprdr)
        return;

    const QByteArray data = localClipboardData(formatId);
    CLIPRDR_FORMAT_DATA_RESPONSE response = {};
    response.common.msgType = CB_FORMAT_DATA_RESPONSE;
    response.common.msgFlags = data.isEmpty() ? CB_RESPONSE_FAIL : CB_RESPONSE_OK;
    response.common.dataLen = static_cast<UINT32>(data.size());
    response.requestedFormatData = reinterpret_cast<const BYTE*>(data.constData());
    if (vctx->cliprdr->ClientFormatDataResponse(vctx->cliprdr, &response) != CHANNEL_RC_OK)
        qCWarning(lcRdp) << "CliprdrClientContext::ClientFormatDataResponse failed";
}

// Serves a server data request from the snapshot; never touches QClipboard, so it cannot
// block on (or deadlock with) the GUI thread.
QByteArray RdpSession::localClipboardData(uint32_t formatId) const {
    QMutexLocker lock(&m_impl->clipboardMutex);
    if (formatId == CF_DIB)
        return m_impl->clipboardDib;
    if (formatId == kLocalHtmlFormatId)
        return vindaugaCfHtmlFromHtml(m_impl->clipboardHtml);
    if (m_impl->clipboardText.isEmpty())
        return {};
    // CF_UNICODETEXT: null-terminated UTF-16 on the wire. QString's internal buffer is
    // already null-terminated at size(), so +1 character (2 bytes) captures the terminator.
    return QByteArray(reinterpret_cast<const char*>(m_impl->clipboardText.utf16()),
                      static_cast<int>((m_impl->clipboardText.size() + 1) * 2));
}

} // namespace vindauga
