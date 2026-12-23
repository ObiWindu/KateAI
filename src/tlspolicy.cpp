/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "tlspolicy.h"

#include "tlspolicy.h"

#include <KLocalizedString>

#include <QRegularExpression>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QVersionNumber>

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{
namespace
{

// Runtime OpenSSL version reported by Qt. The active backend is the OpenSSL one
// on every platform Kate ships for; a different backend (Schannel, Secure
// Transport on macOS) has no `Groups` option and is left untouched.
QVersionNumber opensslVersion()
{
    const QString version = QSslSocket::sslLibraryVersionString();
    if (!version.contains(u"OpenSSL"_s, Qt::CaseInsensitive)
        && !version.contains(u"LibreSSL"_s, Qt::CaseInsensitive)) {
        return {};
    }
    // "OpenSSL 4.1.1 1 Dec 2026" / "LibreSSL 3.9.2" -> the numeric run.
    static const QRegularExpression pattern(u"(\\d+\\.\\d+(?:\\.\\d+)?)"_s);
    const QRegularExpressionMatch match = pattern.match(version);
    if (!match.hasMatch()) {
        return {};
    }
    return QVersionNumber::fromString(match.captured(1));
}

bool backendIsOpenSsl()
{
    const QString active = QSslSocket::activeBackend();
    return active.isEmpty() || active.compare(u"openssl"_s, Qt::CaseInsensitive) == 0;
}

// ML-KEM hybrids OpenSSL exposes through SSL_CONF_cmd("Groups"). MLKEM768 is
// the 128-bit security hybrid with X25519; the P-256 variant is the FIPS-style
// peer. MLKEM768 is listed first because every major provider endpoint
// (OpenAI, Anthropic, OpenRouter, DeepSeek, xAI, Kilo, OpenCode, Proton Lumo)
// was verified to negotiate X25519MLKEM768 in TLS 1.3.
const QStringList kHybridGroups = {
    u"X25519MLKEM768"_s,
    u"SecP256r1MLKEM768"_s,
    u"MLKEM768"_s,
    u"MLKEM1024"_s,
};

const QStringList kClassicalFallback = {
    u"x25519"_s,
    u"secp256r1"_s,
    u"secp384r1"_s,
};

} // namespace

QString postQuantumModeId(PostQuantumMode mode)
{
    switch (mode) {
    case PostQuantumMode::Prefer:
        return u"prefer"_s;
    case PostQuantumMode::Require:
        return u"require"_s;
    case PostQuantumMode::Off:
    default:
        return u"off"_s;
    }
}

QString postQuantumModeLabel(PostQuantumMode mode)
{
    switch (mode) {
    case PostQuantumMode::Prefer:
        return i18n("Prefer post-quantum (hybrid X25519/ML-KEM, classical fallback)");
    case PostQuantumMode::Require:
        return i18n("Require post-quantum (TLS 1.3 with hybrid ML-KEM only)");
    case PostQuantumMode::Off:
    default:
        return i18n("Off (library default)");
    }
}

PostQuantumMode postQuantumModeFromId(const QString &id)
{
    const QString trimmed = id.trimmed().toLower();
    if (trimmed == u"prefer"_s) {
        return PostQuantumMode::Prefer;
    }
    if (trimmed == u"require"_s) {
        return PostQuantumMode::Require;
    }
    return PostQuantumMode::Off;
}

bool postQuantumAvailable()
{
    static const bool available = []() {
        if (!backendIsOpenSsl()) {
            return false;
        }
        // ML-KEM hybrid groups were added in OpenSSL 3.5. LibreSSL has no
        // ML-KEM at all, so it is excluded even when the version parses.
        if (QSslSocket::sslLibraryVersionString().contains(u"LibreSSL"_s, Qt::CaseInsensitive)) {
            return false;
        }
        const QVersionNumber version = opensslVersion();
        return !version.isNull() && version >= QVersionNumber(3, 5);
    }();
    return available;
}

QStringList postQuantumGroupPreference(PostQuantumMode mode)
{
    switch (mode) {
    case PostQuantumMode::Require:
        return kHybridGroups;
    case PostQuantumMode::Prefer:
        return kHybridGroups + kClassicalFallback;
    case PostQuantumMode::Off:
    default:
        return {};
    }
}

QByteArray postQuantumGroupSpec(PostQuantumMode mode)
{
    if (mode == PostQuantumMode::Off || !postQuantumAvailable()) {
        return {};
    }
    return postQuantumGroupPreference(mode).join(u':').toLatin1();
}

void applyTlsPolicy(QNetworkRequest &request, PostQuantumMode mode)
{
    if (mode == PostQuantumMode::Off) {
        return;
    }
    const QByteArray spec = postQuantumGroupSpec(mode);
    if (spec.isEmpty()) {
        // No PQ-capable backend here. Leave the request exactly as it was
        // rather than trading a working connection for a failed handshake.
        return;
    }

    QSslConfiguration config = request.sslConfiguration();
    config.setPeerVerifyMode(QSslSocket::VerifyPeer);
    if (mode == PostQuantumMode::Require) {
        // A required PQ handshake is TLS 1.3 only: the hybrid groups do not
        // exist in TLS 1.2. Fail closed instead of downgrading.
        config.setProtocol(QSsl::TlsV1_3);
    }
    config.setBackendConfigurationOption("Groups", spec);
    request.setSslConfiguration(config);
}

PostQuantumMode tlsPolicyForProvider(const Settings &settings, Provider provider)
{
    Q_UNUSED(provider)
    return postQuantumModeFromId(settings.tlsPostQuantum);
}

void applyTlsPolicy(QNetworkRequest &request, const Settings &settings, Provider provider)
{
    applyTlsPolicy(request, tlsPolicyForProvider(settings, provider));
}

void applyTlsPolicy(QNetworkRequest &request, const Settings &settings)
{
    applyTlsPolicy(request, postQuantumModeFromId(settings.tlsPostQuantum));
}

} // namespace KateAi
