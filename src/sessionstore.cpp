/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "sessionstore.h"

#include "contextmanager.h"
#include "harness/eventstore.h"
#include "harness/worktree.h"
#include "types.h"

#include <KConfigGroup>
#include <KLocalizedString>
#include <KSharedConfig>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QUuid>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QGlobalStatic>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QSqlDatabase>
#include <QSqlError>
#include <QProcessEnvironment>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QThread>

#include <atomic>

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{

// Helper functions (defined first so they can be used by static methods)
static QString subagentRoot()
{
    QString base = QProcessEnvironment::systemEnvironment().value(u"KATEAI_SUBAGENT_DIR"_s);
    if (base.trimmed().isEmpty()) {
        base = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        if (base.isEmpty()) {
            // Never let an empty location turn the joined path into "/subagents"
            // at the filesystem root; deletion walks this tree.
            base = QDir::tempPath() + u"/kateai"_s;
        }
        base += u"/subagents"_s;
    }
    return base;
}

struct ConversationCleanup {
    QString workspace;
    QJsonArray subagents;
};

// Deletion only needs the workspace and the worktree records. Parsing the
// whole payload into messages would make pruning a conversation with a long
// transcript needlessly expensive.
static ConversationCleanup cleanupInfoFromPayload(const QByteArray &payload)
{
    ConversationCleanup info;
    const QJsonDocument doc = QJsonDocument::fromJson(payload);
    if (!doc.isObject()) {
        return info;
    }
    const QJsonObject object = doc.object();
    info.workspace = object.value(u"workspace"_s).toString();
    info.subagents = object.value(u"subagents"_s).toArray();
    return info;
}

static void removeSubagentWorktrees(const QString &workspace, const QJsonArray &records)
{
    for (const QJsonValue &value : records) {
        const QString path = value.toObject().value(u"worktreePath"_s).toString();
        if (path.isEmpty()) {
            continue;
        }
        QString error;
        // Best effort: a worktree may already be gone, or git may be missing.
        // The record is being deleted, so there is nothing to report to the UI.
        SubagentWorktree::remove(workspace, path, &error);
    }
}

static void removeSidechains(const QString &conversationId)
{
    if (conversationId.isEmpty()) {
        return;
    }
    QString safe;
    for (const QChar c : conversationId) {
        if (c.isLetterOrNumber() || c == u'-' || c == u'_') {
            safe.append(c);
        }
    }
    if (safe.isEmpty()) {
        return;
    }
    QDir(subagentRoot() + u'/' + safe).removeRecursively();
}

static QJsonObject messageToJson(const ChatMessage &msg)
{
    QJsonObject obj;
    obj[u"role"_s] = static_cast<int>(msg.role);
    if (!msg.authorRole.isEmpty()) {
        obj[u"authorRole"_s] = msg.authorRole;
    }
    obj[u"content"_s] = msg.content;
    // Empty fields are common on plain user/tool messages. Omitting them
    // keeps the session JSON smaller without changing the reader, which
    // already treats a missing value as empty.
    if (!msg.thinking.isEmpty()) {
        obj[u"thinking"_s] = msg.thinking;
    }
    if (!msg.plan.isEmpty()) {
        obj[u"plan"_s] = msg.plan;
    }
    if (!msg.toolCallId.isEmpty()) {
        obj[u"toolCallId"_s] = msg.toolCallId;
    }
    if (!msg.name.isEmpty()) {
        obj[u"name"_s] = msg.name;
    }
    if (!msg.toolCalls.isEmpty()) {
        obj[u"toolCalls"_s] = msg.toolCalls;
    }
    return obj;
}

static QJsonArray messagesToJson(const QList<ChatMessage> &messages)
{
    QJsonArray arr;
    for (const auto &msg : messages) {
        arr.append(messageToJson(msg));
    }
    return arr;
}

static QList<ChatMessage> messagesFromJson(const QJsonArray &arr)
{
    QList<ChatMessage> messages;
    for (const auto &val : arr) {
        const QJsonObject obj = val.toObject();
        ChatMessage msg;
        // The role comes out of the stored payload. A corrupted value would
        // be an enumerator no switch handles, and the message would be
        // silently dropped everywhere.
        const int roleValue = obj[u"role"_s].toInt(static_cast<int>(ChatMessage::Role::User));
        if (roleValue < static_cast<int>(ChatMessage::Role::System)
            || roleValue > static_cast<int>(ChatMessage::Role::Tool)) {
            qWarning() << "KateAI: a stored message has an unknown role" << roleValue << "- using User";
            msg.role = ChatMessage::Role::User;
        } else {
            msg.role = static_cast<ChatMessage::Role>(roleValue);
        }
        msg.authorRole = obj[u"authorRole"_s].toString();
        msg.content = obj[u"content"_s].toString();
        msg.thinking = obj[u"thinking"_s].toString();
        msg.plan = obj[u"plan"_s].toArray();
        msg.toolCallId = obj[u"toolCallId"_s].toString();
        msg.name = obj[u"name"_s].toString();
        msg.toolCalls = obj[u"toolCalls"_s].toArray();
        messages.append(msg);
    }
    return messages;
}

static QJsonArray stringListToJson(const QList<QString> &list)
{
    QJsonArray arr;
    for (const auto &s : list) {
        arr.append(s);
    }
    return arr;
}

static QList<QString> stringListFromJson(const QJsonArray &arr)
{
    QList<QString> list;
    for (const auto &val : arr) {
        list.append(val.toString());
    }
    return list;
}

static QJsonObject hashToJson(const QHash<QString, int> &hash)
{
    QJsonObject obj;
    for (auto it = hash.constBegin(); it != hash.constEnd(); ++it) {
        obj[it.key()] = it.value();
    }
    return obj;
}

static QHash<QString, int> hashFromJson(const QJsonObject &obj)
{
    QHash<QString, int> hash;
    for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
        hash[it.key()] = it.value().toInt();
    }
    return hash;
}

