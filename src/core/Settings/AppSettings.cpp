#include "AppSettings.h"

#include <QDir>
#include <QSettings>
#include <QStandardPaths>

#include <algorithm>

namespace vindauga {

namespace {

QString resolveDefaultPath() {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) +
                        QStringLiteral("/vindauga");
    QDir().mkpath(dir);
    return dir + QStringLiteral("/settings.ini");
}

constexpr auto kUseDisplayScaleFactorKey = "useDisplayScaleFactor";
constexpr auto kHardwareVideoDecodingKey = "hardwareVideoDecoding";
constexpr auto kPreferredVaapiDeviceKey = "preferredVaapiDevice";
constexpr auto kFrameBufferMsKey = "frameBufferMs";
constexpr auto kAppearanceKey = "appearance";
constexpr auto kPreventSessionLockSecondsKey = "preventSessionLockSeconds";
constexpr auto kCaptureKeyboardKey = "captureKeyboard";
constexpr auto kFeedDiscoveryUrlKey = "feedDiscoveryUrl";
constexpr auto kSignInUserAgentKey = "signInUserAgent";

constexpr auto kCheckForUpdatesKey = "checkForUpdates";
constexpr auto kUpdateLastCheckKey = "updateLastCheck";
constexpr auto kUpdateNextAttemptKey = "updateNextAttempt";
constexpr auto kUpdateFailuresKey = "updateFailures";
constexpr auto kUpdateSkippedVersionKey = "updateSkippedVersion";

} // namespace

AppSettings::AppSettings(QString storagePath, QObject* parent)
    : QObject(parent), m_path(storagePath.isEmpty() ? resolveDefaultPath() : std::move(storagePath)) {}

bool AppSettings::useDisplayScaleFactor() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return settings.value(kUseDisplayScaleFactorKey, false).toBool();
}

void AppSettings::setUseDisplayScaleFactor(bool value) {
    if (value == useDisplayScaleFactor())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kUseDisplayScaleFactorKey, value);
    emit useDisplayScaleFactorChanged();
}

bool AppSettings::hardwareVideoDecoding() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return settings.value(kHardwareVideoDecodingKey, true).toBool();
}

void AppSettings::setHardwareVideoDecoding(bool value) {
    if (value == hardwareVideoDecoding())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kHardwareVideoDecodingKey, value);
    emit hardwareVideoDecodingChanged();
}

QString AppSettings::preferredVaapiDevice() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return settings.value(kPreferredVaapiDeviceKey, QString()).toString();
}

void AppSettings::setPreferredVaapiDevice(QString value) {
    if (value == preferredVaapiDevice())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kPreferredVaapiDeviceKey, value);
    emit preferredVaapiDeviceChanged();
}

int AppSettings::frameBufferMs() const {
    QSettings settings(m_path, QSettings::IniFormat);
    // Clamp on read as well as on write: a hand-edited or older .ini file may hold an
    // absurd value, which would otherwise go straight to RdpItem's QTimer::start() and
    // hold frames back indefinitely.
    return std::clamp(settings.value(kFrameBufferMsKey, 0).toInt(), 0, 1000);
}

void AppSettings::setFrameBufferMs(int value) {
    // Clamp here too, not only in the QML SpinBox; the .ini file can be hand-edited.
    value = std::clamp(value, 0, 1000);
    if (value == frameBufferMs())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kFrameBufferMsKey, value);
    emit frameBufferMsChanged();
}

int AppSettings::appearance() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return std::clamp(settings.value(kAppearanceKey, 0).toInt(), 0, 2);
}

void AppSettings::setAppearance(int value) {
    value = std::clamp(value, 0, 2);
    if (value == appearance())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kAppearanceKey, value);
    emit appearanceChanged();
}

int AppSettings::preventSessionLockSeconds() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return std::clamp(settings.value(kPreventSessionLockSecondsKey, 0).toInt(), 0, 3600);
}

void AppSettings::setPreventSessionLockSeconds(int value) {
    value = std::clamp(value, 0, 3600);
    if (value == preventSessionLockSeconds())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kPreventSessionLockSecondsKey, value);
    emit preventSessionLockSecondsChanged();
}

bool AppSettings::captureKeyboard() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return settings.value(kCaptureKeyboardKey, false).toBool();
}

void AppSettings::setCaptureKeyboard(bool value) {
    if (value == captureKeyboard())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kCaptureKeyboardKey, value);
    emit captureKeyboardChanged();
}

QString AppSettings::feedDiscoveryUrl() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return settings.value(kFeedDiscoveryUrlKey, QString()).toString().trimmed();
}

void AppSettings::setFeedDiscoveryUrl(QString value) {
    value = value.trimmed();
    if (value == feedDiscoveryUrl())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kFeedDiscoveryUrlKey, value);
    emit feedDiscoveryUrlChanged();
}

QString AppSettings::signInUserAgent() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return settings.value(kSignInUserAgentKey, QString()).toString().trimmed();
}

void AppSettings::setSignInUserAgent(QString value) {
    value = value.trimmed();
    if (value == signInUserAgent())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kSignInUserAgentKey, value);
    emit signInUserAgentChanged();
}

bool AppSettings::checkForUpdates() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return settings.value(kCheckForUpdatesKey, true).toBool();
}

void AppSettings::setCheckForUpdates(bool value) {
    if (value == checkForUpdates())
        return;
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kCheckForUpdatesKey, value);
    emit checkForUpdatesChanged();
}

qint64 AppSettings::updateLastCheck() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return std::max<qint64>(0, settings.value(kUpdateLastCheckKey, 0).toLongLong());
}

void AppSettings::setUpdateLastCheck(qint64 secsSinceEpoch) {
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kUpdateLastCheckKey, secsSinceEpoch);
}

qint64 AppSettings::updateNextAttempt() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return std::max<qint64>(0, settings.value(kUpdateNextAttemptKey, 0).toLongLong());
}

void AppSettings::setUpdateNextAttempt(qint64 secsSinceEpoch) {
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kUpdateNextAttemptKey, secsSinceEpoch);
}

int AppSettings::updateFailures() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return std::clamp(settings.value(kUpdateFailuresKey, 0).toInt(), 0, 100);
}

void AppSettings::setUpdateFailures(int value) {
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kUpdateFailuresKey, std::clamp(value, 0, 100));
}

QString AppSettings::updateSkippedVersion() const {
    QSettings settings(m_path, QSettings::IniFormat);
    return settings.value(kUpdateSkippedVersionKey, QString()).toString().trimmed();
}

void AppSettings::setUpdateSkippedVersion(QString value) {
    QSettings settings(m_path, QSettings::IniFormat);
    settings.setValue(kUpdateSkippedVersionKey, value.trimmed());
}

} // namespace vindauga
