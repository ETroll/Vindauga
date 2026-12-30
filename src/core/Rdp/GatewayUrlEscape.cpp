#include "GatewayUrlEscape.h"

namespace vindauga {

namespace {

bool acceptedByFreeRdp(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '/' || c == '?' || c == '=' || c == '&' || c == '%' || c == '-';
}

} // namespace

QByteArray escapeGatewayUrlForFreeRdp(const QByteArray& url) {
    const qsizetype schemeEnd = url.indexOf("://");
    const qsizetype pathStart = url.indexOf('/', schemeEnd < 0 ? 0 : schemeEnd + 3);
    if (pathStart < 0)
        return url;

    static const char hex[] = "0123456789ABCDEF";
    QByteArray escaped = url.left(pathStart);
    escaped.reserve(url.size() + 16);
    for (qsizetype i = pathStart; i < url.size(); ++i) {
        const char c = url.at(i);
        if (acceptedByFreeRdp(c)) {
            escaped += c;
        } else {
            const auto byte = static_cast<unsigned char>(c);
            escaped += '%';
            escaped += hex[byte >> 4];
            escaped += hex[byte & 0x0F];
        }
    }
    return escaped;
}

} // namespace vindauga