static QString generateConversationId()
{
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

static bool isBadTitle(const QString &title)
{
    const QString trimmed = title.trimmed();
    if (trimmed.isEmpty()) {
        return true;
    }
    // Compaction summaries must never become a conversation title. Older
    // builds stored the first line of a compacted summary as the title, so a
    // title that starts with (or is a truncated prefix of) the summary header
    // is treated as missing and regenerated.
    if (trimmed.startsWith(ContextManager::summaryHeader().left(20))) {
        return true;
    }
    if (trimmed.contains(u"compacted to fit the context window"_s)) {
        return true;
    }
    if (trimmed.startsWith(u"[Earlier conversation was compacted"_s)) {
        return true;
    }
    return false;
}

static QString generateTitleFromMessages(const QList<ChatMessage> &messages)
{
    // First pass: a real user request that survived compaction.
    for (const auto &msg : messages) {
        if (msg.role != ChatMessage::Role::User || msg.content.trimmed().isEmpty()) {
            continue;
        }
        if (msg.content.trimmed().startsWith(ContextManager::summaryHeader())) {
            continue; // compaction summary, not a real request
        }
        if (msg.content.trimmed().startsWith(u"[KateAI agent controller]"_s)) {
            continue;
        }
        QString title = msg.content.trimmed().split(u'\n').first();
        if (title.length() > 50) {
            title = truncateSafe(title, 47) + u"...";
        }
        if (!title.isEmpty() && !isBadTitle(title)) {
            return title;
        }
    }

    // Second pass: if every user message was folded into a summary, recover the
    // first request the summary still records instead of showing the marker.
    for (const auto &msg : messages) {
        if (msg.role != ChatMessage::Role::User || msg.content.trimmed().isEmpty()) {
            continue;
        }
        if (!msg.content.trimmed().startsWith(ContextManager::summaryHeader())) {
            continue;
        }
        const QStringList lines = msg.content.split(u'\n');
        bool inAsked = false;
        for (const QString &line : lines) {
            const QString trimmedLine = line.trimmed();
            if (trimmedLine.startsWith(u"What was asked:"_s)) {
                inAsked = true;
                continue;
            }
            if (inAsked && trimmedLine.startsWith(u"1. "_s)) {
                QString title = trimmedLine.mid(3).trimmed();
                if (title.length() > 50) {
                    title = truncateSafe(title, 47) + u"...";
                }
                if (!title.isEmpty() && !isBadTitle(title)) {
                    return title;
                }
                break;
            }
            if (inAsked && trimmedLine.isEmpty()) {
                break;
            }
        }
    }

    return QDateTime::currentDateTime().toString(u"yyyy-MM-dd hh:mm"_s);
}

// The metadata is a small JSON object. Large message lists are stored in
// session_message_chunk and appended incrementally instead of being
// reserialized into this blob on every autosave.
static QByteArray sessionDataToJson(const SessionStore::SessionData &data,
                                    bool includeMessages = true)
{
    QJsonObject obj;
    obj[u"version"_s] = data.version;
    if (includeMessages) {
        obj[u"messages"_s] = messagesToJson(data.messages);
        if (!data.transcript.isEmpty()) {
            obj[u"transcript"_s] = messagesToJson(data.transcript);
        }
    }
    obj[u"currentThinking"_s] = data.currentThinking;
    obj[u"currentPlan"_s] = data.currentPlan;
    if (data.todosStored) obj[u"todos"_s] = data.todos;
    obj[u"planShown"_s] = data.planShown;
    obj[u"currentAssistant"_s] = data.currentAssistant;
    obj[u"lastTurnId"_s] = data.lastTurnId;
    obj[u"stateEpoch"_s] = static_cast<qint64>(data.stateEpoch);
    obj[u"actionSignatures"_s] = stringListToJson(data.actionSignatures);
    obj[u"actionRepeatCounts"_s] = hashToJson(data.actionRepeatCounts);
    obj[u"changedPaths"_s] = stringListToJson(data.changedPaths);
    obj[u"changesNeedVerification"_s] = data.changesNeedVerification;
    obj[u"verificationAttempted"_s] = data.verificationAttempted;
    obj[u"verificationPromptCount"_s] = data.verificationPromptCount;
    obj[u"modelRequests"_s] = data.modelRequests;
    obj[u"toolCalls"_s] = data.toolCalls;
    obj[u"acpSessionId"_s] = data.acpSessionId;
    obj[u"workspace"_s] = data.workspace;
    if (!data.parentConversationId.isEmpty()) {
        obj[u"parentConversationId"_s] = data.parentConversationId;
    }
    if (!data.subagents.isEmpty()) {
        obj[u"subagents"_s] = data.subagents;
    }
    if (!data.orchestration.isEmpty()) {
        obj[u"orchestration"_s] = data.orchestration;
    }
    return QJsonDocument(obj).toJson(QJsonDocument::Compact);
}

static SessionStore::SessionData sessionDataFromJson(const QByteArray &payload)
{
    SessionStore::SessionData data;
    const QJsonDocument doc = QJsonDocument::fromJson(payload);
    if (doc.isNull() || !doc.isObject()) {
        data.loadFailed = true;
        return data;
    }

    const QJsonObject obj = doc.object();
    data.version = obj[u"version"_s].toInt(SessionStore::CURRENT_VERSION);
    data.messages = messagesFromJson(obj[u"messages"_s].toArray());
    data.transcript = messagesFromJson(obj[u"transcript"_s].toArray());
    data.currentThinking = obj[u"currentThinking"_s].toString();
    data.currentPlan = obj[u"currentPlan"_s].toArray();
    data.todosStored = obj.value(u"todos"_s).isArray();
    data.todos = obj.value(u"todos"_s).toArray();
    data.planShown = obj[u"planShown"_s].toBool();
    data.currentAssistant = obj[u"currentAssistant"_s].toString();
    data.lastTurnId = obj[u"lastTurnId"_s].toString();
    // The epoch counts up, so a negative value is nonsense. Casting it to an
    // unsigned type would turn it into a huge number.
    data.stateEpoch = static_cast<quint64>(qMax<qint64>(0, obj[u"stateEpoch"_s].toInteger()));
    data.actionSignatures = stringListFromJson(obj[u"actionSignatures"_s].toArray());
    data.actionRepeatCounts = hashFromJson(obj[u"actionRepeatCounts"_s].toObject());
    data.changedPaths = stringListFromJson(obj[u"changedPaths"_s].toArray());
    data.changesNeedVerification = obj[u"changesNeedVerification"_s].toBool();
    data.verificationAttempted = obj[u"verificationAttempted"_s].toBool();
    data.verificationPromptCount = obj[u"verificationPromptCount"_s].toInt();
    data.modelRequests = obj[u"modelRequests"_s].toInt();
    data.toolCalls = obj[u"toolCalls"_s].toInt();
    data.acpSessionId = obj[u"acpSessionId"_s].toString();
    data.workspace = obj[u"workspace"_s].toString();
    data.parentConversationId = obj[u"parentConversationId"_s].toString();
    data.subagents = obj[u"subagents"_s].toArray();
    data.orchestration = obj[u"orchestration"_s].toObject();

    // Version 2 added the version field, version 3 the last turn id, version 4
    // the full display transcript. All are additive: an older payload simply
    // leaves the new field empty. A newer payload is not safe to rewrite,
    // because saving it from this build would drop fields the newer build
    // wrote.
    if (data.version > SessionStore::CURRENT_VERSION) {
        data.loadFailed = true;
        return data;
    }
    if (data.version < SessionStore::CURRENT_VERSION) {
        data.version = SessionStore::CURRENT_VERSION;
    }

    return data;
}

// Large conversations keep their message lists in session_message_chunk so an
// autosave only appends the new tail. Small sessions stay in the single
// payload, which keeps the common path and old payloads byte-for-byte
// compatible.
static constexpr int kJournalThresholdMessages = 200;
static const QString kModelStream = u"model"_s;
static const QString kTranscriptStream = u"transcript"_s;

static QString streamPrefixHash(const QList<ChatMessage> &messages, int count)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    const int end = qBound(0, count, messages.size());
    for (int i = 0; i < end; ++i) {
        hash.addData(QJsonDocument(messageToJson(messages.at(i)))
                         .toJson(QJsonDocument::Compact));
        hash.addData("\n");
    }
    return QString::fromLatin1(hash.result().toHex());
}

static bool failJournal(QSqlDatabase &db, const QString &error, QString *outError)
{
    db.rollback();
    if (outError) {
        *outError = error;
    }
    return false;
}

static bool deleteJournalStream(QSqlDatabase &db, const QString &conversationId,
                                const QString &stream, QString *error)
{
    QSqlQuery query(db);
    query.prepare(u"DELETE FROM session_message_chunk "
                  "WHERE conversation_id = ? AND stream = ?"_s);
    query.addBindValue(conversationId);
    query.addBindValue(stream);
    if (!query.exec()) {
        return failJournal(db, query.lastError().text(), error);
    }
    return true;
}

