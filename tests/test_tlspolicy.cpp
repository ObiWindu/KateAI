/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "tlspolicy.h"

#include <QNetworkRequest>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTest>
#include <QUrl>

using namespace Qt::Literals::StringLiterals;
using namespace KateAi;

class TestTlsPolicy : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void modeIdsRoundTrip()
    {
        QCOMPARE(postQuantumModeFromId(postQuantumModeId(PostQuantumMode::Prefer)),
                 PostQuantumMode::Prefer);
        QCOMPARE(postQuantumModeFromId(postQuantumModeId(PostQuantumMode::Require)),
                 PostQuantumMode::Require);
        QCOMPARE(postQuantumModeFromId(postQuantumModeId(PostQuantumMode::Off)),
                 PostQuantumMode::Off);
        // Unknown and empty ids fall back to Off, never to a stricter mode.
        QCOMPARE(postQuantumModeFromId(u"REQUIRE"_s), PostQuantumMode::Require);
        QCOMPARE(postQuantumModeFromId(u"nonsense"_s), PostQuantumMode::Off);
        QCOMPARE(postQuantumModeFromId(QString()), PostQuantumMode::Off);
        QVERIFY(!postQuantumModeLabel(PostQuantumMode::Prefer).isEmpty());
        QVERIFY(!postQuantumModeLabel(PostQuantumMode::Require).isEmpty());
        QVERIFY(!postQuantumModeLabel(PostQuantumMode::Off).isEmpty());
    }

    void groupPreferenceNamesHybridsFirst()
    {
        const QStringList require = postQuantumGroupPreference(PostQuantumMode::Require);
        QVERIFY(!require.isEmpty());
        QVERIFY(require.first().contains(u"MLKEM"_s));
        // Require must not silently allow a classical-only fallback.
        QVERIFY(!require.contains(u"x25519"_s));
        QVERIFY(!require.contains(u"secp256r1"_s));

        const QStringList prefer = postQuantumGroupPreference(PostQuantumMode::Prefer);
        QVERIFY(prefer.size() > require.size());
        QVERIFY(prefer.first().contains(u"MLKEM"_s));
        // The classical fallback follows the hybrids so a server that cannot do
        // PQ still connects.
        QVERIFY(prefer.contains(u"x25519"_s));

        QVERIFY(postQuantumGroupPreference(PostQuantumMode::Off).isEmpty());
    }

    void groupSpecIsEmptyWhenOffOrUnsupported()
    {
        QVERIFY(postQuantumGroupSpec(PostQuantumMode::Off).isEmpty());
        if (!postQuantumAvailable()) {
            QVERIFY(postQuantumGroupSpec(PostQuantumMode::Prefer).isEmpty());
            QVERIFY(postQuantumGroupSpec(PostQuantumMode::Require).isEmpty());
        } else {
            const QByteArray spec = postQuantumGroupSpec(PostQuantumMode::Prefer);
            QVERIFY(spec.contains("MLKEM"));
            QVERIFY(spec.contains(':'));
        }
    }

    void offLeavesTheRequestUntouched()
    {
        QNetworkRequest request(QUrl(u"https://api.openai.com/v1/models"_s));
        const QSslConfiguration before = request.sslConfiguration();
        applyTlsPolicy(request, PostQuantumMode::Off);
        const QSslConfiguration after = request.sslConfiguration();
        QCOMPARE(after.backendConfiguration(), before.backendConfiguration());
        QCOMPARE(after.protocol(), before.protocol());
    }

    void policySetsGroupsAndVerifiesPeers()
    {
        if (!postQuantumAvailable()) {
            QSKIP("The active TLS backend cannot offer post-quantum groups");
        }

        QNetworkRequest request(QUrl(u"https://api.openai.com/v1/models"_s));
        applyTlsPolicy(request, PostQuantumMode::Prefer);
        const QSslConfiguration prefer = request.sslConfiguration();
        QCOMPARE(prefer.peerVerifyMode(), QSslSocket::VerifyPeer);
        const QByteArray groups = prefer.backendConfiguration().value("Groups").toByteArray();
        QVERIFY(groups.contains("X25519MLKEM768"));
        QVERIFY(groups.contains("x25519"));

        // Require raises the floor to TLS 1.3 so a hybrid group is possible.
        QNetworkRequest strict(QUrl(u"https://api.openai.com/v1/models"_s));
        applyTlsPolicy(strict, PostQuantumMode::Require);
        const QSslConfiguration required = strict.sslConfiguration();
        QCOMPARE(required.protocol(), QSsl::TlsV1_3);
        const QByteArray strictGroups = required.backendConfiguration().value("Groups").toByteArray();
        QVERIFY(strictGroups.contains("X25519MLKEM768"));
        QVERIFY(!strictGroups.contains("x25519:"));
    }

    void providerResolutionUsesTheSetting()
    {
        Settings settings;
        settings.tlsPostQuantum = u"require"_s;
        QCOMPARE(tlsPolicyForProvider(settings, Provider::OpenAI), PostQuantumMode::Require);
        QCOMPARE(tlsPolicyForProvider(settings, Provider::Lumo), PostQuantumMode::Require);
        QCOMPARE(tlsPolicyForProvider(settings, Provider::OpenRouter), PostQuantumMode::Require);

        settings.tlsPostQuantum = u"off"_s;
        QCOMPARE(tlsPolicyForProvider(settings, Provider::OpenAI), PostQuantumMode::Off);

        // A default-constructed Settings prefers PQ rather than leaving it off.
        QCOMPARE(tlsPolicyForProvider(Settings{}, Provider::OpenAI), PostQuantumMode::Prefer);
    }
};

QTEST_GUILESS_MAIN(TestTlsPolicy)
#include "test_tlspolicy.moc"
