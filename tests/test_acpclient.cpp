#include "acpclient.h"
#include "acpinstall.h"
#include "agentloop.h"
#include "documentbridge.h"
#include "test_python.h"
#include "tools.h"
#include "types.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTextStream>
#include <QTimer>

#if defined(Q_OS_LINUX)
#include <unistd.h>
#endif

using namespace Qt::Literals::StringLiterals;
using namespace KateAi;

class TestAcpClient : public QObject
{
    Q_OBJECT

private:
    static QString mockAgentPath()
    {
        QDir dir(QDir::current());
        for (int i = 0; i < 5; ++i) {
            const QString candidate = dir.absoluteFilePath(u"tests/mock_acp_agent.py"_s);
            if (QFileInfo::exists(candidate)) {
                return candidate;
            }
            dir.cdUp();
        }
        return {};
    }

    template<typename Predicate>
    static bool waitFor(Predicate predicate, int timeoutMs = 15000)
    {
        QElapsedTimer timer;
        timer.start();
        while (!predicate()) {
            if (timer.elapsed() > timeoutMs) {
                return false;
            }
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
            QTest::qWait(10);
        }
        return true;
    }

#ifdef Q_OS_UNIX
    // A killed process can linger in /proc as a zombie until the container's
    // PID 1 reaps it. It is not running; reading the state lets the test wait
    // for the process to die without depending on init's reaping cadence.
    static bool processStillRunning(const QString &pid)
    {
        QFile stat(u"/proc/"_s + pid + u"/stat"_s);
        if (!stat.open(QIODevice::ReadOnly)) {
            return false;
        }
        const QByteArray line = stat.readLine();
        const int closeParen = line.lastIndexOf(')');
        if (closeParen < 0 || closeParen + 2 >= line.size()) {
            return true;
        }
        const char state = line.at(closeParen + 2);
        return state != 'Z' && state != 'X';
    }
#endif

    Settings mockSettings(const QString &scenario) const
    {
        Settings settings;
        settings.provider = Provider::Acp;
        settings.apiFormat = ApiFormat::AcpNative;
        settings.acpAgentId = u"custom"_s;
        settings.acpCommand = python3Command();
        settings.acpArgs = u'"' + m_agent + u"\" "_s + scenario;
        settings.permissionMode = PermissionMode::Ask;
        settings.sandbox = SandboxProfile::Off;
        return settings;
    }

private Q_SLOTS:
    void initTestCase()
    {
        m_agent = mockAgentPath();
        QVERIFY2(!m_agent.isEmpty(), "could not locate tests/mock_acp_agent.py");
    }

    void resolvedCommandFindsGrokFallbacksAndFlags()
    {
        Settings settings;
        settings.acpAgentId = u"grok-build"_s;
        settings.acpCommand = u"grok"_s;
        settings.acpArgs = u"agent stdio"_s;
        settings.acpModel = u"grok-4.6"_s;
        settings.permissionMode = PermissionMode::AlwaysApprove;
        const QStringList args = AcpClient::agentArguments(settings);
        QVERIFY(args.contains(u"--model"_s));
        QVERIFY(args.contains(u"grok-4.6"_s));
        QVERIFY(args.contains(u"--always-approve"_s));
        QCOMPARE(args.last(), u"stdio"_s);
        QVERIFY(acpAgentIsGrok(settings));
        QVERIFY(usesAcpNative(settings) == false);
        settings.provider = Provider::Acp;
        QVERIFY(usesAcpNative(settings));
        QVERIFY(!providerRequiresApiKey(settings, Provider::Acp));
        QVERIFY(providerIsSelectable(settings, Provider::Acp));
    }

    void genericAgentsKeepTheirOwnArguments()
    {
        Settings settings;
        settings.provider = Provider::Acp;
        settings.apiFormat = ApiFormat::AcpNative;
        settings.acpAgentId = u"gemini"_s;
        settings.acpCommand = u"gemini"_s;
        settings.acpArgs = u"--acp"_s;
        settings.acpModel = u"gemini-2.5-pro"_s;
        settings.permissionMode = PermissionMode::AlwaysApprove;
        QCOMPARE(AcpClient::agentArguments(settings).last(3),
                 (QStringList{u"--model"_s, u"gemini-2.5-pro"_s, u"--acp"_s}));
        QVERIFY(!acpAgentIsGrok(settings));

        settings.acpAgentId = u"custom"_s;
        settings.acpCommand = python3Command();
        settings.acpArgs = u"/tmp/mock_acp_agent.py echo"_s;
        QCOMPARE(AcpClient::agentArguments(settings),
                 (QStringList{u"/tmp/mock_acp_agent.py"_s, u"echo"_s}));

        settings.acpCommand.clear();
        settings.acpArgs.clear();
        settings.acpModel.clear();
        settings.acpAgentId = u"custom"_s;
        QVERIFY(AcpClient::resolvedCommand(settings).isEmpty());
        QVERIFY(AcpClient::agentArguments(settings).isEmpty());

        settings.acpAgentId = u"claude-acp"_s;
        QCOMPARE(acpEffectiveCommand(settings), u"npx"_s);
        const QString command = QFileInfo(AcpClient::resolvedCommand(settings)).completeBaseName();
        const QStringList claudeArgs = AcpClient::agentArguments(settings);
        if (command == u"claude-agent-acp"_s) {
            QVERIFY(claudeArgs.isEmpty());
        } else {
            QCOMPARE(claudeArgs.last(), u"@agentclientprotocol/claude-agent-acp"_s);
        }
        QVERIFY(!acpAgentIsGrok(settings));
    }

    void minimaxCredentialFilesAreTightenedBeforeLaunch()
    {
        // MiniMax Code answers session/new with "The OAuth credential file
        // permissions are not private" when ~/.minimax/auth carries group or
        // other bits -- the agent itself writes the file that way under a
        // permissive umask. The launch path has to strip those bits.
        QTemporaryDir home;
        QVERIFY(home.isValid());
        const QDir authDir(home.path() + u"/.minimax/auth/prod/en/mcode-public"_s);
        QVERIFY(authDir.mkpath(u"."_s));
        const QString credentialPath = authDir.filePath(u"auth.json"_s);
        QFile credential(credentialPath);
        QVERIFY(credential.open(QIODevice::WriteOnly | QIODevice::Text));
        credential.write("{}");
        credential.close();
        QVERIFY(credential.setPermissions(QFile::ReadOwner | QFile::WriteOwner
                                           | QFile::ReadGroup | QFile::WriteGroup));
        QVERIFY((QFileInfo(credentialPath).permissions() & QFile::ReadGroup) != 0);

        const QByteArray originalHome = qgetenv("HOME");
        qputenv("HOME", home.path().toLocal8Bit());
        acpTightenMinimaxCredentials();
        if (!originalHome.isEmpty()) {
            qputenv("HOME", originalHome);
        } else {
            qunsetenv("HOME");
        }

        // Qt reports an owner-only file as both *Owner and *User on Linux, so
        // assert the mode, not the exact flag combination.
        const QFile::Permissions tightened = QFileInfo(credentialPath).permissions();
        QVERIFY((tightened & (QFile::ReadOwner | QFile::WriteOwner)) == (QFile::ReadOwner | QFile::WriteOwner));
        QVERIFY((tightened & (QFile::ReadGroup | QFile::WriteGroup | QFile::ExeGroup
                               | QFile::ReadOther | QFile::WriteOther | QFile::ExeOther)) == 0);

        // Already-private files and unrelated names are left untouched.
        QFile alreadyPrivate(authDir.filePath(u"auth-state.json"_s));
        QVERIFY(alreadyPrivate.open(QIODevice::WriteOnly | QIODevice::Text));
        alreadyPrivate.write("{}");
        alreadyPrivate.close();
        QFile unrelated(authDir.filePath(u"notes.txt"_s));
        QVERIFY(unrelated.open(QIODevice::WriteOnly | QIODevice::Text));
        unrelated.write("keep me readable");
        unrelated.close();
        QVERIFY(unrelated.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup));