static bool writeJournalStream(QSqlDatabase &db, const QString &conversationId,
                               const QString &stream, const QList<ChatMessage> &messages,
                               QString *error)
{
    if (messages.isEmpty()) {
        return deleteJournalStream(db, conversationId, stream, error);
    }

    qint64 revision = 0;
    int storedCount = 0;
    QString storedHash;
    {
        QSqlQuery latest(db);
        latest.prepare(u"SELECT revision, message_count, prefix_hash "
                       "FROM session_message_chunk "
                       "WHERE conversation_id = ? AND stream = ? "
                       "ORDER BY revision DESC LIMIT 1"_s);
        latest.addBindValue(conversationId);
        latest.addBindValue(stream);
        if (!latest.exec()) {
            return failJournal(db, latest.lastError().text(), error);
        }
        if (latest.next()) {
            revision = latest.value(0).toLongLong();
            storedCount = latest.value(1).toInt();
            storedHash = latest.value(2).toString();
        }
    }

    // Every autosave adds a revision. A long session would otherwise turn into
    // thousands of chunk rows, slowing every load; fold them into one full
    // chunk periodically.
    constexpr qint64 kMaxJournalRevisions = 512;
    const int total = messages.size();
    const bool canAppend = revision > 0 && revision < kMaxJournalRevisions
        && storedCount > 0 && storedCount <= total
        && storedHash == streamPrefixHash(messages, storedCount);
    if (canAppend && storedCount == total) {
        return true;
    }

    const int baseCount = canAppend ? storedCount : 0;
    if (!canAppend) {
        // Compaction or a pruned transcript replaced the shape; the old
        // chunks cannot be extended.
        if (!deleteJournalStream(db, conversationId, stream, error)) {
            return false;
        }
    }

    const QJsonArray chunk = messagesToJson(messages.mid(baseCount));
    QSqlQuery insert(db);
    insert.prepare(u"INSERT INTO session_message_chunk "
                   "(conversation_id, stream, revision, base_count, message_count, "
                   "prefix_hash, payload) "
                   "VALUES (?, ?, ?, ?, ?, ?, ?)"_s);
    insert.addBindValue(conversationId);
    insert.addBindValue(stream);
    insert.addBindValue(canAppend ? revision + 1 : 1);
    insert.addBindValue(baseCount);
    insert.addBindValue(total);
    insert.addBindValue(streamPrefixHash(messages, total));
    insert.addBindValue(QString::fromUtf8(
        QJsonDocument(chunk).toJson(QJsonDocument::Compact)));
    if (!insert.exec()) {
        return failJournal(db, insert.lastError().text(), error);
    }
    return true;
}

static bool deleteMessageJournal(QSqlDatabase &db, const QString &conversationId,
                                 QString *error)
{
    QSqlQuery query(db);
    query.prepare(u"DELETE FROM session_message_chunk WHERE conversation_id = ?"_s);
    query.addBindValue(conversationId);
    if (!query.exec()) {
        return failJournal(db, query.lastError().text(), error);
    }
    return true;
}

static bool loadJournalStream(const QSqlDatabase &db, const QString &conversationId,
                              const QString &stream, QList<ChatMessage> *messages,
                              bool *found)
{
    if (found) {
        *found = false;
    }
    QSqlQuery query(db);
    query.prepare(u"SELECT payload FROM session_message_chunk "
                  "WHERE conversation_id = ? AND stream = ? "
                  "ORDER BY revision ASC"_s);
    query.addBindValue(conversationId);
    query.addBindValue(stream);
    if (!query.exec()) {
        return false;
    }
    while (query.next()) {
        const QJsonDocument document = QJsonDocument::fromJson(query.value(0).toByteArray());
        if (!document.isArray()) {
            return false;
        }
        if (found) {
            *found = true;
        }
        const QList<ChatMessage> chunk = messagesFromJson(document.array());
        for (const ChatMessage &message : chunk) {
            if (messages) {
                messages->append(message);
            }
        }
    }
    return true;
}

// The payload is the metadata and, for small or legacy sessions, the message
// lists. Large sessions reconstruct the lists from the journal.
static SessionStore::SessionData sessionDataFromStore(const QSqlDatabase &db,
                                                      const QString &conversationId)
{
    QSqlQuery query(db);
    query.prepare(u"SELECT payload FROM conversations WHERE id = ?"_s);
    query.addBindValue(conversationId);
    if (!query.exec()) {
        SessionStore::SessionData failed;
        failed.loadFailed = true;
        return failed;
    }
    if (!query.next()) {
        return {};
    }

    SessionStore::SessionData data =
        sessionDataFromJson(query.value(0).toByteArray());
    if (data.loadFailed || !data.messages.isEmpty()) {
        return data;
    }

    QList<ChatMessage> messages;
    bool found = false;
    if (!loadJournalStream(db, conversationId, kModelStream, &messages, &found)) {
        data.loadFailed = true;
        return data;
    }
    if (found) {
        data.messages = std::move(messages);
    }
    // The transcript is a separate stream because it survives compaction. It
    // can exist even when the model stream is empty, so load it independently.
    QList<ChatMessage> transcript;
    bool transcriptFound = false;
    if (!loadJournalStream(db, conversationId, kTranscriptStream, &transcript,
                           &transcriptFound)) {
        data.loadFailed = true;
        return data;
    }
    if (transcriptFound) {
        data.transcript = std::move(transcript);
    }
    return data;
}

static void repairBadConversationTitles(const QSqlDatabase &db)
{
    // Only titles are scanned up front. The full payload is fetched for the
    // (rare) rows whose title actually needs repair, instead of loading every
    // transcript at startup.
    QSqlQuery query(db);
    if (!query.exec(u"SELECT id, title FROM conversations"_s)) {
        return;
    }

    struct Row {
        QString id;
        QString title;
    };
    QList<Row> rows;
    while (query.next()) {
        Row row;
        row.id = query.value(0).toString();
        row.title = query.value(1).toString();
        if (isBadTitle(row.title)) {
            rows.append(row);
        }
    }

    for (const Row &row : rows) {
        const SessionStore::SessionData data = sessionDataFromStore(db, row.id);
        if (data.loadFailed) {
            continue;
        }
        const QString newTitle = generateTitleFromMessages(data.messages);
        if (newTitle.isEmpty() || isBadTitle(newTitle) || newTitle == row.title) {
            continue;
        }
        QSqlQuery update(db);
        update.prepare(u"UPDATE conversations SET title = ? WHERE id = ?"_s);
        update.addBindValue(newTitle);
        update.addBindValue(row.id);
        if (!update.exec()) {
            qWarning() << "KateAI: cannot repair conversation title" << row.id << update.lastError().text();
        }
    }
}

// --- session database ---------------------------------------------------

static QString databaseFilePath();

QString SessionStore::databasePath()
{
    return databaseFilePath();
}

static const QString ACTIVE_CONVERSATION_KEY = u"active_conversation"_s;
static const QString LEGACY_IMPORT_KEY = u"legacy_kconfig_imported"_s;
static const QString SCHEMA_VERSION_KEY = u"schema_version"_s;

// Incremented whenever a statement below changes the on-disk shape. The
// migration step for each version lives in migrateSchema().
static constexpr int CURRENT_SCHEMA_VERSION = 2;

// Guards the database handle and every read-modify-write sequence below.
// Recursive because the public helpers call each other (save() -> saveConversation(),
// clear() -> deleteConversation(), ...).
static QRecursiveMutex &storeMutex()
{
    static QRecursiveMutex mutex;
    return mutex;
}

static QString databaseFilePath()
{
    const QByteArray overridePath = qgetenv("KATEAI_SESSION_DB");
    if (!overridePath.isEmpty()) {
        return QString::fromLocal8Bit(overridePath);
    }

    QString dataDir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (dataDir.isEmpty()) {
        dataDir = QDir::home().filePath(u".local/share"_s);
    }
    return dataDir + u"/kateai/sessions.sqlite"_s;
}

