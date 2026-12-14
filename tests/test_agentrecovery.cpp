/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Drives a real AgentLoop through repeated-failure, repeat-blocking,
 * false-truncation, state-changing bash, unfinished-checklist, and empty-reply
 * scenarios to guarantee the agent adapts intelligently instead of stopping
 * prematurely before reaching the user's goal.
 */

#include "agentloop.h"
#include "documentbridge.h"
#include "types.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxyFactory>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <functional>
#include <memory>

using namespace Qt::Literals::StringLiterals;
using namespace KateAi;

namespace
{

struct ScriptedCall {
    QString id;
    QString name;
    QJsonObject args;
};

struct ScriptedReply {
    QString text;
    QList<ScriptedCall> calls;
    bool emptyStream = false;
};

ScriptedReply textReply(const QString &text)
{
    ScriptedReply r;
    r.text = text;
    return r;
}

ScriptedReply toolReply(const QList<ScriptedCall> &calls, const QString &text = QString())
{
    ScriptedReply r;
    r.text = text;
    r.calls = calls;
    return r;
}

class ScriptedMockLlm : public QObject
{
    Q_OBJECT
public:
    using Handler = std::function<ScriptedReply(int requestIndex, const QJsonObject &body)>;

    int requests = 0;
    QList<QJsonObject> capturedRequests;

    explicit ScriptedMockLlm(Handler handler, QObject *parent = nullptr)
        : QObject(parent)
        , m_handler(std::move(handler))
        , m_server(new QTcpServer(this))
    {
        connect(m_server, &QTcpServer::newConnection, this, [this] {
            QTcpSocket *socket = m_server->nextPendingConnection();
            connect(socket, &QTcpSocket::disconnected, socket, &QTcpSocket::deleteLater);
            auto buffer = std::make_shared<QByteArray>();
            auto replied = std::make_shared<bool>(false);
            connect(socket, &QTcpSocket::readyRead, this, [this, socket, buffer, replied] {
                if (*replied) {
                    return;
                }
                buffer->append(socket->readAll());
                const int headerEnd = buffer->indexOf("\r\n\r\n");
                if (headerEnd < 0) {
                    return;
                }
                int contentLength = 0;
                for (const QByteArray &line : buffer->left(headerEnd).split('\n')) {
                    if (line.toLower().startsWith("content-length:")) {
                        contentLength = line.mid(15).trimmed().toInt();
                        break;
                    }
                }
                if (buffer->size() < headerEnd + 4 + contentLength) {
                    return;
                }
                *replied = true;
                const QByteArray rawBody = buffer->mid(headerEnd + 4, contentLength);
                const QJsonObject body = QJsonDocument::fromJson(rawBody).object();
                capturedRequests.append(body);
                ++requests;
                const ScriptedReply reply = m_handler(requests, body);
                sendReply(socket, reply);
            });
        });
    }

    bool listen()
    {
        return m_server->listen(QHostAddress::LocalHost);
    }