        qputenv("HOME", home.path().toLocal8Bit());
        acpTightenMinimaxCredentials();
        if (!originalHome.isEmpty()) {
            qputenv("HOME", originalHome);
        } else {
            qunsetenv("HOME");
        }
        const QFile::Permissions state = QFileInfo(authDir.filePath(u"auth-state.json"_s)).permissions();
        QVERIFY((state & (QFile::ReadOwner | QFile::WriteOwner)) == (QFile::ReadOwner | QFile::WriteOwner));
        QVERIFY((state & (QFile::ReadGroup | QFile::ReadOther)) == 0);
        QVERIFY((QFileInfo(authDir.filePath(u"notes.txt"_s)).permissions() & QFile::ReadGroup) != 0);
    }

    void echoStreamsThoughtToolsAndText()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"echo"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString text;
        QString thinking;
        QJsonArray plan;
        int toolsStarted = 0;
        int toolsFinished = 0;
        QString toolOutput;
        QString stopReason;
        QString finishedText;
        QString error;

        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::thinkingDelta, this, [&](const QString &delta) {
            thinking += delta;
        });
        connect(&client, &AcpClient::planUpdated, this, [&](const QJsonArray &next) {
            plan = next;
        });
        connect(&client, &AcpClient::toolStarted, this, [&](const PermissionRequest &) {
            ++toolsStarted;
        });
        connect(&client, &AcpClient::toolFinished, this, [&](const ToolResult &result) {
            ++toolsFinished;
            QVERIFY(result.ok);
            toolOutput = result.output;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &full, const QJsonArray &) {
            stopReason = reason;
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"world"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);
        QCOMPARE(thinking, u"thinking..."_s);
        QCOMPARE(text, u"hello world"_s);
        QCOMPARE(finishedText, u"hello world"_s);
        QCOMPARE(toolsStarted, 1);
        QCOMPARE(toolsFinished, 1);
        QCOMPARE(toolOutput, u"ok"_s);
        // The plan carries the ACP spec form (content-block arrays) and the
        // status spellings seen in the wild; every variant has to reach the
        // todo list as a readable step. The textless entry is skipped.
        QCOMPARE(plan.size(), 3);
        const QJsonObject first = plan.at(0).toObject();
        QCOMPARE(first.value(u"description"_s).toString(), u"Look around"_s);
        QVERIFY(first.value(u"completed"_s).toBool());
        QVERIFY(!first.value(u"inProgress"_s).toBool());
        const QJsonObject second = plan.at(1).toObject();
        QCOMPARE(second.value(u"description"_s).toString(), u"Fix the bug"_s);
        QVERIFY(second.value(u"inProgress"_s).toBool());
        QVERIFY(!second.value(u"completed"_s).toBool());
        const QJsonObject third = plan.at(2).toObject();
        QCOMPARE(third.value(u"description"_s).toString(), u"Tell the user"_s);
        QVERIFY(third.value(u"inProgress"_s).toBool());
        QVERIFY(!third.value(u"completed"_s).toBool());
        QCOMPARE(client.sessionId(), u"sess_kateai_test"_s);
        client.stop();
    }

    void toolStreamsPartialOutputBeforeItFinishes()
    {
        // An ACP agent reports a running tool through repeated in-progress
        // tool_call_update notifications. Dropping those meant the card stayed
        // blank for the whole command and only filled in when it ended, which is
        // exactly what the live stream is meant to avoid.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"toolstream"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QStringList streamed;
        int toolsFinished = 0;
        QString toolOutput;
        QString error;
        QString stopReason;
        connect(&client, &AcpClient::toolProgress, this, [&](const QString &toolCallId, const QString &partial) {
            QCOMPARE(toolCallId, u"call_stream"_s);
            streamed << partial;
        });
        connect(&client, &AcpClient::toolFinished, this, [&](const ToolResult &result) {
            ++toolsFinished;
            toolOutput = result.output;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"build"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);

        // Both in-progress updates arrived, and each one carried more than the
        // last, so a card can grow rather than flicker.
        QCOMPARE(streamed.size(), 2);
        QVERIFY2(streamed.at(0).contains(u"scanning dependencies"_s), qPrintable(streamed.value(0)));
        QVERIFY2(streamed.at(1).contains(u"scanning dependencies"_s), qPrintable(streamed.value(1)));
        QVERIFY2(streamed.at(1).contains(u"building target"_s), qPrintable(streamed.value(1)));

        // The stream is not the result: the finished call still reports once.
        QCOMPARE(toolsFinished, 1);
        QVERIFY2(toolOutput.contains(u"build finished"_s), qPrintable(toolOutput));
        client.stop();
    }

    void errorDetailsAreCarriedIntoTheFailure()
    {
        // MiniMax Code refuses session/new on a credential file with loose
        // permissions by answering with the generic "Internal error" and the
        // actual explanation in error.data.details. A client that only reads
        // error.message shows "Error: Internal error" and nothing actionable.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"error-details"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString error;
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"hello"_s);
        QVERIFY2(waitFor([&] {
            return !error.isEmpty();
        }), "the agent never failed");
        QVERIFY2(error.contains(u"Internal error"_s), qPrintable(error));
        QVERIFY2(error.contains(u"permissions are not private"_s), qPrintable(error));
        client.stop();
    }

    void permissionRoundTripSelectsAllowOnce()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"permission"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString text;
        QString error;
        QString stopReason;
        bool asked = false;

        connect(&client, &AcpClient::permissionNeeded, this, [&](const PermissionRequest &request) {
            asked = true;
            QCOMPARE(request.toolCallId, u"call_perm"_s);
            client.resolvePermission(PermissionDecision::AllowOnce);
        });
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"please write"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(asked);
        QCOMPARE(text, u"permission:allow-once"_s);
        client.stop();
    }

    void refusingWithoutARejectOptionCancelsRatherThanApproving()
    {
        // The agent advertises only allow options, so there is no matching kind
        // for a Deny. The client must fall back to "cancelled" instead of
        // echoing the first option id, which would execute the denied tool.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"permission-allowonly"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString text;
        QString error;
        QString stopReason;
        bool asked = false;

        connect(&client, &AcpClient::permissionNeeded, this, [&](const PermissionRequest &) {
            asked = true;
            client.resolvePermission(PermissionDecision::Deny);
        });
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"please write"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(asked);
        QCOMPARE(text, u"refusal:cancelled"_s);
        client.stop();
    }

    void pipelinedPermissionRequestsBothGetAnswered()
    {
        // An agent that asks twice before the first answer arrives must not have
        // the first question dropped: an unanswered session/request_permission
        // blocks that agent for the rest of the session. The client shows one bar
        // at a time, so it has to close the earlier question itself.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"permission-double"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString text;
        QString error;
        QString stopReason;
        int asks = 0;

        connect(&client, &AcpClient::permissionNeeded, this, [&](const PermissionRequest &) {
            ++asks;
        });
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"please write"_s);
        // Let both questions arrive while nothing is answered, which is the
        // overlapping case. Then settle whichever one is still on screen.
        QVERIFY2(waitFor([&] { return asks >= 2; }, 10000),
                 "the second permission request never reached the client");
        client.resolvePermission(PermissionDecision::Deny);

        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(asks, 2);
        // The earlier question is closed by the client as cancelled; the later
        // one carries the user's decision.
        QCOMPARE(text, u"permissions:a=cancelled;b=reject-once"_s);
        client.stop();
    }

    void stringIdsInRepliesStillFinishTheTurn()
    {
        // session/prompt carries no timeout, so a reply that quotes the request
        // id as a string used to be dropped and the turn never ended at all.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"stringid"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString text;
        QString error;
        QString stopReason;
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"hello"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), "the turn never finished; the string id was dropped");
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);
        QCOMPARE(text, u"string-id-ok"_s);
        client.stop();
    }

    void transientPromptErrorIsRetried()
    {
        // The agent's stream to its model provider drops mid-turn ("peer
        // closed connection without sending complete message body (incomplete
        // chunked read)"). The turn must be retried automatically instead of
        // surfacing the transport error to the user.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"flaky"_s);
        settings.baseRetryDelaySeconds = 1;
        settings.retryStrategy = u"fixed"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString stopReason;
        QString finishedText;
        QString error;
        int resets = 0;
        int retries = 0;
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &full, const QJsonArray &) {
            stopReason = reason;
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });
        connect(&client, &AcpClient::textReset, this, [&] {
            ++resets;
        });
        connect(&client, &AcpClient::retryStatus, this, [&](const QString &, int, int, int) {
            ++retries;
        });

        client.prompt(u"hello"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), "the turn never finished; the retry was not sent");
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);
        // The retry continues the interrupted turn instead of replaying the
        // original prompt verbatim.
        QCOMPARE(finishedText, u"flaky-recovered:nudged"_s);
        QCOMPARE(retries, 1);
        // The partial answer streamed before the failure belonged to the
        // failed attempt and was dropped for the retry.
        QCOMPARE(resets, 1);
        client.stop();
    }

    void persistentTransientPromptErrorExhaustsTheRetryBudget()
    {
        // A stream that keeps breaking must not retry forever: after the
        // configured budget is spent, the original error reaches the user.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"flaky-persistent"_s);
        settings.baseRetryDelaySeconds = 1;
        settings.maxRetryAttempts = 2;
        settings.retryStrategy = u"fixed"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString error;
        int retries = 0;
        int finished = 0;
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });
        connect(&client, &AcpClient::retryStatus, this, [&](const QString &, int, int, int) {
            ++retries;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &, const QJsonArray &) {
            ++finished;
        });

        client.prompt(u"hello"_s);
        QVERIFY2(waitFor([&] {
            return !error.isEmpty();
        }), "the turn never failed; the budget was not enforced");
        QVERIFY(error.contains(u"incomplete chunked read"_s));
        QCOMPARE(retries, 2);
        QCOMPARE(finished, 0);
        client.stop();
    }

    void outputLimitStopIsContinuedWithChunkedWriteSteering()
    {
        // The agent's model is cut off at the output token limit while
        // producing one oversized write tool call (a whole large file in a
        // single call) and the turn ends with stopReason "max_tokens" — not an
        // error. The client must continue the turn with steering to split the
        // write instead of surfacing a dead turn.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"output-limit"_s);
        settings.baseRetryDelaySeconds = 1;
        settings.retryStrategy = u"fixed"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString stopReason;
        QString finishedText;
        QString error;
        int resets = 0;
        int retries = 0;
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &full, const QJsonArray &) {
            stopReason = reason;
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });
        connect(&client, &AcpClient::textReset, this, [&] {
            ++resets;
        });
        connect(&client, &AcpClient::retryStatus, this, [&](const QString &, int, int, int) {
            ++retries;
        });

        client.prompt(u"write a large readme"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), "the turn never finished; the output-limit continuation was not sent");
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);
        // The continuation carried the steering ("nudged"), not a verbatim
        // replay of the original prompt.
        QCOMPARE(finishedText, u"output-limit-recovered:nudged"_s);
        QCOMPARE(retries, 1);
        // The announcement streamed before the cut-off belonged to the failed
        // attempt and was dropped for the continuation.
        QCOMPARE(resets, 1);
        client.stop();
    }

    void persistentOutputLimitExhaustsTheRetryBudget()
    {
        // An agent that keeps hitting the output limit must not be continued
        // forever: after the configured budget is spent, the turn ends with
        // the "max_tokens" stop reason instead of an error.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"output-limit-persistent"_s);
        settings.baseRetryDelaySeconds = 1;
        settings.maxRetryAttempts = 2;
        settings.retryStrategy = u"fixed"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString stopReason;
        QString error;
        int retries = 0;
        int finished = 0;
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });
        connect(&client, &AcpClient::retryStatus, this, [&](const QString &, int, int, int) {
            ++retries;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
            ++finished;
        });

        client.prompt(u"write a large readme"_s);
        QVERIFY2(waitFor([&] {
            return finished > 0 || !error.isEmpty();
        }), "the turn never ended; the budget was not enforced");
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(retries, 2);
        QCOMPARE(finished, 1);
        QCOMPARE(stopReason, u"max_tokens"_s);
        client.stop();
    }

    void approvingWithoutAnAllowOnceOptionStillAllows()
    {
        // An agent that advertises only allow_always/reject_always leaves no
        // allow_once for a plain Allow. Falling back to "cancelled" would drop a
        // tool the user approved; the safest option that still points the same
        // way is the allow option the agent did advertise.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"permission-alwaysonly"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString text;
        QString error;
        QString stopReason;
        bool asked = false;

        connect(&client, &AcpClient::permissionNeeded, this, [&](const PermissionRequest &) {
            asked = true;
            client.resolvePermission(PermissionDecision::AllowOnce);
        });
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"please write"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(asked);
        QCOMPARE(text, u"approval:allow-always"_s);
        client.stop();
    }

    void fsReadAndWriteGoThroughDocumentBridge()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        const QString readPath = workspace.filePath(u"in.txt"_s);
        const QString writePath = workspace.filePath(u"out.txt"_s);
        {
            QFile file(readPath);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
            QTextStream(&file) << u"payload"_s;
        }

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"fs"_s);
        settings.sandbox = SandboxProfile::Workspace;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        // fs/write_text_file is a mutating client method: it parks until the
        // permission resolves. Approve it, as the user would.
        connect(&client, &AcpClient::permissionNeeded, &client, [&](const PermissionRequest &) {
            client.resolvePermission(PermissionDecision::AllowOnce);
        });

        QString stopReason;
        QString error;
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"READPATH:%1 WRITEPATH:%2"_s.arg(readPath, writePath));
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));

        QString written;
        QVERIFY(bridge.readDocument(writePath, &written));
        QCOMPARE(written, u"from-agent:payload"_s);
        client.stop();
    }

    void fsReadPaginationDoesNotCountPhantomTrailingLine()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        const QString readPath = workspace.filePath(u"in.txt"_s);
        {
            QFile file(readPath);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
            QTextStream(&file) << u"one\ntwo\n"_s;
        }

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"read-pagination"_s);
        settings.sandbox = SandboxProfile::Workspace;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString finishedText;
        QString error;
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &, const QString &full, const QJsonArray &) {
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"READPATH:%1"_s.arg(readPath));
        QVERIFY2(waitFor([&] {
            return !finishedText.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        // A two-line file with a trailing newline has exactly two lines. The
        // empty element after the newline must not produce a "1 more line"
        // note pointing at a line that does not exist.
        QCOMPARE(finishedText, u"one\ntwo"_s);
        QVERIFY(!finishedText.contains(u"more line"_s));
        client.stop();
    }

    void writePlanFileClientMethodFilesThePlanOutsideTheWorkspace()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"plan"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString text;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"plan this"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);

        // The agent is told where the plan landed, and the file itself lives
        // in the temp directory rather than in the user's project.
        const QString planPath = planFilePath(workspace.path());
        QCOMPARE(text, u"plan:"_s + planPath);
        QString written;
        QVERIFY(bridge.readDocument(planPath, &written));
        QCOMPARE(written, u"# Plan\n\n1. Inspect the code\n2. Change it\n"_s);
        QCOMPARE(QDir(workspace.path()).entryList(QDir::Files), QStringList());
        client.stop();
    }

    void suggestClientMethodPostsAdviceTouchingNothing()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"suggest"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QList<Suggestion> posted;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::suggestionPosted, this, [&](const Suggestion &suggestion) {
            posted.append(suggestion);
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"suggest something"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);

        QCOMPARE(posted.size(), 1);
        const Suggestion suggestion = posted.first();
        QVERIFY(suggestion.text.contains(u"std::string_view"_s));
        // A workspace-relative anchor is resolved so Accept opens the right
        // file even though the agent sent "src/main.cpp".
        QCOMPARE(suggestion.path, QDir(workspace.path()).absoluteFilePath(u"src/main.cpp"_s));
        QCOMPARE(suggestion.line, 7);

        // Advice only: the workspace is untouched, exactly as with the native
        // tool, so the card is safe to show without a checkpoint.
        QCOMPARE(QDir(workspace.path()).entryList(QDir::Files), QStringList());
        client.stop();
    }

    void terminalCreateWaitAndOutput()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"terminal"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        // terminal/create parks until the permission resolves.
        connect(&client, &AcpClient::permissionNeeded, &client, [&](const PermissionRequest &) {
            client.resolvePermission(PermissionDecision::AllowOnce);
        });

        QString text;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"run"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }, 20000), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(text.contains(u"hello-term"_s));
        client.stop();
    }

    void terminalShellLineKeepsInnerQuotes()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"quoted"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        // terminal/create parks until the permission resolves.
        connect(&client, &AcpClient::permissionNeeded, &client, [&](const PermissionRequest &) {
            client.resolvePermission(PermissionDecision::AllowOnce);
        });

        QString text;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"run"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }, 20000), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY2(!text.contains(u"unexpected EOF"_s), qPrintable(text));
        QVERIFY2(text.contains(u"quoted-ok"_s), qPrintable(text));
        client.stop();
    }

    void terminalOutputStreamsIntoLinkedToolCard()
    {
        // The agent embeds a terminal it created in its tool call. The output of
        // that command reaches the card while it runs, and the reference itself
        // is never printed as output.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"terminal-card"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        // terminal/create parks until the permission resolves.
        connect(&client, &AcpClient::permissionNeeded, &client, [&](const PermissionRequest &) {
            client.resolvePermission(PermissionDecision::AllowOnce);
        });

        QString progress;
        QString finishedOutput;
        bool finishedOk = false;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::toolProgress, this, [&](const QString &toolCallId, const QString &partial) {
            if (toolCallId == u"call_term"_s) {
                progress = partial;
            }
        });
        connect(&client, &AcpClient::toolFinished, this, [&](const ToolResult &result) {
            if (result.toolCallId == u"call_term"_s) {
                finishedOutput = result.output;
                finishedOk = result.ok;
            }
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"run the probe"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(progress.contains(u"term-card-out"_s));
        QVERIFY(finishedOk);
        QVERIFY(finishedOutput.contains(u"term-card-out"_s));
        QVERIFY(!finishedOutput.contains(u"terminalId"_s));
        client.stop();
    }

    void fsWriteDeniedByTheUserNeverReachesTheDisk()
    {
        // The agent writes without asking first: the call parks, the user
        // denies it, and the file is never created.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        const QString readPath = workspace.filePath(u"in.txt"_s);
        const QString writePath = workspace.filePath(u"out.txt"_s);
        {
            QFile file(readPath);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
            QTextStream(&file) << u"payload"_s;
        }

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"fs"_s);
        settings.sandbox = SandboxProfile::Workspace;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        PermissionRequest asked;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::permissionNeeded, &client, [&](const PermissionRequest &request) {
            asked = request;
            client.resolvePermission(PermissionDecision::Deny);
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"READPATH:%1 WRITEPATH:%2"_s.arg(readPath, writePath));
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);

        // The parked call presented the write, and the denial stopped it.
        QCOMPARE(asked.toolName, u"write_file"_s);
        QCOMPARE(asked.risk, ToolRisk::Write);
        QCOMPARE(asked.path, writePath);
        QVERIFY(!QFile::exists(writePath));
        client.stop();
    }

    void terminalCreateDeniedByTheUserNeverStarts()
    {
        // Same contract for commands: a denied terminal/create never starts, so
        // the mock's chain of terminal calls all fail and no output appears.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"terminal"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        PermissionRequest asked;
        QString text;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::permissionNeeded, &client, [&](const PermissionRequest &request) {
            asked = request;
            client.resolvePermission(PermissionDecision::Deny);
        });
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"run"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }, 20000), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(asked.toolName, u"bash"_s);
        QCOMPARE(asked.risk, ToolRisk::Execute);
        QVERIFY(!text.contains(u"hello-term"_s));
        client.stop();
    }

    void approvalOfAnAnnouncedEditCoversTheWrite()
    {
        // The agent announces the edit, asks permission, then writes: the
        // approval covers the matching fs/write_text_file, so the user is asked
        // once, not twice for the same action.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        const QString writePath = workspace.filePath(u"out.txt"_s);

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"fs-approved"_s);
        settings.sandbox = SandboxProfile::Workspace;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        int askedCount = 0;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::permissionNeeded, &client, [&](const PermissionRequest &) {
            ++askedCount;
            client.resolvePermission(PermissionDecision::AllowOnce);
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"WRITEPATH:%1"_s.arg(writePath));
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));

        QCOMPARE(askedCount, 1);
        QString written;
        QVERIFY(bridge.readDocument(writePath, &written));
        QCOMPARE(written, u"approved write"_s);
        client.stop();
    }

    void terminalKillTakesDownTheWholeProcessTree()
    {
#ifdef Q_OS_UNIX
        // The agent runs a shell that backgrounds a child. terminal/kill must
        // reach the whole process group: the child may not outlive the terminal.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"terminal-tree"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        connect(&client, &AcpClient::permissionNeeded, &client, [&](const PermissionRequest &) {
            client.resolvePermission(PermissionDecision::AllowOnce);
        });

        QString text;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"run"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }, 20000), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY2(text.startsWith(u"pid:"_s), qPrintable(text));
        const QString pid = text.mid(4).trimmed();
        QVERIFY2(!pid.isEmpty(), qPrintable(text));
        // The kill reaches the backgrounded child, not just the shell. A zombie
        // entry can survive until PID 1 reaps it, so check the process state,
        // not merely whether /proc still has a directory for the pid.
        QTRY_VERIFY_WITH_TIMEOUT(!processStillRunning(pid), 5000);
        client.stop();