// `PRAGMA quick_check` walks the b-trees without the full integrity-check
// cost. It catches the damage that makes a SQLite file unusable (truncated
// pages, a broken freelist, an unreadable schema), which otherwise surfaced
// only as "no history" on every start.
static bool databaseIsHealthy(const QSqlDatabase &db, QString *detail)
{
    QSqlQuery check(db);
    if (!check.exec(u"PRAGMA quick_check"_s)) {
        if (detail) {
            *detail = check.lastError().text();
        }
        return false;
    }
    QStringList rows;
    while (check.next()) {
        rows.append(check.value(0).toString());
    }
    if (rows.size() == 1 && rows.first().compare(u"ok"_s, Qt::CaseInsensitive) == 0) {
        return true;
    }
    if (detail) {
        *detail = rows.join(u"; "_s);
    }
    // A successful quick_check always reports one row, "ok". No rows means the
    // check did not actually run, which is not evidence of a healthy database.
    return false;
}

// Moves an unreadable database out of the way instead of deleting it. The
// data may still be recoverable with sqlite3, and the user deserves the
// chance; the application starts with an empty history rather than failing
// forever.
static void quarantineDatabase(const QString &path)
{
    if (!QFileInfo::exists(path)) {
        return;
    }
    const QString suffix = QDateTime::currentDateTimeUtc().toString(u"yyyyMMdd-hhmmss"_s);
    const QString target = path + u".corrupt-"_s + suffix;
    bool moved = QFile::rename(path, target);
    if (!moved) {
        // Cross-device rename is not expected (same directory), but a
        // read-only file can still refuse. Copy then remove as a fallback.
        moved = QFile::copy(path, target) && QFile::remove(path);
    }
    if (moved) {
        // Move the WAL/SHM sidecars next to the quarantined copy instead of
        // deleting them. In WAL mode the newest committed transactions often
        // live only in the -wal file, so deleting it discards the very history
        // the quarantine is meant to preserve.
        for (const QByteArray &suffix : {QByteArrayLiteral("-wal"), QByteArrayLiteral("-shm")}) {
            const QString sidecar = path + QLatin1String(suffix);
            if (QFileInfo::exists(sidecar)) {
                const QString sidecarTarget = target + QLatin1String(suffix);
                if (!QFile::rename(sidecar, sidecarTarget)) {
                    QFile::copy(sidecar, sidecarTarget);
                    QFile::remove(sidecar);
                }
            }
        }
        qWarning() << "KateAI: the session database was unreadable; moved it to" << target;
    } else {
        qWarning() << "KateAI: could not move the unreadable session database" << path;
    }
}

// WAL keeps readers from blocking on a write, which is what makes restoring the
// last session fast even while a request is streaming in.
static bool applySchema(QSqlDatabase &db)
{
    QSqlQuery pragmas(db);
    // FULL makes a committed conversation durable across a power loss. The
    // store writes a few times per turn, not on a hot path, so the extra
    // fsync is worth it. The earlier NORMAL setting could lose the last
    // transaction after an unclean shutdown, which looked like messages
    // vanishing from the transcript.
    pragmas.exec(u"PRAGMA journal_mode=WAL"_s);
    pragmas.exec(u"PRAGMA synchronous=FULL"_s);
    pragmas.exec(u"PRAGMA busy_timeout=5000"_s);
    pragmas.exec(u"PRAGMA foreign_keys=ON"_s);
    // One connection per thread, each with SQLite's ~2 MiB default page
    // cache. The store reads and writes a single conversation at a time, so a
    // 1 MiB cache is ample and keeps the editor's resident set lower.
    pragmas.exec(u"PRAGMA cache_size=-1024"_s);

    static const char *const statements[] = {
        "CREATE TABLE IF NOT EXISTS meta ("
        "key TEXT PRIMARY KEY,"
        "value TEXT NOT NULL)",

        // The payload holds the full SessionData; the remaining columns mirror the
        // metadata the history menu needs so listing conversations never reads it.
        "CREATE TABLE IF NOT EXISTS conversations ("
        "id TEXT PRIMARY KEY,"
        "title TEXT NOT NULL DEFAULT '',"
        "created_at INTEGER NOT NULL DEFAULT 0,"
        "updated_at INTEGER NOT NULL DEFAULT 0,"
        "message_count INTEGER NOT NULL DEFAULT 0,"
        "version INTEGER NOT NULL DEFAULT 0,"
        "payload BLOB NOT NULL)",

        "CREATE INDEX IF NOT EXISTS conversations_updated_at ON conversations (updated_at DESC)",

        // Large sessions append message chunks instead of rewriting the whole
        // payload. `base_count` is the number of messages already covered by
        // earlier revisions; `prefix_hash` lets the next save detect whether
        // the stored prefix is still the prefix of the current list.
        "CREATE TABLE IF NOT EXISTS session_message_chunk ("
        "conversation_id TEXT NOT NULL,"
        "stream TEXT NOT NULL,"
        "revision INTEGER NOT NULL,"
        "base_count INTEGER NOT NULL,"
        "message_count INTEGER NOT NULL,"
        "prefix_hash TEXT NOT NULL,"
        "payload TEXT NOT NULL,"
        "PRIMARY KEY (conversation_id, stream, revision))",
    };

    for (const char *statement : statements) {
        QSqlQuery query(db);
        if (!query.exec(QString::fromLatin1(statement))) {
            qWarning() << "KateAI: cannot create the session database schema:" << query.lastError().text();
            return false;
        }
    }

    // Versioned migration. Version 1 is the initial schema; later versions add
    // their statements here and bump CURRENT_SCHEMA_VERSION. A database from a
    // newer KateAI is left untouched (only a warning is logged) so a downgrade
    // cannot corrupt data it does not understand.
    QSqlQuery readVersion(db);
    readVersion.prepare(u"SELECT value FROM meta WHERE key = ?"_s);
    readVersion.addBindValue(SCHEMA_VERSION_KEY);
    int storedVersion = 0;
    if (readVersion.exec() && readVersion.next()) {
        storedVersion = readVersion.value(0).toInt();
    }
    if (storedVersion > CURRENT_SCHEMA_VERSION) {
        qWarning() << "KateAI: the session database schema is newer than this build"
                   << storedVersion << ">" << CURRENT_SCHEMA_VERSION << "- leaving it unchanged";
        return true;
    }
    if (storedVersion < CURRENT_SCHEMA_VERSION) {
        QSqlQuery writeVersion(db);
        writeVersion.prepare(u"INSERT INTO meta (key, value) VALUES (?, ?) "
                             "ON CONFLICT(key) DO UPDATE SET value = excluded.value"_s);
        writeVersion.addBindValue(SCHEMA_VERSION_KEY);
        writeVersion.addBindValue(QString::number(CURRENT_SCHEMA_VERSION));
        if (!writeVersion.exec()) {
            qWarning() << "KateAI: cannot record the session schema version:"
                       << writeVersion.lastError().text();
            return false;
        }
    }

    return true;
}

// Reads the pre-database (KConfig) history into the given connection.
static void importLegacyConversations(QSqlDatabase db);

// Opens (once per thread) the database backing the session store. Returns an
// invalid handle and sets *ok to false when the store is unavailable; callers
// then degrade to "no history" instead of losing the session.

// Cache of the per-thread connection names, guarded by storeMutex(). It is a
// Q_GLOBAL_STATIC rather than a function-local static: a QThread::finished
// handler erases the entry of a dying thread, and that handler can also run
// for the main thread during static teardown, after plain function-local
// statics have been destroyed. The null return of a destroyed global static
// keeps that path safe instead of touching freed memory.
using ThreadConnectionNames = QHash<QThread *, QString>;
Q_GLOBAL_STATIC(ThreadConnectionNames, connectionNames)