    int port() const
    {
        return m_server->serverPort();
    }

private:
    void sendReply(QTcpSocket *socket, const ScriptedReply &reply)
    {
        QByteArray payload;
        if (reply.emptyStream) {
            payload = "data: [DONE]\n\n";
        } else if (!reply.calls.isEmpty()) {
            QJsonArray calls;
            for (const ScriptedCall &c : reply.calls) {
                QJsonObject fn;
                fn.insert(u"name"_s, c.name);
                fn.insert(u"arguments"_s,
                          QString::fromUtf8(QJsonDocument(c.args).toJson(QJsonDocument::Compact)));
                QJsonObject obj;
                obj.insert(u"id"_s, c.id);
                obj.insert(u"type"_s, u"function"_s);
                obj.insert(u"function"_s, fn);
                calls.append(obj);
            }
            QJsonObject delta;
            if (!reply.text.isEmpty()) {
                delta.insert(u"content"_s, reply.text);
            }
            delta.insert(u"tool_calls"_s, calls);
            payload += "data: ";
            payload += QJsonDocument(QJsonObject{
                {u"choices"_s, QJsonArray{QJsonObject{
                    {u"index"_s, 0},
                    {u"delta"_s, delta},
                    {u"finish_reason"_s, u"tool_calls"_s},
                }}},
            }).toJson(QJsonDocument::Compact);
            payload += "\n\ndata: [DONE]\n\n";
        } else {
            payload += "data: ";
            payload += QJsonDocument(QJsonObject{
                {u"choices"_s, QJsonArray{QJsonObject{
                    {u"index"_s, 0},
                    {u"delta"_s, QJsonObject{{u"content"_s, reply.text}}},
                    {u"finish_reason"_s, u"stop"_s},
                }}},
            }).toJson(QJsonDocument::Compact);
            payload += "\n\ndata: [DONE]\n\n";
        }

        const QByteArray head = "HTTP/1.1 200 OK\r\n"
                                "Content-Type: text/event-stream\r\n"
                                "Connection: close\r\n"
                                "Content-Length: " + QByteArray::number(payload.size()) + "\r\n\r\n";
        socket->write(head);
        socket->write(payload);
        socket->flush();
        socket->disconnectFromHost();
    }

    Handler m_handler;
    QTcpServer *m_server = nullptr;
};

bool writeFile(const QString &path, const QByteArray &content)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(content) == content.size();
}

QString readFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    return QString::fromUtf8(f.readAll());
}

Settings makeSettings(int port)
{
    Settings settings;
    settings.provider = Provider::OpenAICompatible;
    settings.openaiCompatibleUrl = QStringLiteral("http://127.0.0.1:%1/v1").arg(port);
    settings.openaiCompatibleApiKey = u"test"_s;
    settings.openaiCompatibleModel = u"mock"_s;
    settings.agentMode = u"code"_s;
    settings.maxToolCalls = 0;
    settings.maxModelRequests = 0;
    settings.checkpointsEnabled = false;
    // These tests exercise AgentLoop recovery and repeat-guard behaviour, not
    // sandbox isolation. Running bash under the default Workspace profile
    // depends on bubblewrap being able to create namespaces, which is not true
    // inside every CI container, so the shell call would fail for reasons
    // unrelated to the logic under test.
    settings.sandbox = SandboxProfile::Off;
    settings.permissionMode = PermissionMode::AlwaysApprove;
    settings.structuredThinking = false;
    settings.structuredPlanning = false;
    settings.requireVerification = false;
    settings.enableAutoRetry = false;
    return settings;
}

bool waitForTurn(AgentLoop &agent, QString *failureOut, int timeoutMs = 15000)
{
    bool finished = false;
    QObject::connect(&agent, &AgentLoop::turnFinished, &agent, [&finished] { finished = true; });
    QObject::connect(&agent, &AgentLoop::failed, &agent, [failureOut](const QString &error) {
        if (failureOut) {
            *failureOut = error;
        }
    });
    QElapsedTimer timer;
    timer.start();
    while (!finished && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        QTest::qWait(10);
    }
    return finished;
}

} // namespace

class TestAgentRecovery : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_sessionDir;