#else
        QSKIP("process groups are a Unix feature");
#endif
    }

    void permissionRequestKeepsTheAnnouncedToolCall()
    {
        // The permission request names only the tool call's id. The request Kate
        // shows is still the edit the agent announced, with its file and diff,
        // and not an unnamed "tool" that an "always allow" would be keyed on.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        const QString target = workspace.filePath(u"notes.txt"_s);

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"bare-permission"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        PermissionRequest asked;
        int askedCount = 0;
        QString text;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::permissionNeeded, this, [&](const PermissionRequest &request) {
            asked = request;
            ++askedCount;
            client.resolvePermission(PermissionDecision::AllowOnce);
        });
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"EDITPATH:%1"_s.arg(target));
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(askedCount, 1);
        QCOMPARE(asked.toolName, u"edit_file"_s);
        QCOMPARE(asked.path, target);
        QVERIFY(asked.describeDiff.contains(u"+new"_s));
        QCOMPARE(text, u"outcome:allow-once"_s);
        client.stop();
    }

    void lateDiffReachesTheCard()
    {
        // The diff of an edit can arrive in a tool_call_update after the call has
        // started. It is announced once, so the card and the review can show it.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        const QString target = workspace.filePath(u"notes.txt"_s);

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"late-diff"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        bool sawStart = false;
        PermissionRequest started;
        PermissionRequest changed;
        int changes = 0;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::toolStarted, this, [&](const PermissionRequest &request) {
            if (request.toolCallId == u"call_late"_s) {
                started = request;
                sawStart = true;
            }
        });
        connect(&client, &AcpClient::toolDetailsChanged, this, [&](const PermissionRequest &request) {
            changed = request;
            ++changes;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"EDITPATH:%1"_s.arg(target));
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(sawStart);
        QVERIFY(started.describeDiff.isEmpty());
        QCOMPARE(changes, 1);
        QVERIFY(changed.describeDiff.contains(u"+new"_s));
        QCOMPARE(changed.path, target);
        client.stop();
    }

    void sessionNotesReachTheFirstPromptOnly()
    {
        // Kate's rules and its client methods reach the agent once per session,
        // in front of the first prompt. Later prompts of the session do not
        // repeat them.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"prompt-probe"_s);
        settings.globalRules = u"Always write tests."_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        client.setEditorContext(u"Active file: main.cpp"_s);

        QStringList replies;
        QString error;
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &full, const QJsonArray &) {
            replies.append(full);
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"first question"_s);
        QVERIFY2(waitFor([&] {
            return replies.size() == 1 || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        client.prompt(u"second question"_s);
        QVERIFY2(waitFor([&] {
            return replies.size() == 2 || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));

        // The user's message leads every prompt: agents answer the first text
        // block, so the editor context and the session notes must follow it.
        QVERIFY2(replies.at(0).startsWith(u"first question"_s), qPrintable(replies.at(0).left(120)));
        QVERIFY(replies.at(0).contains(u"Always write tests."_s));
        QVERIFY(replies.at(0).contains(u"_kateai/write_plan_file"_s));
        QVERIFY(replies.at(0).contains(u"Editor context:\nActive file: main.cpp"_s));
        QVERIFY2(replies.at(1).startsWith(u"second question"_s), qPrintable(replies.at(1).left(120)));
        QVERIFY(!replies.at(1).contains(u"_kateai/write_plan_file"_s));
        QVERIFY(replies.at(1).contains(u"Editor context:\nActive file: main.cpp"_s));
        client.stop();
    }

    void userMessageLeadsPromptAndContextIsAssistantOnly()
    {
        // ACP agents read the first text block as the user's request. Editor
        // context and the once-per-session notes must follow it, annotated as
        // assistant-only so agents such as OpenCode keep them out of the
        // user's message instead of folding everything into one context blob.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"prompt-blocks"_s);
        settings.globalRules = u"Always write tests."_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        client.setEditorContext(u"Active file: main.cpp"_s);

        QString reply;
        QString error;
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &full, const QJsonArray &) {
            reply = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"fix the bug"_s);
        QVERIFY2(waitFor([&] { return !reply.isEmpty() || !error.isEmpty(); }),
                 qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));

        const QJsonArray blocks = QJsonDocument::fromJson(reply.toUtf8()).array();
        QCOMPARE(blocks.size(), 3);
        QCOMPARE(blocks.at(0).toObject().value(u"text"_s).toString(), u"fix the bug"_s);
        QVERIFY(blocks.at(0).toObject().value(u"annotations"_s).isUndefined());
        QVERIFY(blocks.at(1).toObject().value(u"text"_s).toString().contains(u"Always write tests."_s));
        const QJsonArray notesAudience = blocks.at(1).toObject().value(u"audience"_s).toArray();
        QCOMPARE(notesAudience.size(), 1);
        QCOMPARE(notesAudience.at(0).toString(), u"assistant"_s);
        QCOMPARE(blocks.at(2).toObject().value(u"text"_s).toString(),
                 u"Editor context:\nActive file: main.cpp"_s);
        const QJsonArray contextAudience = blocks.at(2).toObject().value(u"audience"_s).toArray();
        QCOMPARE(contextAudience.size(), 1);
        QCOMPARE(contextAudience.at(0).toString(), u"assistant"_s);
        client.stop();
    }

    void extensionMethodNamesReachTheirHandlers()
    {
        // Kate's client methods, called by the _kateai/ names the capability
        // advertises, reach the same handlers as the bare names.
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"kateai-ext"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QList<Suggestion> posted;
        QString text;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::suggestionPosted, this, [&](const Suggestion &suggestion) {
            posted.append(suggestion);
        });
        connect(&client, &AcpClient::textDelta, this, [&](const QString &delta) {
            text += delta;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"go"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(posted.size(), 1);
        QCOMPARE(posted.first().text, u"extract a helper"_s);
        QCOMPARE(posted.first().line, 3);
        QCOMPARE(text, u"ext-ok"_s);
        client.stop();
    }

    void cancelReturnsCancelledStopReason()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"cancel"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString stopReason;
        QString error;
        connect(&client, &AcpClient::textDelta, this, [&](const QString &) {
            QTimer::singleShot(20, &client, &AcpClient::cancel);
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"hang"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"cancelled"_s);
        client.stop();
    }

    void sessionConfigOptionsLoadModelsLikeZed()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        Settings settings = mockSettings(u"models"_s);
        settings.acpModel = u"grok-4"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());

        QStringList models;
        QString error;
        connect(&client, &AcpClient::modelsReceived, this, [&](const QStringList &next) {
            models = next;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return error.isEmpty() == false || (models.contains(u"grok-4.7"_s) && client.currentModelId() == u"grok-4"_s);
        }), qPrintable(error.isEmpty() ? u"timed out waiting for config option models"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(models, (QStringList{u"grok-4"_s, u"grok-4.5"_s, u"grok-4.7"_s}));
        QVERIFY(!models.contains(u"code"_s));
        QVERIFY(!models.contains(u"stale-model"_s));
        QCOMPARE(client.currentModelId(), u"grok-4"_s);
        client.stop();
    }

    void probesCodexModelsAndEffortsBeforeAuthentication()
    {
        AcpClient client;
        Settings settings = mockSettings(u"codex-options"_s);
        settings.acpAgentId = u"codex-acp"_s;
        settings.acpApiKey = u"test-key"_s;
        client.setSettings(settings);

        QSignalSpy models(&client, &AcpClient::modelsReceived);
        QSignalSpy failures(&client, &AcpClient::failed);
        client.probeModels();
        QVERIFY(waitFor([&] { return !models.isEmpty() || !failures.isEmpty(); }));
        QVERIFY2(failures.isEmpty(), qPrintable(client.statusText()));
        QCOMPARE(models.first().first().toStringList(), (QStringList{u"gpt-6.2-sol"_s, u"gpt-6.2-astra"_s}));
        QCOMPARE(client.currentModelId(), u"gpt-6.2-sol"_s);
        QCOMPARE(client.agentEfforts(), (QStringList{u"minimal"_s, u"low"_s, u"medium"_s, u"high"_s}));
        QCOMPARE(client.currentEffortId(), u"medium"_s);
        QVERIFY(client.sessionId().isEmpty());
        client.stop();
    }

    // The config page's Fetch Models flow owns no workspace (the standard Kate
    // config page is created without one), yet agents reject a non-absolute
    // cwd -- opencode answers "cwd must be an absolute path". The client must
    // fall back to the process working directory so the models still load.
    void modelsLoadWithoutAWorkspace()
    {
        AcpClient client;
        client.setSettings(mockSettings(u"models"_s));

        QStringList models;
        QString error;
        connect(&client, &AcpClient::modelsReceived, this, [&](const QStringList &next) {
            models = next;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.probeModels();
        QVERIFY2(waitFor([&] {
            return !models.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(models.contains(u"grok-4.5"_s));
        client.stop();
    }

    // opencode's installer puts the binary in ~/.opencode/bin, which is only
    // added to the *shell* PATH; a Kate launched from the desktop cannot find
    // a bare "opencode" on PATH, so the fallback has to look there.
    void resolvedCommandFallsBackToTheOpencodeInstallDir()
    {
        Settings settings;
        settings.acpAgentId = u"opencode"_s;
        settings.acpCommand = u"opencode"_s;
        settings.acpArgs = u"acp"_s;

        QString expected = QStandardPaths::findExecutable(u"opencode"_s);
        if (expected.isEmpty()) {
            const QFileInfo ownInstall(QDir::homePath() + u"/.opencode/bin/opencode"_s);
            if (ownInstall.exists() && ownInstall.isExecutable()) {
                expected = ownInstall.absoluteFilePath();
            }
        }
        if (expected.isEmpty()) {
            const QFileInfo localBin(QDir::homePath() + u"/.local/bin/opencode"_s);
            if (localBin.exists() && localBin.isExecutable()) {
                expected = localBin.absoluteFilePath();
            }
        }
        if (expected.isEmpty()) {
            expected = u"opencode"_s;
        }
        QCOMPARE(AcpClient::resolvedCommand(settings), expected);
    }

    // The registry's binary install records the command as "./opencode" with
    // the "acp" argument per platform. Entries saved before that argument was
    // kept must still launch the ACP server, not the interactive TUI that
    // never answers the handshake.
    void registryBinaryOpencodeLaunchesAcp()
    {
        Settings settings;
        settings.acpAgentId = u"opencode-v2"_s;
        settings.acpCommand = u"./opencode"_s;
        settings.acpArgs.clear();
        QCOMPARE(AcpClient::agentArguments(settings), (QStringList{u"acp"_s}));

        // An explicit argument list is never overridden.
        settings.acpArgs = u"acp --flag"_s;
        QCOMPARE(AcpClient::agentArguments(settings), (QStringList{u"acp"_s, u"--flag"_s}));

        // "./opencode" resolves to the same binary a bare "opencode" does,
        // and survives unchanged when no opencode is installed at all.
        settings.acpArgs.clear();
        Settings bare = settings;
        bare.acpCommand = u"opencode"_s;
        const QString resolvedBare = AcpClient::resolvedCommand(bare);
        if (resolvedBare != u"opencode"_s) {
            QCOMPARE(AcpClient::resolvedCommand(settings), resolvedBare);
        } else {
            QCOMPARE(AcpClient::resolvedCommand(settings), u"./opencode"_s);
        }
    }

    // Kilo CLI is an OpenCode fork and has the same split: a bare `kilo`
    // starts the interactive TUI, which never answers the ACP handshake.
    // `kilo acp` is the stdio server. Older launch lines and hand-written
    // entries can lack the subcommand, so it is appended the same way it is
    // for OpenCode.
    void kiloLaunchesTheAcpSubcommand()
    {
        Settings settings;
        settings.acpAgentId = u"kilo"_s;
        settings.acpCommand = u"kilo"_s;
        settings.acpArgs.clear();
        QCOMPARE(AcpClient::agentArguments(settings), (QStringList{u"acp"_s}));

        // An explicit subcommand is never duplicated.
        settings.acpArgs = u"acp --print-logs"_s;
        QCOMPARE(AcpClient::agentArguments(settings), (QStringList{u"acp"_s, u"--print-logs"_s}));

        // Both the local and package launch lines need a single ACP subcommand.
        settings.acpCommand = u"npx"_s;
        settings.acpArgs = u"--yes @kilocode/cli@7.8.32 acp"_s;
        const QStringList args = AcpClient::agentArguments(settings);
        QCOMPARE(args.count(u"acp"_s), 1);
        QCOMPARE(args.last(), u"acp"_s);
    }

    // Kilo CLI's installer uses the same ~/.kilo/bin layout as OpenCode; a
    // shell PATH that contains it is not inherited by a desktop-launched Kate.
    void resolvedCommandFallsBackToTheKiloInstallDir()
    {
        Settings settings;
        settings.acpAgentId = u"kilo"_s;
        settings.acpCommand = u"kilo"_s;
        settings.acpArgs = u"acp"_s;

        QString expected = QStandardPaths::findExecutable(u"kilo"_s);
        if (expected.isEmpty()) {
            const QFileInfo ownInstall(QDir::homePath() + u"/.kilo/bin/kilo"_s);
            if (ownInstall.exists() && ownInstall.isExecutable()) {
                expected = ownInstall.absoluteFilePath();
            }
        }
        if (expected.isEmpty()) {
            const QFileInfo localBin(QDir::homePath() + u"/.local/bin/kilo"_s);
            if (localBin.exists() && localBin.isExecutable()) {
                expected = localBin.absoluteFilePath();
            }
        }
        if (expected.isEmpty()) {
            expected = u"kilo"_s;
        }
        QCOMPARE(AcpClient::resolvedCommand(settings), expected);
    }

    // MiniMax Code: the ACP registry records the npm distribution
    // (@minimax-ai/code) as the launch entry, but the standalone CLI the agent
    // installs through its own installer is the binary that actually speaks the
    // ACP server. Selecting the agent must resolve to it instead of letting the
    // broken npm distribution kill the process before the handshake.
    void minimaxCodePrefersStandaloneAcpInstall()
    {
        Settings settings;
        settings.acpAgentId = u"minimax-code"_s;
        settings.acpCommand = u"npx"_s;
        settings.acpArgs = u"--yes @minimax-ai/code@0.2.7 acp"_s;

        const QString command = QFileInfo(AcpClient::resolvedCommand(settings)).completeBaseName();
        const QStringList args = AcpClient::agentArguments(settings);
        if (command == u"mcode"_s) {
            QCOMPARE(args, (QStringList{u"acp"_s}));
        } else {
            QCOMPARE(args.last(2), (QStringList{u"@minimax-ai/code@0.2.7"_s, u"acp"_s}));
        }

        // A bare "mcode" with no arguments must run the ACP server, not the
        // interactive TUI that never answers the handshake.
        Settings bare = settings;
        bare.acpCommand = u"mcode"_s;
        bare.acpArgs.clear();
        QCOMPARE(AcpClient::agentArguments(bare), (QStringList{u"acp"_s}));
    }

    void registryAgentsLaunchLocalCliAndKeepPinnedPackageFallback()
    {
#ifndef Q_OS_UNIX
        QSKIP("Uses POSIX executable scripts");
#else
        const QString python = QStandardPaths::findExecutable(python3Command());
        QVERIFY(!python.isEmpty());
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString tools = temp.filePath(u"tools"_s);
        QVERIFY(QDir().mkpath(tools));
        const QByteArray oldPath = qgetenv("PATH");
        const auto restorePath = qScopeGuard([&] { qputenv("PATH", oldPath); });
        qputenv("PATH", tools.toUtf8());

        const auto writeAgent = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::WriteOnly)
                && file.write("#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$KATEAI_TEST_LAUNCH_LOG\"\n"
                              "exec \"$KATEAI_TEST_PYTHON\" \"$KATEAI_TEST_AGENT\" echo\n") > 0
                && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        };
        const QString local = QDir(tools).filePath(u"kateai-test-registry-agent"_s);
        const QString npx = QDir(tools).filePath(u"npx"_s);
        const QString npm = QDir(tools).filePath(u"npm"_s);
        QVERIFY(writeAgent(local));
        QVERIFY(writeAgent(npx));
        QVERIFY(writeAgent(npm));

        Settings settings;
        settings.acpAgentId = u"kateai-test-acp"_s;
        settings.acpCommand.clear();
        settings.acpArgs.clear();
        const QString package = u"@example/kateai-test-registry-agent"_s;
        const QString pinned = package + u"@1.2.3"_s;
        const QString label = u"two \"quoted\" words"_s;
        const QString logPath = temp.filePath(u"launch.log"_s);
        const QJsonObject distribution{{u"npx"_s, QJsonObject{
            {u"package"_s, package}, {u"args"_s, QJsonArray{u"--label"_s, label}}}}};
        const QJsonObject record{
            {u"id"_s, settings.acpAgentId}, {u"version"_s, u"1.2.3"_s},
            {u"command"_s, u"npx"_s}, {u"distributionType"_s, u"npx"_s},
            {u"args"_s, QJsonArray{u"--yes"_s, pinned, u"--label"_s, label}},
            {u"distribution"_s, distribution},
            {u"env"_s, QJsonObject{{u"KATEAI_TEST_PYTHON"_s, python}, {u"KATEAI_TEST_AGENT"_s, m_agent},
                                   {u"KATEAI_TEST_LAUNCH_LOG"_s, logPath}}}
        };
        const auto save = [&](const QJsonObject &entry) {
            settings.acpInstalledAgents = QString::fromUtf8(QJsonDocument(QJsonArray{entry}).toJson(QJsonDocument::Compact));
        };
        save(record);
        const auto checkLaunch = [&](const QString &command, const QStringList &args) {
            QCOMPARE(AcpClient::resolvedCommand(settings), command);
            QCOMPARE(AcpClient::agentArguments(settings), args);
            AcpClient client;
            client.setSettings(settings);
            client.start();
            QVERIFY2(waitFor([&] { return client.isReady(); }, 5000), qPrintable(client.statusText()));
            QFile log(logPath);
            QVERIFY(log.open(QIODevice::ReadOnly));
            QCOMPARE(QString::fromUtf8(log.readAll()), args.join(u'\n') + u'\n');
        };
        checkLaunch(local, {u"--label"_s, label});

        // The model picker previously saved registry arguments joined by spaces.
        settings.acpCommand = u"npx"_s;
        settings.acpArgs = u"--yes "_s + pinned + u" --label "_s + label;
        checkLaunch(local, {u"--label"_s, label});

        Settings custom = settings;
        custom.acpAgentId = u"custom"_s;
        custom.acpCommand = u"npx"_s;
        custom.acpArgs = u"--yes "_s + pinned + u" --custom"_s;
        QCOMPARE(AcpClient::resolvedCommand(custom), npx);
        QCOMPARE(AcpClient::agentArguments(custom), (QStringList{u"--yes"_s, pinned, u"--custom"_s}));

        QVERIFY(QFile::remove(local));
        checkLaunch(npx, {u"--yes"_s, pinned, u"--label"_s, label});

        // Older registrations can still point at an archive that is no longer installed.
        settings.acpCommand.clear();
        settings.acpArgs.clear();
        QJsonObject binaryRecord = record;
        binaryRecord.insert(u"command"_s, u"./kateai-test-missing-registry-binary"_s);
        binaryRecord.insert(u"distributionType"_s, u"binary"_s);
        binaryRecord.insert(u"binaryInstallDir"_s, temp.filePath(u"missing"_s));
        binaryRecord.insert(u"args"_s, QJsonArray{u"--binary-only"_s});
        save(binaryRecord);
        checkLaunch(npx, {u"--yes"_s, pinned, u"--label"_s, label});

        QVERIFY(QFile::remove(npx));
        if (QFileInfo(AcpClient::resolvedCommand(settings)).fileName() == u"npx"_s) {
            QSKIP("A system npx remains available through the tool directories");
        }
        checkLaunch(npm, {u"exec"_s, u"--yes"_s, u"--"_s, pinned, u"--label"_s, label});
#endif
    }

    // Binary registry agents record a command relative to the unpacked archive
    // ("./example_acp_server.bin"). Kate installs them under its own data directory,
    // so the launcher must resolve that path instead of using the process cwd.
    void binaryRegistryAgentResolvesFromInstallDir()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QByteArray previous = qgetenv("KATEAI_ACP_AGENTS_DIR");
        qputenv("KATEAI_ACP_AGENTS_DIR", temp.path().toUtf8());

        const QString installDir = acpBinaryInstallDir(u"example-binary-acp"_s);
        QVERIFY(QDir().mkpath(installDir));
        const QString executable = installDir + u"/example_acp_server.bin"_s;
        {
            QFile file(executable);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("#!/bin/sh\n");
        }
        QVERIFY(QFile::setPermissions(executable, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                                       | QFileDevice::ExeOwner));

        Settings settings;
        settings.acpAgentId = u"example-binary-acp"_s;
        settings.acpCommand = u"./example_acp_server.bin"_s;
        settings.acpArgs = u"--uid="_s;
        QJsonObject installed;
        installed.insert(u"id"_s, settings.acpAgentId);
        installed.insert(u"command"_s, settings.acpCommand);
        installed.insert(u"distributionType"_s, u"binary"_s);
        settings.acpInstalledAgents = QString::fromUtf8(
            QJsonDocument(QJsonArray{installed}).toJson(QJsonDocument::Compact));

        QCOMPARE(AcpClient::resolvedCommand(settings), executable);

        // Without the unpacked file the relative command is not allowed to
        // fall through to the workspace as a working-directory lookup.
        QVERIFY(QFile::remove(executable));
        QVERIFY(AcpClient::resolvedCommand(settings).isEmpty());

        if (previous.isNull()) {
            qunsetenv("KATEAI_ACP_AGENTS_DIR");
        } else {
            qputenv("KATEAI_ACP_AGENTS_DIR", previous);
        }
    }

    void legacySessionModelsUseSetModel()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        client.setSettings(mockSettings(u"legacy-models"_s));
        client.setWorkspace(workspace.path());

        QStringList models;
        QString error;
        connect(&client, &AcpClient::modelsReceived, this, [&](const QStringList &next) {
            models = next;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return !models.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(models, (QStringList{u"gemini-2.5-pro"_s, u"gemini-2.5-flash"_s}));
        QCOMPARE(client.currentModelId(), u"gemini-2.5-pro"_s);

        client.setModel(u"gemini-2.5-flash"_s);
        QVERIFY2(waitFor([&] {
            return client.currentModelId() == u"gemini-2.5-flash"_s || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out setting legacy model"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(client.currentModelId(), u"gemini-2.5-flash"_s);
        client.stop();
    }

    void mistralVibeModelIsPinnedAgainstAgentSwitches()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        Settings settings = mockSettings(u"model-drift"_s);
        settings.acpAgentId = u"mistral-vibe"_s;
        settings.acpModel = u"mistral-medium-3.5"_s;
        QVERIFY(acpAgentIsMistralVibe(settings));

        AcpClient client;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());

        QStringList observedCurrent;
        QString error;
        connect(&client, &AcpClient::modelsReceived, this, [&](const QStringList &) {
            observedCurrent.append(client.currentModelId());
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        // The session opens on the agent's own model; the configured one must
        // be pushed onto the session instead of adopted.
        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return client.currentModelId() == u"mistral-medium-3.5"_s || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out pinning the configured model"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));

        // A mid-session report that the agent switched models must be
        // corrected, not followed. The session-open report also carries the
        // agent's own model before the pin settles, so the switch counts only
        // once the configured model has been reported current once.
        client.prompt(u"drift"_s);
        QVERIFY2(waitFor([&] {
            return observedCurrent.lastIndexOf(u"glm-5-3"_s)
                    > observedCurrent.indexOf(u"mistral-medium-3.5"_s)
                || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the agent switch"_s : error));
        QVERIFY2(waitFor([&] {
            return client.currentModelId() == u"mistral-medium-3.5"_s || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"agent switch was not corrected"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        client.stop();
    }

    // Agents expose their effort/thought level as a session config option
    // (Zed's thought_level category). The advertised levels must be collected,
    // and a configured level must be forced onto the session at open.
    void effortOptionsAreCollectedAndForcedAtSessionOpen()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        Settings settings = mockSettings(u"effort"_s);
        settings.acpEffort = u"high"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());

        QStringList efforts;
        QString error;
        connect(&client, &AcpClient::effortsReceived, this, [&](const QStringList &next) {
            efforts = next;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return !error.isEmpty() || (efforts.contains(u"high"_s) && client.currentEffortId() == u"high"_s);
        }), qPrintable(error.isEmpty() ? u"timed out forcing the effort level"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(efforts, (QStringList{u"minimal"_s, u"low"_s, u"medium"_s, u"high"_s}));
        // The agent opened on "medium"; the configured "high" must win.
        QCOMPARE(client.currentEffortId(), u"high"_s);
        QCOMPARE(client.agentEfforts(), efforts);
        client.stop();
    }

    // Mistral's vibe-acp exposes its thinking level as an option with the
    // category and id "thinking", not Zed's "thought_level" category: the
    // levels must be collected from that shape too, or the effort button
    // stays disabled with "Auto".
    void mistralThinkingCategoryEffortOptionsAreCollected()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        Settings settings = mockSettings(u"mistral-thinking"_s);
        settings.acpEffort = u"low"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());

        QStringList efforts;
        QString error;
        connect(&client, &AcpClient::effortsReceived, this, [&](const QStringList &next) {
            efforts = next;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return !error.isEmpty() || client.currentEffortId() == u"low"_s;
        }), qPrintable(error.isEmpty() ? u"timed out collecting the thinking levels"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(efforts, (QStringList{u"low"_s, u"high"_s, u"max"_s}));
        QCOMPARE(client.agentEfforts(), efforts);
        client.stop();
    }

    // Auto (an empty configured level) leaves the agent's own level alone;
    // an explicit setEffort() switches the live session.
    void autoEffortFollowsTheAgentUntilSet()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        client.setSettings(mockSettings(u"effort"_s));
        client.setWorkspace(workspace.path());

        QString error;
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return !error.isEmpty() || client.currentEffortId() == u"medium"_s;
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the agent default"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(client.currentEffortId(), u"medium"_s);

        QVERIFY(client.setEffort(u"low"_s));
        QVERIFY2(waitFor([&] {
            return client.currentEffortId() == u"low"_s || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out switching the effort level"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(client.currentEffortId(), u"low"_s);
        client.stop();
    }

    // An agent that drops its own thinking level mid-turn must be pushed back
    // to the forced level before the turn continues.
    void effortDriftIsPinnedBackMidTurn()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        Settings settings = mockSettings(u"effort-drift"_s);
        settings.acpEffort = u"high"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());

        QString stopReason;
        QString finishedText;
        QString error;
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &reason, const QString &full, const QJsonArray &) {
            stopReason = reason;
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return !error.isEmpty() || client.currentEffortId() == u"high"_s;
        }), qPrintable(error.isEmpty() ? u"timed out forcing the effort level"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));

        // The mock holds the turn open until the client restores the forced
        // level, so a finished turn proves the push happened.
        client.prompt(u"drift"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the turn"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);
        QCOMPARE(finishedText, u"effort:high"_s);
        QCOMPARE(client.currentEffortId(), u"high"_s);
        client.stop();
    }

    // The ask_user client method parks the RPC, surfaces the question, and
    // the user's answer comes back as the RPC result.
    void askUserMethodParksUntilAnswered()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"ask_user"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        bool asked = false;
        PermissionRequest question;
        QString stopReason;
        QString finishedText;
        QString error;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) {
            asked = true;
            question = request;
        });
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &reason, const QString &full, const QJsonArray &) {
            stopReason = reason;
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"ask me something"_s);
        QVERIFY2(waitFor([&] {
            return asked || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the question"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(client.hasPendingQuestion());
        QCOMPARE(question.questionText, u"Rewrite the file, or patch it in place?"_s);
        QCOMPARE(question.questionOptions, QStringList({u"Rewrite"_s, u"Patch"_s}));
        QVERIFY(question.allowFreeform);

        // The turn must not finish while the question is parked: the agent is
        // blocked on the RPC, so an early finish would mean Kate dropped it.
        QTest::qWait(1000);
        QVERIFY(stopReason.isEmpty());

        client.answerQuestion(u"Patch"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the turn"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(stopReason, u"end_turn"_s);
        QCOMPARE(finishedText, u"answer:Patch"_s);
        QVERIFY(!client.hasPendingQuestion());
        client.stop();
    }

    void elicitationUsesSpecResponseShape_data()
    {
        QTest::addColumn<QString>("scenario");
        QTest::newRow("standard-form") << u"elicitation"_s;
        QTest::newRow("codex-async-form") << u"codex-elicitation"_s;
    }

    void elicitationUsesSpecResponseShape()
    {
        QFETCH(QString, scenario);
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(scenario));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        bool asked = false;
        PermissionRequest question;
        QString finishedText;
        QString error;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) {
            asked = true;
            question = request;
        });
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &, const QString &full, const QJsonArray &) {
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"ask me something"_s);
        QVERIFY2(waitFor([&] {
            return asked || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the elicitation"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const bool codex = scenario == u"codex-elicitation"_s;
        QCOMPARE(question.questionText, codex ? u"Which strategy should I use?"_s
                                               : u"Which strategy should I use?\n\nPick one of the options."_s);
        QCOMPARE(question.questionOptions, QStringList({u"conservative"_s, u"balanced"_s}));
        QCOMPARE(question.allowFreeform, codex);

        client.answerQuestion(u"balanced"_s);
        if (!codex) {
            QVERIFY(client.hasPendingQuestion());
            QVERIFY(question.questionAllowSkip);
            client.skipQuestion();
        }
        QVERIFY2(waitFor([&] {
            return !finishedText.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        // The mock echoes back what it parsed from the ACP accept response.
        QCOMPARE(finishedText, u"accept:balanced"_s);
        client.stop();
    }

    void completedSubagentsDoNotExhaustSessionSlots()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        AcpClient client;
        client.setSettings(mockSettings(u"subagent-many"_s));
        client.setWorkspace(workspace.path());
        QSignalSpy started(&client, &AcpClient::toolStarted);
        QSignalSpy finished(&client, &AcpClient::toolFinished);
        QSignalSpy promptFinished(&client, &AcpClient::promptFinished);
        client.prompt(u"Run sequential tasks"_s);
        QVERIFY(waitFor([&] { return !promptFinished.isEmpty(); }));
        QCOMPARE(started.size(), 260);
        QCOMPARE(finished.size(), 260);
        client.stop();
    }

    void elicitationPreservesExactStringsAndOmitsUnsupportedOptionalField()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-exact-text"_s));
        client.setWorkspace(workspace.path());
        QList<PermissionRequest> questions;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) {
            questions.append(request);
        });
        QSignalSpy finished(&client, &AcpClient::promptFinished);
        client.prompt(u"Enter text"_s);
        QVERIFY(waitFor([&] { return !questions.isEmpty(); }));
        QVERIFY(questions.first().questionPreserveText);
        client.answerQuestion(QString());
        QCOMPARE(questions.size(), 2);
        client.answerQuestion(u"  exact  "_s);
        QVERIFY(waitFor([&] { return !finished.isEmpty(); }));
        QCOMPARE(questions.size(), 2);
        const auto response = QJsonDocument::fromJson(finished.first().at(1).toString().toUtf8()).object();
        QCOMPARE(response.value(u"action"_s).toString(), u"accept"_s);
        const auto content = response.value(u"content"_s).toObject();
        QCOMPARE(content.value(u"empty"_s), QJsonValue(u""_s));
        QCOMPARE(content.value(u"exact"_s), QJsonValue(u"  exact  "_s));
        QVERIFY(!content.contains(u"unsupported"_s));
        client.stop();
    }

    void elicitationCollectsEveryRequiredFieldAndValidatesTypes()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-multiple"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        QList<PermissionRequest> questions;
        QString output;
        QString error;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) { questions.append(request); });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) { error = message; });
        client.prompt(u"Configure"_s);
        QVERIFY2(waitFor([&] { return !questions.isEmpty() || !error.isEmpty(); }), "timed out");
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(questions.at(0).questionOptions, QStringList({u"Conservative"_s, u"Fast"_s}));
        client.skipQuestion(); // Required fields cannot be skipped.
        QCOMPARE(questions.size(), 1);
        client.answerQuestion(u"Conservative"_s);
        QCOMPARE(questions.size(), 2);
        QVERIFY(output.isEmpty());
        QCOMPARE(questions.at(1).questionOptions, QStringList({u"Yes"_s, u"No"_s}));
        client.answerQuestion(u"No"_s);
        QCOMPARE(questions.size(), 3);
        client.answerQuestion(u"5"_s); // Outside the declared range: ask again.
        QCOMPARE(questions.size(), 4);
        QVERIFY(client.hasPendingQuestion());
        QVERIFY(output.isEmpty());
        QVERIFY(questions.last().questionText.contains(u"valid"_s));
        client.answerQuestion(u"2"_s);
        QCOMPARE(questions.size(), 5);
        QVERIFY(questions.last().questionAllowSkip);
        client.skipQuestion();
        QVERIFY2(waitFor([&] { return !output.isEmpty() || !error.isEmpty(); }), "timed out");
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const QJsonObject response = QJsonDocument::fromJson(output.toUtf8()).object();
        QCOMPARE(response.value(u"action"_s).toString(), u"accept"_s);
        const QJsonObject content = response.value(u"content"_s).toObject();
        QCOMPARE(content.value(u"strategy"_s).toString(), u"safe"_s);
        QCOMPARE(content.value(u"approved"_s).toBool(true), false);
        QCOMPARE(content.value(u"retries"_s).toInt(), 2);
        QVERIFY(!content.contains(u"comment"_s));
        client.stop();
    }

    void elicitationMultiSelectReturnsMappedArrayAndValidatesSelection()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-multiselect"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        QList<PermissionRequest> questions;
        QString output;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) { questions.append(request); });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        client.prompt(u"Select features"_s);
        QVERIFY(waitFor([&] { return !questions.isEmpty(); }));
        QVERIFY(questions.last().questionMultiSelect);
        QCOMPARE(questions.last().questionOptions, QStringList({u"Alpha"_s, u"Beta"_s, u"Gamma"_s}));
        client.answerQuestion(u"[\"Alpha\"]"_s);
        QCOMPARE(questions.size(), 2);
        QVERIFY(output.isEmpty());
        client.answerQuestion(u"[\"Alpha\",\"Alpha\"]"_s);
        QCOMPARE(questions.size(), 3);
        client.answerQuestion(u"[\"Alpha\",\"Gamma\"]"_s);
        QCOMPARE(questions.size(), 4);
        QVERIFY(questions.last().questionMultiSelect);
        QVERIFY(questions.last().questionAllowSkip);
        client.skipQuestion();
        QVERIFY(waitFor([&] { return !output.isEmpty(); }));
        const QJsonObject content = QJsonDocument::fromJson(output.toUtf8()).object().value(u"content"_s).toObject();
        QCOMPARE(content.value(u"features"_s).toArray(), QJsonArray({u"alpha"_s, u"gamma"_s}));
        QVERIFY(!content.contains(u"extras"_s));
        client.stop();
    }

    void elicitationSingleBooleanReturnsJsonBoolean()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-single-boolean"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        PermissionRequest question;
        QString output;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) { question = request; });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        client.prompt(u"Proceed"_s);
        QVERIFY(waitFor([&] { return !question.toolCallId.isEmpty(); }));
        QCOMPARE(question.questionOptions, QStringList({u"Yes"_s, u"No"_s}));
        client.answerQuestion(u"No"_s);
        QVERIFY(waitFor([&] { return !output.isEmpty(); }));
        const QJsonValue approved = QJsonDocument::fromJson(output.toUtf8()).object().value(u"content"_s).toObject().value(u"approved"_s);
        QVERIFY(approved.isBool());
        QCOMPARE(approved.toBool(), false);
        client.stop();
    }

    void elicitationCanAdvanceSynchronouslyFromQuestionSignals()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-multiple"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        int count = 0;
        QString output;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &) {
            switch (++count) {
            case 1: client.answerQuestion(u"Fast"_s); break;
            case 2: client.answerQuestion(u"Yes"_s); break;
            case 3: client.answerQuestion(u"2"_s); break;
            case 4: client.skipQuestion(); break;
            }
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        client.prompt(u"Configure"_s);
        QVERIFY(waitFor([&] { return !output.isEmpty(); }));
        QCOMPARE(count, 4);
        const QJsonObject content = QJsonDocument::fromJson(output.toUtf8()).object().value(u"content"_s).toObject();
        QCOMPARE(content.value(u"strategy"_s).toString(), u"fast"_s);
        QVERIFY(content.value(u"approved"_s).toBool());
        QCOMPARE(content.value(u"retries"_s).toInt(), 2);
        client.stop();
    }

    void elicitationEmptySchemaReturnsConfirmationWithoutInventedFields()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-empty"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        PermissionRequest question;
        QString output;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) { question = request; });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        client.prompt(u"Proceed"_s);
        QVERIFY(waitFor([&] { return !question.toolCallId.isEmpty(); }));
        QCOMPARE(question.questionOptions, QStringList({u"Continue"_s, u"Decline"_s}));
        client.answerQuestion(u"Continue"_s);
        QVERIFY(waitFor([&] { return !output.isEmpty(); }));
        const QJsonObject response = QJsonDocument::fromJson(output.toUtf8()).object();
        QCOMPARE(response.value(u"action"_s).toString(), u"accept"_s);
        QVERIFY(response.value(u"content"_s).isObject());
        QVERIFY(response.value(u"content"_s).toObject().isEmpty());
        client.stop();
    }

    void elicitationUnsupportedRequiredFieldIsNotPartiallyAccepted()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-unsupported"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        QString output;
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        client.prompt(u"Proceed"_s);
        QVERIFY(waitFor([&] { return !output.isEmpty(); }));
        const QJsonObject response = QJsonDocument::fromJson(output.toUtf8()).object();
        QCOMPARE(response.value(u"action"_s).toString(), u"cancel"_s);
        QVERIFY(!response.contains(u"content"_s));
        client.stop();
    }

    void codexMultipleQuestionsKeepCustomAnswersWithTheirField()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"codex-multiple-elicitation"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        QList<PermissionRequest> questions;
        QString output;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) { questions.append(request); });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        client.prompt(u"Configure"_s);
        QVERIFY(waitFor([&] { return !questions.isEmpty(); }));
        QCOMPARE(questions.first().questionOptions, QStringList({u"Safe"_s}));
        QVERIFY(questions.first().allowFreeform);
        QVERIFY(questions.first().questionSecret);
        client.answerQuestion(u"Use a custom strategy"_s);
        QCOMPARE(questions.size(), 2);
        QCOMPARE(questions.last().questionOptions, QStringList({u"Text"_s, u"JSON"_s}));
        client.answerQuestion(u"JSON"_s);
        QVERIFY(waitFor([&] { return !output.isEmpty(); }));
        const QJsonObject content = QJsonDocument::fromJson(output.toUtf8()).object().value(u"content"_s).toObject();
        QCOMPARE(content.value(u"first"_s).toString(), u"None of the above"_s);
        QCOMPARE(content.value(u"first_note"_s).toString(), u"Use a custom strategy"_s);
        QCOMPARE(content.value(u"second"_s).toString(), u"json"_s);
        client.stop();
    }

    void elicitationIncludesAnOptionalAnswerWhenProvided()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-multiple"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        int asked = 0;
        QString output;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &) { ++asked; });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        client.prompt(u"Configure"_s);
        QVERIFY(waitFor([&] { return asked == 1; }));
        client.answerQuestion(u"Fast"_s);
        client.answerQuestion(u"Yes"_s);
        client.answerQuestion(u"1"_s);
        QCOMPARE(asked, 4);
        client.answerQuestion(u"Keep logs"_s);
        QVERIFY(waitFor([&] { return !output.isEmpty(); }));
        const QJsonObject content = QJsonDocument::fromJson(output.toUtf8()).object().value(u"content"_s).toObject();
        QCOMPARE(content.value(u"comment"_s).toString(), u"Keep logs"_s);
        QVERIFY(content.value(u"approved"_s).toBool());
        client.stop();
    }

    void cancellingMultiFieldElicitationDoesNotSendPartialAnswers()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-multiple"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        QList<PermissionRequest> questions;
        QString output;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) { questions.append(request); });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) { output = text; });
        client.prompt(u"Configure"_s);
        QVERIFY(waitFor([&] { return !questions.isEmpty(); }));
        client.answerQuestion(u"Fast"_s);
        QCOMPARE(questions.size(), 2);
        client.cancelPendingQuestion();
        QVERIFY(waitFor([&] { return !output.isEmpty(); }));
        const QJsonObject response = QJsonDocument::fromJson(output.toUtf8()).object();
        QCOMPARE(response.value(u"action"_s).toString(), u"cancel"_s);
        QVERIFY(!response.contains(u"content"_s));
        client.stop();
    }

    void askUserCancelledWhenTurnStops()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"ask_user"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        bool asked = false;
        bool cancelled = false;
        QString finishedText;
        QString error;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &) {
            asked = true;
        });
        connect(&client, &AcpClient::questionCancelled, this, [&](const QString &toolCallId) {
            cancelled = !toolCallId.isEmpty();
        });
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &, const QString &full, const QJsonArray &) {
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"ask me something"_s);
        QVERIFY2(waitFor([&] {
            return asked;
        }), "the mock never asked");
        // Stopping the turn answers the parked RPC as cancelled so the agent
        // does not block on it forever.
        client.cancel();
        QVERIFY2(waitFor([&] {
            return finishedText == u"cancelled"_s || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY(!client.hasPendingQuestion());
        QVERIFY(cancelled);
        client.stop();
    }

    void todoMethodsShareOneStore()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"todo"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QJsonArray stored;
        client.setTodoStore([&stored]() {
            return stored;
        }, [&stored](const QJsonArray &todos) {
            stored = todos;
        });

        QList<QJsonArray> updates;
        QString finishedText;
        QString error;
        connect(&client, &AcpClient::todosChanged, this, [&](const QJsonArray &todos) {
            updates.append(todos);
        });
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &, const QString &full, const QJsonArray &) {
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"update the todo list"_s);
        QVERIFY2(waitFor([&] {
            return !finishedText.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(updates.size(), 1);
        QCOMPARE(updates.first().size(), 2);
        QCOMPARE(stored.size(), 2);
        // The read-back the mock performed went through the same store.
        QVERIFY(finishedText.contains(u"[completed] step one"_s));
        QVERIFY(finishedText.contains(u"[in_progress] step two"_s));
        client.stop();
    }

    void agentTodoCallsAndPlansShareTheTodoStore()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"agent-todos"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        QJsonArray stored;
        QList<QJsonArray> writes;
        client.setTodoStore([&stored]() { return stored; }, [&](const QJsonArray &todos) {
            stored = todos;
            writes.append(todos);
        });
        bool finished = false;
        QString error;
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &, const QJsonArray &) { finished = true; });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) { error = message; });
        client.prompt(u"Update tasks"_s);
        QVERIFY2(waitFor([&] { return finished || !error.isEmpty(); }), "timed out");
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(writes.size(), 4);
        QCOMPARE(writes.at(0).size(), 3);
        QCOMPARE(writes.at(0).at(0).toObject().value(u"description"_s).toString(), u"First"_s);
        QVERIFY(writes.at(0).at(0).toObject().value(u"completed"_s).toBool());
        QVERIFY(writes.at(0).at(1).toObject().value(u"inProgress"_s).toBool());
        QCOMPARE(writes.at(0).at(2).toObject().value(u"id"_s).toString(), u"skip"_s);
        QVERIFY(writes.at(0).at(2).toObject().value(u"cancelled"_s).toBool());
        QCOMPARE(writes.at(1).at(0).toObject().value(u"description"_s).toString(), u"Late name"_s);
        QVERIFY(writes.at(2).isEmpty());
        QCOMPARE(stored.at(0).toObject().value(u"description"_s).toString(), u"Protocol plan"_s);
        client.stop();
    }

    void lspSymbolsMethodAnswersOrReportsUnavailable()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"lsp-symbols"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);
        // No LspProvider: the method must answer "unavailable", not fail.

        QString finishedText;
        QString error;
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &, const QString &full, const QJsonArray &) {
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"list symbols"_s);
        QVERIFY2(waitFor([&] {
            return !finishedText.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(finishedText, u"lsp-unavailable"_s);
        client.stop();
    }

    void titleOnlyUpdateAnnouncesDetailsChanged()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"title-update"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QStringList detailTitles;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::toolDetailsChanged, this, [&](const PermissionRequest &request) {
            detailTitles.append(request.summary);
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"run the suite"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY2(detailTitles.contains(u"Running the full test suite"_s),
                 qPrintable(detailTitles.join(u", "_s)));
        client.stop();
    }

    void applyPatchCallGetsPerFileDiffs()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"apply-patch"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QList<PermissionRequest> started;
        QString stopReason;
        QString error;
        connect(&client, &AcpClient::toolStarted, this, [&](const PermissionRequest &request) {
            started.append(request);
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &reason, const QString &, const QJsonArray &) {
            stopReason = reason;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"apply this patch"_s);
        QVERIFY2(waitFor([&] {
            return !stopReason.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(started.size(), 1);
        const PermissionRequest request = started.first();
        QCOMPARE(request.toolName, u"apply_patch"_s);
        QVERIFY(request.mutatesFiles);
        QCOMPARE(request.path, u"src/a.cpp"_s);
        QCOMPARE(request.additionalPaths, QStringList{u"src/b.cpp"_s});
        QVERIFY(request.describeDiff.contains(u"+++ b/src/a.cpp"_s));
        QCOMPARE(request.additionalDiffs.size(), 1);
        client.stop();
    }

    void toolQuestionIsNormalizedForTheCard()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"tool-question"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        PermissionRequest question;
        QString error;
        connect(&client, &AcpClient::toolStarted, this, [&](const PermissionRequest &request) {
            if (request.toolName == u"question"_s) {
                question = request;
            }
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"go"_s);
        QVERIFY2(waitFor([&] {
            return !question.toolCallId.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the question tool"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(question.questionText, u"Which strategy should I use?"_s);
        QCOMPARE(question.questionOptions, QStringList({u"conservative"_s, u"balanced"_s}));
        QCOMPARE(question.risk, ToolRisk::Read);
        const QJsonObject details = QJsonDocument::fromJson(question.details.toUtf8()).object();
        QCOMPARE(details.value(u"question"_s).toString(), u"Which strategy should I use?"_s);
        client.stop();
    }

    void permissionRequestWithAnswerChoicesBecomesAQuestionCard()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"permission-question"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        PermissionRequest question;
        QString finishedText;
        QString error;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) {
            question = request;
        });
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &, const QString &full, const QJsonArray &) {
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"go"_s);
        QVERIFY2(waitFor([&] {
            return !question.toolCallId.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the question card"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(question.questionText, u"Which strategy should I use?"_s);
        QCOMPARE(question.questionOptions, QStringList({u"conservative"_s, u"balanced"_s}));
        QCOMPARE(question.risk, ToolRisk::Read);

        client.answerQuestion(u"balanced"_s);
        QVERIFY2(waitFor([&] {
            return !finishedText.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the selected option"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(finishedText, u"choice:opt-balanced"_s);
        client.stop();
    }

    void permissionQuestionWithAcpKindsAndLabelAnswersUnblocksAgentLoop()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AgentLoop loop;
        Settings settings = mockSettings(u"permission-question-schema"_s);
        settings.checkpointsEnabled = false;
        loop.setSettings(settings);
        loop.setWorkspace(workspace.path());
        DiskDocumentBridge bridge;
        loop.setDocumentBridge(&bridge);

        PermissionRequest lastQuestion;
        bool sawRpcQuestion = false;
        bool sawPermissionDuringQuestion = false;
        QString finalText;
        QString error;
        connect(&loop, &AgentLoop::permissionNeeded, this, [&](const PermissionRequest &) {
            sawPermissionDuringQuestion = true;
        });
        connect(&loop, &AgentLoop::questionAsked, this, [&](const PermissionRequest &request) {
            lastQuestion = request;
            if (request.questionOptions.contains(u"PostgreSQL (Recommended)"_s)) {
                sawRpcQuestion = true;
                QVERIFY(loop.acpClient()->hasPendingQuestion());
                QVERIFY(!loop.acpClient()->hasPendingPermission());
                QVERIFY(!request.allowFreeform);
                // Answer with the rendered label (which differs from name "pg")
                // to verify AcpClient matches label and unblocks the ACP RPC.
                loop.answerQuestion(u"PostgreSQL (Recommended)"_s);
            }
        });
        connect(&loop, &AgentLoop::assistantFinished, this, [&](const QString &text) {
            finalText += text;
        });
        connect(&loop, &AgentLoop::failed, this, [&](const QString &message) {
            error = message;
        });

        loop.start(u"go"_s);
        QVERIFY2(waitFor([&] {
            return finalText.contains(u"choice:opt-pg"_s) || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for ACP permission-question answer"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(sawRpcQuestion);
        QVERIFY(!sawPermissionDuringQuestion);
        QCOMPARE(lastQuestion.questionText, u"Which database should I configure?"_s);
        QCOMPARE(finalText, u"choice:opt-pg"_s);
    }

    void elicitationOneOfSynchronousAnswerMapsConstValue()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"elicitation-oneof"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString finishedText;
        QString error;
        connect(&client, &AcpClient::questionAsked, this, [&](const PermissionRequest &request) {
            QCOMPARE(request.questionOptions, QStringList({u"Strict mode"_s, u"Relaxed mode"_s}));
            // Answer synchronously inside questionAsked to verify valueMap is
            // already populated before the signal fires.
            client.answerQuestion(u"Strict mode"_s);
        });
        connect(&client, &AcpClient::promptFinished, this,
                [&](const QString &, const QString &full, const QJsonArray &) {
            finishedText = full;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"go"_s);
        QVERIFY2(waitFor([&] {
            return !finishedText.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for oneOf elicitation reply"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(finishedText, u"accept:strict"_s);
        client.stop();
    }

    void agentLoopAnswerToAcpToolQuestionBecomesNextPrompt()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AgentLoop loop;
        Settings settings = mockSettings(u"tool-question"_s);
        settings.checkpointsEnabled = false;
        loop.setSettings(settings);
        loop.setWorkspace(workspace.path());
        DiskDocumentBridge bridge;
        loop.setDocumentBridge(&bridge);

        QString asked;
        QStringList options;
        QString finalText;
        QString error;
        bool answered = false;
        connect(&loop, &AgentLoop::questionAsked, this, [&](const PermissionRequest &request) {
            asked = request.questionText;
            options = request.questionOptions;
        });
        connect(&loop, &AgentLoop::turnFinished, this, [&]() {
            // The agent's turn may end before the user answers. The card (and
            // the pending id) must survive so the late answer can still start
            // the answer turn.
            if (!asked.isEmpty() && !answered) {
                answered = true;
                loop.answerQuestion(u"balanced"_s);
            }
        });
        connect(&loop, &AgentLoop::assistantFinished, this, [&](const QString &text) {
            finalText += text;
        });
        connect(&loop, &AgentLoop::failed, this, [&](const QString &message) {
            error = message;
        });

        loop.start(u"go"_s);
        QVERIFY2(waitFor([&] {
            return finalText.contains(u"answer:balanced"_s) || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the answered turn"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(asked, u"Which strategy should I use?"_s);
        QCOMPARE(options, QStringList({u"conservative"_s, u"balanced"_s}));
    }

    void toolSuggestionIsNormalizedForTheCard()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"tool-suggestion"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        PermissionRequest suggestion;
        QString error;
        connect(&client, &AcpClient::toolStarted, this, [&](const PermissionRequest &request) {
            if (request.toolName == u"suggest"_s) {
                suggestion = request;
            }
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(u"go"_s);
        QVERIFY2(waitFor([&] {
            return !suggestion.toolCallId.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for the suggestion tool"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(suggestion.risk, ToolRisk::Read);
        const QJsonObject details = QJsonDocument::fromJson(suggestion.details.toUtf8()).object();
        QCOMPARE(details.value(u"suggestion"_s).toString(), u"Use std::string_view here"_s);
        QCOMPARE(details.value(u"path"_s).toString(), u"src/main.cpp"_s);
        QCOMPARE(details.value(u"line"_s).toInt(), 7);
        client.stop();
    }

    void availableCommandsFromSessionSetup()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        client.setSettings(mockSettings(u"commands_setup"_s));
        client.setWorkspace(workspace.path());

        QList<QJsonArray> commands;
        QString error;
        connect(&client, &AcpClient::availableCommandsChanged, this, [&](const QJsonArray &cmds) {
            commands.append(cmds);
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return !commands.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(commands.first().size(), 1);
        client.stop();
    }

    void availableCommandsUpdateIsAnnounced()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        client.setSettings(mockSettings(u"commands"_s));
        client.setWorkspace(workspace.path());

        QList<QJsonArray> commands;
        QString error;
        connect(&client, &AcpClient::availableCommandsChanged, this, [&](const QJsonArray &cmds) {
            commands.append(cmds);
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.fetchModels();
        QVERIFY2(waitFor([&] {
            return !commands.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(commands.first().size(), 2);
        client.stop();
    }

    void agyCliQuirksAndPresetAvoidLegacyGflags()
    {
        // Built-in preset exists and launches `agy acp` with GEMINI_API_KEY.
        const AcpAgentPreset preset = acpAgentPreset(u"antigravity-acp"_s);
        QCOMPARE(preset.id, u"antigravity-acp"_s);
        QCOMPARE(preset.command, u"agy"_s);
        QCOMPARE(preset.args, u"acp"_s);
        QCOMPARE(preset.apiKeyEnv, u"GEMINI_API_KEY"_s);
        QCOMPARE(acpAgentIdMatching(u"agy"_s, QString()), u"antigravity-acp"_s);
        QCOMPARE(acpAgentIdMatching(u"agy"_s, u"acp"_s), u"antigravity-acp"_s);

        // Modern `agy` CLI gets `acp` subcommand and strips legacy gflags and --uid.
        Settings agySettings;
        agySettings.acpAgentId = u"antigravity-acp"_s;
        agySettings.acpCommand = u"agy"_s;
        agySettings.acpArgs = u"--uid= --enforce_kernel_ipv6_support=false --core_sanitization_enabled=false --hugepage_text=false"_s;
        QVERIFY(acpAgentIsAntigravity(agySettings));
        QVERIFY(!acpAgentIsLegacyAntigravityServer(agySettings));
        QCOMPARE(AcpClient::agentArguments(agySettings), (QStringList{u"acp"_s}));

        agySettings.acpArgs = u"--uid 1000 --uid=42 --sandbox"_s;
        QCOMPARE(AcpClient::agentArguments(agySettings), (QStringList{u"--sandbox"_s, u"acp"_s}));

        // Legacy standalone `agy_acp_server.par` prefers native `agy` when
        // installed (dropping `--uid=` and legacy gflags) and falls back to
        // `agy_acp_server.par` with its gflags when `agy` is absent.
        QTemporaryDir tempHome;
        QTemporaryDir fakeBin;
        QTemporaryDir agentsDir;
        QVERIFY(tempHome.isValid());
        QVERIFY(fakeBin.isValid());
        QVERIFY(agentsDir.isValid());

        const QByteArray prevPath = qgetenv("PATH");
        const QByteArray prevHome = qgetenv("HOME");
        const QByteArray prevAgents = qgetenv("KATEAI_ACP_AGENTS_DIR");
        qputenv("HOME", tempHome.path().toUtf8());
        qputenv("KATEAI_ACP_AGENTS_DIR", agentsDir.path().toUtf8());

        const QString legacyDir = acpBinaryInstallDir(u"antigravity-acp"_s);
        QVERIFY(QDir().mkpath(legacyDir));
        const QString legacyExe = legacyDir + u"/agy_acp_server.par"_s;
        {
            QFile file(legacyExe);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("#!/bin/sh\n");
        }
        QVERIFY(QFile::setPermissions(legacyExe, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        Settings legacy;
        legacy.acpAgentId = u"antigravity-acp"_s;
        legacy.acpCommand = legacyExe;
        legacy.acpArgs = u"--uid="_s;
        QVERIFY(acpAgentIsAntigravity(legacy));
        QVERIFY(acpAgentIsLegacyAntigravityServer(legacy));

        // Case A: no native `agy` on PATH or in HOME -> stays on legacy server.
        qputenv("PATH", fakeBin.path().toUtf8());
        QCOMPARE(AcpClient::resolvedCommand(legacy), legacyExe);
        const QStringList legacyArgs = AcpClient::agentArguments(legacy);
        QVERIFY(legacyArgs.contains(u"--enforce_kernel_ipv6_support=false"_s));
        QVERIFY(legacyArgs.contains(u"--hugepage_text=false"_s));
        QVERIFY(!legacyArgs.contains(u"acp"_s));

        // Case B: native `agy` installed -> upgrades automatically to `agy acp`
        // and strips `--uid=` and legacy gflags.
        const QString fakeAgy = fakeBin.path() + u"/agy"_s;
        {
            QFile file(fakeAgy);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("#!/bin/sh\n");
        }
        QVERIFY(QFile::setPermissions(fakeAgy, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(AcpClient::resolvedCommand(legacy), fakeAgy);
        QCOMPARE(AcpClient::agentArguments(legacy), (QStringList{u"acp"_s}));

        if (prevPath.isNull()) qunsetenv("PATH"); else qputenv("PATH", prevPath);
        if (prevHome.isNull()) qunsetenv("HOME"); else qputenv("HOME", prevHome);
        if (prevAgents.isNull()) qunsetenv("KATEAI_ACP_AGENTS_DIR"); else qputenv("KATEAI_ACP_AGENTS_DIR", prevAgents);
    }

    void agyResumeSuggestsLoadFallback()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        AcpClient client;
        client.setSettings(mockSettings(u"agy-resume-suggests-load"_s));
        client.setWorkspace(workspace.path());
        client.setResumeSessionId(u"34d283dd-5f8f-465e-8d16-35d6fa84e6db"_s);

        bool isReady = false;
        QString error;
        connect(&client, &AcpClient::ready, this, [&]() { isReady = true; });
        connect(&client, &AcpClient::failed, this, [&](const QString &msg) { error = msg; });

        client.start();
        QVERIFY2(waitFor([&] {
            return isReady || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out waiting for session/load fallback"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(client.sessionId(), u"34d283dd-5f8f-465e-8d16-35d6fa84e6db"_s);
        client.stop();
    }

    void modelUnreachableBadGatewayRetriesAndRecovers()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        DiskDocumentBridge bridge;
        AcpClient client;
        Settings settings = mockSettings(u"flaky-model-unreachable"_s);
        settings.baseRetryDelaySeconds = 1;
        settings.maxRetryAttempts = 2;
        settings.retryStrategy = u"fixed"_s;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        QString finishedText;
        QString error;
        int retries = 0;
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) {
            finishedText = text;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &msg) { error = msg; });
        connect(&client, &AcpClient::retryStatus, this, [&](const QString &, int, int, int) { ++retries; });

        client.prompt(u"hello"_s);
        QVERIFY2(waitFor([&] {
            return !finishedText.isEmpty() || !error.isEmpty();
        }, 10000), qPrintable(error.isEmpty() ? u"timed out waiting for retry recovery"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(finishedText, u"model-unreachable-recovered"_s);
        QCOMPARE(retries, 1);
        client.stop();
    }

    void agyProtocolAuthModesUsageAndSystemPrompt()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        // Case 1: No API key -> session/new triggers auth retry with oauth-personal
        // (NOT gemini-api-key), forwards globalRules via _meta.systemPrompt.append,
        // syncs desired mode, handles usage_update and cancelled tool status.
        {
            const QByteArray prevGeminiKey = qgetenv("GEMINI_API_KEY");
            qunsetenv("GEMINI_API_KEY");

            Settings settings = mockSettings(u"agy-protocol"_s);
            settings.acpAgentId = u"antigravity-acp"_s;
            settings.acpApiKey.clear();
            settings.globalRules = u"Always write clean C++."_s;

            DiskDocumentBridge bridge;
            AcpClient client;
            client.setSettings(settings);
            client.setWorkspace(workspace.path());
            client.setDocumentBridge(&bridge);
            client.setDesiredMode(u"plan"_s);

            QString finalText;
            QString error;
            qint64 seenUsed = -1;
            qint64 seenSize = -1;
            bool seenCancelledTool = false;
            QString toolOutput;
            connect(&client, &AcpClient::usageUpdated, this, [&](qint64 used, qint64 size) {
                seenUsed = used;
                seenSize = size;
            });
            connect(&client, &AcpClient::toolFinished, this, [&](const ToolResult &res) {
                if (res.toolCallId == u"call_cancel"_s) {
                    seenCancelledTool = res.cancelled && !res.ok;
                    toolOutput = res.output;
                }
            });
            connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) {
                finalText = text;
            });
            connect(&client, &AcpClient::failed, this, [&](const QString &message) {
                error = message;
            });

            client.prompt(u"ping"_s);
            QVERIFY2(waitFor([&] {
                return !finalText.isEmpty() || !error.isEmpty();
            }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QVERIFY2(finalText.contains(u"auth=oauth-personal"_s), qPrintable(finalText));
            QVERIFY2(finalText.contains(u"sys=Always write clean C++."_s), qPrintable(finalText));
            QVERIFY2(finalText.contains(u"mode=plan"_s), qPrintable(finalText));
            QCOMPARE(client.currentModeId(), u"plan"_s);
            QCOMPARE(seenUsed, 1234);
            QCOMPARE(seenSize, 1048576);
            QVERIFY(seenCancelledTool);
            QCOMPARE(toolOutput, u"[Image: image/png]"_s);
            client.stop();

            if (!prevGeminiKey.isNull()) {
                qputenv("GEMINI_API_KEY", prevGeminiKey);
            }
        }

        // Case 2: API key configured -> selects gemini-api-key and sends _meta.apiKey.
        {
            Settings settings = mockSettings(u"agy-protocol"_s);
            settings.acpAgentId = u"antigravity-acp"_s;
            settings.acpApiKey = u"test-secret-key"_s;

            DiskDocumentBridge bridge;
            AcpClient client;
            client.setSettings(settings);
            client.setWorkspace(workspace.path());
            client.setDocumentBridge(&bridge);

            QString finalText;
            QString error;
            connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) {
                finalText = text;
            });
            connect(&client, &AcpClient::failed, this, [&](const QString &message) {
                error = message;
            });

            client.prompt(u"ping"_s);
            QVERIFY2(waitFor([&] {
                return !finalText.isEmpty() || !error.isEmpty();
            }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QVERIFY2(finalText.contains(u"auth=gemini-api-key"_s), qPrintable(finalText));
            QVERIFY2(finalText.contains(u"key=test-secret-key"_s), qPrintable(finalText));
            client.stop();
        }
    }

    void acpClientSupportsAllWorkspaceAndTerminalTools()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        const QString f1 = workspace.path() + u"/alpha.txt"_s;
        const QString f2 = workspace.path() + u"/beta.txt"_s;
        {
            QFile file1(f1);
            QVERIFY(file1.open(QIODevice::WriteOnly));
            file1.write("hello world\nline2\n");
            QFile file2(f2);
            QVERIFY(file2.open(QIODevice::WriteOnly));
            file2.write("remove me\n");
        }

        DiskDocumentBridge bridge;
        AcpClient client;
        client.setSettings(mockSettings(u"acp-all-tools"_s));
        client.setWorkspace(workspace.path());
        client.setDocumentBridge(&bridge);

        bool exitPlanEmitted = false;
        QString finalText;
        QString error;
        connect(&client, &AcpClient::permissionNeeded, this, [&](const PermissionRequest &req) {
            client.resolvePermission(PermissionDecision::AllowOnce, req.toolCallId);
        });
        connect(&client, &AcpClient::exitPlanModeRequested, this, [&]() {
            exitPlanEmitted = true;
        });
        connect(&client, &AcpClient::promptFinished, this, [&](const QString &, const QString &text, const QJsonArray &) {
            finalText = text;
        });
        connect(&client, &AcpClient::failed, this, [&](const QString &message) {
            error = message;
        });

        client.prompt(workspace.path());
        QVERIFY2(waitFor([&] {
            return !finalText.isEmpty() || !error.isEmpty();
        }), qPrintable(error.isEmpty() ? u"timed out"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));

        const QJsonObject report = QJsonDocument::fromJson(finalText.toUtf8()).object();
        QVERIFY2(report.value(u"list"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"glob"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"grep"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"edit"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"multi"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"patch"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"del"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"exit_plan"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"term_in"_s).toBool(), qPrintable(finalText));
        QVERIFY2(report.value(u"term_out"_s).toBool(), qPrintable(finalText));
        QVERIFY(exitPlanEmitted);
        QVERIFY(!QFileInfo::exists(f2));

        QString finalContent;
        QVERIFY(bridge.readDocument(f1, &finalContent));
        QCOMPARE(finalContent, u"patched acp\nlineTWO\n"_s);
        client.stop();
    }

    void realAgyAcpHandshakeAndSessionControl()
    {
        const QString agyPath = QStandardPaths::findExecutable(u"agy"_s);
        if (agyPath.isEmpty()) {
            QSKIP("agy CLI is not installed on PATH");
        }
        QTemporaryDir tempHome;
        QTemporaryDir workspace;
        QVERIFY(tempHome.isValid());
        QVERIFY(workspace.isValid());

        const QByteArray prevHome = qgetenv("HOME");
        qputenv("HOME", tempHome.path().toUtf8());

        Settings settings;
        settings.provider = Provider::Acp;
        settings.apiFormat = ApiFormat::AcpNative;
        settings.acpAgentId = u"antigravity-acp"_s;
        settings.acpCommand = agyPath;
        settings.acpArgs = u"acp --log-file="_s + tempHome.path() + u"/agy_test.log"_s;
        settings.acpApiKeyEnv = u"GEMINI_API_KEY"_s;
        settings.acpApiKey = u"test-dummy-key"_s;
        settings.globalRules = u"Prefer concise C++."_s;

        AcpClient client;
        client.setSettings(settings);
        client.setWorkspace(workspace.path());

        QStringList models;
        QStringList efforts;
        QStringList modes;
        QString error;
        bool isReady = false;
        connect(&client, &AcpClient::ready, this, [&]() { isReady = true; });
        connect(&client, &AcpClient::modelsReceived, this, [&](const QStringList &m) { models = m; });
        connect(&client, &AcpClient::effortsReceived, this, [&](const QStringList &e) { efforts = e; });
        connect(&client, &AcpClient::modesReceived, this, [&](const QStringList &m) { modes = m; });
        connect(&client, &AcpClient::failed, this, [&](const QString &msg) { error = msg; });

        client.start();
        QVERIFY2(waitFor([&] {
            return isReady || !error.isEmpty();
        }, 15000), qPrintable(error.isEmpty() ? u"timed out waiting for agy acp ready"_s : error));
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(!client.sessionId().isEmpty());
        QVERIFY(!models.isEmpty());
        QVERIFY(!efforts.isEmpty());
        QVERIFY(modes.contains(u"plan"_s));

        QVERIFY(client.setSessionMode(u"plan"_s));
        QVERIFY2(waitFor([&] {
            return client.currentModeId() == u"plan"_s || !error.isEmpty();
        }, 10000), qPrintable(error.isEmpty() ? u"timed out switching agy mode to plan"_s : error));
        QCOMPARE(client.currentModeId(), u"plan"_s);

        client.stop();
        if (prevHome.isNull()) {
            qunsetenv("HOME");
        } else {
            qputenv("HOME", prevHome);
        }
    }

    void page4kShimPreservesRealPageSizeForAllocatorsAndUpdatesStaleCopy()
    {
#if !defined(Q_OS_LINUX)
        QSKIP("Linux-only 4KB page shim test");
#else
        const QString builtShim = QDir(QCoreApplication::applicationDirPath()).filePath(u"libpage4k.so"_s);
        if (!QFileInfo::exists(builtShim)) {
            QSKIP("libpage4k.so not present next to test binary");
        }

        // acpEnsurePageShim must overwrite a stale libpage4k.so with the
        // current trusted build so users upgrading KateAI stop loading an old shim.
        QTemporaryDir agentDir;
        QVERIFY(agentDir.isValid());
        const QString targetShim = QDir(agentDir.path()).filePath(u"libpage4k.so"_s);
        {
            QFile stale(targetShim);
            QVERIFY(stale.open(QIODevice::WriteOnly));
            stale.write("stale-shim-bytes");
        }
        const QString ensured = acpEnsurePageShim(agentDir.path());
        QCOMPARE(ensured, targetShim);
        {
            QFile srcFile(builtShim);
            QFile dstFile(targetShim);
            QVERIFY(srcFile.open(QIODevice::ReadOnly));
            QVERIFY(dstFile.open(QIODevice::ReadOnly));
            QCOMPARE(dstFile.readAll(), srcFile.readAll());
        }

        const long hostPage = ::sysconf(_SC_PAGESIZE);
        if (hostPage <= 4096) {
            return;
        }
        const QString cc = QStandardPaths::findExecutable(u"gcc"_s).isEmpty()
            ? QStandardPaths::findExecutable(u"cc"_s)
            : QStandardPaths::findExecutable(u"gcc"_s);
        if (cc.isEmpty()) {
            QSKIP("No C compiler available to verify LD_PRELOAD shim behavior");
        }

        // Verify that under LD_PRELOAD=libpage4k.so:
        // 1. Allocator / normal callers still observe the real kernel page size
        //    (preventing TCMalloc from issuing sub-page madvise(MADV_DONTNEED)).
        // 2. Direct and GoogleInitializer-wrapped verify_page_size checks get 4096.
        const QString probeSrc = QDir(agentDir.path()).filePath(u"probe.c"_s);
        const QString probeBin = QDir(agentDir.path()).filePath(u"probe"_s);
        {
            QFile f(probeSrc);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(
                "#include <stdio.h>\n"
                "#include <unistd.h>\n"
                "__attribute__((noinline)) long tcmalloc_like_GetPageSize(void) {\n"
                "    volatile long v = sysconf(_SC_PAGESIZE);\n"
                "    return v;\n"
                "}\n"
                "__attribute__((noinline)) long bamm2_init_verify_page_size(void) {\n"
                "    volatile long v = sysconf(_SC_PAGESIZE);\n"
                "    return v;\n"
                "}\n"
                "__attribute__((noinline)) static long static_verify_page_size(void) {\n"
                "    volatile long v = sysconf(_SC_PAGESIZE);\n"
                "    return v;\n"
                "}\n"
                "__attribute__((noinline)) long GoogleInitializer_RunIfNecessary(void) {\n"
                "    volatile long v = static_verify_page_size();\n"
                "    return v;\n"
                "}\n"
                "int main(void) {\n"
                "    printf(\"alloc=%ld getpagesize=%d direct_verify=%ld init_verify=%ld\\n\",\n"
                "           tcmalloc_like_GetPageSize(), getpagesize(),\n"
                "           bamm2_init_verify_page_size(), GoogleInitializer_RunIfNecessary());\n"
                "    return 0;\n"
                "}\n");
        }

        QProcess compile;
        compile.start(cc, {u"-O2"_s, u"-fno-omit-frame-pointer"_s, u"-fno-ipa-icf"_s, u"-rdynamic"_s,
                           u"-o"_s, probeBin, probeSrc});
        QVERIFY(compile.waitForFinished(10000));
        QCOMPARE(compile.exitCode(), 0);

        QProcess run;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(u"LD_PRELOAD"_s, ensured);
        run.setProcessEnvironment(env);
        run.start(probeBin);
        QVERIFY(run.waitForFinished(10000));
        QCOMPARE(run.exitCode(), 0);
        const QString output = QString::fromUtf8(run.readAllStandardOutput()).trimmed();
        const QString expected = u"alloc=%1 getpagesize=%1 direct_verify=4096 init_verify=4096"_s.arg(hostPage);
        QCOMPARE(output, expected);
#endif
    }

private:
    QString m_agent;
};

QTEST_MAIN(TestAcpClient)
#include "test_acpclient.moc"