static QSqlDatabase openStore(bool *ok)
{
    *ok = false;

    if (!QSqlDatabase::isDriverAvailable(u"QSQLITE"_s)) {
        qWarning() << "KateAI: the QSQLITE driver is missing, session history is unavailable.";
        return {};
    }

    QThread *thread = QThread::currentThread();

    auto *names = connectionNames();
    if (names) {
        const auto cached = names->constFind(thread);
        if (cached != names->constEnd()) {
            QSqlDatabase db = QSqlDatabase::database(cached.value(), false);
            if (db.isValid() && db.isOpen()) {
                *ok = true;
                return db;
            }
            names->erase(cached);
        }
    }

    const QString path = databaseFilePath();
    const QString directory = QFileInfo(path).absolutePath();
    if (!QDir().mkpath(directory)) {
        qWarning() << "KateAI: cannot create the session database directory:" << directory;
    }
    // Transcripts contain source code and whatever the agent saw. Keep them
    // owner-only instead of inheriting the umask (usually 0644).
    QFile::setPermissions(directory, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

    // A thread that ends frees its address, and a new thread can get the same
    // one. A counter keeps the connection names unique, and the connection is
    // closed when the thread ends.
    static quint64 connectionCounter = 0;
    const QString connectionName = u"kateai_sessions_%1_%2"_s
                                       .arg(reinterpret_cast<quintptr>(thread))
                                       .arg(++connectionCounter);
    QString error;

    // Open, verify and, when the file is damaged, quarantine it and start over
    // once. Without this a single bad page made every later start report "no
    // history" while the file sat there blocking the store.
    for (int attempt = 0; attempt < 2; ++attempt) {
        error.clear();
        bool corrupt = false;
        {
            // The handle must be destroyed before removeDatabase() runs.
            QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, connectionName);
            db.setDatabaseName(path);
            if (!db.open()) {
                error = db.lastError().text();
            } else {
                // Wait for a competing writer before probing. Without this a
                // second Kate process could make quick_check fail with "busy"
                // and, before the fix, get the healthy database quarantined.
                QSqlQuery timeout(db);
                timeout.exec(u"PRAGMA busy_timeout=5000"_s);

                QString damage;
                if (!databaseIsHealthy(db, &damage)) {
                    qWarning() << "KateAI: session database failed its integrity check:"
                               << (damage.isEmpty() ? QStringLiteral("unknown damage") : damage);
                    // Contention is transient and must never move the file.
                    corrupt = !damage.contains(u"locked"_s, Qt::CaseInsensitive)
                        && !damage.contains(u"busy"_s, Qt::CaseInsensitive);
                    db.close();
                    error = u"integrity check failed"_s;
                } else if (!applySchema(db)) {
                    // A schema failure can be a permission or lock problem;
                    // only a demonstrably damaged file is quarantined.
                    error = u"cannot create the schema"_s;
                    db.close();
                }
            }
        }

        if (error.isEmpty()) {
            break;
        }

        QSqlDatabase::removeDatabase(connectionName);
        if (attempt == 0 && corrupt) {
            quarantineDatabase(path);
            continue;
        }
        qWarning() << "KateAI: cannot open the session database" << path << error;
        return {};
    }

    QSqlDatabase db = QSqlDatabase::database(connectionName, true);
    // SQLite creates the main file (and its WAL sidecars) with the process
    // umask. Tighten them now that they exist.
    const QStringList sessionFiles{path, path + u"-wal"_s, path + u"-shm"_s};
    for (const QString &file : sessionFiles) {
        if (QFileInfo::exists(file)) {
            QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        }
    }
    importLegacyConversations(db);
    repairBadConversationTitles(db);

    // The connection belongs to the thread that opened it. When the thread
    // ends, close and remove the connection directly on QThread::finished
    // without cross-thread parenting a helper QObject onto `thread`.
    QObject::connect(thread, &QThread::finished, thread, [thread, connectionName]() {
        {
            QSqlDatabase connection = QSqlDatabase::database(connectionName, false);
            if (connection.isValid()) {
                connection.close();
            }
        }
        QSqlDatabase::removeDatabase(connectionName);
        // The thread's address can be reused by a later thread: drop the
        // stale cache entry so nobody inherits a removed connection, and so
        // the cache cannot grow without bound. The guard also covers a
        // finished() that fires for the main thread during static teardown,
        // where the global static has already been destroyed.
        if (auto *names = connectionNames()) {
            QMutexLocker locker(&storeMutex());
            names->remove(thread);
        }
    }, Qt::DirectConnection);

    if (names) {
        names->insert(thread, connectionName);
    }
    *ok = true;
    return db;
}

static QString readMeta(const QSqlDatabase &db, const QString &key)
{
    QSqlQuery query(db);
    query.prepare(u"SELECT value FROM meta WHERE key = ?"_s);
    query.addBindValue(key);
    if (!query.exec() || !query.next()) {
        return QString();
    }
    return query.value(0).toString();
}

static void clearMeta(QSqlDatabase db, const QString &key);

static void writeMeta(QSqlDatabase db, const QString &key, const QString &value)
{
    // Empty means clear: callers previously had to remember clearMeta, and
    // saveConversation worked around with a double readMeta query.
    if (value.isEmpty()) {
        clearMeta(db, key);
        return;
    }
    QSqlQuery query(db);
    query.prepare(u"INSERT INTO meta (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value"_s);
    query.addBindValue(key);
    query.addBindValue(value);
    if (!query.exec()) {
        qWarning() << "KateAI: cannot store" << key << "in the session database:" << query.lastError().text();
    }
}

static void clearMeta(QSqlDatabase db, const QString &key)
{
    QSqlQuery query(db);
    query.prepare(u"DELETE FROM meta WHERE key = ?"_s);
    query.addBindValue(key);
    if (!query.exec()) {
        qWarning() << "KateAI: cannot clear" << key << "in the session database:" << query.lastError().text();
    }
}

// A session is saved several times per turn, often within the same millisecond.
// Strictly increasing timestamps keep "most recent first" ordering stable.
static qint64 nextTimestamp()
{
    static qint64 lastIssued = 0; // guarded by storeMutex()
    lastIssued = qMax(QDateTime::currentMSecsSinceEpoch(), lastIssued + 1);
    return lastIssued;
}

static bool conversationExists(const QSqlDatabase &db, const QString &conversationId)
{
    QSqlQuery query(db);
    query.prepare(u"SELECT 1 FROM conversations WHERE id = ?"_s);
    query.addBindValue(conversationId);
    return query.exec() && query.next();
}

// --- one-time import of the legacy KConfig history -----------------------

static const QString LEGACY_LIST_GROUP = u"KateAIConversations"_s;
static const QString LEGACY_CONVERSATION_GROUP_PREFIX = u"KateAIConversation_"_s;
static const QString LEGACY_LIST_ENTRY_PREFIX = u"conv_"_s;
static const QString LEGACY_ACTIVE_ENTRY = u"ActiveConversation"_s;

static SessionStore::SessionData legacyConversationData(const QString &id)
{
    SessionStore::SessionData data;
    const KConfigGroup g(KSharedConfig::openConfig(), LEGACY_CONVERSATION_GROUP_PREFIX + id);

    data.version = g.readEntry(u"Version"_s, 1);

    const QByteArray messagesData = g.readEntry(u"Messages"_s, QByteArray());
    if (!messagesData.isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(messagesData);
        if (!doc.isNull() && doc.isArray()) {
            data.messages = messagesFromJson(doc.array());
        }
    }

    data.currentThinking = g.readEntry(u"CurrentThinking"_s, QString());
    const QByteArray planData = g.readEntry(u"CurrentPlan"_s, QByteArray());
    if (!planData.isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(planData);
        if (!doc.isNull() && doc.isArray()) {
            data.currentPlan = doc.array();
        }
    }
    data.planShown = g.readEntry(u"PlanShown"_s, false);
    data.currentAssistant = g.readEntry(u"CurrentAssistant"_s, QString());
    data.stateEpoch = g.readEntry(u"StateEpoch"_s, quint64(0));

    const QByteArray actionSigsData = g.readEntry(u"ActionSignatures"_s, QByteArray());
    if (!actionSigsData.isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(actionSigsData);
        if (!doc.isNull() && doc.isArray()) {
            data.actionSignatures = stringListFromJson(doc.array());
        }
    }

    const QByteArray actionCountsData = g.readEntry(u"ActionRepeatCounts"_s, QByteArray());
    if (!actionCountsData.isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(actionCountsData);
        if (!doc.isNull() && doc.isObject()) {
            data.actionRepeatCounts = hashFromJson(doc.object());
        }
    }

    const QByteArray changedPathsData = g.readEntry(u"ChangedPaths"_s, QByteArray());
    if (!changedPathsData.isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(changedPathsData);
        if (!doc.isNull() && doc.isArray()) {
            data.changedPaths = stringListFromJson(doc.array());
        }
    }

    data.changesNeedVerification = g.readEntry(u"ChangesNeedVerification"_s, false);
    data.verificationAttempted = g.readEntry(u"VerificationAttempted"_s, false);
    data.verificationPromptCount = g.readEntry(u"VerificationPromptCount"_s, 0);
    data.modelRequests = g.readEntry(u"ModelRequests"_s, 0);
    data.toolCalls = g.readEntry(u"ToolCalls"_s, 0);

    if (data.version < SessionStore::CURRENT_VERSION) {
        data.version = SessionStore::CURRENT_VERSION;
    }

    return data;
}