private Q_SLOTS:
    void initTestCase()
    {
        QNetworkProxyFactory::setUseSystemConfiguration(false);
        QVERIFY(m_sessionDir.isValid());
        qputenv("KATEAI_SESSION_DB", m_sessionDir.filePath(u"sessions.sqlite"_s).toUtf8());
    }

    void failedEditUnlocksReReadAndReachesGoal()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        QVERIFY(writeFile(workspace.filePath(u"app.cpp"_s), "int value() { return 1; }\n"));

        bool sawUnlockedReadSuccess = false;
        ScriptedMockLlm mock([&sawUnlockedReadSuccess](int req, const QJsonObject &body) -> ScriptedReply {
            if (req == 1) {
                return toolReply({ScriptedCall{u"c1"_s, u"read_file"_s, QJsonObject{{u"path"_s, u"app.cpp"_s}}}});
            }
            if (req == 2) {
                return toolReply({ScriptedCall{u"c2"_s, u"edit_file"_s,
                    QJsonObject{{u"path"_s, u"app.cpp"_s},
                                {u"old_string"_s, u"nonexistent"_s},
                                {u"new_string"_s, u"int value() { return 2; }"_s}}}});
            }
            if (req == 3) {
                return toolReply({ScriptedCall{u"c3"_s, u"read_file"_s, QJsonObject{{u"path"_s, u"app.cpp"_s}}}});
            }
            if (req == 4) {
                const QJsonArray msgs = body.value(u"messages"_s).toArray();
                for (const QJsonValue &v : msgs) {
                    const QJsonObject m = v.toObject();
                    if (m.value(u"role"_s).toString() == u"tool"_s
                        && m.value(u"tool_call_id"_s).toString() == u"c3"_s
                        && m.value(u"content"_s).toString().contains(u"STATUS: success"_s)) {
                        sawUnlockedReadSuccess = true;
                    }
                }
                return toolReply({ScriptedCall{u"c4"_s, u"edit_file"_s,
                    QJsonObject{{u"path"_s, u"app.cpp"_s},
                                {u"old_string"_s, u"int value() { return 1; }"_s},
                                {u"new_string"_s, u"int value() { return 2; }"_s}}}});
            }
            return textReply(u"Updated value() to return 2."_s);
        });
        QVERIFY(mock.listen());

        DiskDocumentBridge bridge;
        bridge.setUseOpenDocuments(false);
        AgentLoop agent;
        agent.setDocumentBridge(&bridge);
        agent.setSettings(makeSettings(mock.port()));
        agent.setWorkspace(workspace.path());

        QString failure;
        agent.start(u"Change value() to return 2."_s);
        QVERIFY(waitForTurn(agent, &failure));
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QVERIFY2(sawUnlockedReadSuccess, "re-reading app.cpp after a failed edit_file was still blocked");
        QCOMPARE(readFile(workspace.filePath(u"app.cpp"_s)), u"int value() { return 2; }\n"_s);
    }

    void repeatedFailuresTriggerSmartPivotAndNeverAbortPrematurely()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        QVERIFY(writeFile(workspace.filePath(u"target.txt"_s), "original\n"));

        bool sawPivotAfterToolResult = false;
        ScriptedMockLlm mock([&sawPivotAfterToolResult](int req, const QJsonObject &body) -> ScriptedReply {
            const QJsonArray msgs = body.value(u"messages"_s).toArray();
            // Verify wire order on every request: no user controller message may
            // sit between an assistant tool_calls message and its tool results.
            for (int i = 0; i + 1 < msgs.size(); ++i) {
                const QJsonObject cur = msgs.at(i).toObject();
                const QJsonObject next = msgs.at(i + 1).toObject();
                if (cur.value(u"role"_s).toString() == u"assistant"_s
                    && !cur.value(u"tool_calls"_s).toArray().isEmpty()) {
                    if (next.value(u"role"_s).toString() != u"tool"_s) {
                        return textReply(u"PROTOCOL ERROR: user message preceded tool result"_s);
                    }
                }
            }
            if (!msgs.isEmpty()) {
                const QJsonObject last = msgs.at(msgs.size() - 1).toObject();
                if (last.value(u"role"_s).toString() == u"user"_s
                    && last.value(u"content"_s).toString().contains(u"Strategy pivot:"_s)) {
                    sawPivotAfterToolResult = true;
                }
            }

            // Issue 5 failing edit_file calls in a row (including exact repeats
            // well past the old MaxRecoveryPrompts=3 abort threshold).
            if (req >= 1 && req <= 5) {
                return toolReply({ScriptedCall{QStringLiteral("fail_%1").arg(req), u"edit_file"_s,
                    QJsonObject{{u"path"_s, u"target.txt"_s},
                                {u"old_string"_s, u"missing_text"_s},
                                {u"new_string"_s, u"fixed"_s}}}});
            }
            if (req == 6) {
                // Pivot to write_file and reach the goal.
                return toolReply({ScriptedCall{u"fix_write"_s, u"write_file"_s,
                    QJsonObject{{u"path"_s, u"target.txt"_s}, {u"content"_s, u"fixed\n"_s}}}});
            }
            return textReply(u"Updated target.txt cleanly."_s);
        });
        QVERIFY(mock.listen());

        DiskDocumentBridge bridge;
        bridge.setUseOpenDocuments(false);
        AgentLoop agent;
        agent.setDocumentBridge(&bridge);
        agent.setSettings(makeSettings(mock.port()));
        agent.setWorkspace(workspace.path());

        QString failure;
        agent.start(u"Update target.txt to fixed."_s);
        QVERIFY(waitForTurn(agent, &failure));
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QVERIFY2(sawPivotAfterToolResult, "expected deferred Strategy pivot controller message after tool results");
        QCOMPARE(readFile(workspace.filePath(u"target.txt"_s)), u"fixed\n"_s);
    }

    void readingFilesContainingWordTruncatedNeverAbortsTurn()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        for (int i = 1; i <= 5; ++i) {
            QVERIFY(writeFile(workspace.filePath(QStringLiteral("f%1.txt").arg(i)),
                              "const char *note = \"output may be truncated in logs\";\n"));
        }

        ScriptedMockLlm mock([](int req, const QJsonObject &) -> ScriptedReply {
            if (req >= 1 && req <= 5) {
                return toolReply({ScriptedCall{QStringLiteral("r_%1").arg(req), u"read_file"_s,
                    QJsonObject{{u"path"_s, QStringLiteral("f%1.txt").arg(req)}}}});
            }
            return textReply(u"Inspected all 5 files."_s);
        });
        QVERIFY(mock.listen());

        DiskDocumentBridge bridge;
        bridge.setUseOpenDocuments(false);
        AgentLoop agent;
        agent.setDocumentBridge(&bridge);
        agent.setSettings(makeSettings(mock.port()));
        agent.setWorkspace(workspace.path());

        QString failure;
        agent.start(u"Inspect f1.txt through f5.txt."_s);
        QVERIFY(waitForTurn(agent, &failure));
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QCOMPARE(mock.requests, 6);
    }

    void stateChangingBashAdvancesEpochAndAllowsReRead()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        QVERIFY(writeFile(workspace.filePath(u"data.txt"_s), "before\n"));

        bool sawAfterContent = false;
        ScriptedMockLlm mock([&sawAfterContent](int req, const QJsonObject &body) -> ScriptedReply {
            if (req == 1) {
                return toolReply({ScriptedCall{u"r1"_s, u"read_file"_s, QJsonObject{{u"path"_s, u"data.txt"_s}}}});
            }
            if (req == 2) {
                return toolReply({ScriptedCall{u"b1"_s, u"bash"_s,
                    QJsonObject{{u"command"_s, u"printf 'after\\n' > data.txt"_s}}}});
            }
            if (req == 3) {
                return toolReply({ScriptedCall{u"r2"_s, u"read_file"_s, QJsonObject{{u"path"_s, u"data.txt"_s}}}});
            }
            const QJsonArray msgs = body.value(u"messages"_s).toArray();
            for (const QJsonValue &v : msgs) {
                const QJsonObject m = v.toObject();
                if (m.value(u"role"_s).toString() == u"tool"_s
                    && m.value(u"tool_call_id"_s).toString() == u"r2"_s
                    && m.value(u"content"_s).toString().contains(u"after"_s)) {
                    sawAfterContent = true;
                }
            }
            return textReply(u"Verified data.txt is now after."_s);
        });
        QVERIFY(mock.listen());

        DiskDocumentBridge bridge;
        bridge.setUseOpenDocuments(false);
        AgentLoop agent;
        agent.setDocumentBridge(&bridge);
        agent.setSettings(makeSettings(mock.port()));
        agent.setWorkspace(workspace.path());

        QString failure;
        agent.start(u"Update data.txt with bash and verify it."_s);
        QVERIFY(waitForTurn(agent, &failure));
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QVERIFY2(sawAfterContent, "re-reading data.txt after state-changing bash was blocked");
    }

    void unfinishedTodoChecklistNudgesContinuationUntilGoalReached()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        bool sawTodoNudge = false;
        ScriptedMockLlm mock([&sawTodoNudge](int req, const QJsonObject &body) -> ScriptedReply {
            if (req == 1) {
                QJsonArray todos{QJsonObject{{u"id"_s, u"1"_s}, {u"content"_s, u"Create done.txt"_s}, {u"status"_s, u"in_progress"_s}}};
                return toolReply({ScriptedCall{u"t1"_s, u"todo_write"_s, QJsonObject{{u"todos"_s, todos}}}});
            }
            if (req == 2) {
                // Model pauses with prose only while todo is still in_progress.
                return textReply(u"I will create done.txt next."_s);
            }
            if (req == 3) {
                const QJsonArray msgs = body.value(u"messages"_s).toArray();
                if (!msgs.isEmpty()
                    && msgs.at(msgs.size() - 1).toObject().value(u"content"_s).toString().contains(u"unfinished items in your task checklist"_s)) {
                    sawTodoNudge = true;
                }
                QJsonArray todos{QJsonObject{{u"id"_s, u"1"_s}, {u"content"_s, u"Create done.txt"_s}, {u"status"_s, u"completed"_s}}};
                return toolReply({
                    ScriptedCall{u"w1"_s, u"write_file"_s, QJsonObject{{u"path"_s, u"done.txt"_s}, {u"content"_s, u"ok\n"_s}}},
                    ScriptedCall{u"t2"_s, u"todo_write"_s, QJsonObject{{u"todos"_s, todos}}},
                });
            }
            return textReply(u"Created done.txt and completed all tasks."_s);
        });
        QVERIFY(mock.listen());

        DiskDocumentBridge bridge;
        bridge.setUseOpenDocuments(false);
        AgentLoop agent;
        agent.setDocumentBridge(&bridge);
        agent.setSettings(makeSettings(mock.port()));
        agent.setWorkspace(workspace.path());

        QString failure;
        agent.start(u"Create done.txt."_s);
        QVERIFY(waitForTurn(agent, &failure));
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QVERIFY2(sawTodoNudge, "expected unfinished-checklist continuation nudge");
        QCOMPARE(mock.requests, 4); // A completed checklist must not trigger another nudge.
        QCOMPARE(readFile(workspace.filePath(u"done.txt"_s)), u"ok\n"_s);
    }

    void emptyProviderResponseAutoRecoversWithoutFailingTurn()
    {
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());

        ScriptedMockLlm mock([](int req, const QJsonObject &) -> ScriptedReply {
            if (req == 1) {
                ScriptedReply empty;
                empty.emptyStream = true;
                return empty;
            }
            return textReply(u"Recovered final answer."_s);
        });
        QVERIFY(mock.listen());

        DiskDocumentBridge bridge;
        bridge.setUseOpenDocuments(false);
        AgentLoop agent;
        agent.setDocumentBridge(&bridge);
        agent.setSettings(makeSettings(mock.port()));
        agent.setWorkspace(workspace.path());

        QString failure;
        agent.start(u"Say hello."_s);
        QVERIFY(waitForTurn(agent, &failure));
        QVERIFY2(failure.isEmpty(), qPrintable(failure));
        QCOMPARE(mock.requests, 2);
    }
};

QTEST_MAIN(TestAgentRecovery)
#include "test_agentrecovery.moc"
