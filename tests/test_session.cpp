#include "sessionstore.h"
#include "sessionstoreisolation.h"
#include "agentloop.h"
#include "types.h"

#include <QTest>
#include <QSignalSpy>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QTemporaryDir>
#include <KConfigGroup>
#include <KSharedConfig>

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{

class TestSession : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        // Work on a scratch database: clearAllConversations() below would
        // otherwise delete the user's real conversation history.
        isolateSessionStore();

        // Clear any existing session data
        SessionStore::clearAllConversations();
    }

    void cleanupTestCase()
    {
        SessionStore::clearAllConversations();
    }

    void testEmptySession()
    {
        const auto data = SessionStore::load();
        QVERIFY(data.messages.isEmpty());
        QVERIFY(data.currentThinking.isEmpty());
        QVERIFY(data.currentPlan.isEmpty());
        QVERIFY(!data.planShown);
        QVERIFY(data.currentAssistant.isEmpty());
        QCOMPARE(data.stateEpoch, quint64(0));
        QVERIFY(data.actionSignatures.isEmpty());
        QVERIFY(data.actionRepeatCounts.isEmpty());
        QVERIFY(data.changedPaths.isEmpty());
        QVERIFY(!data.changesNeedVerification);
        QVERIFY(!data.verificationAttempted);
        QCOMPARE(data.verificationPromptCount, 0);
        QCOMPARE(data.modelRequests, 0);
        QCOMPARE(data.toolCalls, 0);
    }

    void testSaveAndLoadMessages()
    {
        SessionStore::SessionData data;
        
        // Create test messages
        ChatMessage systemMsg;
        systemMsg.role = ChatMessage::Role::System;
        systemMsg.content = u"System prompt"_s;
        
        ChatMessage userMsg;
        userMsg.role = ChatMessage::Role::User;
        userMsg.content = u"Hello, world!"_s;
        
        ChatMessage assistantMsg;
        assistantMsg.role = ChatMessage::Role::Assistant;
        assistantMsg.content = u"Hi there!"_s;
        assistantMsg.thinking = u"User said hello"_s;
        assistantMsg.plan = QJsonArray::fromStringList({u"Step 1"_s, u"Step 2"_s});
        
        ChatMessage toolMsg;
        toolMsg.role = ChatMessage::Role::Tool;
        toolMsg.content = u"Tool result"_s;
        toolMsg.toolCallId = u"call_123"_s;
        toolMsg.name = u"read_file"_s;
        
        data.messages = {systemMsg, userMsg, assistantMsg, toolMsg};
        data.currentThinking = u"Current thinking"_s;
        data.currentPlan = QJsonArray::fromStringList({u"Plan step 1"_s});
        data.planShown = true;
        data.currentAssistant = u"Current assistant text"_s;
        data.stateEpoch = 42;
        data.actionSignatures = {u"sig1"_s, u"sig2"_s};
        data.actionRepeatCounts = {{u"sig1"_s, 3}, {u"sig2"_s, 1}};
        data.changedPaths = {u"/path/to/file1.cpp"_s, u"/path/to/file2.cpp"_s};
        data.changesNeedVerification = true;
        data.verificationAttempted = false;
        data.verificationPromptCount = 1;
        data.modelRequests = 5;
        data.toolCalls = 10;
        
        SessionStore::save(data);
        
        const auto loaded = SessionStore::load();
        
        QCOMPARE(loaded.messages.size(), 4);
        QCOMPARE(loaded.messages[0].role, ChatMessage::Role::System);
        QCOMPARE(loaded.messages[0].content, u"System prompt"_s);
        QCOMPARE(loaded.messages[1].role, ChatMessage::Role::User);
        QCOMPARE(loaded.messages[1].content, u"Hello, world!"_s);
        QCOMPARE(loaded.messages[2].role, ChatMessage::Role::Assistant);
        QCOMPARE(loaded.messages[2].content, u"Hi there!"_s);
        QCOMPARE(loaded.messages[2].thinking, u"User said hello"_s);
        QCOMPARE(loaded.messages[2].plan.size(), 2);
        QCOMPARE(loaded.messages[3].role, ChatMessage::Role::Tool);
        QCOMPARE(loaded.messages[3].toolCallId, u"call_123"_s);
        QCOMPARE(loaded.messages[3].name, u"read_file"_s);
        
        QCOMPARE(loaded.currentThinking, u"Current thinking"_s);
        QCOMPARE(loaded.currentPlan.size(), 1);
        QVERIFY(loaded.planShown);
        QCOMPARE(loaded.currentAssistant, u"Current assistant text"_s);
        QCOMPARE(loaded.stateEpoch, quint64(42));
        QCOMPARE(loaded.actionSignatures.size(), 2);
        QVERIFY(loaded.actionSignatures.contains(u"sig1"_s));
        QVERIFY(loaded.actionSignatures.contains(u"sig2"_s));
        QCOMPARE(loaded.actionRepeatCounts[u"sig1"_s], 3);
        QCOMPARE(loaded.actionRepeatCounts[u"sig2"_s], 1);
        QCOMPARE(loaded.changedPaths.size(), 2);
        QVERIFY(loaded.changedPaths.contains(u"/path/to/file1.cpp"_s));
        QVERIFY(loaded.changedPaths.contains(u"/path/to/file2.cpp"_s));
        QVERIFY(loaded.changesNeedVerification);
        QVERIFY(!loaded.verificationAttempted);
        QCOMPARE(loaded.verificationPromptCount, 1);
        QCOMPARE(loaded.modelRequests, 5);
        QCOMPARE(loaded.toolCalls, 10);
    }

    void testClearSession()
    {
        SessionStore::SessionData data;
        ChatMessage msg;
        msg.role = ChatMessage::Role::User;
        msg.content = u"Test"_s;
        data.messages.append(msg);
        SessionStore::save(data);
        
        QVERIFY(!SessionStore::load().messages.isEmpty());
        
        SessionStore::clear();
        
        const auto loaded = SessionStore::load();
        QVERIFY(loaded.messages.isEmpty());
    }

    void testAgentLoopSessionData()
    {
        AgentLoop agent;
        
        // Initially empty
        auto sessionData = agent.sessionData();
        QVERIFY(sessionData.messages.isEmpty());
        
        // Test that sessionData() returns a valid structure
        QVERIFY(sessionData.messages.isEmpty());
        QVERIFY(sessionData.currentThinking.isEmpty());
        QVERIFY(sessionData.currentPlan.isEmpty());
        QVERIFY(!sessionData.planShown);
        QCOMPARE(sessionData.modelRequests, 0);
        QCOMPARE(sessionData.toolCalls, 0);
    }

    void testAgentLoopRestoreSession()
    {
        AgentLoop agent;
        
        SessionStore::SessionData data;
        ChatMessage userMsg;
        userMsg.role = ChatMessage::Role::User;
        userMsg.content = u"Test message"_s;
        data.messages = {userMsg};
        data.currentThinking = u"Restored thinking"_s;
        data.currentPlan = QJsonArray::fromStringList({u"Restored plan"_s});
        data.planShown = true;
        data.stateEpoch = 100;
        data.modelRequests = 3;
        data.toolCalls = 5;
        
        agent.restoreSession(data);
        
        const auto restored = agent.sessionData();
        QCOMPARE(restored.messages.size(), 1);
        QCOMPARE(restored.messages[0].content, u"Test message"_s);
        QCOMPARE(restored.currentThinking, u"Restored thinking"_s);
        QCOMPARE(restored.currentPlan.size(), 1);
        QVERIFY(restored.planShown);
        QCOMPARE(restored.stateEpoch, quint64(100));
        QCOMPARE(restored.modelRequests, 3);
        QCOMPARE(restored.toolCalls, 5);
    }

    void testWorkspaceSwitchCarriesAcpConversationContext()
    {
        QTemporaryDir firstWorkspace;
        QTemporaryDir secondWorkspace;
        QVERIFY(firstWorkspace.isValid());
        QVERIFY(secondWorkspace.isValid());

        AgentLoop agent;
        Settings settings;
        settings.provider = Provider::Acp;
        settings.apiFormat = ApiFormat::AcpNative;
        agent.setSettings(settings);
        agent.setWorkspace(firstWorkspace.path());

        SessionStore::SessionData data;
        ChatMessage userMsg;
        userMsg.role = ChatMessage::Role::User;
        userMsg.content = u"Remember the marker KATE-SWITCH-731."_s;
        ChatMessage assistantMsg;
        assistantMsg.role = ChatMessage::Role::Assistant;
        assistantMsg.content = u"I'll remember KATE-SWITCH-731."_s;
        data.messages = {userMsg, assistantMsg};
        agent.restoreSession(data);

        agent.setWorkspace(secondWorkspace.path());

        const QString acpNotes = agent.acpClient()->sessionNotesPreview().value(u"text"_s).toString();
        QVERIFY2(acpNotes.contains(userMsg.content), qPrintable(acpNotes));
        QVERIFY2(acpNotes.contains(assistantMsg.content), qPrintable(acpNotes));
        QVERIFY2(acpNotes.contains(u"currently selected workspace is authoritative"_s), qPrintable(acpNotes));

        agent.resetConversation();
        const QString resetNotes = agent.acpClient()->sessionNotesPreview().value(u"text"_s).toString();
        QVERIFY(!resetNotes.contains(u"KATE-SWITCH-731"_s));
    }

    // The display transcript survives compaction, so it needs its own bound:
    // otherwise every tool result and reasoning string stays in memory and is
    // rewritten into the session database on every save.
    void testTranscriptBudgetElidesOldMessages()
    {
        AgentLoop agent;

        SessionStore::SessionData data;
        data.messages.reserve(1200);
        for (int i = 0; i < 1200; ++i) {
            ChatMessage msg;
            msg.role = ChatMessage::Role::User;
            msg.content = u"message %1"_s.arg(i);
            data.messages.append(msg);
        }

        agent.restoreSession(data);
        const auto restored = agent.sessionData();

        // The model history is untouched; only the display transcript is cut.
        QCOMPARE(restored.messages.size(), 1200);
        QVERIFY2(restored.transcript.size() < restored.messages.size(),
                 "the display transcript was not bounded");
        QVERIFY(restored.transcript.first().name == u"transcript_elision"_s);
        QCOMPARE(restored.transcript.last().content, u"message 1199"_s);
    }

    // A normal conversation has no reason to serialize the display transcript
    // as a second full copy of the model history.
    void testIdenticalTranscriptIsNotPersisted()
    {
        AgentLoop agent;
        SessionStore::SessionData data;
        ChatMessage message;
        message.role = ChatMessage::Role::User;
        message.content = u"one copy is enough"_s;
        data.messages = {message};
        agent.restoreSession(data);

        const auto saved = agent.sessionData();
        QCOMPARE(saved.messages.size(), 1);
        QVERIFY2(saved.transcript.isEmpty(),
                 "an identical display transcript was serialized again");
    }

    void testAgentLoopClearSession()
    {
        AgentLoop agent;
        
        SessionStore::SessionData data;
        ChatMessage userMsg;
        userMsg.role = ChatMessage::Role::User;
        userMsg.content = u"Test message"_s;
        data.messages = {userMsg};
        data.modelRequests = 3;
        data.toolCalls = 5;
        
        agent.restoreSession(data);
        QCOMPARE(agent.sessionData().messages.size(), 1);
        
        agent.clearSession();
        
        const auto cleared = agent.sessionData();
        QVERIFY(cleared.messages.isEmpty());
        QCOMPARE(cleared.modelRequests, 0);
        QCOMPARE(cleared.toolCalls, 0);
    }

    // Regression: ChatWidget::newChat() saves the current conversation and then
    // calls clearSession(). clearSession() used to call SessionStore::clear(),
    // which deletes the active conversation, so pressing "+" made the thread
    // you had just been working in disappear from the history list.
    void testNewChatKeepsThePreviousConversationInHistory()
    {
        SessionStore::clearAllConversations();

        const QString firstId = SessionStore::createNewConversation();
        SessionStore::SessionData data;
        ChatMessage msg;
        msg.role = ChatMessage::Role::User;
        msg.content = u"First thread"_s;
        data.messages = {msg};
        SessionStore::saveConversation(firstId, data, QString(), 50);
        QCOMPARE(SessionStore::listConversations(10).size(), 1);

        // Exactly what newChat() does.
        AgentLoop agent;
        agent.restoreSession(data);
        agent.abort();
        agent.resetConversation();
        agent.clearSession();
        const QString secondId = SessionStore::createNewConversation();
        QVERIFY(secondId != firstId);

        const auto conversations = SessionStore::listConversations(10);
        QCOMPARE(conversations.size(), 1);
        QCOMPARE(conversations.first().id, firstId);
        QCOMPARE(SessionStore::loadConversation(firstId).messages.size(), 1);
    }

    // Regression: abort() with tool calls outstanding used to hold a reference
    // into m_messages across the appends of the cancelled results. The append
    // grows the list and frees the buffer, so the remaining tool calls were
    // iterated from freed memory — the heap corruption that took Kate down
    // whenever Stop was pressed while the agent was typing or a tool ran.
    void testAbortAppendsCancelledResultForEachOutstandingCall()
    {
        AgentLoop agent;

        SessionStore::SessionData data;
        ChatMessage systemMsg;
        systemMsg.role = ChatMessage::Role::System;
        systemMsg.content = u"System prompt"_s;
        data.messages.append(systemMsg);
        ChatMessage userMsg;
        userMsg.role = ChatMessage::Role::User;
        userMsg.content = u"Run these"_s;
        data.messages.append(userMsg);

        // Enough unanswered calls on the last assistant message that the
        // result appends must grow the message list mid-iteration.
        ChatMessage assistantMsg;
        assistantMsg.role = ChatMessage::Role::Assistant;
        assistantMsg.content = u"Working on it"_s;
        const int outstanding = 40;
        for (int i = 0; i < outstanding; ++i) {
            QJsonObject call;
            call.insert(u"id"_s, u"call_%1"_s.arg(i));
            call.insert(u"function"_s, QJsonObject{{u"name"_s, u"bash"_s},
                                                  {u"arguments"_s, u"{}"_s}});
            assistantMsg.toolCalls.append(call);
        }
        data.messages.append(assistantMsg);

        agent.restoreSession(data);
        agent.abort();

        const auto messages = agent.sessionData().messages;
        QSet<QString> cancelled;
        for (const ChatMessage &msg : messages) {
            if (msg.role == ChatMessage::Role::Tool) {
                cancelled.insert(msg.toolCallId);
            }
        }
        QCOMPARE(cancelled.size(), outstanding);
        for (int i = 0; i < outstanding; ++i) {
            QVERIFY2(cancelled.contains(u"call_%1"_s.arg(i)),
                     qPrintable(u"missing cancelled result for call_%1"_s.arg(i)));
        }
    }

    void testSessionPersistenceRoundTrip()
    {
        // Test full round-trip: AgentLoop -> SessionStore -> AgentLoop
        AgentLoop agent1;
        
        SessionStore::SessionData originalData;
        ChatMessage userMsg;
        userMsg.role = ChatMessage::Role::User;
        userMsg.content = u"Round trip test"_s;
        originalData.messages = {userMsg};
        originalData.currentThinking = u"Thinking content"_s;
        originalData.currentPlan = QJsonArray::fromStringList({u"Plan 1"_s, u"Plan 2"_s});
        originalData.planShown = false;
        originalData.currentAssistant = u"Assistant response"_s;
        originalData.stateEpoch = 999;
        originalData.actionSignatures = {u"action1"_s, u"action2"_s};
        originalData.actionRepeatCounts = {{u"action1"_s, 2}};
        originalData.changedPaths = {u"/changed/file.cpp"_s};
        originalData.changesNeedVerification = true;
        originalData.verificationAttempted = true;
        originalData.verificationPromptCount = 2;
        originalData.modelRequests = 10;
        originalData.toolCalls = 20;
        
        agent1.restoreSession(originalData);
        
        // Save from agent1
        const auto savedData = agent1.sessionData();
        SessionStore::save(savedData);
        
        // Create new agent and restore
        AgentLoop agent2;
        const auto loadedData = SessionStore::load();
        agent2.restoreSession(loadedData);
        
        const auto finalData = agent2.sessionData();
        
        QCOMPARE(finalData.messages.size(), 1);
        QCOMPARE(finalData.messages[0].content, u"Round trip test"_s);
        QCOMPARE(finalData.currentThinking, u"Thinking content"_s);
        QCOMPARE(finalData.currentPlan.size(), 2);
        QVERIFY(!finalData.planShown);
        QCOMPARE(finalData.currentAssistant, u"Assistant response"_s);
        QCOMPARE(finalData.stateEpoch, quint64(999));
        // actionSignatures is legacy-only: AgentLoop no longer repopulates it.
        QVERIFY(finalData.actionSignatures.isEmpty());
        QCOMPARE(finalData.actionRepeatCounts[u"action1"_s], 2);
        QCOMPARE(finalData.changedPaths.size(), 1);
        QVERIFY(finalData.changesNeedVerification);
        QVERIFY(finalData.verificationAttempted);
        QCOMPARE(finalData.verificationPromptCount, 2);
        QCOMPARE(finalData.modelRequests, 10);
        QCOMPARE(finalData.toolCalls, 20);
    }

    void testSessionWithToolCalls()
    {
        SessionStore::SessionData data;
        
        ChatMessage toolMsg;
        toolMsg.role = ChatMessage::Role::Tool;
        toolMsg.content = u"File content here"_s;
        toolMsg.toolCallId = u"call_abc123"_s;
        toolMsg.name = u"read_file"_s;
        toolMsg.toolCalls = QJsonArray();
        
        data.messages = {toolMsg};
        SessionStore::save(data);
        
        const auto loaded = SessionStore::load();
        QCOMPARE(loaded.messages.size(), 1);
        QCOMPARE(loaded.messages[0].role, ChatMessage::Role::Tool);
        QCOMPARE(loaded.messages[0].toolCallId, u"call_abc123"_s);
        QCOMPARE(loaded.messages[0].name, u"read_file"_s);
    }

    void testSessionWithAssistantToolCalls()
    {
        SessionStore::SessionData data;
        
        ChatMessage assistantMsg;
        assistantMsg.role = ChatMessage::Role::Assistant;
        assistantMsg.content = u"I'll read that file"_s;
        assistantMsg.toolCalls = QJsonArray();
        
        QJsonObject toolCall;
        toolCall[u"id"_s] = u"call_123"_s;
        toolCall[u"name"_s] = u"read_file"_s;
        toolCall[u"arguments"_s] = QJsonObject{{u"path"_s, u"/test/file.cpp"_s}};
        assistantMsg.toolCalls.append(toolCall);
        
        data.messages = {assistantMsg};
        SessionStore::save(data);
        
        const auto loaded = SessionStore::load();
        QCOMPARE(loaded.messages.size(), 1);
        QCOMPARE(loaded.messages[0].toolCalls.size(), 1);
        QCOMPARE(loaded.messages[0].toolCalls[0].toObject()[u"name"_s].toString(), u"read_file"_s);
    }

    void testConversationHistory()
    {
        // Test creating multiple conversations
        SessionStore::clearAllConversations();

        // Create first conversation
        SessionStore::SessionData data1;
        ChatMessage userMsg1;
        userMsg1.role = ChatMessage::Role::User;
        userMsg1.content = u"First conversation"_s;
        data1.messages = {userMsg1};
        QString id1 = SessionStore::createNewConversation();
        SessionStore::saveConversation(id1, data1, u"First Chat"_s);

        // Create second conversation
        SessionStore::SessionData data2;
        ChatMessage userMsg2;
        userMsg2.role = ChatMessage::Role::User;
        userMsg2.content = u"Second conversation"_s;
        data2.messages = {userMsg2};
        QString id2 = SessionStore::createNewConversation();
        SessionStore::saveConversation(id2, data2, u"Second Chat"_s);

        // Create third conversation
        SessionStore::SessionData data3;
        ChatMessage userMsg3;
        userMsg3.role = ChatMessage::Role::User;
        userMsg3.content = u"Third conversation"_s;
        data3.messages = {userMsg3};
        QString id3 = SessionStore::createNewConversation();
        SessionStore::saveConversation(id3, data3, u"Third Chat"_s);

        // List conversations - should be sorted by updatedAt (most recent first)
        auto conversations = SessionStore::listConversations(10);
        QCOMPARE(conversations.size(), 3);
        // Verify all three conversations exist (order may vary due to timing)
        QStringList titles;
        for (const auto &c : conversations) {
            titles.append(c.title);
        }
        QVERIFY(titles.contains(u"First Chat"_s));
        QVERIFY(titles.contains(u"Second Chat"_s));
        QVERIFY(titles.contains(u"Third Chat"_s));

        // Test active conversation - should be the last created (id3)
        QString activeId = SessionStore::getActiveConversationId();
        QVERIFY(activeId == id1 || activeId == id2 || activeId == id3);
        bool foundActive = false;
        for (const auto &c : conversations) {
            if (c.isActive) {
                foundActive = true;
                QCOMPARE(c.id, activeId);
            }
        }
        QVERIFY(foundActive);

        // Switch active conversation
        SessionStore::setActiveConversation(id1);
        QCOMPARE(SessionStore::getActiveConversationId(), id1);
        conversations = SessionStore::listConversations(10);
        foundActive = false;
        for (const auto &c : conversations) {
            if (c.isActive) {
                foundActive = true;
                QCOMPARE(c.id, id1);
            }
        }
        QVERIFY(foundActive);

        // Load specific conversation
        auto loaded1 = SessionStore::loadConversation(id1);
        QCOMPARE(loaded1.messages.size(), 1);
        QCOMPARE(loaded1.messages[0].content, u"First conversation"_s);

        // Delete conversation
        SessionStore::deleteConversation(id2);
        conversations = SessionStore::listConversations(10);
        QCOMPARE(conversations.size(), 2);
        QVERIFY(std::none_of(conversations.begin(), conversations.end(),
                             [&id2](const SessionStore::ConversationInfo &c) { return c.id == id2; }));

        // Delete active conversation - SessionStore just clears active, ChatWidget handles switching
        SessionStore::setActiveConversation(id1);
        SessionStore::deleteConversation(id1);
        QString newActiveId = SessionStore::getActiveConversationId();
        QVERIFY(newActiveId.isEmpty()); // SessionStore clears active, ChatWidget would switch

        // Test pruning - create 5 conversations, then test listConversations limit
        // First delete all existing conversations
        auto allConvs = SessionStore::listConversations(0);
        for (const auto &c : allConvs) {
            SessionStore::deleteConversation(c.id);
        }
        QStringList createdIds;
        for (int i = 0; i < 5; ++i) {
            SessionStore::SessionData d;
            ChatMessage m;
            m.role = ChatMessage::Role::User;
            m.content = QString(u"Conv %1"_s).arg(i);
            d.messages = {m};
            QString id = SessionStore::createNewConversation();
            createdIds.append(id);
            SessionStore::saveConversation(id, d, QString(u"Chat %1"_s).arg(i));
        }
        // Test listConversations limit
        conversations = SessionStore::listConversations(3); // Limit returned to 3
        QCOMPARE(conversations.size(), 3);
        // Verify all 5 are still stored
        conversations = SessionStore::listConversations(0);
        QCOMPARE(conversations.size(), 5);
    }
};

} // namespace KateAi

QTEST_GUILESS_MAIN(KateAi::TestSession)
#include "test_session.moc"