// Releases before this version stored the history as KConfig groups. Importing
// them once keeps existing conversations reachable after the upgrade; the legacy
// entries are only dropped once every conversation is readable from the database.
static void importLegacyConversations(QSqlDatabase db)
{
    // The import runs once per process. The flag in the database only stops
    // a second import in a later session; two threads that open a connection
    // at the same time would both pass that check and import at the same
    // time.
    static std::atomic_bool importStarted{false};
    bool expected = false;
    if (!importStarted.compare_exchange_strong(expected, true)) {
        return;
    }
    if (!readMeta(db, LEGACY_IMPORT_KEY).isEmpty()) {
        return;
    }

    KSharedConfig::Ptr config = KSharedConfig::openConfig();
    KConfigGroup listGroup(config, LEGACY_LIST_GROUP);

    QStringList conversationIds;
    for (const QString &key : listGroup.keyList()) {
        if (key.startsWith(LEGACY_LIST_ENTRY_PREFIX)) {
            conversationIds.append(key.mid(LEGACY_LIST_ENTRY_PREFIX.size()));
        }
    }
    const QString activeId = listGroup.readEntry(LEGACY_ACTIVE_ENTRY, QString());

    if (conversationIds.isEmpty()) {
        writeMeta(db, LEGACY_IMPORT_KEY, u"1"_s);
        return;
    }

    if (!db.transaction()) {
        qWarning() << "KateAI: cannot start the session history import:" << db.lastError().text();
        return;
    }

    const qint64 now = nextTimestamp();
    bool complete = true;

    for (int index = 0; index < conversationIds.size(); ++index) {
        const QString &id = conversationIds.at(index);
        const SessionStore::SessionData data = legacyConversationData(id);
        const KConfigGroup convGroup(config, LEGACY_CONVERSATION_GROUP_PREFIX + id);
        const QDateTime createdAt = QDateTime::fromString(convGroup.readEntry(u"CreatedAt"_s, QString()), Qt::ISODate);
        const QDateTime updatedAt = QDateTime::fromString(convGroup.readEntry(u"UpdatedAt"_s, QString()), Qt::ISODate);

        QSqlQuery insert(db);
        insert.prepare(u"INSERT OR IGNORE INTO conversations (id, title, created_at, updated_at, message_count, version, payload) VALUES (?, ?, ?, ?, ?, ?, ?)"_s);
        insert.addBindValue(id);
        insert.addBindValue(convGroup.readEntry(u"Title"_s, generateTitleFromMessages(data.messages)));
        // Legacy entries without a timestamp must still sort deterministically.
        // Giving every imported conversation the same "now" made the history
        // order arbitrary.
        const qint64 fallbackTime = now - (conversationIds.size() - index);
        insert.addBindValue(createdAt.isValid() ? createdAt.toMSecsSinceEpoch() : fallbackTime);
        insert.addBindValue(updatedAt.isValid() ? updatedAt.toMSecsSinceEpoch() : fallbackTime);
        insert.addBindValue(data.messages.size());
        insert.addBindValue(SessionStore::CURRENT_VERSION);
        insert.addBindValue(sessionDataToJson(data));

        if (!insert.exec()) {
            qWarning() << "KateAI: cannot import conversation" << id << insert.lastError().text();
            complete = false;
            break;
        }

        if (id == activeId && conversationExists(db, id)) {
            writeMeta(db, ACTIVE_CONVERSATION_KEY, id);
        }
    }

    if (complete) {
        for (const QString &id : conversationIds) {
            if (!conversationExists(db, id)) {
                complete = false;
                break;
            }
        }
    }

    if (!complete) {
        db.rollback();
        return; // Keep the legacy entries, the next start retries the import.
    }

    if (!db.commit()) {
        qWarning() << "KateAI: cannot commit the session history import:" << db.lastError().text();
        db.rollback();
        return;
    }

    for (const QString &id : conversationIds) {
        KConfigGroup(config, LEGACY_CONVERSATION_GROUP_PREFIX + id).deleteGroup();
    }
    listGroup.deleteGroup();
    config->sync();

    writeMeta(db, LEGACY_IMPORT_KEY, u"1"_s);
}

SessionStore::SessionData SessionStore::load()
{
    // Load the active conversation
    const QString activeId = getActiveConversationId();
    if (!activeId.isEmpty()) {
        const SessionData activeData = loadConversation(activeId);
        if (!activeData.messages.isEmpty()) {
            return activeData;
        }
    }

    // The active pointer can refer to a new, not-yet-saved chat (or a row that
    // was lost before its transaction completed). Resume the newest persisted
    // conversation instead of presenting an empty transcript while history is
    // still available.
    const QList<ConversationInfo> latest = listConversations(1);
    if (!latest.isEmpty()) {
        setActiveConversation(latest.first().id);
        return loadConversation(latest.first().id);
    }

    return SessionData();
}

void SessionStore::save(const SessionData &data, int maxConversations)
{
    const QString activeId = getActiveConversationId();
    if (!activeId.isEmpty()) {
        saveConversation(activeId, data, QString(), maxConversations);
    } else {
        // Create a new conversation if none active
        const QString newId = createNewConversation();
        saveConversation(newId, data, QString(), maxConversations);
    }
}

void SessionStore::clear()
{
    const QString activeId = getActiveConversationId();
    if (!activeId.isEmpty()) {
        deleteConversation(activeId);
    }
}

QList<SessionStore::ConversationInfo> SessionStore::listConversations(int maxConversations)
{
    QList<ConversationInfo> conversations;

    QMutexLocker locker(&storeMutex());
    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return conversations;
    }

    const QString activeId = readMeta(db, ACTIVE_CONVERSATION_KEY);

    // A LIMIT placeholder cannot be left unbound, so build the query for the
    // requested bound (0 means "no limit").
    QSqlQuery query(db);
    if (maxConversations > 0) {
        query.prepare(u"SELECT id, title, created_at, updated_at, message_count FROM conversations ORDER BY updated_at DESC LIMIT ?"_s);
        query.addBindValue(maxConversations);
    } else {
        query.prepare(u"SELECT id, title, created_at, updated_at, message_count FROM conversations ORDER BY updated_at DESC"_s);
    }
    if (!query.exec()) {
        qWarning() << "KateAI: cannot list conversations:" << query.lastError().text();
        return conversations;
    }

    while (query.next()) {
        ConversationInfo info;
        info.id = query.value(0).toString();
        info.title = query.value(1).toString();
        info.createdAt = QDateTime::fromMSecsSinceEpoch(query.value(2).toLongLong());
        info.updatedAt = QDateTime::fromMSecsSinceEpoch(query.value(3).toLongLong());
        info.messageCount = query.value(4).toInt();
        info.isActive = (info.id == activeId);

        // Repair any title that still carries a compaction marker so the history
        // list never shows "earlier conversation was compacted...".
        if (isBadTitle(info.title)) {
            // Payload is only fetched for the rare bad title, not for every
            // row in the history.
            QSqlQuery payloadQuery(db);
            payloadQuery.prepare(u"SELECT payload FROM conversations WHERE id = ?"_s);
            payloadQuery.addBindValue(info.id);
            SessionStore::SessionData data;
            if (payloadQuery.exec() && payloadQuery.next()) {
                data = sessionDataFromJson(payloadQuery.value(0).toByteArray());
            }
            const QString repaired = generateTitleFromMessages(data.messages);
            if (!repaired.isEmpty() && !isBadTitle(repaired)) {
                info.title = repaired;
                QSqlQuery upd(db);
                upd.prepare(u"UPDATE conversations SET title = ? WHERE id = ?"_s);
                upd.addBindValue(repaired);
                upd.addBindValue(info.id);
                upd.exec();
            }
        }

        conversations.append(info);
    }

    return conversations;
}

QString SessionStore::conversationTitle(const QString &conversationId)
{
    if (conversationId.isEmpty()) {
        return QString();
    }
    QMutexLocker locker(&storeMutex());

    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return QString();
    }

    QSqlQuery query(db);
    query.prepare(u"SELECT title FROM conversations WHERE id = ?"_s);
    query.addBindValue(conversationId);
    if (!query.exec() || !query.next()) {
        return QString();
    }
    QString title = query.value(0).toString();
    if (isBadTitle(title)) {
        // Only a bad title needs the message list (payload or journal).
        const SessionStore::SessionData data = sessionDataFromStore(db, conversationId);
        const QString repaired = generateTitleFromMessages(data.messages);
        if (!repaired.isEmpty() && !isBadTitle(repaired)) {
            title = repaired;
            QSqlQuery upd(db);
            upd.prepare(u"UPDATE conversations SET title = ? WHERE id = ?"_s);
            upd.addBindValue(repaired);
            upd.addBindValue(conversationId);
            upd.exec();
        }
    }
    return title;
}

SessionStore::SessionData SessionStore::loadConversation(const QString &conversationId)
{
    QMutexLocker locker(&storeMutex());

    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return SessionData();
    }

    return sessionDataFromStore(db, conversationId);
}

bool SessionStore::saveConversation(const QString &conversationId, const SessionData &data, const QString &title, int maxConversations)
{
    if (conversationId.isEmpty()) {
        qWarning() << "KateAI: refusing to save a conversation with an empty ID";
        return false;
    }

    QMutexLocker locker(&storeMutex());

    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return false;
    }

    // Generate title if not provided
    const QString convTitle = title.isEmpty() ? generateTitleFromMessages(data.messages) : title;
    const qint64 now = nextTimestamp();

    if (!db.transaction()) {
        qWarning() << "KateAI: cannot save conversation" << conversationId << db.lastError().text();
        return false;
    }

    bool stored = false;
    // Whether the conversation is new. The caller uses it to know if the
    // number of stored conversations grew.
    const bool isNew = !conversationExists(db, conversationId);

    // A large session stores its message lists in the journal so an autosave
    // appends only the new tail. Small sessions keep the historical
    // single-payload format.
    const bool useJournal =
        data.messages.size() + data.transcript.size() >= kJournalThresholdMessages;
    const QByteArray payload = sessionDataToJson(data, !useJournal);

    QString convTitleToUse = convTitle;
    if (!isNew && title.isEmpty()) {
        // Preserve existing title when updating (e.g. after context compaction)
        // so titles don't get lost or regenerated from compacted messages.
        // A previously stored bad/compacted title is treated as missing and
        // regenerated from the (possibly compacted) messages instead of being
        // kept forever.
        QSqlQuery getTitle(db);
        getTitle.prepare(u"SELECT title FROM conversations WHERE id = ?"_s);
        getTitle.addBindValue(conversationId);
        if (getTitle.exec() && getTitle.next()) {
            const QString existingTitle = getTitle.value(0).toString();
            if (!existingTitle.isEmpty() && !isBadTitle(existingTitle)) {
                convTitleToUse = existingTitle;
            } else {
                convTitleToUse = generateTitleFromMessages(data.messages);
            }
        } else {
            convTitleToUse = generateTitleFromMessages(data.messages);
        }
    } else if (isNew && title.isEmpty()) {
        convTitleToUse = generateTitleFromMessages(data.messages);
    } else if (!title.isEmpty()) {
        convTitleToUse = title;
    }

    if (!isNew) {
        QSqlQuery update(db);
        update.prepare(u"UPDATE conversations SET title = ?, updated_at = ?, message_count = ?, version = ?, payload = ? WHERE id = ?"_s);
        update.addBindValue(convTitleToUse);
        update.addBindValue(now);
        update.addBindValue(data.messages.size());
        update.addBindValue(CURRENT_VERSION);
        update.addBindValue(payload);
        update.addBindValue(conversationId);
        stored = update.exec();
        if (stored) {
            const int affected = update.numRowsAffected();
            // The row was pruned by another process between isNew and the
            // UPDATE. An UPDATE that affects no rows is not a save.
            if (affected == 0) {
                db.rollback();
                return saveConversation(conversationId, data, title, maxConversations);
            }
        }
        if (!stored) {
            qWarning() << "KateAI: cannot update conversation" << conversationId << update.lastError().text();
        }
    } else {
        QSqlQuery insert(db);
        insert.prepare(u"INSERT INTO conversations (id, title, created_at, updated_at, message_count, version, payload) VALUES (?, ?, ?, ?, ?, ?, ?)"_s);
        insert.addBindValue(conversationId);
        insert.addBindValue(convTitle);
        insert.addBindValue(now);
        insert.addBindValue(now);
        insert.addBindValue(data.messages.size());
        insert.addBindValue(CURRENT_VERSION);
        insert.addBindValue(payload);
        stored = insert.exec();
        if (!stored) {
            qWarning() << "KateAI: cannot store conversation" << conversationId << insert.lastError().text();
        }
    }

    if (stored) {
        QString journalError;
        const bool journalOk = useJournal
            ? (writeJournalStream(db, conversationId, kModelStream, data.messages,
                                  &journalError)
               && writeJournalStream(db, conversationId, kTranscriptStream,
                                     data.transcript, &journalError))
            : deleteMessageJournal(db, conversationId, &journalError);
        if (!journalOk) {
            stored = false;
            qWarning() << "KateAI: cannot update the session journal"
                       << conversationId << journalError;
        }
    }

    if (stored) {
        // Keep the restore pointer in the same transaction as the transcript.
        // A crash must not leave SQLite pointing at an unpersisted blank chat.
        // Only the conversation the user is actually in may become the active
        // one: saving any conversation would otherwise switch the pointer
        // away from the chat the user is reading.
        if (readMeta(db, ACTIVE_CONVERSATION_KEY).isEmpty() || readMeta(db, ACTIVE_CONVERSATION_KEY) == conversationId) {
            writeMeta(db, ACTIVE_CONVERSATION_KEY, conversationId);
        }
    }

    if (!stored || !db.commit()) {
        db.rollback();
        qWarning() << "KateAI: cannot commit conversation" << conversationId << db.lastError().text();
        return false;
    }

    // Pruning is only needed when a conversation was added. Running the
    // DELETE subquery on every autosave of an existing thread was wasted
    // work in long sessions.
    if (isNew) {
        pruneOldConversations(maxConversations);
    }
    return isNew;
}

void SessionStore::deleteConversation(const QString &conversationId)
{
    QMutexLocker locker(&storeMutex());

    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return;
    }
    // Read the payload before the row disappears: it names the isolated
    // worktrees that must not outlive the conversation. Only the workspace and
    // sub-agent records are decoded, not the transcript.
    ConversationCleanup cleanup;
    {
        QSqlQuery payloadQuery(db);
        payloadQuery.prepare(u"SELECT payload FROM conversations WHERE id = ?"_s);
        payloadQuery.addBindValue(conversationId);
        if (payloadQuery.exec() && payloadQuery.next()) {
            cleanup = cleanupInfoFromPayload(payloadQuery.value(0).toByteArray());
        }
    }

    if (!db.transaction()) {
        qWarning() << "KateAI: cannot delete conversation" << conversationId << db.lastError().text();
        return;
    }

    QSqlQuery query(db);
    query.prepare(u"DELETE FROM conversations WHERE id = ?"_s);
    query.addBindValue(conversationId);
    if (!query.exec()) {
        db.rollback();
        qWarning() << "KateAI: cannot delete conversation" << conversationId << query.lastError().text();
        return;
    }

    QSqlQuery journal(db);
    journal.prepare(u"DELETE FROM session_message_chunk WHERE conversation_id = ?"_s);
    journal.addBindValue(conversationId);
    if (!journal.exec()) {
        db.rollback();
        qWarning() << "KateAI: cannot delete the message journal" << conversationId
                   << journal.lastError().text();
        return;
    }

    // If this was the active conversation, clear active
    if (readMeta(db, ACTIVE_CONVERSATION_KEY) == conversationId) {
        clearMeta(db, ACTIVE_CONVERSATION_KEY);
    }

    if (!db.commit()) {
        qWarning() << "KateAI: cannot commit the deletion of conversation" << conversationId << db.lastError().text();
        db.rollback();
        return;
    }
    // The event log is part of the same history. Removing the payload without
    // it would leave replayable turns for a conversation that no longer
    // exists.
    EventStore events;
    events.removeConversation(conversationId);
    removeSidechains(conversationId);
    removeSubagentWorktrees(cleanup.workspace, cleanup.subagents);
}

QString SessionStore::createNewConversation()
{
    const QString newId = generateConversationId();

    // Only set this ID as active — do NOT save an empty conversation record yet.
    // The conversation will be registered in the list the first time
    // saveConversation() is called with real messages, preventing ghost entries
    // from appearing in the history menu.
    setActiveConversation(newId);

    return newId;
}

QString SessionStore::forkConversation(const QString &sourceId, const QString &title)
{
    if (sourceId.isEmpty()) {
        return {};
    }
    SessionData data = loadConversation(sourceId);
    if (data.loadFailed) {
        return {};
    }
    const QString newId = generateConversationId();
    data.parentConversationId = sourceId;
    // An agent-side session belongs to the source thread. A fork starts its
    // own ACP session instead of resuming (and contaminating) the original.
    data.acpSessionId.clear();
    // Worktree records point at paths and patch files owned by the source
    // conversation. Copying them would let either branch discard the other's
    // worktree, so the fork keeps the transcript but not the pending patches.
    data.subagents = QJsonArray();
    QString forkTitle = title.trimmed();
    if (forkTitle.isEmpty()) {
        const QString sourceTitle = conversationTitle(sourceId);
        forkTitle = sourceTitle.isEmpty() ? i18n("Forked conversation")
                                          : i18n("%1 (fork)", sourceTitle);
    }
    if (!saveConversation(newId, data, forkTitle)) {
        return {};
    }
    // Copy the replayable prefix by value. A failure here does not invalidate
    // the transcript fork; the payload is the fast-load path.
    EventStore events;
    QString eventError;
    if (!events.copyConversation(sourceId, newId, -1, &eventError) && !eventError.isEmpty()) {
        qWarning() << "KateAI: could not copy the event log into the fork:" << eventError;
    }
    setActiveConversation(newId);
    return newId;
}

void SessionStore::setActiveConversation(const QString &conversationId)
{
    QMutexLocker locker(&storeMutex());

    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return;
    }

    if (conversationId.isEmpty()) {
        clearMeta(db, ACTIVE_CONVERSATION_KEY);
        return;
    }

    writeMeta(db, ACTIVE_CONVERSATION_KEY, conversationId);
}

QString SessionStore::getActiveConversationId()
{
    QMutexLocker locker(&storeMutex());

    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return QString();
    }

    return readMeta(db, ACTIVE_CONVERSATION_KEY);
}

void SessionStore::pruneOldConversations(int maxConversations)
{
    if (maxConversations <= 0) {
        return; // Unlimited
    }

    QMutexLocker locker(&storeMutex());

    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return;
    }

    // Delete the oldest conversations beyond the limit. The active
    // conversation is kept: pruning it would leave the restore pointer
    // naming a row that no longer exists, and the app would silently fall
    // back to another conversation on the next start.
    QStringList victims;
    {
        QSqlQuery query(db);
        query.prepare(u"SELECT id FROM conversations WHERE id NOT IN "
                      u"(SELECT id FROM conversations ORDER BY updated_at DESC LIMIT ?) "
                      u"AND id IS NOT (SELECT value FROM meta WHERE key = ?)"_s);
        query.addBindValue(maxConversations);
        query.addBindValue(ACTIVE_CONVERSATION_KEY);
        if (!query.exec()) {
            qWarning() << "KateAI: cannot prune old conversations:" << query.lastError().text();
            return;
        }
        while (query.next()) {
            victims.append(query.value(0).toString());
        }
    }
    // deleteConversation() also removes each conversation's sidechains,
    // worktrees and event rows; the old bulk DELETE leaked all three.
    for (const QString &id : victims) {
        deleteConversation(id);
    }
    EventStore events;
    events.pruneOrphans();
}

void SessionStore::clearAllConversations()
{
    QMutexLocker locker(&storeMutex());

    bool ok = false;
    QSqlDatabase db = openStore(&ok);
    if (!ok) {
        return;
    }

    if (!db.transaction()) {
        qWarning() << "KateAI: cannot clear the conversation history:" << db.lastError().text();
        return;
    }

    // Read the payloads inside the same transaction as the delete: a
    // concurrent window must not add a conversation between the SELECT and
    // the DELETE and leave its worktree unreachable.
    QStringList conversationIds;
    QList<ConversationCleanup> removed;
    {
        QSqlQuery read(db);
        if (!read.exec(u"SELECT id, payload FROM conversations"_s)) {
            db.rollback();
            qWarning() << "KateAI: cannot read the conversation history:" << read.lastError().text();
            return;
        }
        while (read.next()) {
            conversationIds.append(read.value(0).toString());
            removed.append(cleanupInfoFromPayload(read.value(1).toByteArray()));
        }
    }

    QSqlQuery query(db);
    if (!query.exec(u"DELETE FROM conversations"_s)) {
        db.rollback();
        qWarning() << "KateAI: cannot clear the conversation history:" << query.lastError().text();
        return;
    }
    QSqlQuery journal(db);
    if (!journal.exec(u"DELETE FROM session_message_chunk"_s)) {
        db.rollback();
        qWarning() << "KateAI: cannot clear the message journal:" << journal.lastError().text();
        return;
    }

    clearMeta(db, ACTIVE_CONVERSATION_KEY);
    if (!db.commit()) {
        qWarning() << "KateAI: cannot commit the conversation history clear:" << db.lastError().text();
        db.rollback();
        return;
    }
    EventStore events;
    events.clearAll();
    for (int i = 0; i < conversationIds.size(); ++i) {
        removeSidechains(conversationIds.at(i));
        removeSubagentWorktrees(removed.at(i).workspace, removed.at(i).subagents);
    }
    QDir(subagentRoot()).removeRecursively();
}

} // namespace KateAi
