/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "acpclient.h"
#include "modes.h"
#include "acpinstall.h"
#include "processenv.h"
#include "tools.h"
#include "graph/projectgraph.h"

#include <utility>

#include <QDir>
#include <QDesktopServices>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <limits>

#ifdef Q_OS_UNIX
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#endif

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{

static const QString JsonRpcVersion = QStringLiteral("2.0");
static const int kAcpProtocolVersion = 1;
static const int kMethodNotFound = -32601;
static const int kInvalidParams = -32602;
static const int kInternalError = -32603;
static const int kServerError = -32000;
// The largest protocol frame the client accepts. A frame above it is dropped,
// and the turn is failed rather than left waiting for an answer that cannot
// arrive. Frames carry streamed deltas, so 8 MiB is already far above a normal
// chunk; the previous 16 MiB only widened the peak a broken agent could force.
static constexpr qsizetype MaxFrameBytes = 8 * 1024 * 1024;
// ACP agents own their model context, but their streamed answer and reasoning
// are copied into our history and session. Bound those copies just like the
// native client's assistant buffer. The frame cap alone allows an 8 MiB delta
// and does not bound the sum.
static constexpr qsizetype MaxPromptTextChars = 4 * 1024 * 1024;
static constexpr qsizetype MaxPromptThinkingChars = 1024 * 1024;
// ACP edit methods must materialise the whole file to apply old/new strings.
// Keep that allocation bounded like the native edit tools.
static constexpr qint64 MaxEditableFileBytes = 16 * 1024 * 1024;
static constexpr qsizetype MaxPatchWorkingChars = 32 * 1024 * 1024;

static bool acpFileTooLargeToEdit(const QString &path, QString *error)
{
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile() || info.size() <= MaxEditableFileBytes) {
        return false;
    }
    if (error) {
        *error = u"File is %1 bytes; editing files larger than %2 bytes is disabled to keep memory bounded."_s
                     .arg(info.size())
                     .arg(MaxEditableFileBytes);
    }
    return true;
}

static QString jsonText(const QJsonValue &value)
{
    if (value.isString()) {
        return value.toString();
    }
    if (value.isDouble()) {
        return QString::number(value.toDouble());
    }
    if (value.isBool()) {
        return value.toBool() ? u"true"_s : u"false"_s;
    }
    if (value.isObject() || value.isArray()) {
        return QString::fromUtf8(QJsonDocument(value.isArray() ? QJsonDocument(value.toArray())
                                                               : QJsonDocument(value.toObject()))
                                     .toJson(QJsonDocument::Compact));
    }
    return {};
}

static QString contentBlockText(const QJsonValue &content)
{
    if (content.isString()) {
        return content.toString();
    }
    const QJsonObject obj = content.toObject();
    const QString type = obj.value(u"type"_s).toString();
    if (type == u"text"_s || type.isEmpty()) {
        return obj.value(u"text"_s).toString();
    }
    if (type == u"resource"_s) {
        return obj.value(u"resource"_s).toObject().value(u"text"_s).toString();
    }
    if (type == u"resource_link"_s) {
        const QString title = obj.value(u"title"_s).toString();
        const QString name = obj.value(u"name"_s).toString();
        const QString uri = obj.value(u"uri"_s).toString();
        const QString label = !title.isEmpty() ? title : name;
        if (!label.isEmpty() && !uri.isEmpty()) {
            return u"%1 (%2)"_s.arg(label, uri);
        }
        return !label.isEmpty() ? label : uri;
    }
    if (type == u"image"_s) {
        const QString mime = obj.value(u"mimeType"_s).toString();
        return mime.isEmpty() ? u"[Image]"_s : u"[Image: %1]"_s.arg(mime);
    }
    return obj.value(u"text"_s).toString();
}

// ACP agents use both the standard content-block array and shorthand output
// shapes. Preserve useful results even when an agent uses the latter.
static QString toolContentText(const QJsonValue &content)
{
    QStringList parts;
    const QJsonArray blocks = content.isArray() ? content.toArray() : QJsonArray{content};
    for (const QJsonValue &item : blocks) {
        if (item.isString()) {
            parts.append(item.toString());
            continue;
        }
        const QJsonObject obj = item.toObject();
        if (obj.isEmpty()) {
            continue;
        }
        const QString type = obj.value(u"type"_s).toString();
        if (type == u"content"_s || type.isEmpty()) {
            const QString text = obj.contains(u"content"_s) ? toolContentText(obj.value(u"content"_s)) : contentBlockText(item);
            if (!text.isEmpty()) {
                parts.append(text);
            } else if (obj.contains(u"output"_s)) {
                parts.append(toolContentText(obj.value(u"output"_s)));
            } else if (obj.contains(u"result"_s)) {
                parts.append(toolContentText(obj.value(u"result"_s)));
            } else {
                parts.append(jsonText(item));
            }
        } else if (type == u"diff"_s) {
            parts.append(unifiedDiff(obj.value(u"path"_s).toString(),
                                     obj.value(u"oldText"_s).toString(),
                                     obj.value(u"newText"_s).toString()));
        } else if (type == u"terminal"_s || type == u"session"_s) {
            // A terminal the agent embedded streams into the card on its own
            // (see linkToolTerminals). Its JSON reference is not output.
        } else if (type == u"text"_s) {
            parts.append(obj.value(u"text"_s).toString());
        } else if (type == u"resource_link"_s || type == u"image"_s || type == u"resource"_s) {
            const QString text = contentBlockText(item);
            if (!text.isEmpty()) {
                parts.append(text);
            }
        } else if (obj.contains(u"content"_s)) {
            parts.append(toolContentText(obj.value(u"content"_s)));
        } else if (obj.contains(u"output"_s)) {
            parts.append(toolContentText(obj.value(u"output"_s)));
        } else if (obj.contains(u"result"_s)) {
            parts.append(toolContentText(obj.value(u"result"_s)));
        } else if (obj.contains(u"stdout"_s) || obj.contains(u"stderr"_s)) {
            const QString stdoutText = jsonText(obj.value(u"stdout"_s));
            const QString stderrText = jsonText(obj.value(u"stderr"_s));
            if (!stdoutText.isEmpty()) {
                parts.append(stdoutText);
            }
            if (!stderrText.isEmpty()) {
                parts.append(stderrText);
            }
        } else {
            parts.append(jsonText(item));
        }
    }
    return parts.join(u"\n"_s);
}

// Builds the final ToolResult for a tool_call/tool_call_update that already
// carries a terminal status. The tool_call branch used to ignore status, so a
// fast call that completed in one message spun forever and leaked into the
// next turn's live-tool sweep.
static QString legacySubtaskParent(const QJsonObject &update)
{
    const QJsonObject meta = update.value(u"_meta"_s).toObject();
    QString parent = meta.value(u"claudeCode"_s).toObject().value(u"parentToolUseId"_s).toString();
    if (parent.isEmpty()) parent = meta.value(u"parentToolCallId"_s).toString();
    const QJsonObject copilot = meta.value(u"github.com/copilot"_s).toObject();
    if (parent.isEmpty()) parent = copilot.value(u"parentToolCallId"_s).toString();
    const QString kind = update.value(u"sessionUpdate"_s).toString();
    if (parent.isEmpty() && (kind == u"agent_message_chunk"_s || kind == u"agent_thought_chunk"_s)) {
        parent = copilot.value(u"agentId"_s).toString();
    }
    if (parent.isEmpty()) parent = update.value(u"parentToolCallId"_s).toString();
    // A malformed self-reference must not route a parent call into itself.
    return parent == update.value(u"toolCallId"_s).toString() ? QString() : parent;
}

static QString toolOutputText(const QJsonObject &update)
{
    for (const QString &field : {u"content"_s, u"rawOutput"_s, u"output"_s, u"result"_s, u"error"_s}) {
        const QString output = toolContentText(update.value(field));
        if (!output.trimmed().isEmpty()) {
            return output;
        }
    }
    return {};
}

static bool isTerminalToolStatus(const QString &status)
{
    return status == u"completed"_s || status == u"failed"_s
        || status == u"cancelled"_s || status == u"canceled"_s
        || status == u"error"_s;
}

static ToolResult completedToolResult(const QString &toolCallId, const QString &toolName,
                                      const QJsonObject &update, const QString &streamed)
{
    ToolResult result;
    result.toolCallId = toolCallId;
    result.name = toolName;
    const QString status = update.value(u"status"_s).toString();
    result.ok = status == u"completed"_s;
    result.cancelled = status == u"cancelled"_s || status == u"canceled"_s;
    result.output = toolOutputText(update);
    if (result.output.isEmpty()) {
        result.output = streamed;
    }
    if (result.cancelled && result.output.isEmpty()) {
        result.output = u"Tool cancelled."_s;
    } else if ((status == u"failed"_s || status == u"error"_s) && result.output.isEmpty()) {
        result.output = u"Tool failed."_s;
    }
    return result;
}

// Streamed tool content is retained for the final card when an agent sends a
// terminal status without content. Bound it like the command buffers: a very
// chatty tool must not pin an unbounded string per live call.
static qsizetype permissionRequestBytes(const PermissionRequest &request)
{
    qsizetype total = request.details.size() + request.describeDiff.size()
        + request.summary.size() + request.path.size() + request.resolvedPath.size();
    for (const QString &diff : request.additionalDiffs) {
        total += diff.size();
    }
    for (const QString &path : request.additionalPaths) {
        total += path.size();
    }
    return total;
}

static QString capToolStream(QString text)
{
    constexpr int kMaxStreamChars = 1024 * 1024;
    if (text.size() <= kMaxStreamChars) {
        return text;
    }
    return u"… (earlier output truncated) …\n"_s + text.right(kMaxStreamChars);
}

static ToolRisk riskForKind(const QString &kind, const QString &name)
{
    const QString canonical = canonicalToolName(name);
    if (kind == u"read"_s || kind == u"search"_s || kind == u"fetch"_s || kind == u"think"_s) {
        return ToolRisk::Read;
    }
    if (kind == u"execute"_s || name == u"bash"_s || canonical == u"bash"_s) {
        return ToolRisk::Execute;
    }
    if (kind == u"edit"_s || kind == u"write"_s || kind == u"delete"_s || kind == u"move"_s) {
        return ToolRisk::Write;
    }
    // Well-known read-only or UI-only tools when an agent omits kind or sends "other".
    if (canonical == u"read_file"_s || canonical == u"list_dir"_s || canonical == u"grep"_s
        || canonical == u"glob"_s || canonical == u"web_search"_s || canonical == u"web_fetch"_s
        || canonical == u"query_project_graph"_s || canonical == u"write_plan_file"_s
        || canonical == u"suggest"_s || canonical == u"question"_s || canonical == u"todo_write"_s
        || canonical == u"todo_read"_s || canonical == u"think"_s || canonical == u"exit_plan_mode"_s
        || canonical.startsWith(u"lsp_"_s)
        || name == u"command_status"_s || name == u"read_terminal"_s
        || name == u"task_boundary"_s || name == u"notify_user"_s) {
        return ToolRisk::Read;
    }
    // An unrecognized kind is not evidence the tool is safe: in AcceptEdits
    // mode a Write risk is auto-approved, which would let a mislabeled
    // command-running tool skip the prompt the way the native bash tool never
    // does. Execute makes the policy ask.
    return ToolRisk::Execute;
}

// Kate's own client methods, which agents call by name. The protocol reserves
// underscore names for extensions, so the advertised form is _kateai/<method>.
// The bare and camelCase names agents were given before still reach the same
// handlers.
static QString kateClientMethod(const QString &method)
{
    static const QHash<QString, QString> aliases = {
        {u"queryProjectGraph"_s, u"query_project_graph"_s},
        {u"writePlanFile"_s, u"write_plan_file"_s},
        {u"lspDiagnostics"_s, u"lsp_diagnostics"_s},
        {u"lspSymbols"_s, u"lsp_symbols"_s},
        {u"lspHover"_s, u"lsp_hover"_s},
        {u"lspDefinition"_s, u"lsp_definition"_s},
        {u"lspReferences"_s, u"lsp_references"_s},
        {u"lspCodeActions"_s, u"lsp_code_actions"_s},
        {u"askUser"_s, u"ask_user"_s},
        {u"askUserQuestion"_s, u"ask_user"_s},
        {u"AskUserQuestion"_s, u"ask_user"_s},
        {u"ask_user_question"_s, u"ask_user"_s},
        {u"askQuestion"_s, u"ask_user"_s},
        {u"ask_question"_s, u"ask_user"_s},
        {u"session/ask_user"_s, u"ask_user"_s},
        {u"question"_s, u"ask_user"_s},
        {u"suggestion"_s, u"suggest"_s},
        {u"postSuggestion"_s, u"suggest"_s},
        {u"newTask"_s, u"new_task"_s},
        {u"subagent"_s, u"new_task"_s},
        {u"delegate"_s, u"new_task"_s},
        {u"subagentTranscript"_s, u"subagent_transcript"_s},
        {u"webSearch"_s, u"web_search"_s},
        {u"webFetch"_s, u"web_fetch"_s},
        {u"memoryWrite"_s, u"memory_write"_s},
        {u"readToolResult"_s, u"read_tool_result"_s},
        {u"todoWrite"_s, u"todo_write"_s},
        {u"todoRead"_s, u"todo_read"_s},
        {u"listDir"_s, u"list_dir"_s},
        {u"listDirectory"_s, u"list_dir"_s},
        {u"editFile"_s, u"edit_file"_s},
        {u"multiEditFile"_s, u"multi_edit_file"_s},
        {u"deleteFile"_s, u"delete_file"_s},
        {u"applyPatch"_s, u"apply_patch"_s},
        {u"exitPlanMode"_s, u"exit_plan_mode"_s},
        {u"viewFile"_s, u"read_file"_s},
        {u"view_file"_s, u"read_file"_s},
        {u"readFile"_s, u"read_file"_s},
        {u"writeFile"_s, u"write_file"_s},
        {u"createFile"_s, u"write_file"_s},
        {u"client_view_file"_s, u"read_file"_s},
        {u"client_create_file"_s, u"write_file"_s},
        {u"client_edit_file"_s, u"edit_file"_s},
    };
    QString name = method;
    if (name.startsWith(u"_kateai/"_s)) {
        name = name.mid(8);
    } else if (name.startsWith(u"kateai/"_s)) {
        name = name.mid(7);
    } else if (name.startsWith(u"com.kateai/"_s)) {
        name = name.mid(11);
    }
    return aliases.value(name, name);
}

// JSON numbers arrive as numbers, but models and extensions routinely send
// integers as strings ("12"). QJsonValue::toInt() silently turns those into
// the fallback, which moved LSP queries to line 1. Accept both forms.
static int jsonIntValue(const QJsonValue &value, int fallback)
{
    if (value.isDouble()) {
        return value.toInt();
    }
    if (value.isString()) {
        bool ok = false;
        const int parsed = value.toString().trimmed().toInt(&ok);
        if (ok) {
            return parsed;
        }
    }
    return fallback;
}

static QString firstStringField(const QJsonObject &object, const QStringList &keys)
{
    for (const QString &key : keys) {
        const QJsonValue value = object.value(key);
        if (value.isString()) {
            const QString text = value.toString().trimmed();
            if (!text.isEmpty()) {
                return text;
            }
        }
    }
    return {};
}

static bool boolishValue(const QJsonValue &value, bool fallback)
{
    if (value.isBool()) {
        return value.toBool();
    }
    if (value.isDouble()) {
        return value.toInt() != 0;
    }
    if (value.isString()) {
        const QString text = value.toString().trimmed().toLower();
        if (text == u"true"_s || text == u"1"_s || text == u"yes"_s) {
            return true;
        }
        if (text == u"false"_s || text == u"0"_s || text == u"no"_s) {
            return false;
        }
    }
    return fallback;
}

static QStringList optionLabels(const QJsonValue &value)
{
    QStringList labels;
    const auto add = [&labels](const QJsonValue &item) {
        QString label;
        if (item.isString()) {
            label = item.toString().trimmed();
        } else if (item.isObject()) {
            const QJsonObject option = item.toObject();
            label = firstStringField(option, {u"label"_s, u"title"_s, u"name"_s, u"text"_s, u"value"_s});
            if (label.isEmpty()) {
                label = firstStringField(option, {u"description"_s});
            }
        }
        if (!label.isEmpty() && !labels.contains(label)) {
            labels.append(label);
        }
    };

    if (value.isArray()) {
        for (const QJsonValue &item : value.toArray()) {
            add(item);
        }
    } else if (!value.isUndefined() && !value.isNull()) {
        add(value);
    }
    return labels;
}

static bool isStandardPermissionLabel(const QString &rawLabel)
{
    const QString label = rawLabel.trimmed().toLower();
    if (label.isEmpty()) {
        return true;
    }
    static const QSet<QString> kPermissionLabels = {
        u"allow"_s,
        u"allow once"_s,
        u"allow always"_s,
        u"always allow"_s,
        u"allow for session"_s,
        u"allow this session"_s,
        u"allow all"_s,
        u"approve"_s,
        u"approve once"_s,
        u"approve always"_s,
        u"always approve"_s,
        u"yes, allow"_s,
        u"yes, always"_s,
        u"permit"_s,
        u"reject"_s,
        u"reject once"_s,
        u"reject always"_s,
        u"always reject"_s,
        u"never allow"_s,
        u"deny"_s,
        u"deny once"_s,
        u"deny always"_s,
        u"always deny"_s,
        u"decline"_s,
        u"refuse"_s,
        u"don't allow"_s,
        u"do not allow"_s,
        u"cancel"_s,
        u"abort"_s,
        u"dismiss"_s,
    };
    return kPermissionLabels.contains(label);
}

// Decides whether a session/request_permission option list carries user answer
// choices rather than a standard allow/reject tool approval. Official ACP
// schemas restrict PermissionOption.kind to allow_*/reject_*, so agents that
// tunnel AskUserQuestion through session/request_permission tag every answer
// choice with allow_once (and optional Cancel with reject_once). Checking only
// the kind field misclassified those tunneled questions as permissions.
static bool permissionOptionsAreAnswerChoices(const QJsonArray &options, const PermissionRequest &request,
                                              bool isQuestionCall)
{
    if (options.isEmpty()) {
        return false;
    }
    bool anyPermissionKind = false;
    bool allStandardPermission = true;
    bool anyMatchesQuestionOption = false;
    QSet<QString> knownOptions;
    for (const QString &opt : request.questionOptions) {
        const QString lowered = opt.trimmed().toLower();
        if (!lowered.isEmpty()) {
            knownOptions.insert(lowered);
        }
    }

    for (const QJsonValue &value : options) {
        const QJsonObject option = value.toObject();
        const QString kind = option.value(u"kind"_s).toString().trimmed().toLower();
        const bool permKind = kind.startsWith(u"allow"_s) || kind.startsWith(u"reject"_s);
        if (permKind) {
            anyPermissionKind = true;
        } else {
            allStandardPermission = false;
        }
        const QString label = firstStringField(option, {u"label"_s, u"title"_s, u"name"_s, u"text"_s, u"value"_s});
        const QString fallbackLabel = label.isEmpty() ? firstStringField(option, {u"description"_s}) : label;
        if (!fallbackLabel.isEmpty() && knownOptions.contains(fallbackLabel.trimmed().toLower())) {
            anyMatchesQuestionOption = true;
        }
        if (!isStandardPermissionLabel(fallbackLabel)) {
            allStandardPermission = false;
        }
    }

    if (isQuestionCall) {
        return !allStandardPermission || anyMatchesQuestionOption;
    }
    // Generic tool_call ("other" / "tool") that omitted the word "question"
    // from its title/name, yet offers options without any allow/reject kind:
    // pickPermissionOption() could never pick an allow/reject option anyway.
    const bool genericTool = request.toolName == u"other"_s || request.toolName == u"tool"_s;
    return genericTool && !anyPermissionKind;
}

static QString matchPermissionOptionId(const QJsonArray &options, const QString &answer)
{
    const QString text = answer.trimmed();
    if (text.isEmpty()) {
        return QString();
    }
    const auto optionIdOf = [](const QJsonObject &option) -> QString {
        QString id = option.value(u"optionId"_s).toString().trimmed();
        if (id.isEmpty()) {
            id = option.value(u"id"_s).toString().trimmed();
        }
        return id;
    };
    const auto candidateLabels = [](const QJsonObject &option, const QString &optionId) -> QStringList {
        QStringList out;
        if (!optionId.isEmpty()) {
            out.append(optionId);
        }
        for (const QString &key : {u"label"_s, u"title"_s, u"name"_s, u"text"_s, u"value"_s, u"description"_s}) {
            const QString val = option.value(key).toString().trimmed();
            if (!val.isEmpty() && !out.contains(val)) {
                out.append(val);
            }
        }
        return out;
    };

    // Pass 1: exact trimmed match against optionId or any label field that
    // optionLabels() may have rendered on the chip.
    for (const QJsonValue &value : options) {
        const QJsonObject option = value.toObject();
        const QString optionId = optionIdOf(option);
        if (optionId.isEmpty()) {
            continue;
        }
        if (candidateLabels(option, optionId).contains(text)) {
            return optionId;
        }
    }
    // Pass 2: case-insensitive trimmed match.
    const QString lowered = text.toLower();
    for (const QJsonValue &value : options) {
        const QJsonObject option = value.toObject();
        const QString optionId = optionIdOf(option);
        if (optionId.isEmpty()) {
            continue;
        }
        const QStringList labels = candidateLabels(option, optionId);
        for (const QString &candidate : labels) {
            if (candidate.toLower() == lowered) {
                return optionId;
            }
        }
    }
    return QString();
}

// Normalizes the many question-tool shapes agents use into the fields the
// QuestionWidget reads. Claude/OpenCode send {questions: [{question, options:
// [{label}]}]}; simpler agents send {question, options: ["a"]}; others use
// prompt/message. The normalized form is also written back to the details JSON
// so history restoration and the suggestion/question card parsers see it.
static void normalizeQuestionMetadata(PermissionRequest &request, QJsonObject *args)
{
    const QString question = questionTextFromToolArguments(*args, /*allowFallback=*/false);
    request.questionText = question.isEmpty() ? questionTextFromToolArguments(*args) : question;
    request.questionOptions = questionOptionsFromToolArguments(*args);
    request.allowFreeform = request.questionOptions.isEmpty()
        || questionAllowFreeformFromToolArguments(*args, true);
    if (!request.questionText.isEmpty()) {
        request.summary = request.questionText.left(200);
    }
    if (!question.isEmpty()) {
        args->insert(u"question"_s, question);
    }
    if (!request.questionOptions.isEmpty()) {
        args->insert(u"options"_s, QJsonArray::fromStringList(request.questionOptions));
        args->insert(u"allow_freeform"_s, request.allowFreeform);
    }
}

static void normalizeSuggestionMetadata(PermissionRequest &request, QJsonObject *args)
{
    const Suggestion suggestion = suggestionFromToolArguments(*args);
    const QString text = suggestionTextFromToolArguments(*args, /*allowFallback=*/false);
    if (!text.isEmpty()) {
        args->insert(u"suggestion"_s, text);
    }

    if (!suggestion.path.isEmpty()) {
        args->insert(u"path"_s, suggestion.path);
        if (request.path.isEmpty()) {
            request.path = suggestion.path;
        }
    }
    if (suggestion.line > 0) {
        args->insert(u"line"_s, suggestion.line);
    }
    if (!suggestion.text.isEmpty()) {
        request.summary = suggestion.text.left(200);
    }
}

static QJsonObject envValueToObject(const QJsonValue &env)
{
    QJsonObject out;
    if (env.isObject()) {
        const QJsonObject obj = env.toObject();
        for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
            if (!it.key().isEmpty()) {
                out.insert(it.key(), it.value().toString());
            }
        }
        return out;
    }
    for (const QJsonValue &item : env.toArray()) {
        const QJsonObject row = item.toObject();
        const QString name = row.value(u"name"_s).toString();
        if (!name.isEmpty()) {
            out.insert(name, row.value(u"value"_s).toString());
        }
    }
    return out;
}

// Agents normally send a local absolute path, but some registries send a
// file:// URI or use "uri" / PascalCase keys instead of "path". Accept all so
// fs and terminal methods work across implementations.
static QString acpPathParam(const QJsonObject &params)
{
    QString path = firstStringField(
        params, {u"path"_s, u"uri"_s, u"file_path"_s, u"filePath"_s, u"file"_s, u"File"_s,
                 u"Path"_s, u"target_file"_s, u"targetFile"_s, u"TargetFile"_s,
                 u"absolute_path"_s, u"AbsolutePath"_s, u"target"_s,
                 u"DirectoryPath"_s, u"SearchPath"_s, u"SearchDirectory"_s});
    if (path.startsWith(u"file:"_s, Qt::CaseInsensitive)) {
        const QUrl url(path);
        if (url.isLocalFile()) {
            path = url.toLocalFile();
        }
    }
    return path;
}

AcpClient::AcpClient(QObject *parent)
    : QObject(parent)
{
}

AcpClient::~AcpClient()
{
    m_shuttingDown = true;
    disconnect();
    stop();
}

// Desktop-launched editors often inherit a minimal PATH (/usr/bin:/bin), so
// npx/uvx/node installed by nvm, Volta, fnm, Homebrew or pip --user are
// invisible. The registry is mostly npx/uvx packages, so search the standard
// user tool locations and pass the same PATH to the child.
static QStringList agentToolDirectories()
{
    const QString home = QDir::homePath();
    QStringList dirs = {
        home + u"/.local/bin"_s,
        home + u"/.npm-global/bin"_s,
        home + u"/.volta/bin"_s,
        home + u"/.bun/bin"_s,
        home + u"/.cargo/bin"_s,
        home + u"/.kilo/bin"_s,
        home + u"/.local/share/pnpm"_s,
        home + u"/.asdf/shims"_s,
        home + u"/.fnm/aliases/default/bin"_s,
        u"/opt/homebrew/bin"_s,
        u"/usr/local/bin"_s,
    };
    // nvm keeps each Node version under ~/.nvm/versions/node/<version>/bin.
    QDir nvm(home + u"/.nvm/versions/node"_s);
    if (nvm.exists()) {
        const QStringList versions = nvm.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (auto it = versions.crbegin(); it != versions.crend(); ++it) {
            dirs.append(nvm.absoluteFilePath(*it) + u"/bin"_s);
        }
    }
    return dirs;
}

static QString findExecutableInToolDirs(const QString &command)
{
    if (command.isEmpty() || command.contains(u'/') || command.contains(u'\\')) {
        return {};
    }
#ifdef Q_OS_WIN
    const QStringList names = {command + u".exe"_s, command + u".cmd"_s, command + u".bat"_s, command};
#else
    const QStringList names = {command};
#endif
    for (const QString &dir : agentToolDirectories()) {
        for (const QString &name : names) {
            const QString candidate = QDir(dir).filePath(name);
            const QFileInfo info(candidate);
            if (info.exists() && info.isFile() && info.isExecutable()) {
                return info.absoluteFilePath();
            }
        }
    }
    return {};
}

struct AcpLaunch {
    QString command;
    QStringList args;
};

static AcpLaunch agentLaunch(const Settings &settings);

static QStringList argsWithoutModelFlag(const QStringList &args)
{    QStringList out;
    for (int i = 0; i < args.size(); ++i) {
        if ((args.at(i) == u"--model"_s || args.at(i) == u"-m"_s) && i + 1 < args.size()) {
            ++i;
            continue;
        }
        out.append(args.at(i));
    }
    return out;
}

void AcpClient::setSettings(const Settings &settings)
{
    if (m_state == State::Stopped || m_state == State::Failed) {
        m_settings = settings;
        return;
    }
    const AcpLaunch oldLaunch = agentLaunch(m_settings);
    const QString oldModel = m_settings.acpModel;
    const QString oldEffort = m_settings.acpEffort;
    m_settings = settings;
    const AcpLaunch newLaunch = agentLaunch(m_settings);
    if (oldLaunch.command != newLaunch.command
        || argsWithoutModelFlag(oldLaunch.args) != argsWithoutModelFlag(newLaunch.args)) {
        stop();
        return;
    }
    // Same process. A model change is applied on the live session, the way
    // Zed does, instead of restarting the agent so a --model flag is reread.
    // Clearing the model must restart: setModel("") is a no-op and the old
    // --model flag would otherwise keep applying.
    if (oldModel != m_settings.acpModel && m_settings.acpModel.trimmed().isEmpty()
        && !oldModel.trimmed().isEmpty()) {
        stop();
        return;
    }
    if (oldModel != m_settings.acpModel && !setModel(m_settings.acpModel)) {
        stop();
        return;
    }
    // An effort change rides the same live-session path. Unlike the model it
    // has no --flag fallback, so an agent without an effort selector simply
    // keeps its own level and the configured one is applied at the next start.
    if (oldEffort != m_settings.acpEffort) {
        setEffort(m_settings.acpEffort);
    }
}

void AcpClient::setWorkspace(const QString &workspace)
{
    if (m_workspace == workspace) {
        return;
    }
    m_workspace = workspace;
    // A saved session belongs to its cwd; resuming it under another workspace
    // makes agents reject the load or index the wrong tree.
    m_resumeSessionId.clear();
    if (m_state != State::Stopped && m_state != State::Failed) {
        stop();
    }
}

void AcpClient::setDocumentBridge(DocumentBridge *bridge)
{
    m_bridge = bridge;
}

void AcpClient::setMcpServers(const QList<McpServerConfig> &servers)
{
    m_mcpServers = servers;
}

void AcpClient::setEditorContext(const QString &context)
{
    m_editorContext = context;
}

void AcpClient::setProjectGraph(ProjectGraph *graph)
{
    m_projectGraph = graph;
}

void AcpClient::setResumeSessionId(const QString &sessionId)
{
    m_resumeSessionId = sessionId;
}

static void appendModelId(QStringList *models, const QString &id)
{
    const QString trimmed = id.trimmed();
    if (!trimmed.isEmpty() && !models->contains(trimmed)) {
        models->append(trimmed);
    }
}

static void appendModelEntry(QStringList *models, const QJsonValue &value)
{
    if (value.isString()) {
        appendModelId(models, value.toString());
        return;
    }
    if (!value.isObject()) {
        return;
    }
    const QJsonObject obj = value.toObject();
    // Grouped SessionConfigSelectOptions nest the real values under "options".
    if (obj.contains(u"options"_s) && !obj.contains(u"value"_s) && !obj.contains(u"modelId"_s)) {
        const QJsonArray nested = obj.value(u"options"_s).toArray();
        for (const QJsonValue &child : nested) {
            appendModelEntry(models, child);
        }
        return;
    }
    QString id = obj.value(u"value"_s).toString();
    if (id.isEmpty()) {
        id = obj.value(u"modelId"_s).toString();
    }
    if (id.isEmpty()) {
        id = obj.value(u"id"_s).toString();
    }
    appendModelId(models, id);
}

static bool isModelConfigOption(const QJsonObject &option)
{
    const QString category = option.value(u"category"_s).toString();
    if (category == u"model_config"_s || category == u"mode"_s || category == u"thought_level"_s) {
        return false;
    }
    if (category == u"model"_s) {
        return true;
    }
    return option.value(u"id"_s).toString().compare(u"model"_s, Qt::CaseInsensitive) == 0;
}

// Returns true when a model selector was present, even if it had no values.
static bool collectModelConfig(const QJsonArray &configOptions, QStringList *models, QString *current, QString *configId)
{
    bool found = false;
    for (const QJsonValue &optionValue : configOptions) {
        const QJsonObject option = optionValue.toObject();
        if (!isModelConfigOption(option)) {
            continue;
        }
        const QString type = option.value(u"type"_s).toString();
        if (!type.isEmpty() && type != u"select"_s) {
            continue;
        }
        found = true;
        *configId = option.value(u"id"_s).toString();
        *current = option.value(u"currentValue"_s).toString();
        models->clear();
        const QJsonArray options = option.value(u"options"_s).toArray();
        for (const QJsonValue &optValue : options) {
            appendModelEntry(models, optValue);
        }
    }
    return found;
}

// Effort selector: an option the agent exposes to control how hard it thinks
// (Claude's thinking level, Gemini's thinking level, a reasoning effort).
// Zed's agents advertise these with category "thought_level"; Mistral's
// agents use category/id "thinking"; the id or name is the fallback signal
// (thinking_level, effort, reasoning_effort, ...).
static bool isEffortConfigOption(const QJsonObject &option)
{
    const QString category = option.value(u"category"_s).toString();
    if (category == u"model"_s || category == u"model_config"_s || category == u"mode"_s) {
        return false;
    }
    if (category == u"thought_level"_s || category == u"thinking"_s) {
        return true;
    }
    const QString id = option.value(u"id"_s).toString().toLower();
    const QString name = option.value(u"name"_s).toString().toLower();
    return id.contains(u"thought"_s) || id.contains(u"effort"_s) || id.contains(u"thinking"_s)
        || name.contains(u"thought"_s) || name.contains(u"effort"_s) || name.contains(u"thinking"_s);
}

// Returns true when an effort selector was present, even if it had no values.
static bool collectEffortConfig(const QJsonArray &configOptions, QStringList *efforts, QString *current, QString *configId)
{
    bool found = false;
    for (const QJsonValue &optionValue : configOptions) {
        const QJsonObject option = optionValue.toObject();
        if (!isEffortConfigOption(option)) {
            continue;
        }
        const QString type = option.value(u"type"_s).toString();
        if (!type.isEmpty() && type != u"select"_s) {
            continue;
        }
        found = true;
        *configId = option.value(u"id"_s).toString();
        *current = option.value(u"currentValue"_s).toString();
        efforts->clear();
        const QJsonArray options = option.value(u"options"_s).toArray();
        for (const QJsonValue &optValue : options) {
            appendModelEntry(efforts, optValue);
        }
    }
    return found;
}

// Mode selector: an option the agent exposes for execution mode (default,
// accept-edits, plan, etc.).
static bool isModeConfigOption(const QJsonObject &option)
{
    const QString category = option.value(u"category"_s).toString();
    if (category == u"mode"_s) {
        return true;
    }
    if (category == u"model"_s || category == u"model_config"_s
        || category == u"thought_level"_s || category == u"thinking"_s) {
        return false;
    }
    return option.value(u"id"_s).toString().compare(u"mode"_s, Qt::CaseInsensitive) == 0;
}

static bool collectModeConfig(const QJsonArray &configOptions, QStringList *modes, QString *current, QString *configId)
{
    bool found = false;
    for (const QJsonValue &optionValue : configOptions) {
        const QJsonObject option = optionValue.toObject();
        if (!isModeConfigOption(option)) {
            continue;
        }
        const QString type = option.value(u"type"_s).toString();
        if (!type.isEmpty() && type != u"select"_s) {
            continue;
        }
        found = true;
        *configId = option.value(u"id"_s).toString();
        *current = option.value(u"currentValue"_s).toString();
        modes->clear();
        const QJsonArray options = option.value(u"options"_s).toArray();
        for (const QJsonValue &optValue : options) {
            appendModelEntry(modes, optValue);
        }
    }
    return found;
}

void AcpClient::ingestSessionModels(const QJsonObject &result, bool applyPreferred)
{
    // A current_model_update may carry only the id, with no model list.
    if (result.contains(u"currentModelId"_s)) {
        m_currentModelId = result.value(u"currentModelId"_s).toString();
    }
    if (result.contains(u"currentEffortId"_s)) {
        m_currentEffortId = result.value(u"currentEffortId"_s).toString();
    }
    // ACP v2 setup responses can carry the initial complete command list, and
    // v1 setup responses (session/new, session/resume) do the same in recent
    // agents. Only replace the list when the field is present: an update that
    // omits it must not clear commands announced earlier.
    if (result.contains(u"availableCommands"_s)) {
        setAvailableCommands(result.value(u"availableCommands"_s).toArray());
    }

    QStringList models;
    QString current;
    QString configId;
    bool fromConfig = false;
    if (result.contains(u"configOptions"_s)) {
        fromConfig = collectModelConfig(result.value(u"configOptions"_s).toArray(), &models, &current, &configId);
    }

    bool legacy = false;
    if (!fromConfig && result.contains(u"models"_s)) {
        const QJsonValue modelsValue = result.value(u"models"_s);
        if (modelsValue.isObject()) {
            const QJsonObject state = modelsValue.toObject();
            current = state.value(u"currentModelId"_s).toString();
            const QJsonArray available = state.value(u"availableModels"_s).toArray();
            for (const QJsonValue &entry : available) {
                appendModelEntry(&models, entry);
            }
            legacy = !models.isEmpty() || !current.isEmpty();
        } else if (modelsValue.isArray()) {
            for (const QJsonValue &entry : modelsValue.toArray()) {
                appendModelEntry(&models, entry);
            }
            legacy = !models.isEmpty();
        }
    } else if (result.contains(u"availableModels"_s)) {
        for (const QJsonValue &entry : result.value(u"availableModels"_s).toArray()) {
            appendModelEntry(&models, entry);
        }
        if (current.isEmpty()) {
            current = result.value(u"currentModelId"_s).toString();
        }
        legacy = !models.isEmpty();
    }

    if (fromConfig) {
        m_modelConfigId = configId.isEmpty() ? u"model"_s : configId;
        m_legacySetModel = false;
    } else if (legacy) {
        m_modelConfigId.clear();
        m_legacySetModel = true;
    }
    if (!current.isEmpty()) {
        m_currentModelId = current;
    }
    // A current_model_update carries only the id. Don't drop the list we already have.
    if (fromConfig || legacy) {
        m_agentModels = models;
    }

    // Mistral Vibe keeps its selected model in its own global state and
    // reports it as current in every session report, so a configured model
    // must be pushed onto the session instead of letting the agent's state
    // win. For every other agent the report is authoritative.
    const bool pinConfiguredModel = acpAgentIsMistralVibe(m_settings)
        && !m_settings.acpModel.trimmed().isEmpty();
    if (applyPreferred) {
        const QString preferred = m_settings.acpModel.trimmed();
        if (!preferred.isEmpty() && preferred != m_currentModelId
            && (pinConfiguredModel || m_agentModels.isEmpty() || m_agentModels.contains(preferred))) {
            setModel(preferred);
        } else if (preferred.isEmpty() && !m_currentModelId.isEmpty()) {
            m_settings.acpModel = m_currentModelId;
        }
    } else if (pinConfiguredModel && !m_modelSetInFlight) {
        // A report whose current model differs from the configured one means
        // the agent switched: restore the configured model. The response of
        // that restore settles here as well, but then the ids match and no
        // second request goes out, so this cannot loop.
        setModel(m_settings.acpModel.trimmed());
    }

    ingestSessionEfforts(result);
    ingestSessionModes(result);

    Q_EMIT modelsReceived(m_agentModels);
}

void AcpClient::ingestSessionModes(const QJsonObject &result)
{
    if (result.contains(u"currentModeId"_s)) {
        const QString modeId = result.value(u"currentModeId"_s).toString().trimmed();
        if (!modeId.isEmpty() && modeId != m_currentModeId) {
            m_currentModeId = modeId;
            Q_EMIT modeChanged(m_currentModeId);
        }
    }
    QStringList modes;
    QString current;
    QString configId;
    bool fromConfig = false;
    if (result.contains(u"configOptions"_s)) {
        fromConfig = collectModeConfig(result.value(u"configOptions"_s).toArray(), &modes, &current, &configId);
    }
    bool legacy = false;
    if (!fromConfig && result.contains(u"modes"_s) && result.value(u"modes"_s).isObject()) {
        const QJsonObject state = result.value(u"modes"_s).toObject();
        current = state.value(u"currentModeId"_s).toString().trimmed();
        for (const QJsonValue &entry : state.value(u"availableModes"_s).toArray()) {
            appendModelEntry(&modes, entry);
        }
        legacy = !modes.isEmpty() || !current.isEmpty();
    }
    if (!fromConfig && !legacy) {
        return;
    }
    if (fromConfig) {
        m_modeConfigId = configId.isEmpty() ? u"mode"_s : configId;
        m_legacySetMode = result.contains(u"modes"_s);
    } else if (legacy) {
        m_modeConfigId.clear();
        m_legacySetMode = true;
    }
    if (!current.isEmpty()) {
        const bool changed = (current != m_currentModeId);
        m_currentModeId = current;
        if (changed) {
            Q_EMIT modeChanged(m_currentModeId);
        }
    }
    if (!modes.isEmpty()) {
        m_agentModes = modes;
        Q_EMIT modesReceived(m_agentModes);
    }
    applyDesiredMode();
}

void AcpClient::setDesiredMode(const QString &modeId)
{
    const QString trimmed = modeId.trimmed();
    if (m_desiredModeId == trimmed) {
        return;
    }
    m_desiredModeId = trimmed;
    applyDesiredMode();
}

void AcpClient::applyDesiredMode()
{
    if (m_desiredModeId.isEmpty() || m_desiredModeId == m_currentModeId || m_modeSetInFlight) {
        return;
    }
    if (m_sessionId.isEmpty() || m_agentModes.isEmpty()) {
        return;
    }
    QString targetMode;
    for (const QString &m : m_agentModes) {
        if (m == m_desiredModeId) {
            targetMode = m;
            break;
        }
    }
    if (targetMode.isEmpty()) {
        for (const QString &m : m_agentModes) {
            if (m.compare(m_desiredModeId, Qt::CaseInsensitive) == 0) {
                targetMode = m;
                break;
            }
        }
    }
    if (targetMode.isEmpty() || targetMode == m_currentModeId) {
        return;
    }
    setSessionMode(targetMode);
}

bool AcpClient::setSessionMode(const QString &modeId)
{
    QString id = modeId.trimmed();
    if (id.isEmpty() || id == m_currentModeId) {
        return true;
    }
    if (m_sessionId.isEmpty()) {
        return false;
    }
    if (!m_agentModes.isEmpty()) {
        if (!m_agentModes.contains(id)) {
            QString matched;
            for (const QString &m : m_agentModes) {
                if (m.compare(id, Qt::CaseInsensitive) == 0) {
                    matched = m;
                    break;
                }
            }
            if (matched.isEmpty()) {
                return false;
            }
            id = matched;
        }
    }
    if (!m_modeConfigId.isEmpty()) {
        sendSetModeOption(id);
        return true;
    }
    if (m_legacySetMode) {
        sendSetSessionMode(id);
        return true;
    }
    return false;
}

void AcpClient::sendSetModeOption(const QString &modeId)
{
    m_modeSetInFlight = true;
    QJsonObject params;
    params.insert(u"sessionId"_s, m_sessionId);
    params.insert(u"configId"_s, m_modeConfigId.isEmpty() ? u"mode"_s : m_modeConfigId);
    params.insert(u"value"_s, modeId);
    sendRequest(u"session/set_config_option"_s, params, [this, modeId](const QJsonObject &result, const QString &error) {
        m_modeSetInFlight = false;
        if (!error.isEmpty()) {
            Q_EMIT logMessage(u"Failed to set session mode: %1"_s.arg(error));
            if (m_legacySetMode) {
                sendSetSessionMode(modeId);
            }
            return;
        }
        m_currentModeId = modeId;
        if (result.contains(u"configOptions"_s)) {
            ingestSessionModes(result);
        } else {
            Q_EMIT modeChanged(m_currentModeId);
        }
    });
}

void AcpClient::sendSetSessionMode(const QString &modeId)
{
    m_modeSetInFlight = true;
    QJsonObject params;
    params.insert(u"sessionId"_s, m_sessionId);
    params.insert(u"modeId"_s, modeId);
    sendRequest(u"session/set_mode"_s, params, [this, modeId](const QJsonObject &result, const QString &error) {
        m_modeSetInFlight = false;
        if (!error.isEmpty()) {
            Q_EMIT logMessage(u"Failed to set session mode: %1"_s.arg(error));
            return;
        }
        m_currentModeId = modeId;
        if (result.contains(u"modes"_s) || result.contains(u"configOptions"_s)) {
            ingestSessionModes(result);
        } else {
            Q_EMIT modeChanged(m_currentModeId);
        }
    });
}

void AcpClient::ingestSessionEfforts(const QJsonObject &result)
{
    // Model-only updates (current_model_update) carry no effort state; the
    // advertised levels must survive them untouched.
    if (!result.contains(u"configOptions"_s)) {
        return;
    }
    QStringList efforts;
    QString current;
    QString configId;
    if (!collectEffortConfig(result.value(u"configOptions"_s).toArray(), &efforts, &current, &configId)) {
        return;
    }
    if (!configId.isEmpty()) {
        m_effortConfigId = configId;
    }
    if (!current.isEmpty()) {
        m_currentEffortId = current;
    }
    if (!efforts.isEmpty()) {
        m_agentEfforts = efforts;
    }
    // A configured effort is forced, not merely preferred: an agent that
    // changed its own level gets pushed back to the configured one. The
    // response of that restore settles here as well, but then the ids match
    // and the in-flight guard blocks any second request, so this cannot loop.
    applyForcedEffort();
    Q_EMIT effortsReceived(m_agentEfforts);
}

void AcpClient::applyForcedEffort()
{
    const QString forced = m_settings.acpEffort.trimmed();
    // Auto: the agent's own level is authoritative and Kate sends nothing.
    if (forced.isEmpty() || forced == m_currentEffortId || m_effortSetInFlight) {
        return;
    }
    if (m_sessionId.isEmpty() || m_effortConfigId.isEmpty()) {
        return;
    }
    if (!m_agentEfforts.contains(forced)) {
        // A stale id from another agent/session would fail on every update.
        return;
    }
    sendSetEffortOption(forced);
}

bool AcpClient::setEffort(const QString &effortId)
{
    const QString id = effortId.trimmed();
    if (id.isEmpty() || id == m_currentEffortId) {
        return true;
    }
    if (m_sessionId.isEmpty() || m_effortConfigId.isEmpty()) {
        return false;
    }
    sendSetEffortOption(id);
    return true;
}

void AcpClient::sendSetEffortOption(const QString &effortId)
{
    m_effortSetInFlight = true;
    QJsonObject params;
    params.insert(u"sessionId"_s, m_sessionId);
    params.insert(u"configId"_s, m_effortConfigId);
    // value_id variant: `value` is the option id. `type` is omitted.
    params.insert(u"value"_s, effortId);
    sendRequest(u"session/set_config_option"_s, params, [this, effortId](const QJsonObject &result, const QString &error) {
        m_effortSetInFlight = false;
        if (!error.isEmpty()) {
            Q_EMIT logMessage(u"Failed to set effort level: %1"_s.arg(error));
            return;
        }
        m_currentEffortId = effortId;
        if (result.contains(u"configOptions"_s)) {
            ingestSessionEfforts(result);
        } else {
            Q_EMIT effortsReceived(m_agentEfforts);
        }
    });
}

static bool isLegacyAntigravityCommand(const QString &command)
{
    return QFileInfo(command).fileName().toLower().contains(u"agy_acp_server"_s);
}

static QString executableName(const QString &command)
{
    QString name = QFileInfo(command).fileName();
#ifdef Q_OS_WIN
    const QString suffix = QFileInfo(name).suffix().toLower();
    if (suffix == u"exe"_s || suffix == u"cmd"_s || suffix == u"bat"_s) {
        name.chop(suffix.size() + 1);
    }
#endif
    return name;
}

static QString findAgentExecutable(const QString &name)
{
    const QString found = QStandardPaths::findExecutable(name);
    if (!found.isEmpty()) {
        return found;
    }
    const QString toolDirFound = findExecutableInToolDirs(name);
    if (!toolDirFound.isEmpty()) {
        return toolDirFound;
    }
    const QString home = QDir::homePath();
    const QString base = executableName(name).toLower();
    QStringList directories;
    if (base == u"grok"_s) {
        directories.append(home + u"/.grok/bin"_s);
    } else if (base == u"opencode"_s) {
        directories.append(home + u"/.opencode/bin"_s);
    } else if (base == u"mcode"_s) {
        directories.append(home + u"/.minimax-code/bin"_s);
    } else if (base == u"agy"_s) {
        directories.append(home + u"/.gemini/antigravity-cli/bin"_s);
    } else if (base == u"kilo"_s) {
        // A saved Windows wrapper name may have been replaced by the native executable.
        return name != base ? findAgentExecutable(base) : QString();
    }
    if (directories.isEmpty()) {
        return {};
    }
    return QStandardPaths::findExecutable(name, directories);
}

static QJsonObject installedRegistryAgent(const Settings &settings)
{
    const QJsonArray agents = QJsonDocument::fromJson(settings.acpInstalledAgents.toUtf8()).array();
    for (const QJsonValue &value : agents) {
        const QJsonObject agent = value.toObject();
        if (agent.value(u"id"_s).toString() == settings.acpAgentId) {
            return agent;
        }
    }
    return {};
}

static QStringList launchArguments(const QJsonArray &array)
{
    QStringList args;
    args.reserve(array.size());
    for (const QJsonValue &value : array) {
        args.append(value.toString());
    }
    return args;
}

static QString npmPackageName(const QString &spec)
{
    // Only named packages identify a possible local executable. URL and path
    // specs carry no executable name.
    static const QRegularExpression pattern(u"^((?:@[a-z0-9][a-z0-9._-]*/)?[a-z0-9][a-z0-9._-]*)(?:@[^/\\s]+)?$"_s);
    return pattern.match(spec).captured(1);
}

static qsizetype npxPackageIndex(const QStringList &args)
{
    qsizetype index = 0;
    if (args.value(index) == u"--yes"_s || args.value(index) == u"-y"_s) {
        ++index;
    }
    if (args.value(index) == u"--"_s) {
        ++index;
    }
    return npmPackageName(args.value(index)).isEmpty() ? -1 : index;
}

static QStringList registryNpmArgs(const QJsonObject &distribution, const QString &version)
{
    QString package = distribution.value(u"package"_s).toString();
    if (npmPackageName(package).isEmpty()) {
        return {};
    }
    if (package.lastIndexOf(u'@') <= 0 && !version.isEmpty()) {
        package += u'@' + version;
    }
    return QStringList{u"--yes"_s, package} + launchArguments(distribution.value(u"args"_s).toArray());
}

static const QHash<QString, QString> &npmCliNames()
{
    static const QHash<QString, QString> names{
        {u"@google/gemini-cli"_s, u"gemini"_s},
        {u"@kilocode/cli"_s, u"kilo"_s},
        {u"@minimax-ai/code"_s, u"mcode"_s},
        {u"@minimax-ai/code-acp"_s, u"mcode"_s},
        {u"@qoder-ai/qodercli"_s, u"qoder"_s},
        {u"@qwen-code/qwen-code"_s, u"qwen"_s},
    };
    return names;
}

static AcpLaunch adjustAgentLaunch(const Settings &settings, AcpLaunch launch);

static AcpLaunch npmAgentLaunch(const Settings &settings, const QStringList &npmArgs, qsizetype packageIndex)
{
    const QString npx = findAgentExecutable(u"npx"_s);
    const QString npm = npx.isEmpty() ? findAgentExecutable(u"npm"_s) : QString();
    const QString command = npm.isEmpty() ? (npx.isEmpty() ? u"npx"_s : npx) : npm;
    AcpLaunch launch = adjustAgentLaunch(settings, {command, npmArgs.sliced(packageIndex + 1)});
    const QStringList prefix = npm.isEmpty() ? npmArgs.first(packageIndex + 1)
        : QStringList{u"exec"_s, u"--yes"_s, u"--"_s, npmArgs.at(packageIndex)};
    launch.args = prefix + launch.args;
    return launch;
}

static AcpLaunch agentLaunch(const Settings &settings)
{
    const QString command = acpEffectiveCommand(settings);
    if (command.isEmpty()) {
        return {};
    }
    const QJsonObject registry = installedRegistryAgent(settings);
    const QString registryCommand = registry.value(u"command"_s).toString();
    const bool registryLaunch = command == registryCommand;
    const AcpAgentPreset preset = acpAgentPreset(settings.acpAgentId);
    const bool presetLaunch = executableName(command) == preset.command && !QFileInfo(command).isAbsolute();
    const QString rawArgs = acpEffectiveArgs(settings);
    const auto savedArgs = registry.value(u"args"_s);
    const QStringList registryArgs = launchArguments(savedArgs.toArray());
    const bool useSavedArgs = registryLaunch && savedArgs.isArray()
        && (rawArgs == acpAgentLaunchLine(settings, settings.acpAgentId).args
            || rawArgs == registryArgs.join(u' ').trimmed()
            || (presetLaunch && rawArgs == preset.args));
    QStringList args = useSavedArgs ? registryArgs : QProcess::splitCommand(rawArgs);
    const QJsonObject distribution = registry.value(u"distribution"_s).toObject();
    const QJsonObject binary = distribution.value(u"binary"_s).toObject().value(acpCurrentPlatformKey()).toObject();
    const QString binaryName = QFileInfo(binary.value(u"cmd"_s).toString()).fileName();
    const QJsonObject npxDistribution = distribution.value(u"npx"_s).toObject();
    const QString registryVersion = registry.value(u"version"_s).toString().trimmed();

    // The native Antigravity CLI uses a different ACP launch line from the archive.
    if (acpAgentIsLegacyAntigravityServer(settings)) {
        const QString native = findAgentExecutable(u"agy"_s);
        if (!native.isEmpty()) {
            return adjustAgentLaunch(settings, {native, args});
        }
    }

    const QFileInfo commandInfo(command);
    const QString baseName = commandInfo.fileName();
    const bool relative = command.contains(u'/') || command.contains(u'\\');
    const bool binaryRegistryLaunch = registryLaunch && acpAgentHasBinaryInstall(settings);
    const bool searchPath = !relative || command == u"./"_s + baseName || command == u".\\"_s + baseName
        || binaryRegistryLaunch;
    if (executableName(command) == u"npx"_s && !relative && settings.acpAgentId != u"custom"_s) {
        if (registryLaunch && args.isEmpty()) {
            args = registryNpmArgs(npxDistribution, registryVersion);
        }
        const qsizetype packageIndex = npxPackageIndex(args);
        if (packageIndex >= 0) {
            const QString package = npmPackageName(args.at(packageIndex));
            const QString expected = npmPackageName(npxDistribution.value(u"package"_s).toString());
            const QString presetPackage = preset.command == u"npx"_s
                ? npmPackageName(QProcess::splitCommand(preset.args).value(1)) : QString();
            const bool legacyPackage = (settings.acpAgentId == u"kilo"_s && package == u"@kilocode/cli"_s)
                || (acpAgentIsMinimaxCode(settings) && npmCliNames().value(package) == u"mcode"_s);
            if (package == expected || package == presetPackage || (registryLaunch && expected.isEmpty()) || legacyPackage) {
                if (!binaryName.isEmpty() && package == expected && useSavedArgs) {
                    const QString native = findAgentExecutable(binaryName);
                    if (!native.isEmpty()) {
                        return adjustAgentLaunch(settings, {native, launchArguments(binary.value(u"args"_s).toArray())});
                    }
                }
                const QString cli = npmCliNames().value(package, package.section(u'/', -1));
                const QString native = findAgentExecutable(cli);
                if (!native.isEmpty()) {
                    return adjustAgentLaunch(settings, {native, args.sliced(packageIndex + 1)});
                }
                return npmAgentLaunch(settings, args, packageIndex);
            }
        }
    }

    if (searchPath) {
        const QString native = findAgentExecutable(baseName);
        if (!native.isEmpty()) {
            return adjustAgentLaunch(settings, {native, args});
        }
    }
    if (binaryRegistryLaunch || (searchPath && executableName(registryCommand) == executableName(command))) {
        const QString installed = acpInstalledBinaryCommand(settings);
        if (!installed.isEmpty()) {
            return adjustAgentLaunch(settings, {installed, args});
        }
    }

    if (binaryRegistryLaunch || (presetLaunch && searchPath)) {
        const QStringList npmArgs = registryNpmArgs(npxDistribution, registryVersion);
        if (!npmArgs.isEmpty()) {
            return npmAgentLaunch(settings, npmArgs, 1);
        }
    }
    if (presetLaunch && searchPath) {
        // These built-in presets also have npm distributions in the ACP Registry.
        // When an entry is saved above, use its version and launch arguments.
        static const QHash<QString, QString> presetPackages{
            {u"gemini"_s, u"@google/gemini-cli"_s},
            {u"github-copilot-cli"_s, u"@github/copilot"_s},
            {u"mcode"_s, u"@minimax-ai/code-acp"_s},
        };
        const QString package = presetPackages.value(settings.acpAgentId);
        if (!package.isEmpty()) {
            return npmAgentLaunch(settings, QStringList{u"--yes"_s, package} + args, 1);
        }
    }

    // A missing registry archive should never resolve to a file in the workspace.
    return adjustAgentLaunch(settings, {binaryRegistryLaunch ? QString() : command, args});
}

static AcpLaunch adjustAgentLaunch(const Settings &settings, AcpLaunch launch)
{
    QStringList &args = launch.args;
    const QString effectiveCommand = launch.command.isEmpty() ? acpEffectiveCommand(settings) : launch.command;
    const QString agentId = settings.acpAgentId;
    const QString model = settings.acpModel.trimmed();
    // Per-agent launch quirks, keyed by registry id and the resolved launch
    // executable so upgrading a legacy registry binary (e.g. `agy_acp_server`
    // -> `agy`) applies the target binary's flags rather than the legacy ones.
    const AcpAgentQuirks quirks = acpAgentQuirks(agentId, effectiveCommand);

    for (const QString &strip : quirks.stripArgs) {
        args.removeAll(strip);
    }
    if (acpAgentIsAntigravity(settings) && !isLegacyAntigravityCommand(effectiveCommand)) {
        // The ACP registry entry for `antigravity-acp` (`agy_acp_server.par`)
        // persists `--uid=` and legacy gflags that modern `agy acp` rejects
        // with exit code 1. Strip any value-bearing variant as well.
        QStringList kept;
        kept.reserve(args.size());
        for (int i = 0; i < args.size(); ++i) {
            const QString &arg = args.at(i);
            if (arg == u"--uid"_s) {
                if (i + 1 < args.size() && !args.at(i + 1).startsWith(u'-') && args.at(i + 1) != u"acp"_s) {
                    ++i;
                }
                continue;
            }
            if (arg.startsWith(u"--uid="_s)
                || arg.startsWith(u"--enforce_kernel_ipv6_support="_s)
                || arg.startsWith(u"--core_register_sanitization_enabled="_s)
                || arg.startsWith(u"--core_sanitization_enabled="_s)
                || arg.startsWith(u"--boringssl_sanitization_enabled="_s)
                || arg.startsWith(u"--hugepage_text="_s)) {
                continue;
            }
            kept.append(arg);
        }
        args = kept;
    }
    if (quirks.needsAcpSubcommand && !args.contains(u"acp"_s)) {
        // Without the "acp" subcommand these CLIs start their interactive TUI
        // instead of the ACP server and stall the handshake until timeout.
        args.append(u"acp"_s);
    }

    // Handle arguments for different ACP agents
    if (acpAgentIsGrok(settings)) {
        // Grok Build: grok agent stdio --model <model> --always-approve
        if (args.isEmpty()) {
            args = QStringList{u"agent"_s, u"stdio"_s};
        }
        int transport = args.lastIndexOf(u"stdio"_s);
        if (transport < 0) {
            transport = args.size();
        }

        QStringList flags;
        if (!model.isEmpty() && !args.contains(u"--model"_s) && !args.contains(u"-m"_s)) {
            flags << u"--model"_s << model;
        }
        if (settings.permissionMode == PermissionMode::AlwaysApprove
            && !args.contains(u"--always-approve"_s) && !args.contains(u"--yolo"_s)) {
            flags << u"--always-approve"_s;
        }

        QStringList out;
        for (int i = 0; i < transport; ++i) {
            out.append(args.at(i));
        }
        out += flags;
        for (int i = transport; i < args.size(); ++i) {
            out.append(args.at(i));
        }
        launch.args = out;
        return launch;
    }

    // Model flag for every agent whose CLI accepts --model (the quirks table
    // says which). Gemini wants it before its --acp flag; everyone else takes
    // it at the end.
    if (!model.isEmpty() && quirks.modelFlag && !args.contains(u"--model"_s) && !args.contains(u"-m"_s)) {
        const int acpIndex = args.indexOf(u"--acp"_s);
        if (acpIndex >= 0) {
            args.insert(acpIndex, u"--model"_s);
            args.insert(acpIndex + 1, model);
        } else {
            args << u"--model"_s << model;
        }
    }

    for (const QString &extra : quirks.extraArgs) {
        if (!args.contains(extra)) {
            args << extra;
        }
    }

    return launch;
}

QString AcpClient::resolvedCommand(const Settings &settings)
{
    return agentLaunch(settings).command;
}

QStringList AcpClient::agentArguments(const Settings &settings)
{
    return agentLaunch(settings).args;
}

void AcpClient::start()
{
    if (m_state == State::Starting || m_state == State::Ready) {
        return;
    }
    spawnProcess();
}

void AcpClient::cancelPendingPermission(bool keepBackgroundQuestion)
{
    cancelParkedMethods();
    if (!keepBackgroundQuestion || pendingBackgroundQuestionId().isEmpty()) {
        cancelPendingQuestion();
    }
    cancelAgentPermission();
}

void AcpClient::cancelAgentPermission()
{
    if (!hasPendingPermission()) {
        return;
    }
    QJsonObject outcome;
    outcome.insert(u"outcome"_s, u"cancelled"_s);
    QJsonObject result;
    result.insert(u"outcome"_s, outcome);
    replyResult(m_permissionRpcId, result);
    m_permissionRpcId = QJsonValue();
    m_permissionOptions = QJsonArray();
    m_permissionRequest = {};
}

QString AcpClient::pendingBackgroundQuestionId() const
{
    if (m_permissionQuestion && !m_subagentPermissionSession.isEmpty()) {
        return m_permissionRequest.toolCallId;
    }
    return (m_questionForm && m_questionForm->background) || !m_subagentQuestionSession.isEmpty()
        ? m_questionRequest.toolCallId : QString();
}

void AcpClient::cancelPendingQuestion(bool triggerParked)
{
    if (m_permissionQuestion) {
        const QString toolCallId = m_permissionRequest.toolCallId;
        QJsonObject outcome;
        outcome.insert(u"outcome"_s, u"cancelled"_s);
        QJsonObject result;
        result.insert(u"outcome"_s, outcome);
        replyResult(m_permissionRpcId, result);
        m_permissionRpcId = QJsonValue();
        m_permissionOptions = QJsonArray();
        m_permissionRequest = {};
        m_permissionQuestion = false;
        if (!toolCallId.isEmpty()) {
            Q_EMIT questionCancelled(toolCallId);
        }
        if (triggerParked) {
            askNextParkedMethod();
        }
        return;
    }
    if (!hasPendingQuestion()) {
        return;
    }
    const QString toolCallId = m_questionRequest.toolCallId;
    QJsonObject result;
    if (m_questionForm) {
        // ACP elicitation uses a three-action response, not the extension's
        // {cancelled, answer} shape.
        result.insert(u"action"_s, u"cancel"_s);
    } else {
        // Same shape as the ask_user answer, but cancelled: the agent must be
        // able to tell "the user dismissed this" apart from a real answer.
        result.insert(u"cancelled"_s, true);
        result.insert(u"answer"_s, QString());
    }
    replyResult(m_questionRpcId, result);
    m_questionRpcId = QJsonValue();
    m_questionRequest = {};
    m_questionForm.reset();
    if (!toolCallId.isEmpty()) {
        Q_EMIT questionCancelled(toolCallId);
    }
    if (triggerParked) {
        askNextParkedMethod();
    }
}

void AcpClient::answerQuestion(const QString &answer)
{
    if (m_permissionQuestion) {
        // A permission request used as an ask-user channel: match the user's
        // chosen label (or optionId) against all option fields optionLabels()
        // may have rendered so the selected optionId always goes back cleanly.
        const QString chosen = matchPermissionOptionId(m_permissionOptions, answer);
        QJsonObject outcome;
        if (chosen.isEmpty()) {
            outcome.insert(u"outcome"_s, u"cancelled"_s);
        } else {
            outcome.insert(u"outcome"_s, u"selected"_s);
            outcome.insert(u"optionId"_s, chosen);
        }
        QJsonObject result;
        result.insert(u"outcome"_s, outcome);
        replyResult(m_permissionRpcId, result);
        m_permissionRpcId = QJsonValue();
        m_permissionOptions = QJsonArray();
        m_permissionRequest = {};
        m_permissionQuestion = false;
        askNextParkedMethod();
        return;
    }
    if (!hasPendingQuestion()) {
        return;
    }
    QJsonObject result;
    if (m_questionForm && m_questionForm->acknowledgement) {
        if (answer == u"Continue"_s) {
            result.insert(u"action"_s, u"accept"_s);
            result.insert(u"content"_s, QJsonObject());
        } else {
            result.insert(u"action"_s, answer == u"Decline"_s ? u"decline"_s : u"cancel"_s);
        }
    } else if (m_questionForm && !m_questionForm->fields.isEmpty()) {
        ElicitationForm &form = *m_questionForm;
        const ElicitationField &field = form.fields.at(form.fieldIndex);
        QJsonValue value;
        bool valid = true;
        if (field.type == u"array"_s) {
            QJsonParseError error;
            const QJsonDocument selected = QJsonDocument::fromJson(answer.toUtf8(), &error);
            valid = error.error == QJsonParseError::NoError && selected.isArray();
            QJsonArray mapped;
            QSet<QString> seen;
            if (valid) {
                for (const QJsonValue &item : selected.array()) {
                    const QString label = item.toString();
                    const auto choice = field.values.constFind(label);
                    if (!item.isString() || seen.contains(label) || choice == field.values.cend()) { valid = false; break; }
                    seen.insert(label);
                    mapped.append(choice.value());
                }
                if (field.schema.value(u"minItems"_s).isDouble()) valid = valid && mapped.size() >= field.schema.value(u"minItems"_s).toInt();
                if (field.schema.value(u"maxItems"_s).isDouble()) valid = valid && mapped.size() <= field.schema.value(u"maxItems"_s).toInt();
            }
            if (valid) value = mapped;
        } else if (!field.options.isEmpty() || !field.noteChoice.isEmpty()) {
            const auto choice = field.values.constFind(answer);
            if (choice != field.values.cend()) value = choice.value();
            else if (!field.noteChoice.isEmpty()) {
                value = field.noteChoice;
                form.answers.insert(field.noteProperty, answer);
            } else valid = false;
        } else if (field.type == u"number"_s || field.type == u"integer"_s) {
            bool ok = false;
            const double number = answer.trimmed().toDouble(&ok);
            valid = ok && std::isfinite(number) && (field.type != u"integer"_s || std::floor(number) == number);
            if (field.schema.value(u"minimum"_s).isDouble()) valid = valid && number >= field.schema.value(u"minimum"_s).toDouble();
            if (field.schema.value(u"maximum"_s).isDouble()) valid = valid && number <= field.schema.value(u"maximum"_s).toDouble();
            if (valid) value = number;
        } else {
            value = answer;
            if (field.schema.value(u"minLength"_s).isDouble()) valid = answer.size() >= field.schema.value(u"minLength"_s).toInt();
            if (field.schema.value(u"maxLength"_s).isDouble()) valid = valid && answer.size() <= field.schema.value(u"maxLength"_s).toInt();
        }
        if (!valid) {
            presentElicitationField(u"Please provide a valid value for this field."_s);
            return;
        }
        form.answers.insert(field.property, value);
        if (++form.fieldIndex < form.fields.size()) {
            presentElicitationField();
            return;
        }
        result.insert(u"action"_s, u"accept"_s);
        result.insert(u"content"_s, form.answers);
    } else if (m_questionForm) {
        if (answer.trimmed().isEmpty()) {
            result.insert(u"action"_s, u"cancel"_s);
        } else {
            result.insert(u"action"_s, u"accept"_s);
            QJsonObject content;
            // The editor card asks one textual question. Map the answer onto
            // the first schema property, which is what a single-field form
            // means in practice.
            const auto &form = *m_questionForm;
            const QString property = form.property.isEmpty() ? u"answer"_s : form.property;
            const auto choice = form.values.constFind(answer);
            if (choice != form.values.constEnd()) {
                content.insert(property, choice.value());
            } else if (!form.noteChoice.isEmpty()) {
                content.insert(property, form.noteChoice);
                content.insert(form.noteProperty, answer);
            } else {
                content.insert(property, answer);
            }
            result.insert(u"content"_s, content);
        }
    } else if (answer.trimmed().isEmpty()) {
        result.insert(u"cancelled"_s, true);
        result.insert(u"answer"_s, QString());
    } else {
        result.insert(u"cancelled"_s, false);
        result.insert(u"answer"_s, answer);
    }
    replyResult(m_questionRpcId, result);
    m_questionRpcId = QJsonValue();
    m_questionRequest = {};
    m_questionForm.reset();
    askNextParkedMethod();
}

void AcpClient::skipQuestion()
{
    if (!hasPendingQuestion() || !m_questionForm || m_questionForm->fields.isEmpty()) return;
    ElicitationForm &form = *m_questionForm;
    if (form.fields.at(form.fieldIndex).required) return;
    if (++form.fieldIndex < form.fields.size()) {
        presentElicitationField();
        return;
    }
    const QJsonObject result{{u"action"_s, u"accept"_s}, {u"content"_s, form.answers}};
    replyResult(m_questionRpcId, result);
    m_questionRpcId = QJsonValue();
    m_questionRequest = {};
    m_questionForm.reset();
    askNextParkedMethod();
}

void AcpClient::finishLiveTools(const QString &message)
{
    for (auto it = m_liveTools.begin(); it != m_liveTools.end(); ++it) {
        ToolResult result;
        result.toolCallId = it.key();
        result.name = it.value().toolName;
        result.ok = false;
        result.cancelled = true;
        result.output = message;
        Q_EMIT toolFinished(result);
    }
    m_liveTools.clear();
    m_flatSubagentAnswers.clear();
    m_flatAnswerDelivered.clear();
    m_pendingFlatActivity.clear();
    m_pendingFlatProgress.clear();
    m_toolStreamed.clear();
    m_liveToolBytes = 0;
    m_toolStreamBytes = 0;
    m_terminalBytes = 0;
    m_toolProgressAt.clear();
    m_toolTerminals.clear();
    m_terminalTools.clear();
    m_lastToolCallId.clear();
}

void AcpClient::cancel()
{
    // A Stop means the turn and everything queued behind it are cancelled; a
    // queued prompt replayed after the agent answers session/cancel started a
    // turn the user had already stopped.
    m_queued.clear();
    cancelPendingPermission();
    if (m_turnRetryPending) {
        // The failed turn was waiting to be retried. Stop closes it here: a
        // cancelled turn must not resurrect itself through the retry timer.
        stopTurnRetry();
        m_turnRetryAttempt = 0;
        finishPrompt(u"cancelled"_s);
        return;
    }
    if (m_promptId != 0 && m_sessionId.isEmpty()) {
        // The prompt is pending but its session id was cleared (resetSession),
        // so session/cancel cannot be sent. Close the turn locally instead of
        // leaving it pending forever.
        finishLiveTools(u"Cancelled."_s);
        finishPrompt(u"cancelled"_s);
        return;
    }
    if (m_promptId != 0 && !m_sessionId.isEmpty()) {
        QJsonObject params;
        params.insert(u"sessionId"_s, m_sessionId);
        sendNotification(u"session/cancel"_s, params);
        finishLiveTools(u"Cancelled."_s);
        // An agent that ignores session/cancel leaves the prompt pending
        // forever, which keeps isBusy() true and makes every later prompt be
        // queued instead of sent. Give it a bounded grace period to answer and
        // then close the turn here.
        const int promptId = m_promptId;
        if (m_cancelGraceTimer) {
            m_cancelGraceTimer->stop();
            m_cancelGraceTimer->deleteLater();
        }
        auto *grace = new QTimer(this);
        grace->setSingleShot(true);
        grace->setInterval(qBound(5000, m_settings.toolCallTimeoutMs, 60000));
        connect(grace, &QTimer::timeout, this, [this, promptId] {
            if (m_promptId != promptId) {
                return;
            }
            // An agent that ignored session/cancel can still be streaming tool
            // updates into this window; those cards must be closed too, or they
            // spin in the transcript for the rest of the session.
            finishLiveTools(u"The turn was stopped before this finished."_s);
            m_pending.remove(promptId);
            m_promptId = 0;
            finishPrompt(QString(), u"The agent did not answer the cancellation in time."_s);
        });
        grace->start();
        m_cancelGraceTimer = grace;
    }
}

void AcpClient::stop()
{
    // Do this before the bookkeeping below clears m_promptId. A stop issued
    // while a turn is running (settings/workspace change) otherwise left the
    // owner busy forever, because every prompt callback bails while shutting
    // down and no failure was reported.
    const bool hadActiveTurn = m_promptId != 0;
    m_shuttingDown = true;
    stopTurnRetry();
    m_turnRetryAttempt = 0;
    if (m_startupTimer) {
        m_startupTimer->stop();
    }
    if (m_cancelGraceTimer) {
        m_cancelGraceTimer->stop();
        m_cancelGraceTimer->deleteLater();
        m_cancelGraceTimer = nullptr;
    }
    failAll(u"ACP agent disconnected."_s);
    releaseAllTerminals();
    if (m_process) {
        if (m_process->state() != QProcess::NotRunning) {
            m_process->disconnect(this);
            m_process->terminate();
            if (!m_process->waitForFinished(500)) {
                m_process->kill();
                m_process->waitForFinished(500);
            }
        }
        m_process->deleteLater();
        m_process = nullptr;
    }
    cancelPendingHostRpcs();
    m_lastParkedToolResult.reset();
    m_stdoutBuffer.clear();
    m_stderrBuffer.clear();
    m_antigravityAuthUrlOpened = false;
    m_discardingStdoutFrame = false;
    m_oversizedFrameReported = false;
    m_sessionId.clear();
    m_replayingLoad = false;
    m_promptId = 0;
    // Capabilities and commands belong to the agent that just went away.
    // Keeping them made the next agent inherit the previous one's slash
    // commands and feature flags.
    m_availableCommands = QJsonArray();
    m_loadSession = false;
    m_resumeSession = false;
    m_closeSession = false;
    m_embeddedContext = false;
    m_supportsSystemPromptAppend = false;
    m_mcpStdioCapable = true;
    m_mcpHttpCapable = false;
    m_protocolVersion = 1;
    m_permissionRpcId = QJsonValue();
    m_permissionOptions = QJsonArray();
    m_permissionRequest = {};
    m_permissionQuestion = false;
    m_questionRpcId = QJsonValue();
    m_questionRequest = {};
    m_questionForm.reset();
    // The agent process is going away, so parked RPCs cannot be answered
    // meaningfully; drop them with the rest of the session state.
    m_parkedMethods.clear();
    m_activeParked.reset();
    m_sessionGrants.clear();
    m_onceGrants.clear();
    m_queued.clear();
    m_sessionNotesSent = false;
    m_toolTerminals.clear();
    m_terminalTools.clear();
    m_agentModels.clear();
    m_currentModelId.clear();
    m_modelConfigId.clear();
    m_legacySetModel = false;
    m_modelSetInFlight = false;
    m_agentEfforts.clear();
    m_currentEffortId.clear();
    m_effortConfigId.clear();
    m_effortSetInFlight = false;
    m_agentModes.clear();
    m_currentModeId.clear();
    m_modeConfigId.clear();
    m_legacySetMode = false;
    m_modeSetInFlight = false;
    m_contextUsedTokens = 0;
    m_contextWindowSize = 0;
    if (m_state != State::Stopped) {
        setState(State::Stopped, u"Disconnected"_s);
    }
    if (hadActiveTurn) {
        Q_EMIT failed(u"The ACP agent was stopped before the turn finished."_s);
    }
}

void AcpClient::resetSession()
{
    // Any permission question posed in the outgoing session must be closed
    // before the session id goes away.
    cancelPendingPermission();
    disconnectSubagents(u"The ACP session was closed before this sub-agent reported a result."_s);
    // A new session is a new trust scope: approvals from the old one do not
    // carry over.
    m_sessionGrants.clear();
    m_onceGrants.clear();
    m_resumeSessionId.clear();
    m_queued.clear();
    m_sessionNotesSent = false;
    if (!m_availableCommands.isEmpty()) {
        // Slash commands belonged to the outgoing session; the next
        // session/new response replaces the list, and omission means none.
        setAvailableCommands(QJsonArray());
    }
    if (m_closeSession && !m_sessionId.isEmpty() && m_state == State::Ready) {
        QJsonObject params;
        params.insert(u"sessionId"_s, m_sessionId);
        sendRequest(u"session/close"_s, params, {}, 5000);
    }
    m_sessionId.clear();
    m_sessionOpening = false;
    m_replayingLoad = false;
    Q_EMIT sessionIdChanged(QString());
}

void AcpClient::detachSession()
{
    // Same reset as resetSession(), except the agent-side session is left
    // open: it still belongs to the conversation being forked.
    cancelPendingPermission();
    disconnectSubagents(u"The ACP session was detached before this sub-agent reported a result."_s);
    m_sessionGrants.clear();
    m_onceGrants.clear();
    m_resumeSessionId.clear();
    m_queued.clear();
    m_sessionNotesSent = false;
    if (!m_availableCommands.isEmpty()) {
        setAvailableCommands(QJsonArray());
    }
    m_sessionId.clear();
    m_sessionOpening = false;
    m_replayingLoad = false;
    Q_EMIT sessionIdChanged(QString());
}

void AcpClient::prompt(const QString &text)
{
    if (text.trimmed().isEmpty()) {
        return;
    }
    // The task a retry continuation quotes: a retry prompt overwrites
    // m_promptText with itself, and a chained retry must still name the
    // user's request, not the previous retry.
    m_taskPrompt = text;
    if (m_state != State::Ready) {
        m_queued.append(QueuedPrompt{text});
        if (m_state != State::Starting) {
            start();
        }
        return;
    }
    if (m_promptId != 0) {
        m_queued.append(QueuedPrompt{text});
        return;
    }
    // If session was reset but process is still ready, create a new session
    if (m_sessionId.isEmpty()) {
        openSession();
        m_queued.append(QueuedPrompt{text});
        return;
    }
    sendPromptNow(text);
}

void AcpClient::resolvePermission(PermissionDecision decision)
{
    resolvePermission(decision, QString());
}

void AcpClient::resolvePermission(PermissionDecision decision, const QString &toolCallId)
{
    // A parked client method is answered by running it or refusing it, not by
    // replying with a permission outcome.
    if (m_activeParked) {
        if (!toolCallId.isEmpty() && m_activeParked->request.toolCallId != toolCallId) {
            return;
        }
        const ParkedMethod parked = *m_activeParked;
        m_activeParked.reset();
        if (decision == PermissionDecision::Deny) {
            replyError(parked.rpcId, kServerError, u"Permission denied."_s);
            ToolResult result;
            result.toolCallId = parked.request.toolCallId;
            result.name = parked.request.toolName;
            result.ok = false;
            result.cancelled = true;
            result.output = u"Permission denied."_s;
            Q_EMIT toolFinished(result);
        } else {
            if (decision == PermissionDecision::AllowSession) {
                m_sessionGrants.insert(parked.grantKey);
            } else {
                m_onceGrants.insert(parked.grantKey);
            }
            m_lastParkedToolResult.reset();
            dispatchParkedMethod(parked);
            // The card was opened by askNextParkedMethod(); the handler only
            // answers the JSON-RPC, so without this it stayed "running" and
            // the end-of-turn sweep marked a successful write as cancelled.
            ToolResult result;
            if (m_lastParkedToolResult) {
                result = *m_lastParkedToolResult;
                m_lastParkedToolResult.reset();
                result.toolCallId = parked.request.toolCallId;
                if (result.name.isEmpty()) {
                    result.name = parked.request.toolName;
                }
            } else {
                result.toolCallId = parked.request.toolCallId;
                result.name = parked.request.toolName;
                result.ok = true;
                if (parked.method == u"terminal/create"_s) {
                    result.output = u"Terminal started."_s;
                } else if (parked.method == u"fs/delete_file"_s) {
                    result.output = u"File deleted."_s;
                } else if (parked.method == u"fs/edit_file"_s || parked.method == u"fs/multi_edit_file"_s) {
                    result.output = u"Edit completed."_s;
                } else if (parked.method == u"apply_patch"_s) {
                    result.output = u"Patch applied."_s;
                } else {
                    result.output = u"Write completed."_s;
                }
            }
            Q_EMIT toolFinished(result);
        }
        askNextParkedMethod();
        return;
    }
    if (!hasPendingPermission()) {
        return;
    }
    if (!toolCallId.isEmpty() && m_permissionRequest.toolCallId != toolCallId) {
        return;
    }
    if (decision != PermissionDecision::Deny) {
        // The approval covers the matching client method, so an agent that
        // announced its edit or command before asking is not asked twice.
        recordApprovalGrants(m_permissionRequest, decision);
    }
    if (decision == PermissionDecision::AllowSession) {
        // Remembered on the Kate side; the agent also gets allow_always when present.
    }
    QJsonObject outcome;
    if (decision == PermissionDecision::Deny) {
        outcome.insert(u"outcome"_s, u"selected"_s);
        outcome.insert(u"optionId"_s, pickPermissionOption(PermissionDecision::Deny));
    } else {
        outcome.insert(u"outcome"_s, u"selected"_s);
        outcome.insert(u"optionId"_s, pickPermissionOption(decision));
    }
    if (outcome.value(u"optionId"_s).toString().isEmpty()) {
        // No advertised option carried a matching kind. Picking the first one
        // could transmit a reject id for an approval, which silently inverts
        // the user's decision; cancelling keeps the tool call from running
        // without telling the agent it was refused.
        outcome.remove(u"optionId"_s);
        outcome.insert(u"outcome"_s, u"cancelled"_s);
    }
    QJsonObject result;
    result.insert(u"outcome"_s, outcome);
    replyResult(m_permissionRpcId, result);
    m_permissionRpcId = QJsonValue();
    m_permissionOptions = QJsonArray();
    m_permissionRequest = {};
    m_permissionQuestion = false;
    // An agent-initiated request that just resolved frees the question slot:
    // the next parked client method can be asked now.
    askNextParkedMethod();
}

void AcpClient::setState(State state, const QString &status)
{
    m_state = state;
    m_status = status;
    if (state == State::Ready || state == State::Failed || state == State::Stopped) {
        m_sessionOpening = false;
    }
}

QString AcpClient::sessionCwd() const
{
    if (!m_workspace.trimmed().isEmpty() && QFileInfo(m_workspace).isDir()) {
        return m_workspace;
    }
    return QDir::currentPath();
}

// MiniMax Code refuses session/new with "The OAuth credential file
// permissions are not private" when its own credentials under ~/.minimax/auth
// are readable by group or other (the agent itself writes them that way under
// a permissive umask). Tighten them to owner-only before launching: 0600 is
// what the agent demands, and nothing besides the agent reads those files.
void acpTightenMinimaxCredentials()
{
    const QString authRoot = QDir::homePath() + u"/.minimax/auth"_s;
    QDirIterator it(authRoot, {u"auth.json"_s, u"auth-state.json"_s}, QDir::Files,
                   QDirIterator::Subdirectories);
    const QFile::Permissions privateMode = QFile::ReadOwner | QFile::WriteOwner;
    while (it.hasNext()) {
        QFile credential(it.next());
        if ((credential.permissions() & ~privateMode) != 0) {
            credential.setPermissions(privateMode);
        }
    }
}

void AcpClient::spawnProcess(bool probeModels)
{
    if (m_process) {
        m_process->disconnect(this);
        if (m_process->state() != QProcess::NotRunning) {
            m_process->kill();
            m_process->waitForFinished(500);
        }
        m_process->deleteLater();
        m_process = nullptr;
    }
    m_shuttingDown = false;
    m_discardingStdoutFrame = false;
    m_oversizedFrameReported = false;
    m_stderrBuffer.clear();
    // A respawn is a new process/session. Leftovers from the previous one
    // (half a frame, live tool ids, one-turn grants) must not be applied to
    // the new agent.
    m_stdoutBuffer.clear();
    m_sessionId.clear();
    m_sessionOpening = false;
    m_replayingLoad = false;
    m_promptId = 0;
    m_lastToolCallId.clear();
    m_liveTools.clear();
    m_toolStreamed.clear();
    m_liveToolBytes = 0;
    m_toolStreamBytes = 0;
    m_terminalBytes = 0;
    m_toolProgressAt.clear();
    m_toolTerminals.clear();
    m_terminalTools.clear();
    m_onceGrants.clear();
    m_sessionGrants.clear();
    m_antigravityAuthUrlOpened = false;
    m_permissionRpcId = QJsonValue();
    m_permissionOptions = QJsonArray();
    m_permissionRequest = {};
    m_permissionQuestion = false;
    m_questionRpcId = QJsonValue();
    m_questionRequest = {};
    m_questionForm.reset();
    m_parkedMethods.clear();
    m_activeParked.reset();
    setState(State::Starting, u"Starting ACP agent…"_s);

    const AcpLaunch launch = agentLaunch(m_settings);
    if (launch.command.isEmpty()) {
        const QString configured = acpEffectiveCommand(m_settings);
        const QString message = configured.isEmpty()
            ? u"ACP agent command is empty. Pick an agent in Settings or set a command."_s
            : u"Could not find the ACP agent executable '%1'. Install it or fix the launch command in Settings."_s.arg(configured);
        setState(State::Failed, message);
        Q_EMIT failed(message);
        return;
    }

    m_process = new QProcess(this);
    m_process->setProgram(launch.command);
    m_process->setArguments(launch.args);
    m_process->setProcessChannelMode(QProcess::SeparateChannels);
    if (!m_workspace.trimmed().isEmpty() && QFileInfo(m_workspace).isDir()) {
        m_process->setWorkingDirectory(m_workspace);
    }
    m_process->setProcessEnvironment(processEnvironment());

    connect(m_process, &QProcess::readyReadStandardOutput, this, &AcpClient::onStdioReadyRead);
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        // A crash after a successful start is reported by finished(), with
        // the exit code and stderr. Reporting it here as "could not start"
        // was both wrong and a duplicate failure.
        if (error != QProcess::FailedToStart) {
            return;
        }
        if (m_shuttingDown) {
            return;
        }
        const QString message = u"Could not start ACP agent '%1': %2"_s.arg(m_process->program(), m_process->errorString());
        failAll(message);
        setState(State::Failed, message);
        Q_EMIT failed(message);
    });
    connect(m_process, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus) {
        if (m_shuttingDown) {
            return;
        }
        QString message = u"ACP agent exited (code %1)."_s.arg(exitCode);
        const QString stderrText = m_stderrBuffer.trimmed();
        if (!stderrText.isEmpty()) {
            // The exit code alone does not explain much; agents print their own
            // diagnostics (native module load failures, missing binaries, auth
            // problems) on stderr right before dying, and that is the useful part.
            const QStringList stderrLines = stderrText.split(u"\n"_s, Qt::SkipEmptyParts);
            QString detail;
            for (const QString &line : stderrLines) {
                detail += u"%1\n"_s.arg(line);
            }
            message += u" Stderr: %1"_s.arg(detail.trimmed());
        }
        failAll(message);
        setState(State::Failed, message);
        Q_EMIT failed(message);
    });
    connect(m_process, &QProcess::readyReadStandardError, this, [this] {
        const QString noise = QString::fromUtf8(m_process->readAllStandardError()).trimmed();
        if (!noise.isEmpty()) {
            // The buffer holds the agent's diagnostics for the whole lifetime
            // of the process and is pasted into the error message when it
            // exits. An agent that chatters on stderr would grow it without
            // bound, so the head and the tail are kept and the rest dropped -
            // the tail is where a failure summary lives.
            constexpr qsizetype kMaxStderrChars = 64 * 1024;
            m_stderrBuffer.append(u"%1\n"_s.arg(noise));
            if (m_stderrBuffer.size() > kMaxStderrChars) {
                m_stderrBuffer = u"[... earlier output dropped ...]\n"_s + m_stderrBuffer.right(kMaxStderrChars);
            }
            Q_EMIT logMessage(noise);
            if (acpAgentIsAntigravity(m_settings) && !m_antigravityAuthUrlOpened) {
                static const QRegularExpression authUrlPattern(
                    u"https://accounts\\.google\\.com/[^\\s\\\"'<>]+"_s);
                const auto match = authUrlPattern.match(m_stderrBuffer);
                if (match.hasMatch()) {
                    QString authUrl = match.captured();
                    while (!authUrl.isEmpty() && u".,);]"_s.contains(authUrl.back())) {
                        authUrl.chop(1);
                    }
                    const QUrl url(authUrl);
                    if (url.isValid() && url.scheme() == u"https"_s
                        && url.host() == u"accounts.google.com"_s) {
                        m_antigravityAuthUrlOpened = true;
                        if (!QDesktopServices::openUrl(url)) {
                            Q_EMIT logMessage(u"Could not open Antigravity sign-in URL: %1"_s.arg(authUrl));
                        }
                    }
                }
            }
        }
    });

    if (acpAgentIsMinimaxCode(m_settings)) {
        acpTightenMinimaxCredentials();
    }
    m_process->start();
    if (!m_process->waitForStarted(5000)) {
        // errorOccurred(FailedToStart) is delivered during waitForStarted and
        // already reported the failure. Do not report it a second time.
        if (m_state == State::Failed) {
            return;
        }
        const QString message = u"Could not start ACP agent '%1': %2"_s.arg(launch.command, m_process->errorString());
        failAll(message);
        setState(State::Failed, message);
        Q_EMIT failed(message);
        return;
    }

    // Retrying replaces the timer. The previous one must go first: it is still
    // parented to this and still counting, and a retry started inside the first
    // attempt's window would then be failed by that stale 30 s deadline.
    if (m_startupTimer) {
        m_startupTimer->stop();
        delete m_startupTimer;
    }
    m_startupTimer = new QTimer(this);
    m_startupTimer->setSingleShot(true);
    // Antigravity ACP authentication may wait for the user to finish its
    // browser OAuth flow. npx/uvx have to fetch and unpack a package on first
    // run, which can take longer than a plain local binary; give them room so
    // the first launch of a registry agent does not fail the handshake.
    const QString startupBase = executableName(launch.command);
    const bool packageRunner = startupBase == u"npx"_s || startupBase == u"uvx"_s
        || startupBase == u"npm"_s || startupBase == u"pnpm"_s || startupBase == u"bunx"_s;
    int startupTimeoutMs = 60000;
    if (acpAgentIsAntigravity(m_settings)) {
        startupTimeoutMs = 300000;
    } else if (packageRunner) {
        startupTimeoutMs = 180000;
    }
    // The initialize request carries the real deadline; the watchdog only backs
    // a handshake that stops between requests. It fires a little later so the
    // initialize timeout reports the failure once, with the method name.
    m_startupTimer->setInterval(startupTimeoutMs + 5000);
    connect(m_startupTimer, &QTimer::timeout, this, [this] {
        if (m_state == State::Starting) {
            const QString message = u"Timed out waiting for the ACP handshake."_s;
            failAll(message);
            setState(State::Failed, message);
            Q_EMIT failed(message);
        }
    });
    m_startupTimer->start();

    sendInitialize(startupTimeoutMs, probeModels);
}

QProcessEnvironment AcpClient::processEnvironment() const
{
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // GUI-launched editors often get a minimal PATH. Registry agents are mostly
    // npx/uvx packages installed under the user's tool managers, so make those
    // locations visible to both the parent-side lookup and the child process.
    {
        QString path = env.value(u"PATH"_s);
        QStringList entries = path.split(QDir::listSeparator(), Qt::SkipEmptyParts);
        for (const QString &dir : agentToolDirectories()) {
            if (QFileInfo(dir).isDir() && !entries.contains(dir)) {
                entries.append(dir);
            }
        }
        env.insert(u"PATH"_s, entries.join(QDir::listSeparator()));
    }
    const QString key = m_settings.acpApiKey.trimmed();
    if (!key.isEmpty()) {
        const QString envName = acpEffectiveApiKeyEnv(m_settings);
        if (!envName.isEmpty()) {
            env.insert(envName, key);
        }
        if (acpAgentIsGrok(m_settings)) {
            env.insert(u"XAI_API_KEY"_s, key);
            env.insert(u"GROK_CODE_XAI_API_KEY"_s, key);
        }
        if (acpAgentIsAntigravity(m_settings)) {
            env.insert(u"GEMINI_API_KEY"_s, key);
        }
    }

    // Registry entries can carry an env array (top-level and per-distribution)
    // naming variables the agent needs, e.g. which variable holds its API key
    // or feature flags. Merge it under the user's explicit key so the typed
    // credential always wins.
    const QJsonArray installed = QJsonDocument::fromJson(m_settings.acpInstalledAgents.toUtf8()).array();
    for (const QJsonValue &value : installed) {
        const QJsonObject agent = value.toObject();
        if (agent.value(u"id"_s).toString() != m_settings.acpAgentId) {
            continue;
        }
        auto mergeEnv = [&env](const QJsonValue &raw) {
            auto insert = [&env](const QString &name, const QString &value) {
                if (!name.isEmpty() && !env.contains(name)) {
                    env.insert(name, value);
                }
            };
            if (raw.isObject()) {
                // The registry schema uses a JSON object for env; older
                // records and some hand-written entries use [{name,value}].
                const QJsonObject map = raw.toObject();
                for (auto it = map.constBegin(); it != map.constEnd(); ++it) {
                    insert(it.key(), it.value().toString());
                }
                return;
            }
            for (const QJsonValue &row : raw.toArray()) {
                const QJsonObject obj = row.toObject();
                insert(obj.value(u"name"_s).toString(), obj.value(u"value"_s).toString());
            }
        };
        mergeEnv(agent.value(u"env"_s));
        const QJsonObject distribution = agent.value(u"distribution"_s).toObject();
        for (const QJsonValue &dist : {distribution.value(u"npx"_s), distribution.value(u"uvx"_s), distribution.value(u"binary"_s)}) {
            mergeEnv(dist.toObject().value(u"env"_s));
        }
        break;
    }

    // Only the legacy standalone C++/Chromium agy_acp_server binary needs the
    // 4KB page shim on >4KB hosts. The modern Go `agy` CLI runs natively and
    // must not get a spoofed sysconf(_SC_PAGESIZE).
    if (m_process && isLegacyAntigravityCommand(m_process->program()) && acpNeedsPageShim()) {
        const QString shim = acpPageShimPath(m_settings.acpAgentId);
        if (!shim.isEmpty()) {
            const QString currentPreload = env.value(u"LD_PRELOAD"_s);
            if (currentPreload.isEmpty()) {
                env.insert(u"LD_PRELOAD"_s, shim);
            } else if (!currentPreload.split(u':').contains(shim)) {
                env.insert(u"LD_PRELOAD"_s, currentPreload + u':' + shim);
            }
        }
    }
    return env;
}

void AcpClient::sendInitialize(int timeoutMs, bool probeModels)
{
    QJsonObject fs;
    fs.insert(u"readTextFile"_s, true);
    fs.insert(u"writeTextFile"_s, true);
    QJsonObject capabilities;
    capabilities.insert(u"fs"_s, fs);
    capabilities.insert(u"terminal"_s, true);
    capabilities.insert(u"subagents"_s, QJsonObject{});
    // Elicitation form is implemented; the value must be an object, not a bool.
    capabilities.insert(u"elicitation"_s, QJsonObject{{u"form"_s, QJsonObject{}}});
    // Config option support is a standard client-session capability. Kate
    // handles select options; advertising boolean support would promise
    // options sendSetConfigOption cannot send, so only select is implied.
    capabilities.insert(u"session"_s, QJsonObject{{u"configOptions"_s, QJsonObject{}}});
    // Kate-specific client methods agents may call are advertised under _meta,
    // where the protocol expects extensions. A top-level "kateai" field is
    // outside the schema and strict validators can reject initialize outright.
    capabilities.insert(u"_meta"_s, QJsonObject{
        {u"com.kateai/methods"_s, QJsonArray{u"_kateai/query_project_graph"_s, u"_kateai/write_plan_file"_s, u"_kateai/suggest"_s,
                                           u"_kateai/ask_user"_s, u"_kateai/todo_write"_s, u"_kateai/todo_read"_s,
                                           u"_kateai/exit_plan_mode"_s,
                                           u"_kateai/list_dir"_s, u"_kateai/edit_file"_s, u"_kateai/multi_edit_file"_s,
                                           u"_kateai/delete_file"_s, u"_kateai/grep"_s, u"_kateai/glob"_s,
                                           u"_kateai/apply_patch"_s,
                                           u"_kateai/lsp_diagnostics"_s, u"_kateai/lsp_symbols"_s, u"_kateai/lsp_hover"_s,
                                           u"_kateai/lsp_definition"_s, u"_kateai/lsp_references"_s, u"_kateai/lsp_code_actions"_s,
                                           u"_kateai/debug_status"_s, u"_kateai/debug_stack"_s, u"_kateai/debug_locals"_s,
                                           u"_kateai/debug_breakpoints"_s, u"_kateai/debug_select_frame"_s, u"_kateai/debug_select_thread"_s,
                                           u"_kateai/debug_snapshot"_s, u"_kateai/debug_set_breakpoint"_s, u"_kateai/debug_step"_s,
                                           u"_kateai/debug_eval"_s, u"_kateai/debug_session"_s, u"_kateai/debug_console"_s,
                                           u"_kateai/build_targets"_s, u"_kateai/build_run"_s, u"_kateai/terminal_run"_s,
                                           u"_kateai/new_task"_s, u"_kateai/subagent_transcript"_s,
                                           u"_kateai/web_search"_s, u"_kateai/web_fetch"_s,
                                           u"_kateai/skill"_s, u"_kateai/memory_write"_s,
                                           u"_kateai/read_tool_result"_s, u"_kateai/think"_s}},
    });

    QJsonObject clientInfo;
    // Some ACP agents (e.g. Google Antigravity) restrict third-party models
    // to specific known clients. Pretend to be Zed for those agents so we
    // can discover the full model list. Keyed by registry id via the quirks
    // table, so other gated agents can be added there.
    if (acpAgentQuirks(m_settings.acpAgentId, m_process->program()).spoofZedClientInfo) {
        clientInfo.insert(u"name"_s, u"zed"_s);
        clientInfo.insert(u"title"_s, u"Zed"_s);
    } else {
        clientInfo.insert(u"name"_s, u"kateai"_s);
        clientInfo.insert(u"title"_s, u"Kate AI"_s);
    }
#ifdef KATEAI_VERSION
    clientInfo.insert(u"version"_s, QStringLiteral(KATEAI_VERSION));
#else
    clientInfo.insert(u"version"_s, QStringLiteral(KATEAI_VERSION));
#endif

    QJsonObject params;
    params.insert(u"protocolVersion"_s, kAcpProtocolVersion);
    params.insert(u"clientCapabilities"_s, capabilities);
    params.insert(u"clientInfo"_s, clientInfo);

    sendRequest(u"initialize"_s, params, [this, probeModels](const QJsonObject &result, const QString &error) {
        if (m_shuttingDown) {
            return;
        }
        if (!error.isEmpty()) {
            setState(State::Failed, error);
            Q_EMIT failed(error);
            return;
        }
        // Negotiate like Zed does: send our maximum, accept whatever the agent
        // chose (clamped to what we speak), and gate optional features on it
        // instead of failing the handshake. A v2 agent that answers 2 is
        // clamped to our v1 and simply does not get the v2 features.
        const int agentVersion = result.value(u"protocolVersion"_s).toInt(kAcpProtocolVersion);
        m_protocolVersion = qMin(agentVersion, kAcpProtocolVersion);
        if (agentVersion != kAcpProtocolVersion) {
            Q_EMIT logMessage(u"ACP agent speaks protocol version %1; Kate AI negotiated %2."_s.arg(agentVersion).arg(m_protocolVersion));
        }
        const QJsonObject caps = result.value(u"agentCapabilities"_s).toObject();
        m_loadSession = caps.value(u"loadSession"_s).toBool() || caps.value(u"load_session"_s).toBool();
        m_embeddedContext = caps.value(u"promptCapabilities"_s).toObject().value(u"embeddedContext"_s).toBool();
        m_supportsSystemPromptAppend = caps.value(u"_meta"_s).toObject()
            .value(u"antigravity"_s).toObject()
            .value(u"systemPrompt"_s).toObject()
            .value(u"append"_s).toBool(false);
        QJsonObject sessionCaps = caps.value(u"sessionCapabilities"_s).toObject();
        if (sessionCaps.isEmpty()) {
            sessionCaps = caps.value(u"session_capabilities"_s).toObject();
        }
        const QJsonValue resumeCap = sessionCaps.value(u"resume"_s);
        const QJsonValue closeCap = sessionCaps.value(u"close"_s);
        const QJsonValue loadCap = sessionCaps.value(u"load"_s);
        m_resumeSession = !resumeCap.isUndefined() && !resumeCap.isNull();
        m_closeSession = !closeCap.isUndefined() && !closeCap.isNull();
        // ACP v2 moved load under sessionCapabilities; accept both spellings.
        if (!loadCap.isUndefined() && !loadCap.isNull()) {
            m_loadSession = true;
        }
        const QJsonValue mcpCapsValue = caps.value(u"mcpCapabilities"_s);
        if (mcpCapsValue.isObject()) {
            const QJsonObject mcpCaps = mcpCapsValue.toObject();
            m_mcpStdioCapable = mcpCaps.value(u"stdio"_s).toBool(false);
            m_mcpHttpCapable = mcpCaps.value(u"http"_s).toBool(false);
        } else {
            m_mcpStdioCapable = true;
            m_mcpHttpCapable = false;
        }
        m_authMethods = result.value(u"authMethods"_s).toArray();
        m_authRetryDone = false;
        if (probeModels && sessionCaps.value(u"options"_s).isObject()) {
            sendSessionOptions();
            return;
        }
        maybeAuthenticate(m_authMethods);
    }, timeoutMs);
}

void AcpClient::fetchModels()
{
    if (m_state == State::Ready) {
        Q_EMIT modelsReceived(m_agentModels);
        return;
    }
    if (m_state == State::Starting) {
        return;
    }
    start();
}

void AcpClient::probeModels()
{
    if (m_state == State::Stopped || m_state == State::Failed) {
        spawnProcess(true);
    }
}

void AcpClient::sendSessionOptions()
{
    sendRequest(u"session/options"_s, QJsonObject{{u"cwd"_s, sessionCwd()}},
                [this](const QJsonObject &result, const QString &error) {
        if (m_shuttingDown) {
            return;
        }
        m_startupTimer->stop();
        if (!error.isEmpty()) {
            setState(State::Failed, error);
            Q_EMIT failed(error);
            return;
        }
        ingestSessionModels(result, false);
    });
}

bool AcpClient::setModel(const QString &modelId)
{
    const QString id = modelId.trimmed();
    if (id.isEmpty() || id == m_currentModelId) {
        return true;
    }
    if (m_sessionId.isEmpty()) {
        return false;
    }
    if (!m_modelConfigId.isEmpty()) {
        sendSetConfigOption(id);
        return true;
    }
    if (m_legacySetModel) {
        sendSetSessionModel(id);
        return true;
    }
    return false;
}

void AcpClient::sendSetConfigOption(const QString &modelId)
{
    m_modelSetInFlight = true;
    QJsonObject params;
    params.insert(u"sessionId"_s, m_sessionId);
    params.insert(u"configId"_s, m_modelConfigId.isEmpty() ? u"model"_s : m_modelConfigId);
    // value_id variant: `value` is the option id. `type` is omitted.
    params.insert(u"value"_s, modelId);
    sendRequest(u"session/set_config_option"_s, params, [this, modelId](const QJsonObject &result, const QString &error) {
        m_modelSetInFlight = false;
        if (!error.isEmpty()) {
            Q_EMIT logMessage(u"Failed to set model: %1"_s.arg(error));
            if (m_legacySetModel) {
                sendSetSessionModel(modelId);
            }
            return;
        }
        m_settings.acpModel = modelId;
        if (result.contains(u"configOptions"_s) || result.contains(u"models"_s)) {
            ingestSessionModels(result, false);
        } else {
            m_currentModelId = modelId;
            Q_EMIT modelsReceived(m_agentModels);
        }
    });
}

void AcpClient::sendSetSessionModel(const QString &modelId)
{
    m_modelSetInFlight = true;
    QJsonObject params;
    params.insert(u"sessionId"_s, m_sessionId);
    params.insert(u"modelId"_s, modelId);
    sendRequest(u"session/set_model"_s, params, [this, modelId](const QJsonObject &result, const QString &error) {
        m_modelSetInFlight = false;
        if (!error.isEmpty()) {
            Q_EMIT logMessage(u"Failed to set model: %1"_s.arg(error));
            return;
        }
        m_settings.acpModel = modelId;
        if (result.contains(u"models"_s) || result.contains(u"configOptions"_s)) {
            ingestSessionModels(result, false);
        } else {
            m_currentModelId = modelId;
            Q_EMIT modelsReceived(m_agentModels);
        }
    });
}

bool AcpClient::isAuthFailureError(const QString &error)
{
    const QString lowerError = error.toLower();
    return lowerError.contains(u"auth"_s) || lowerError.contains(u"login"_s)
        || lowerError.contains(u"credential"_s) || lowerError.contains(u"oauth"_s)
        || lowerError.contains(u"api key"_s) || lowerError.contains(u"unauthorized"_s)
        || lowerError.contains(u"required"_s);
}

void AcpClient::maybeAuthenticate(const QJsonArray &authMethods, bool force)
{
    if (authMethods.isEmpty()) {
        openSession();
        return;
    }

    // Most ACP agents — including modern `agy acp` — use their own CLI login
    // session silently during session/new when no API key is configured.
    // Only the legacy standalone `agy_acp_server` requires an upfront
    // authenticate call before session/new. If session/new or session/load
    // later rejects with an auth error, it retries here with force=true.
    const QString configuredKey = m_settings.acpApiKey.trimmed();
    const bool hasConfiguredKey = !configuredKey.isEmpty();
    const QProcessEnvironment env = processEnvironment();
    const QString keyEnvName = acpEffectiveApiKeyEnv(m_settings);
    const bool hasEnvKey = (!keyEnvName.isEmpty() && !env.value(keyEnvName).trimmed().isEmpty())
        || (acpAgentIsAntigravity(m_settings) && !env.value(u"GEMINI_API_KEY"_s).trimmed().isEmpty());
    const bool hasAnyApiKey = hasConfiguredKey || hasEnvKey;

    if (!force && !hasConfiguredKey && !(m_process && isLegacyAntigravityCommand(m_process->program()))) {
        openSession();
        return;
    }

    const QString effectiveArgs = acpEffectiveArgs(m_settings);
    const bool codexAgent = m_settings.acpAgentId == u"codex-acp"_s
        || effectiveArgs.contains(u"@agentclientprotocol/codex-acp"_s);
    QString preferredMethod;
    if (codexAgent) {
        preferredMethod = u"chat-gpt"_s;
    } else if (acpAgentIsAntigravity(m_settings)) {
        // When an API key is available, select gemini-api-key; otherwise
        // select oauth-personal so Google OAuth runs instead of failing with
        // "GEMINI_API_KEY is not set".
        preferredMethod = hasAnyApiKey ? u"gemini-api-key"_s : u"oauth-personal"_s;
    }

    QJsonObject selectedMethod;
    QJsonObject fallbackMethod;
    auto methodIdOf = [](const QJsonObject &method) {
        QString id = method.value(u"id"_s).toString();
        if (id.isEmpty()) id = method.value(u"methodId"_s).toString();
        return id;
    };
    for (const QJsonValue &value : authMethods) {
        const QJsonObject method = value.toObject();
        const QString id = methodIdOf(method);
        if (fallbackMethod.isEmpty()) {
            fallbackMethod = method;
        }
        if (!preferredMethod.isEmpty() && id == preferredMethod) {
            selectedMethod = method;
            break;
        }
        if (selectedMethod.isEmpty()) {
            const QString type = method.value(u"type"_s).toString().toLower();
            const QString lowerId = id.toLower();
            const bool envLike = type == u"env"_s || lowerId.contains(u"api"_s)
                || lowerId.contains(u"key"_s) || lowerId.contains(u"env"_s)
                || lowerId.contains(u"token"_s);
            const bool interactive = type == u"agent"_s || type == u"terminal"_s
                || lowerId.contains(u"oauth"_s) || lowerId.contains(u"login"_s);
            if (hasAnyApiKey) {
                // Prefer a method that uses the configured key over an
                // interactive browser/terminal flow.
                if (envLike || !interactive) {
                    selectedMethod = method;
                }
            } else {
                // Without an API key, never choose an API-key method that will
                // immediately fail due to a missing key; pick an interactive
                // or OAuth method instead.
                if (!envLike) {
                    selectedMethod = method;
                }
            }
        }
    }
    if (selectedMethod.isEmpty()) {
        selectedMethod = fallbackMethod;
    }
    QString methodId = selectedMethod.value(u"id"_s).toString();
    if (methodId.isEmpty()) methodId = selectedMethod.value(u"methodId"_s).toString();
    if (methodId.isEmpty()) {
        openSession();
        return;
    }
    QJsonObject params;
    params.insert(u"methodId"_s, methodId);
    // Antigravity ACP (`agy acp`) accepts the API key in `_meta.apiKey` in
    // addition to GEMINI_API_KEY in the environment.
    const QString lowerMethodId = methodId.toLower();
    if (hasConfiguredKey
        && (lowerMethodId.contains(u"api"_s) || lowerMethodId.contains(u"key"_s)
            || lowerMethodId.contains(u"token"_s))) {
        params.insert(u"_meta"_s, QJsonObject{{u"apiKey"_s, configuredKey}});
    }
    sendRequest(u"authenticate"_s, params, [this, methodId](const QJsonObject &, const QString &error) {
        if (m_shuttingDown) {
            return;
        }
        if (!error.isEmpty()) {
            const QString message = u"ACP authentication (%1) failed: %2. Complete the agent's CLI login, then try again."_s.arg(methodId, error);
            setState(State::Failed, message);
            Q_EMIT failed(message);
            return;
        }
        openSession();
    }, acpAgentIsAntigravity(m_settings) ? 300000 : 30000);
}

void AcpClient::openSession()
{
    if (m_sessionOpening) {
        return;
    }
    m_sessionOpening = true;
    if (!m_resumeSessionId.isEmpty() && (m_loadSession || m_resumeSession)) {
        sendSessionLoadOrResume();
        return;
    }
    sendSessionNew();
}

void AcpClient::sendSessionNew()
{
    QJsonObject params;
    params.insert(u"cwd"_s, sessionCwd());
    params.insert(u"mcpServers"_s, mcpServersPayload());
    const QJsonObject meta = sessionMeta();
    if (!meta.isEmpty()) {
        params.insert(u"_meta"_s, meta);
    }
    sendRequest(u"session/new"_s, params, [this](const QJsonObject &result, const QString &error) {
        if (m_shuttingDown) {
            return;
        }
        if (!error.isEmpty()) {
            // Some agents only discover that they need the ACP authenticate
            // request when session/new rejects them. Retry once through the
            // advertised methods instead of failing the turn.
            if (!m_authRetryDone && !m_authMethods.isEmpty() && isAuthFailureError(error)) {
                m_authRetryDone = true;
                m_sessionOpening = false;
                maybeAuthenticate(m_authMethods, true);
                return;
            }
            setState(State::Failed, error);
            Q_EMIT failed(error);
            return;
        }
        m_sessionId = result.value(u"sessionId"_s).toString();
        if (m_sessionId.isEmpty()) {
            const QString message = u"ACP agent did not return a session id."_s;
            setState(State::Failed, message);
            Q_EMIT failed(message);
            return;
        }
        ingestSessionModels(result, true);
        if (m_shuttingDown) {
            return;
        }
        if (m_startupTimer) {
            m_startupTimer->stop();
        }
        setState(State::Ready, u"ACP ready"_s);
        Q_EMIT sessionIdChanged(m_sessionId);
        Q_EMIT ready();
        if (!m_queued.isEmpty() && m_promptId == 0) {
            const QueuedPrompt next = m_queued.takeFirst();
            sendPromptNow(next.text);
        }
    }, 0);
}

void AcpClient::sendSessionLoadOrResume()
{
    const QString method = m_resumeSession ? u"session/resume"_s : u"session/load"_s;
    m_replayingLoad = method == u"session/load"_s;
    QJsonObject params;
    params.insert(u"sessionId"_s, m_resumeSessionId);
    params.insert(u"cwd"_s, sessionCwd());
    params.insert(u"mcpServers"_s, mcpServersPayload());
    const QJsonObject meta = sessionMeta();
    if (!meta.isEmpty()) {
        params.insert(u"_meta"_s, meta);
    }
    sendRequest(method, params, [this, method](const QJsonObject &result, const QString &error) {
        if (m_shuttingDown) {
            return;
        }
        if (!error.isEmpty()) {
            m_replayingLoad = false;
            if (!m_authRetryDone && !m_authMethods.isEmpty() && isAuthFailureError(error)) {
                m_authRetryDone = true;
                m_sessionOpening = false;
                maybeAuthenticate(m_authMethods, true);
                return;
            }
            const QString lowerError = error.toLower();
            const bool resumeSuggestsLoad = method == u"session/resume"_s && m_loadSession
                && (lowerError.contains(u"session/load"_s)
                    || lowerError.contains(u"failed to read session"_s));
            const bool unknownSession = lowerError.contains(u"not found"_s)
                || lowerError.contains(u"unknown session"_s)
                || lowerError.contains(u"no such session"_s)
                || lowerError.contains(u"does not exist"_s);
            if (resumeSuggestsLoad || unknownSession) {
                if (method == u"session/resume"_s && m_loadSession) {
                    Q_EMIT logMessage(u"Session resume is unavailable; loading the saved session instead."_s);
                    m_resumeSession = false;
                    sendSessionLoadOrResume();
                    return;
                }
                Q_EMIT logMessage(u"The agent no longer has that session; starting a new one."_s);
                m_resumeSessionId.clear();
                sendSessionNew();
                return;
            }
            // A timeout or transient load failure must not silently start a
            // blank session while the transcript is full of old context.
            setState(State::Failed, error);
            Q_EMIT failed(error);
            return;
        }
        m_sessionId = m_resumeSessionId;
        ingestSessionModels(result, true);
        if (m_startupTimer) {
            m_startupTimer->stop();
        }
        setState(State::Ready, u"ACP ready"_s);
        Q_EMIT sessionIdChanged(m_sessionId);
        Q_EMIT ready();
        auto drainQueue = [this]() {
            if (!m_queued.isEmpty() && m_promptId == 0) {
                const QueuedPrompt next = m_queued.takeFirst();
                sendPromptNow(next.text);
            }
        };
        if (m_replayingLoad) {
            // session/load streams the old conversation as session/update.
            // Give the tail of that replay a moment to arrive before live
            // output starts, so history is not painted as a new answer.
            const QString loadedSession = m_sessionId;
            QTimer::singleShot(150, this, [this, loadedSession, drainQueue]() {
                if (m_sessionId != loadedSession) {
                    return;
                }
                m_replayingLoad = false;
                drainQueue();
            });
        } else {
            m_replayingLoad = false;
            drainQueue();
        }
    }, 0);
}

void AcpClient::sendPromptNow(const QString &text)
{
    stopTurnRetry();
    // Approval-once is scoped to the turn that asked for it.
    m_onceGrants.clear();
    // Every turn starts with a full retry budget. executeTurnRetry() restores
    // the spent count after this reset, so automatic retries count against one
    // budget instead of resetting it.
    m_turnRetryAttempt = 0;
    m_promptText = text;
    m_currentText.clear();
    m_currentThinking.clear();
    m_currentPlan = QJsonArray();
    m_toolCalls = QJsonArray();
    // The live tools of the previous turn are gone, so an update that omits
    // its id must not be filed under one of them.
    m_lastToolCallId.clear();
    // Tools may still be open if the previous turn was cancelled by force (an
    // agent ignoring session/cancel keeps streaming updates until the grace
    // window closes). Close their cards rather than dropping them silently, or
    // they spin in the transcript for the rest of the session.
    finishLiveTools(u"The previous turn was stopped before this finished."_s);

    QJsonObject params;
    params.insert(u"sessionId"_s, m_sessionId);
    QJsonArray prompt = promptBlocks(text);
    const bool includeSessionNotes = !m_sessionNotesSent;
    if (includeSessionNotes) {
        // The user's message stays first: agents treat the leading text block
        // as the request they answer. Kate's rules and client-method notes are
        // context, so they follow the message instead of burying it.
        prompt.insert(1, sessionNotesBlock());
    }
    params.insert(u"prompt"_s, prompt);
    const int promptRequestId = sendRequest(u"session/prompt"_s, params, [this](const QJsonObject &result, const QString &error) {
        if (m_shuttingDown) {
            return;
        }
        if (!error.isEmpty()) {
            // A transient drop of the agent's stream to its model provider is
            // recoverable: the session survives, so ask the agent to continue
            // instead of failing the turn in front of the user.
            if (scheduleTurnRetry(error)) {
                return;
            }
            finishPrompt(QString(), error);
            return;
        }
        const QString stopReason = result.value(u"stopReason"_s).toString(u"end_turn"_s);
        // A "max_tokens" stop is not an error, but the turn is unfinished:
        // the agent's model ran out of output tokens mid-response — almost
        // always while generating one oversized tool call, like a whole large
        // file in a single write. Agents like Mistral Vibe then loop announcing
        // the write without ever completing it. Continue the turn with
        // steering to split the work instead of surfacing a dead turn.
        if (stopReason == u"max_tokens"_s && scheduleOutputLimitRetry()) {
            return;
        }
        finishPrompt(stopReason);
    }, 0);
    // sendRequest invokes the completion callback synchronously when the
    // write fails; that callback cleared m_promptId. Assigning its return
    // value unconditionally put the dead id back and wedged the client busy
    // forever.
    m_promptId = m_pending.contains(promptRequestId) ? promptRequestId : 0;
    if (m_promptId != 0 && includeSessionNotes) {
        m_sessionNotesSent = true;
    }
}

QJsonArray AcpClient::promptBlocks(const QString &text) const
{
    // The user's message is the first block, not the last. Agents read the
    // leading text block as the user's request (session titles, slash-command
    // detection and the model's own reading of the turn all do), so sending
    // editor context first made them answer the context and ignore the
    // message. Context follows the message and is marked assistant-only so
    // agents that honour ACP annotations keep it out of the user's message.
    QJsonArray prompt;
    QJsonObject user;
    user.insert(u"type"_s, u"text"_s);
    user.insert(u"text"_s, text);
    prompt.append(user);

    if (!m_editorContext.trimmed().isEmpty()) {
        QJsonObject context;
        context.insert(u"type"_s, u"text"_s);
        const QString contextText = u"Editor context:\n"_s + m_editorContext.trimmed();
        context.insert(u"text"_s, contextText);
        context.insert(u"annotations"_s,
                       QJsonObject{{u"audience"_s, QJsonArray{u"assistant"_s}}});
        prompt.append(context);
    }
    return prompt;
}

QJsonObject AcpClient::sessionNotesBlock() const
{
    QStringList lines;
    // Grok Build gets the rules through session _meta.rules, and agents that
    // advertise _meta.antigravity.systemPrompt.append get them through
    // _meta.systemPrompt.append (see sessionMeta()).
    if (!acpAgentIsGrok(m_settings) && !m_supportsSystemPromptAppend) {
        if (!m_settings.globalRules.trimmed().isEmpty()) {
            lines.append(u"Rules the user set for every workspace:"_s);
            lines.append(m_settings.globalRules.trimmed());
        }
        if (!m_settings.extraSystemPrompt.trimmed().isEmpty()) {
            lines.append(m_settings.extraSystemPrompt.trimmed());
        }
    }
    if (!m_conversationContext.trimmed().isEmpty()) {
        lines.append(u"Prior dialogue from this Kate AI conversation, before the current request. "
                     u"Use it for conversational continuity. It may refer to an earlier workspace; "
                     u"the currently selected workspace is authoritative for files and tools:"_s);
        lines.append(m_conversationContext.trimmed());
    }
    lines.append(u"Kate AI shows your tool calls in its transcript. Kate also offers these client methods, "
                 u"which you may call when the capability is advertised:"_s);
    lines.append(u"- _kateai/write_plan_file {content}: publish the plan of a multi-step task as markdown the user can follow."_s);
    lines.append(u"- _kateai/suggest {suggestion, path?, line?}: offer an improvement the user did not ask for, instead of making the change."_s);
    lines.append(u"- _kateai/ask_user {question, options?, allow_freeform?}: ask the user something and wait for the answer (the call blocks until they reply; the answer is the result)."_s);
    lines.append(u"- _kateai/todo_write {todos: [{content, status}]} / _kateai/todo_read: keep the user's task checklist current; status is pending, in_progress, or completed."_s);
    lines.append(u"- _kateai/exit_plan_mode: notify Kate AI to leave plan mode once the plan is ready."_s);
    lines.append(u"- _kateai/list_dir {path?} / _kateai/grep {pattern, path?, glob?, case_insensitive?, context?} / _kateai/glob {pattern, path?}: read-only workspace inspection respecting Kate's sandbox."_s);
    lines.append(u"- _kateai/edit_file {path, old_string, new_string} / _kateai/multi_edit_file {path, edits} / _kateai/delete_file {path} / _kateai/apply_patch {patch}: edit workspace files through Kate's open-buffer bridge and permission policy."_s);
    lines.append(u"- _kateai/query_project_graph {query_type, node_id?, relationship?, source_id?, target_id?}: read the project's files, symbols and imports."_s);
    lines.append(u"- _kateai/lsp_diagnostics {path?, severity?}: read language-server diagnostics (errors/warnings) for a file, or workspace-wide when path is omitted. When no LSP server is running, the call reports that instead."_s);
    lines.append(u"- _kateai/lsp_symbols {path}, _kateai/lsp_hover {path, line, column?}, _kateai/lsp_definition {path, line, column?, symbol?}, _kateai/lsp_references {path, line, column?, symbol?, include_declaration?}, _kateai/lsp_code_actions {path, line?, column?}: the same read-only language-server answers the editor tools give."_s);
    lines.append(u"- _kateai/debug_status {include_output?}, _kateai/debug_stack {thread_id?, max_frames?}, _kateai/debug_locals {frame_level?, filter?}, _kateai/debug_breakpoints, _kateai/debug_select_frame {frame_level}, _kateai/debug_select_thread {thread_id}, _kateai/debug_snapshot {action?, label?, first?, second?}: inspect Kate's live debugger (DAP/GDB/LLDB)."_s);
    lines.append(u"- _kateai/debug_set_breakpoint {path?, line?, condition?, hit_condition?, log_message?, remove?, clear_all?}, _kateai/debug_step {action, path?, line?, timeout_ms?}, _kateai/debug_eval {expression}, _kateai/debug_session {action, target?}, _kateai/debug_console {command}: control Kate's live debugger (permission-gated)."_s);
    lines.append(u"- _kateai/build_targets, _kateai/build_run {target?}, _kateai/terminal_run {command, working_dir?}: inspect/trigger Kate's Build plugin and embedded Konsole terminal."_s);
    lines.append(u"- _kateai/web_search {query, max_results?, site?} / _kateai/web_fetch {url, timeout_ms?, max_bytes?}: search the web or fetch a web page using Kate's configured search provider."_s);
    lines.append(u"- _kateai/skill {name, task?} / _kateai/memory_write {name, content, scope?, description?} / _kateai/read_tool_result {id, offset?, max_chars?} / _kateai/think {thought}: load Kate skills, persist memory notes, page stored tool outputs, or record reasoning."_s);
    const QString roster = m_agentRosterProvider ? m_agentRosterProvider().trimmed() : QString();
    if (!roster.isEmpty()) {
        lines.append(u"- _kateai/new_task {description, agent?, mode?, include_transcript?, isolation?}: delegate a self-contained task to a Kate AI sub-agent on the team roster (pass the agent id shown in [id: ...])."_s);
        lines.append(u"- _kateai/subagent_transcript {task_id, offset?, max_chars?}: read the full sidechain transcript of a finished or running sub-agent."_s);
        lines.append(u"\nAvailable Kate AI sub-agent team (delegate with _kateai/new_task using the agent id):"_s);
        lines.append(roster);
    }
    if (m_projectGraph && m_projectGraph->getNodeCount() > 0) {
        const QString graph = m_projectGraph->contextSummary(40, 60, 2);
        if (!graph.trimmed().isEmpty()) {
            lines.append(u"\nProject graph summary (paths are workspace-relative; use _kateai/query_project_graph for details):"_s);
            lines.append(graph);
        }
    }
    QJsonObject block;
    block.insert(u"type"_s, u"text"_s);
    block.insert(u"text"_s, lines.join(u'\n'));
    // The notes are prompt context for the model, not something the user
    // typed. The annotation keeps them out of the user's message in agents
    // that support ACP annotations.
    block.insert(u"annotations"_s,
                 QJsonObject{{u"audience"_s, QJsonArray{u"assistant"_s}}});
    return block;
}

QJsonObject AcpClient::sessionMeta() const
{
    QJsonObject meta;
    const QString agentId = m_settings.acpAgentId;
    const QString command = acpEffectiveCommand(m_settings);
    Q_UNUSED(agentId);
    Q_UNUSED(command);

    QStringList rules;
    if (!m_settings.globalRules.trimmed().isEmpty()) {
        rules.append(m_settings.globalRules.trimmed());
    }
    if (!m_settings.extraSystemPrompt.trimmed().isEmpty()) {
        rules.append(m_settings.extraSystemPrompt.trimmed());
    }

    // Grok Build reads yoloMode / autoMode / rules from session _meta.
    if (acpAgentIsGrok(m_settings)) {
        if (m_settings.permissionMode == PermissionMode::AlwaysApprove) {
            meta.insert(u"yoloMode"_s, true);
        } else if (m_settings.permissionMode == PermissionMode::AcceptEdits) {
            meta.insert(u"autoMode"_s, true);
        }
        if (!rules.isEmpty()) {
            meta.insert(u"rules"_s, rules.join(u"\n\n"_s));
        }
    }

    // Antigravity ACP (`agy acp`) advertises _meta.antigravity.systemPrompt.append
    // and appends `_meta.systemPrompt.append` directly to the agent's system prompt.
    if (m_supportsSystemPromptAppend && !rules.isEmpty()) {
        meta.insert(u"systemPrompt"_s, QJsonObject{{u"append"_s, rules.join(u"\n\n"_s)}});
    }

    return meta;
}

QJsonArray AcpClient::mcpServersPayload() const
{
    QJsonArray out;
    for (const McpServerConfig &server : m_mcpServers) {
        if (!server.enabled) {
            continue;
        }
        QJsonObject obj;
        obj.insert(u"name"_s, server.name);
        if (server.transport == McpTransport::Http) {
            if (!m_mcpHttpCapable) {
                continue;
            }
            obj.insert(u"type"_s, u"http"_s);
            obj.insert(u"url"_s, server.url);
            QJsonArray headers;
            for (auto it = server.headers.constBegin(); it != server.headers.constEnd(); ++it) {
                QJsonObject header;
                header.insert(u"name"_s, it.key());
                header.insert(u"value"_s, it.value());
                headers.append(header);
            }
            obj.insert(u"headers"_s, headers);
        } else {
            if (!m_mcpStdioCapable) {
                continue;
            }
            // ACP requires an absolute executable path. Kate's config is typed
            // by the user and normally holds "npx"/"uvx"/"node", so resolve it
            // the same way a shell would.
            QString command = server.command.trimmed();
            if (command.isEmpty()) {
                continue;
            }
            if (!QFileInfo(command).isAbsolute()) {
                if (command.contains(u'/') || command.contains(u'\\')) {
                    const QString candidate = QDir(m_workspace).absoluteFilePath(command);
                    if (QFileInfo(candidate).isFile() && QFileInfo(candidate).isExecutable()) {
                        command = candidate;
                    } else {
                        continue;
                    }
                } else {
                    const QString resolved = QStandardPaths::findExecutable(command);
                    if (resolved.isEmpty()) {
                        const QString tool = findExecutableInToolDirs(command);
                        if (tool.isEmpty()) {
                            qWarning() << "KateAI: MCP server" << server.name
                                       << "was not passed to the agent: command not found:" << server.command;
                            continue;
                        }
                        command = tool;
                    } else {
                        command = resolved;
                    }
                }
            }
            obj.insert(u"command"_s, command);
            obj.insert(u"args"_s, QJsonArray::fromStringList(server.args));
            QJsonArray env;
            for (auto it = server.env.constBegin(); it != server.env.constEnd(); ++it) {
                QJsonObject row;
                row.insert(u"name"_s, it.key());
                row.insert(u"value"_s, it.value());
                env.append(row);
            }
            obj.insert(u"env"_s, env);
        }
        out.append(obj);
    }
    return out;
}

int AcpClient::sendRequest(const QString &method, const QJsonObject &params,
                           std::function<void(const QJsonObject &, const QString &)> done,
                           int timeoutMs)
{
    if (m_shuttingDown || m_failingAll) {
        if (done) {
            done(QJsonObject(), u"The ACP client is shutting down; the request was not sent."_s);
        }
        return 0;
    }
    // int wraps after 2^31 and would collide with live pending ids.
    if (m_nextId <= 0 || m_nextId == std::numeric_limits<int>::max()) {
        m_nextId = 1;
        while (m_pending.contains(m_nextId) && m_nextId < std::numeric_limits<int>::max()) {
            ++m_nextId;
        }
    }
    while (m_pending.contains(m_nextId) && m_nextId < std::numeric_limits<int>::max()) {
        ++m_nextId;
    }
    const int id = m_nextId++;
    Pending pending;
    pending.id = id;
    pending.method = method;
    pending.done = std::move(done);
    if (timeoutMs > 0) {
        auto *timer = new QTimer(this);
        timer->setSingleShot(true);
        timer->setInterval(timeoutMs);
        connect(timer, &QTimer::timeout, this, [this, id, method, timeoutMs, timer] {
            const auto it = m_pending.constFind(id);
            if (it == m_pending.constEnd()) {
                timer->deleteLater();
                return;
            }
            auto callback = it.value().done;
            m_pending.remove(id);
            timer->deleteLater();
            if (callback) {
                callback(QJsonObject(), u"ACP '%1' timed out after %2 ms."_s.arg(method).arg(timeoutMs));
            }
        });
        pending.timeout = timer;
        timer->start();
    }
    m_pending.insert(id, pending);

    QJsonObject message;
    message.insert(u"jsonrpc"_s, JsonRpcVersion);
    message.insert(u"id"_s, id);
    message.insert(u"method"_s, method);
    message.insert(u"params"_s, params);
    if (!writeMessage(message)) {
        // The request never reached the agent. Leaving it pending would wait
        // for an answer that cannot come - and session/prompt has no timeout,
        // so the turn would hang until the user stopped it.
        const auto it = m_pending.constFind(id);
        if (it != m_pending.constEnd()) {
            auto callback = it.value().done;
            QTimer *timer = it.value().timeout;
            m_pending.remove(id);
            if (timer) {
                timer->stop();
                timer->deleteLater();
            }
            if (callback) {
                callback(QJsonObject(), u"The ACP agent is not running, so the request could not be sent."_s);
            }
        }
        return id;
    }
    return id;
}

void AcpClient::sendNotification(const QString &method, const QJsonObject &params)
{
    QJsonObject message;
    message.insert(u"jsonrpc"_s, JsonRpcVersion);
    message.insert(u"method"_s, method);
    message.insert(u"params"_s, params);
    writeMessage(message);
}

bool AcpClient::writeMessage(const QJsonObject &message)
{
    if (!m_process || m_process->state() == QProcess::NotRunning) {
        return false;
    }
    QByteArray payload = QJsonDocument(message).toJson(QJsonDocument::Compact);
    payload.append('\n');
    // QProcess::write() is allowed to accept fewer bytes than requested. A
    // short write used to leave a partial frame on the wire and treat the
    // request as failed; loop until the whole frame is queued.
    qsizetype written = 0;
    while (written < payload.size()) {
        const qint64 n = m_process->write(payload.constData() + written, payload.size() - written);
        if (n <= 0) {
            return false;
        }
        written += n;
    }
    return true;
}

void AcpClient::replyResult(const QJsonValue &id, const QJsonObject &result)
{
    QJsonObject message;
    message.insert(u"jsonrpc"_s, JsonRpcVersion);
    message.insert(u"id"_s, id);
    message.insert(u"result"_s, result);
    writeMessage(message);
}

void AcpClient::replyError(const QJsonValue &id, int code, const QString &messageText)
{
    QJsonObject error;
    error.insert(u"code"_s, code);
    error.insert(u"message"_s, messageText);
    QJsonObject message;
    message.insert(u"jsonrpc"_s, JsonRpcVersion);
    message.insert(u"id"_s, id);
    message.insert(u"error"_s, error);
    writeMessage(message);
}

void AcpClient::onStdioReadyRead()
{
    if (!m_process) {
        return;
    }
    QPointer<AcpClient> self(this);
    // Read in bounded chunks instead of readAllStandardOutput(): a chatty
    // agent can make QProcess buffer a lot between readyRead deliveries, and
    // the frame buffer is the only structure that needs to grow.
    while (m_process && m_process->bytesAvailable() > 0) {
        const QByteArray chunk = m_process->read(64 * 1024);
        if (chunk.isEmpty()) {
            break;
        }
        if (!self || m_shuttingDown) {
            return;
        }
        if (m_discardingStdoutFrame) {
            const qsizetype newline = chunk.indexOf('\n');
            if (newline < 0) {
                continue;
            }
            m_discardingStdoutFrame = false;
            m_stdoutBuffer.append(chunk.mid(newline + 1));
        } else {
            m_stdoutBuffer.append(chunk);
        }
        handleBuffer();
        if (!self || m_shuttingDown) {
            return;
        }
        if (m_stdoutBuffer.size() > MaxFrameBytes) {
            m_stdoutBuffer.clear();
            m_discardingStdoutFrame = true;
            reportOversizedFrame();
            return;
        }
    }
}

void AcpClient::reportOversizedFrame()
{
    if (m_oversizedFrameReported) {
        return;
    }
    m_oversizedFrameReported = true;
    // A frame this large cannot be parsed, so the answer it carried is lost.
    // Dropping it silently left the turn without an answer: the agent waits
    // for a response to session/prompt, and that request has no timeout, so
    // the chat sat on "Working on it…" forever. Reporting the failure closes
    // the turn with a reason instead.
    const QString message = QStringLiteral("The agent sent a message larger than the %1 MiB limit, so the turn cannot continue.")
                                .arg(MaxFrameBytes / (1024 * 1024));
    // failAll() settles the pending prompt, and its callback reports the
    // failure itself. Without a prompt in flight there is nobody to report it.
    const bool hadPrompt = m_promptId != 0;
    failAll(message);
    setState(State::Failed, message);
    if (!hadPrompt) {
        Q_EMIT failed(message);
    }
}

void AcpClient::handleBuffer()
{
    QPointer<AcpClient> self(this);
    // A UTF-8 BOM before the first JSON frame is not part of the JSON text.
    if (m_stdoutBuffer.startsWith("\xEF\xBB\xBF")) {
        m_stdoutBuffer.remove(0, 3);
    }
    int newline = m_stdoutBuffer.indexOf('\n');
    while (newline >= 0) {
        if (!self || m_shuttingDown) {
            return;
        }
        if (newline > MaxFrameBytes) {
            // A single line this long cannot be a protocol frame. It is
            // dropped, and the turn is failed: the frame it belonged to is
            // lost, and the agent would otherwise wait for an answer that
            // never comes.
            m_stdoutBuffer.remove(0, newline + 1);
            reportOversizedFrame();
            return;
        }
        QByteArray line = m_stdoutBuffer.left(newline);
        m_stdoutBuffer.remove(0, newline + 1);
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        const QByteArray trimmed = line.trimmed();
        if (!trimmed.isEmpty() && trimmed.startsWith('{')) {
            QJsonParseError parseError;
            const QJsonDocument doc = QJsonDocument::fromJson(trimmed, &parseError);
            if (parseError.error == QJsonParseError::NoError && doc.isObject()) {
                handleMessage(doc.object());
                if (!self || m_shuttingDown) {
                    return;
                }
            } else {
                Q_EMIT logMessage(u"Ignored malformed ACP JSON-RPC frame: %1"_s.arg(parseError.errorString()));
            }
        }
        newline = m_stdoutBuffer.indexOf('\n');
    }
}

void AcpClient::handleMessage(const QJsonObject &message)
{
    const QJsonValue idValue = message.value(u"id"_s);
    const bool hasValidId = !idValue.isUndefined() && !idValue.isNull();
    if (message.contains(u"method"_s)) {
        if (hasValidId) {
            handleIncomingRequest(message);
        } else {
            handleNotification(message);
        }
        return;
    }
    if (hasValidId) {
        handleResponse(message);
    }
}

void AcpClient::handleResponse(const QJsonObject &message)
{
    // Our request ids are always integers, but a reply that quotes the id as a
    // string ("1000") would otherwise map to 0 here and be dropped, leaving the
    // request to end only on its timeout -- and session/prompt has none, so the
    // turn would hang. Accept a string only when it is wholly numeric, so a
    // non-numeric id can never collide with a real request.
    const QJsonValue idValue = message.value(u"id"_s);
    int id = 0;
    if (idValue.isDouble()) {
        id = idValue.toInt();
    } else if (idValue.isString()) {
        bool ok = false;
        const int parsed = idValue.toString().toInt(&ok);
        // "123abc" -> toInt() returns 123; only wholly numeric ids may route.
        if (!ok || QString::number(parsed) != idValue.toString().trimmed()) {
            return;
        }
        id = parsed;
    } else {
        return;
    }
    const auto it = m_pending.find(id);
    if (it == m_pending.end()) {
        return;
    }
    Pending pending = it.value();
    m_pending.erase(it);
    if (pending.timeout) {
        pending.timeout->stop();
        pending.timeout->deleteLater();
    }
    if (!pending.done) {
        return;
    }
    if (message.contains(u"error"_s)) {
        const QJsonValue errorValue = message.value(u"error"_s);
        QString messageText;
        QString details;
        if (errorValue.isObject()) {
            const QJsonObject error = errorValue.toObject();
            messageText = error.value(u"message"_s).toString();
            const QJsonValue data = error.value(u"data"_s);
            if (data.isObject()) {
                const QJsonObject dataObj = data.toObject();
                details = dataObj.value(u"details"_s).toString();
                if (details.isEmpty()) {
                    details = dataObj.value(u"message"_s).toString();
                }
                if (details.isEmpty() && dataObj.value(u"error"_s).isObject()) {
                    details = dataObj.value(u"error"_s).toObject().value(u"message"_s).toString();
                } else if (details.isEmpty() && dataObj.value(u"error"_s).isString()) {
                    details = dataObj.value(u"error"_s).toString();
                }
            } else if (data.isString()) {
                details = data.toString();
            }
        } else if (errorValue.isString()) {
            messageText = errorValue.toString();
        }
        if (messageText.isEmpty()) {
            messageText = u"ACP request failed."_s;
        }
        // Agents like MiniMax Code answer with a generic message ("Internal
        // error") and put the actual explanation in error.data.details. Without
        // it the user sees "Error: Internal error" and no way forward.
        if (!details.isEmpty() && !messageText.contains(details)) {
            messageText += u": %1"_s.arg(details);
        }
        pending.done(QJsonObject(), messageText);
        return;
    }
    pending.done(message.value(u"result"_s).toObject(), QString());
}

void AcpClient::handleIncomingRequest(const QJsonObject &message)
{
    const QString method = kateClientMethod(message.value(u"method"_s).toString());
    const QJsonValue id = message.value(u"id"_s);
    QJsonObject params = message.value(u"params"_s).toObject();
    const QString requestSession = params.value(u"sessionId"_s).toString();
    if (!requestSession.isEmpty() && !m_sessionId.isEmpty() && requestSession != m_sessionId) {
        const auto child = m_subagentSessions.constFind(requestSession);
        if (child == m_subagentSessions.cend()) {
            replyError(id, kInvalidParams, u"This request belongs to a session that is no longer active."_s);
            return;
        }
        // Use the child's working directory while retaining the existing
        // permission and sandbox checks on the host operation.
        QString cwd = child->cwd;
        for (auto parent = m_subagentSessions.constFind(child->parentId);
             cwd.isEmpty() && parent != m_subagentSessions.cend();
             parent = m_subagentSessions.constFind(parent->parentId)) {
            cwd = parent->cwd;
        }
        if (!cwd.isEmpty() && method == u"terminal/create"_s) {
            const QString requested = params.value(u"cwd"_s).toString();
            if (requested.isEmpty() || (QDir::isRelativePath(requested) && !requested.startsWith(u"file:"_s))) {
                params.insert(u"cwd"_s, QDir(cwd).absoluteFilePath(requested));
            }
        }
        if (!cwd.isEmpty() && method.startsWith(u"fs/"_s)) {
            const QString path = params.value(u"path"_s).toString();
            if (!path.isEmpty() && QDir::isRelativePath(path) && !path.startsWith(u"file:"_s)) {
                params.insert(u"path"_s, QDir(cwd).absoluteFilePath(path));
            }
        }
    }
    if (method.startsWith(u"terminal/"_s) && method != u"terminal/create"_s) {
        const Terminal *terminal = m_terminals.value(params.value(u"terminalId"_s).toString());
        const QString session = requestSession.isEmpty() ? m_sessionId : requestSession;
        if (terminal && terminal->sessionId != session) {
            replyError(id, kInvalidParams, u"This terminal belongs to a different session."_s);
            return;
        }
    }

    if (method == u"session/request_permission"_s) {
        handleRequestPermission(id, params);
        return;
    }
    if (method == u"fs/read_text_file"_s || method == u"fs/read_file"_s
        || method == u"read_file"_s || method == u"read_text_file"_s || method == u"view_file"_s) {
        handleFsRead(id, params);
        return;
    }
    if (method == u"fs/write_text_file"_s || method == u"fs/write_file"_s
        || method == u"write_file"_s || method == u"write_text_file"_s || method == u"create_file"_s) {
        handleFsWrite(id, params);
        return;
    }
    if (method == u"fs/edit_file"_s || method == u"edit_file"_s) {
        handleFsEdit(id, params);
        return;
    }
    if (method == u"fs/multi_edit_file"_s || method == u"multi_edit_file"_s) {
        handleFsMultiEdit(id, params);
        return;
    }
    if (method == u"fs/delete_file"_s || method == u"fs/remove_file"_s || method == u"delete_file"_s) {
        handleFsDelete(id, params);
        return;
    }
    if (method == u"fs/list_directory"_s || method == u"list_dir"_s) {
        handleFsListDir(id, params);
        return;
    }
    if (method == u"fs/grep"_s || method == u"grep"_s) {
        handleFsGrep(id, params);
        return;
    }
    if (method == u"fs/glob"_s || method == u"glob"_s) {
        handleFsGlob(id, params);
        return;
    }
    if (method == u"apply_patch"_s) {
        handleApplyPatch(id, params);
        return;
    }
    if (method == u"exit_plan_mode"_s) {
        handleExitPlanMode(id, params);
        return;
    }
    if (method == u"write_plan_file"_s) {
        handleWritePlanFile(id, params);
        return;
    }
    if (method == u"suggest"_s) {
        handleSuggest(id, params);
        return;
    }
    if (method == u"terminal/create"_s) {
        handleTerminalCreate(id, params);
        return;
    }
    if (method == u"terminal/output"_s) {
        handleTerminalOutput(id, params);
        return;
    }
    if (method == u"terminal/wait_for_exit"_s) {
        handleTerminalWait(id, params);
        return;
    }
    if (method == u"terminal/kill"_s) {
        handleTerminalKill(id, params);
        return;
    }
    if (method == u"terminal/release"_s) {
        handleTerminalRelease(id, params);
        return;
    }
    if (method == u"terminal/send_input"_s) {
        handleTerminalSendInput(id, params);
        return;
    }
    if (method == u"query_project_graph"_s) {
        handleQueryProjectGraph(id, params);
        return;
    }
    if (method == u"lsp_diagnostics"_s) {
        handleLspDiagnostics(id, params);
        return;
    }
    if (method == u"lsp_symbols"_s) {
        handleLspSymbols(id, params);
        return;
    }
    if (method == u"lsp_hover"_s) {
        handleLspHover(id, params);
        return;
    }
    if (method == u"lsp_definition"_s) {
        handleLspDefinition(id, params);
        return;
    }
    if (method == u"lsp_references"_s) {
        handleLspReferences(id, params);
        return;
    }
    if (method == u"lsp_code_actions"_s) {
        handleLspCodeActions(id, params);
        return;
    }
    if (method == u"debug_status"_s || method == u"debug_stack"_s || method == u"debug_locals"_s
        || method == u"debug_breakpoints"_s || method == u"debug_select_frame"_s
        || method == u"debug_select_thread"_s || method == u"debug_snapshot"_s
        || method == u"debug_set_breakpoint"_s || method == u"debug_step"_s
        || method == u"debug_eval"_s || method == u"debug_session"_s
        || method == u"debug_console"_s || method == u"build_targets"_s
        || method == u"build_run"_s || method == u"terminal_run"_s) {
        handleKateToolMethod(method, id, params);
        return;
    }
    if (method == u"ask_user"_s) {
        handleAskUser(id, params);
        return;
    }
    if (method == u"todo_write"_s) {
        handleTodoWrite(id, params);
        return;
    }
    if (method == u"todo_read"_s) {
        handleTodoRead(id, params);
        return;
    }
    if (method == u"think"_s) {
        handleThink(id, params);
        return;
    }
    if (method == u"new_task"_s || method == u"subagent_transcript"_s
        || method == u"web_search"_s || method == u"web_fetch"_s
        || method == u"skill"_s || method == u"memory_write"_s
        || method == u"read_tool_result"_s) {
        handleHostToolMethod(method, id, params);
        return;
    }
    // ACP v2 draft: elicitation is the standardized ask-the-user channel.
    if (method == u"elicitation/create"_s) {
        handleElicitationCreate(id, params);
        return;
    }
    replyError(id, kMethodNotFound, u"Method not found: %1"_s.arg(method));
}

void AcpClient::handleNotification(const QJsonObject &message)
{
    const QString method = message.value(u"method"_s).toString();
    const QJsonObject params = message.value(u"params"_s).toObject();
    if (method == u"$/cancel_request"_s && m_questionForm
        && params.value(u"requestId"_s) == m_questionRpcId) {
        cancelPendingQuestion();
        return;
    }
    if (m_replayingLoad) {
        // session/load replays history through session/update. Rendering it
        // again would duplicate the prior conversation in the live transcript.
        return;
    }
    const QString notificationSession = params.value(u"sessionId"_s).toString();
    if (method == u"session/update"_s || method == u"x.ai/session/update"_s) {
        QJsonObject update = params.value(u"update"_s).toObject();
        if (update.isEmpty()) {
            update = params;
        }
        QString routedSession = m_codexFallbackSessions.value(notificationSession, notificationSession);
        const QString kind = update.value(u"sessionUpdate"_s).toString();
        if ((routedSession.isEmpty() || routedSession == m_sessionId)
            && (kind == u"tool_call"_s || kind == u"tool_call_update"_s || kind == u"plan"_s
                || kind == u"agent_message_chunk"_s || kind == u"agent_thought_chunk"_s)) {
            const QString parent = legacySubtaskParent(update);
            const QString child = m_codexFallbackSessions.value(parent, parent);
            if (m_subagentSessions.contains(child)) routedSession = child;
        }
        if (!handleSubagentUpdate(routedSession, update)) {
            handleSessionUpdate(update);
        }
        return;
    }
    if (!notificationSession.isEmpty() && notificationSession != m_sessionId) {
        return;
    } else if (method == u"config_option_update"_s) {
        ingestSessionModels(params, false);
    } else if (method == u"available_commands_update"_s) {
        // Some non-conforming agents send this as a top-level notification.
        // The protocol-defined form is a session/update variant, handled in
        // handleSessionUpdate(); keep this as a compatibility fallback.
        const QJsonArray commands = params.value(u"availableCommands"_s).toArray();
        setAvailableCommands(commands.isEmpty() ? params.value(u"commands"_s).toArray() : commands);
    }
}

void AcpClient::setAvailableCommands(const QJsonArray &commands)
{
    m_availableCommands = commands;
    Q_EMIT availableCommandsChanged(m_availableCommands);
    Q_EMIT logMessage(u"Agent advertised %1 slash command(s)."_s.arg(m_availableCommands.size()));
}

// A plan entry's content is an array of content blocks in the ACP spec, but
// agents in the wild also send a single block or a bare string (see
// toolContentText() for the same story on tool content). Every variant has to
// end up as the step's description, or the todo list renders blank rows.
static QString planEntryText(const QJsonValue &content)
{
    QStringList parts;
    const QJsonArray blocks = content.isArray() ? content.toArray() : QJsonArray{content};
    for (const QJsonValue &item : blocks) {
        const QString text = contentBlockText(item);
        if (!text.isEmpty()) {
            parts.append(text);
        }
    }
    return parts.join(u' ').trimmed();
}

bool AcpClient::hasRunningSubagent(const QString &taskId) const
{
    return std::any_of(m_subagentSessions.cbegin(), m_subagentSessions.cend(), [&taskId](const SubagentSession &child) {
        return !taskId.isEmpty() && child.taskId == taskId;
    });
}

bool AcpClient::subagentActivityConfirmed(const QString &taskId) const
{
    return std::any_of(m_subagentSessions.cbegin(), m_subagentSessions.cend(), [&taskId](const SubagentSession &child) {
        return !taskId.isEmpty() && child.taskId == taskId
            && (child.state == u"running"_s || child.state == u"requires_action"_s);
    });
}

bool AcpClient::canCancelSubagent(const QString &taskId) const
{
    return std::any_of(m_subagentSessions.cbegin(), m_subagentSessions.cend(), [&taskId](const SubagentSession &child) {
        return !taskId.isEmpty() && child.taskId == taskId && child.canCancel;
    });
}

void AcpClient::cancelSubagent(const QString &taskId)
{
    for (auto it = m_subagentSessions.cbegin(); it != m_subagentSessions.cend(); ++it) {
        if (it->taskId == taskId && it->canCancel && !taskId.isEmpty()) {
            sendNotification(u"session/cancel"_s, QJsonObject{{u"sessionId"_s, it.key()}});
            cancelSubagentRequests(it.key());
            return;
        }
    }
}

void AcpClient::cancelSubagentRequests(const QString &sessionId)
{
    cancelParkedMethods(/*keepSubagents=*/false, sessionId);
    if (m_subagentQuestionSession == sessionId && hasPendingQuestion() && !m_permissionQuestion) {
        cancelPendingQuestion(false);
    }
    if (m_subagentPermissionSession == sessionId && (hasPendingPermission() || m_permissionQuestion)) {
        if (m_permissionQuestion) {
            cancelPendingQuestion(false);
        } else {
            const QString toolCallId = m_permissionRequest.toolCallId;
            cancelAgentPermission();
            Q_EMIT subagentPermissionCancelled(toolCallId);
        }
    }
    askNextParkedMethod();
}

bool AcpClient::makeSubagentSlot()
{
    if (m_subagentSessions.size() < 256) return true;

    QSet<QString> inUse;
    for (const SubagentSession &child : std::as_const(m_subagentSessions)) {
        inUse.insert(child.parentId);
    }
    if (hasPendingQuestion()) inUse.insert(m_subagentQuestionSession);
    if (hasPendingPermission() || m_permissionQuestion) inUse.insert(m_subagentPermissionSession);
    if (m_activeParked) inUse.insert(m_activeParked->params.value(u"sessionId"_s).toString());
    for (const ParkedMethod &parked : std::as_const(m_parkedMethods)) {
        inUse.insert(parked.params.value(u"sessionId"_s).toString());
    }

    auto oldest = m_subagentSessions.end();
    for (auto it = m_subagentSessions.begin(); it != m_subagentSessions.end(); ++it) {
        if (it->state != u"idle"_s || !it->taskId.isEmpty() || inUse.contains(it.key())) continue;
        if (oldest == m_subagentSessions.end() || it->idleOrder < oldest->idleOrder) oldest = it;
    }
    if (oldest == m_subagentSessions.end()) return false;
    const QString fallbackThread = m_codexFallbackSessions.key(oldest.key());
    if (!fallbackThread.isEmpty()) m_codexFallbackSessions.remove(fallbackThread);
    m_subagentSessions.erase(oldest);
    return true;
}

void AcpClient::disconnectSubagents(const QString &message)
{
    const auto sessions = std::exchange(m_subagentSessions, {});
    m_codexFallbackSessions.clear();
    m_subagentIdleOrder = 0;
    for (const SubagentSession &child : sessions) {
        if (!child.taskId.isEmpty()) {
            ToolResult result;
            result.toolCallId = child.taskId;
            result.name = subtaskToolName();
            result.ok = false;
            result.interrupted = true;
            result.output = message;
            Q_EMIT toolFinished(result);
        }
    }
    m_subagentPermissionSession.clear();
    m_subagentQuestionSession.clear();
    m_rootSubagentMessage = {};
}

bool AcpClient::handleSubagentUpdate(const QString &sessionId, const QJsonObject &update)
{
    const QString kind = update.value(u"sessionUpdate"_s).toString();
    const bool root = sessionId.isEmpty() || sessionId == m_sessionId;
    if (kind == u"subagent_spawned"_s || kind == u"subagent_state_update"_s) {
        // Earlier ACP v1 adapters used separate announcement and state updates.
        QJsonObject normalized = update;
        normalized.insert(u"sessionUpdate"_s, u"subagent_update"_s);
        normalized.insert(u"sessionId"_s, firstStringField(update, {u"childSessionId"_s, u"sessionId"_s}));
        if (kind == u"subagent_spawned"_s) {
            normalized.insert(u"title"_s, firstStringField(update, {u"title"_s, u"name"_s}));
            normalized.insert(u"description"_s, firstStringField(update, {u"task"_s, u"prompt"_s, u"description"_s}));
            normalized.insert(u"state"_s, QJsonObject{{u"state"_s, u"running"_s}});
        } else {
            const QString status = firstStringField(update, {u"status"_s, u"state"_s});
            const QString reason = status == u"completed"_s ? u"end_turn"_s
                : status == u"failed"_s ? u"error"_s : status;
            normalized.insert(u"state"_s, QJsonObject{
                {u"state"_s, status == u"running"_s ? u"running"_s : status == u"disconnected"_s ? u"unknown"_s : u"idle"_s},
                {u"stopReason"_s, reason},
                {u"error"_s, update.value(u"error"_s)},
            });
        }
        return handleSubagentUpdate(sessionId, normalized);
    }
    if (kind == u"subagent_update"_s) {
        const QString parentId = root ? m_sessionId : sessionId;
        const QString childId = update.value(u"sessionId"_s).toString();
        if (parentId.isEmpty() || childId.isEmpty() || childId.size() > 1024
            || childId == m_sessionId || childId == parentId
            || (!root && !m_subagentSessions.contains(parentId))) {
            return true;
        }
        // An adapter may start with legacy collaboration metadata and later
        // announce the same thread as a native ACP child. Adopt its existing
        // card rather than creating a duplicate.
        if (root && !m_subagentSessions.contains(childId)) {
            const QString fallbackId = m_codexFallbackSessions.take(childId);
            auto fallback = m_subagentSessions.find(fallbackId);
            if (!fallbackId.isEmpty() && fallback != m_subagentSessions.end()) {
                SubagentSession child = fallback.value();
                m_subagentSessions.erase(fallback);
                child.parentId = parentId;
                m_subagentSessions.insert(childId, child);
            }
        }
        auto it = m_subagentSessions.find(childId);
        const bool newlyAnnounced = it == m_subagentSessions.end();
        if (it == m_subagentSessions.end()) {
            if (!makeSubagentSlot()) {
                return true;
            }
            it = m_subagentSessions.insert(childId, SubagentSession{});
            it->parentId = parentId;
        } else if (it->parentId != parentId) {
            return true;
        }
        SubagentSession &child = it.value();
        if (update.contains(u"title"_s)) {
            child.title = update.value(u"title"_s).toString().left(512);
        }
        if (update.contains(u"description"_s)) {
            child.description = update.value(u"description"_s).toString().left(8192);
        }
        if (update.contains(u"cwd"_s)) {
            const QString cwd = update.value(u"cwd"_s).toString();
            child.cwd = cwd.size() <= 4096 && QDir::isAbsolutePath(cwd) ? cwd : QString();
        }
        if (update.contains(u"capabilities"_s)) {
            child.canCancel = update.value(u"capabilities"_s).toObject().value(u"cancel"_s).isObject();
        }
        const QJsonObject state = update.value(u"state"_s).toObject();
        if (update.contains(u"state"_s)) {
            if (child.state != u"idle"_s && state.value(u"state"_s) == u"idle"_s) {
                child.idleOrder = ++m_subagentIdleOrder;
            }
            child.state = state.value(u"state"_s).toString();
        }
        if (update.contains(u"state"_s) && child.state == u"idle"_s) {
            const QString reason = state.value(u"stopReason"_s).toString();
            if (newlyAnnounced && !reason.isEmpty()) {
                publishSubagent(childId, child);
            }
            if (reason == u"cancelled"_s) {
                cancelSubagentRequests(childId);
            }
            if (!child.taskId.isEmpty()) {
                ToolResult result;
                result.toolCallId = std::exchange(child.taskId, {});
                result.name = subtaskToolName();
                result.cancelled = reason == u"cancelled"_s;
                result.interrupted = reason.isEmpty();
                result.ok = reason == u"end_turn"_s || reason == u"tool_calls"_s;
                const QJsonValue error = state.value(u"error"_s);
                result.output = error.isObject() ? error.toObject().value(u"message"_s).toString() : error.toString();
                if (result.output.isEmpty()) {
                    result.output = toolOutputText(update);
                }
                if (result.output.isEmpty()) {
                    result.output = toolOutputText(state);
                }
                if (result.output.isEmpty()) {
                    result.output = firstStringField(update, {u"summary"_s, u"message"_s});
                }
                if (result.output.isEmpty()) {
                    result.output = firstStringField(state, {u"summary"_s, u"message"_s});
                }
                if (result.output.isEmpty()) {
                    result.output = child.report.isEmpty() ? child.answer : child.report;
                }
                if (result.interrupted && result.output.isEmpty()) {
                    result.output = u"The ACP agent did not report an outcome for this work."_s;
                } else if (!result.ok && !result.cancelled && !result.interrupted && result.output.isEmpty()) {
                    result.output = reason;
                }
                child.answer.clear();
                child.report.clear();
                child.hasOwnReport = false;
                child.task.clear();
                child.tools.clear();
                child.message = {};
                child.thinking = false;
                Q_EMIT toolFinished(result);
            }
        } else if (child.state != u"idle"_s) {
            // An announcement or unknown state does not establish that work
            // finished. Keep the same card and session association until idle.
            // A metadata-only patch to an idle child must not start new work.
            publishSubagent(childId, child);
            if (state.value(u"state"_s) == u"requires_action"_s) {
                Q_EMIT subagentActivity(child.taskId, u"Waiting for user action"_s, false);
            }
        }
        return true;
    }

    if (kind == u"session_message"_s || kind == u"session_message_chunk"_s) {
        handleSubagentMessage(root ? m_sessionId : sessionId, update, kind == u"session_message_chunk"_s);
        return true;
    }

    if (root) {
        return false;
    }
    auto it = m_subagentSessions.find(sessionId);
    if (it == m_subagentSessions.end()) {
        return true;
    }
    SubagentSession &child = it.value();
    const bool isTool = kind == u"tool_call"_s || kind == u"tool_call_update"_s;
    if (kind != u"agent_message_chunk"_s && kind != u"agent_thought_chunk"_s && kind != u"plan"_s && !isTool) {
        return true;
    }
    if (child.taskId.isEmpty()) {
        if (child.state == u"idle"_s) {
            return true;
        }
        publishSubagent(sessionId, child);
    }
    if (kind == u"agent_message_chunk"_s) {
        const QString delta = contentBlockText(update.value(u"content"_s)).left(qMax<qsizetype>(0, 256 * 1024 - child.answer.size()));
        if (!delta.isEmpty()) {
            child.answer += delta;
            Q_EMIT subagentMessageDelta(child.taskId, delta);
        }
    } else if (isTool) {
        child.thinking = false;
        linkSubagentTerminals(sessionId, child.taskId, update.value(u"content"_s));
        const QString id = update.value(u"toolCallId"_s).toString().left(1024);
        if (!child.tools.contains(id) && child.tools.size() >= 128) {
            return true;
        }
        const QString oldTitle = child.tools.value(id);
        QString title = update.value(u"title"_s).toString().simplified().left(512);
        if (title.isEmpty()) {
            title = oldTitle.isEmpty() ? firstStringField(update, {u"name"_s, u"kind"_s}).left(512) : oldTitle;
        }
        const QString status = update.value(u"status"_s).toString();
        if (isTerminalToolStatus(status)) {
            child.tools.remove(id);
            if (!title.isEmpty()) {
                const bool failed = status == u"failed"_s || status == u"error"_s;
                const QString marker = status == u"completed"_s ? u"  ✓ "_s : failed ? u"  ✗ "_s : u"↳ "_s;
                Q_EMIT subagentActivity(child.taskId, marker + title, failed);
            }
        } else {
            child.tools.insert(id, title);
            if (!title.isEmpty() && title != oldTitle) {
                Q_EMIT subagentActivity(child.taskId, (oldTitle.isEmpty() ? u"→ "_s : QString()) + title, false);
            }
        }
        const QString output = toolOutputText(update).right(12000);
        if (!output.isEmpty()) {
            Q_EMIT toolProgress(child.taskId, output);
        }
    } else if (kind == u"plan"_s) {
        for (const QJsonValue &value : update.value(u"entries"_s).toArray()) {
            const QJsonObject entry = value.toObject();
            if (entry.value(u"status"_s) == u"in_progress"_s) {
                const QString step = planEntryText(entry.value(u"content"_s)).left(512);
                if (!step.isEmpty()) {
                    Q_EMIT subagentActivity(child.taskId, step, false);
                }
                break;
            }
        }
    } else if (!child.thinking) {
        child.thinking = true;
        Q_EMIT subagentActivity(child.taskId, u"Thinking…"_s, false);
    }
    return true;
}

void AcpClient::handleSubagentMessage(const QString &sessionId, const QJsonObject &update, bool chunk)
{
    auto owner = m_subagentSessions.find(sessionId);
    if (sessionId != m_sessionId && owner == m_subagentSessions.end()) {
        return;
    }
    SubagentMessageRoute &route = owner == m_subagentSessions.end() ? m_rootSubagentMessage : owner->message;
    if (!chunk) {
        route = {};
        const QString sender = update.value(u"senderSessionId"_s).toString();
        const QString recipient = update.value(u"recipientSessionId"_s).toString();
        if (owner != m_subagentSessions.end() && (sender == owner->parentId || sender.isEmpty())
            && (recipient == sessionId || (recipient.isEmpty() && !sender.isEmpty()))) {
            route.childId = sessionId;
        } else if (m_subagentSessions.contains(sender) && (sender == sessionId || recipient == sessionId)) {
            route.childId = sender;
            route.report = true;
        }
    }
    auto child = m_subagentSessions.find(route.childId);
    if (child == m_subagentSessions.end()
        || (route.report && (child->taskId.isEmpty() || (sessionId != route.childId && child->hasOwnReport)))) {
        return;
    }
    QString &text = route.report ? child->report : child->task;
    const QString content = toolContentText(update.value(u"content"_s));
    if (chunk) {
        text += content.left(qMax<qsizetype>(0, 64 * 1024 - text.size()));
    } else if (update.contains(u"content"_s)) {
        text = content.left(64 * 1024);
    }
    if (route.report && sessionId == route.childId) {
        child->hasOwnReport = true;
    }
    if (!child->taskId.isEmpty() && !text.isEmpty()) {
        if (route.report) {
            Q_EMIT toolProgress(child->taskId, text);
        } else {
            publishSubagent(route.childId, child.value());
        }
    }
}

void AcpClient::publishSubagent(const QString &sessionId, SubagentSession &child)
{
    const bool start = child.taskId.isEmpty();
    if (start) {
        child.taskId = u"acp-subagent-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    PermissionRequest request;
    request.toolCallId = child.taskId;
    request.toolName = subtaskToolName();
    request.originalToolName = request.toolName;
    request.summary = child.title;
    request.acpSubagentSessionId = sessionId;
    request.acpSubagentState = child.state;
    request.canCancelSubagent = child.canCancel;
    request.details = jsonText(QJsonObject{
        {u"agent"_s, child.title},
        {u"description"_s, child.task.isEmpty() ? child.description : child.task},
    });
    if (start) {
        Q_EMIT toolStarted(request);
    } else {
        Q_EMIT toolDetailsChanged(request);
    }
}

// Older Codex ACP adapters expose collaboration as ordinary tool calls. The
// spawn call's completion only acknowledges launching the child; agentsStates
// on later calls is the evidence that the child itself finished.
void AcpClient::ingestCodexCollaboration(const QJsonObject &update)
{
    if (m_sessionId.isEmpty()) return;
    QString toolId = update.value(u"toolCallId"_s).toString();
    if (toolId.isEmpty() && update.value(u"sessionUpdate"_s) == u"tool_call_update"_s) toolId = m_lastToolCallId;
    const auto parseObject = [](const QJsonValue &value) {
        return value.isObject() ? value.toObject() : QJsonDocument::fromJson(value.toString().toUtf8()).object();
    };
    const PermissionRequest live = m_liveTools.value(toolId);
    const QJsonObject incoming = parseObject(update.value(u"rawInput"_s));
    QJsonObject input;
    if (update.value(u"sessionUpdate"_s) == u"tool_call_update"_s) {
        input = QJsonDocument::fromJson(live.details.toUtf8()).object();
    }
    for (auto it = incoming.constBegin(); it != incoming.constEnd(); ++it) input.insert(it.key(), it.value());
    // Newer Codex runtimes may instead report per-child activity items.
    const QString activity = input.value(u"activityKind"_s).toString();
    const QString activityThread = input.value(u"agentThreadId"_s).toString();
    if (!activity.isEmpty() && !activityThread.trimmed().isEmpty() && activityThread.size() <= 900
        && input.value(u"agentPath"_s).isString()) {
        QString path = input.value(u"agentPath"_s).toString().trimmed();
        while (path.endsWith(u'/')) path.chop(1);
        if (path.isEmpty() || path == u"root"_s || path == u"/root"_s || activityThread == m_sessionId
            || m_subagentSessions.contains(activityThread)) return; // Root or native child.

        QString childId = m_codexFallbackSessions.value(activityThread);
        if (childId.isEmpty()) {
            childId = u"codex-fallback:"_s + activityThread;
            if (m_subagentSessions.contains(childId) || !makeSubagentSlot()) return;
            m_codexFallbackSessions.insert(activityThread, childId);
            QString name = path.section(u'/', -1).left(128);
            if (name.isEmpty()) name = activityThread.left(128);
            handleSubagentUpdate(m_sessionId, QJsonObject{{u"sessionUpdate"_s, u"subagent_update"_s},
                                                         {u"sessionId"_s, childId}, {u"title"_s, name}});
        }
        if (childId.isEmpty()) return;
        QJsonObject state;
        QString report;
        if (activity == u"started"_s) state.insert(u"state"_s, u"running"_s);
        else if ((activity == u"completed"_s || activity == u"interrupted"_s)
                 && update.value(u"status"_s).toString() == u"completed"_s) {
            state.insert(u"state"_s, u"idle"_s);
            state.insert(u"stopReason"_s, activity == u"completed"_s ? u"end_turn"_s : u"cancelled"_s);
            report = toolOutputText(update);
            if (report.isEmpty()) report = m_toolStreamed.value(toolId);
            if (report.isEmpty()) report = firstStringField(input, {u"result"_s, u"message"_s});
        }
        if (!state.isEmpty()) {
            handleSubagentUpdate(m_sessionId, QJsonObject{{u"sessionUpdate"_s, u"subagent_update"_s},
                                                         {u"sessionId"_s, childId}, {u"state"_s, state},
                                                         {u"result"_s, report.left(64 * 1024)}});
        }
        return;
    }
    const QJsonObject output = parseObject(update.value(u"rawOutput"_s));
    for (const QString &field : {u"senderThreadId"_s, u"receiverThreadIds"_s, u"agentsStates"_s}) {
        if (output.contains(field)) input.insert(field, output.value(field));
    }
    if (!input.value(u"receiverThreadIds"_s).isArray() || !input.contains(u"senderThreadId"_s)) return;

    const auto isSpawn = [](const QString &name) {
        const QString operation = name.trimmed().toLower();
        return operation == u"spawnagent"_s || operation == u"spawn_agent"_s;
    };
    const QString operation = firstStringField(update, {u"name"_s, u"title"_s});
    const bool spawn = isSpawn(operation)
        || (operation.isEmpty() && (isSpawn(live.originalToolName) || isSpawn(live.summary)));
    if (!spawn && !input.value(u"agentsStates"_s).isObject()) return;
    QString task = input.value(u"prompt"_s).toString();
    if (task.isEmpty()) {
        task = QJsonDocument::fromJson(m_liveTools.value(toolId).details.toUtf8()).object().value(u"prompt"_s).toString();
    }

    if (spawn) {
        for (const QJsonValue &value : input.value(u"receiverThreadIds"_s).toArray()) {
            const QString threadId = value.toString();
            // Native child sessions already have their own authoritative lifecycle.
            if (threadId.trimmed().isEmpty() || threadId.size() > 900 || threadId == m_sessionId
                || m_subagentSessions.contains(threadId) || m_codexFallbackSessions.contains(threadId)) continue;
            const QString childId = u"codex-fallback:"_s + threadId;
            if (m_subagentSessions.contains(childId) || !makeSubagentSlot()) continue;
            m_codexFallbackSessions.insert(threadId, childId);
            handleSubagentUpdate(m_sessionId, QJsonObject{{u"sessionUpdate"_s, u"subagent_update"_s},
                                                         {u"sessionId"_s, childId},
                                                         {u"title"_s, threadId.left(128)},
                                                         {u"description"_s, task.left(8192)}});
        }
    }
    const QJsonObject states = input.value(u"agentsStates"_s).toObject();
    for (auto it = states.begin(); it != states.end(); ++it) {
        const QString childId = m_codexFallbackSessions.value(it.key());
        if (childId.isEmpty() || !it.value().isObject()) continue;
        const QJsonObject state = it.value().toObject();
        const QString status = state.value(u"status"_s).toString();
        QJsonObject snapshot;
        if (status == u"running"_s || status == u"pendingInit"_s) {
            snapshot.insert(u"state"_s, u"running"_s);
        } else if (status == u"completed"_s || status == u"interrupted"_s
                   || status == u"errored"_s || status == u"shutdown"_s || status == u"notFound"_s) {
            snapshot.insert(u"state"_s, u"idle"_s);
            snapshot.insert(u"stopReason"_s, status == u"completed"_s ? u"end_turn"_s
                            : status == u"interrupted"_s ? u"cancelled"_s : u"error"_s);
        } else {
            continue;
        }
        QJsonObject change{{u"sessionUpdate"_s, u"subagent_update"_s}, {u"sessionId"_s, childId},
                           {u"state"_s, snapshot}};
        const QString message = state.value(u"message"_s).toString();
        if (!message.isEmpty()) change.insert(u"result"_s, message.left(64 * 1024));
        handleSubagentUpdate(m_sessionId, change);
    }
    if (spawn && update.value(u"status"_s) == u"failed"_s) {
        // A failed spawn may have assigned a thread id without ever starting
        // it. Settle only those unconfirmed children; an observed running
        // child has its own lifecycle.
        for (const QJsonValue &value : input.value(u"receiverThreadIds"_s).toArray()) {
            const QString childId = m_codexFallbackSessions.value(value.toString());
            const auto child = m_subagentSessions.constFind(childId);
            if (childId.isEmpty() || child == m_subagentSessions.cend() || !child->state.isEmpty()) continue;
            handleSubagentUpdate(m_sessionId, QJsonObject{
                {u"sessionUpdate"_s, u"subagent_update"_s}, {u"sessionId"_s, childId},
                {u"state"_s, QJsonObject{{u"state"_s, u"idle"_s}, {u"stopReason"_s, u"error"_s}}},
                {u"result"_s, u"The agent could not start this subagent."_s}});
        }
    }
}

void AcpClient::routeFlatSubagentActivity(const QString &parent, const QString &line, bool error)
{
    if (parent.isEmpty() || parent.size() > 1024 || line.isEmpty()) return;
    if (m_liveTools.value(parent).toolName == subtaskToolName()) {
        Q_EMIT subagentActivity(parent, line.left(2048), error);
        return;
    }
    if (!m_pendingFlatActivity.contains(parent) && m_pendingFlatActivity.size() >= 128) return;
    auto &pending = m_pendingFlatActivity[parent];
    if (pending.size() < 64) pending.append({line.left(2048), error});
}

void AcpClient::flushFlatSubagent(const QString &parent)
{
    if (m_liveTools.value(parent).toolName != subtaskToolName()) return;
    const auto activity = m_pendingFlatActivity.take(parent);
    for (const auto &entry : activity) Q_EMIT subagentActivity(parent, entry.first, entry.second);
    const QString answer = m_flatSubagentAnswers.value(parent);
    const qsizetype delivered = m_flatAnswerDelivered.value(parent);
    if (delivered < answer.size()) {
        m_flatAnswerDelivered.insert(parent, answer.size());
        Q_EMIT subagentMessageDelta(parent, answer.mid(delivered));
    }
    const QString progress = m_pendingFlatProgress.take(parent);
    if (!progress.isEmpty()) Q_EMIT toolProgress(parent, progress);
}

void AcpClient::handleSessionUpdate(const QJsonObject &update)
{
    const QString kind = update.value(u"sessionUpdate"_s).toString();
    if (kind == u"tool_call"_s || kind == u"tool_call_update"_s) ingestCodexCollaboration(update);
    if (kind == u"config_option_update"_s || kind == u"available_models_update"_s || kind == u"current_model_update"_s) {
        ingestSessionModels(update, false);
        return;
    }
    if (kind == u"current_mode_update"_s) {
        ingestSessionModes(update);
        return;
    }
    if (kind == u"usage_update"_s) {
        const qint64 used = static_cast<qint64>(update.value(u"used"_s).toDouble(0));
        const qint64 size = static_cast<qint64>(update.value(u"size"_s).toDouble(0));
        if (used >= 0 && size >= 0) {
            m_contextUsedTokens = used;
            m_contextWindowSize = size;
            Q_EMIT usageUpdated(used, size);
        }
        return;
    }
    if (kind == u"session_info_update"_s || kind == u"user_message_chunk"_s) {
        return;
    }
    if (kind == u"available_commands_update"_s) {
        // Protocol-defined form: params.update.sessionUpdate names the variant
        // and availableCommands is the complete replacement list.
        setAvailableCommands(update.value(u"availableCommands"_s).toArray());
        return;
    }
    if (kind == u"agent_message_chunk"_s) {
        const QString delta = contentBlockText(update.value(u"content"_s));
        const QString parent = legacySubtaskParent(update);
        if (!parent.isEmpty()) {
            if (parent.size() > 1024 || (!m_flatSubagentAnswers.contains(parent) && m_flatSubagentAnswers.size() >= 128)) return;
            QString &answer = m_flatSubagentAnswers[parent];
            const QString kept = delta.left(qMax<qsizetype>(0, 64 * 1024 - answer.size()));
            if (!kept.isEmpty()) {
                answer += kept;
                flushFlatSubagent(parent);
            }
            return;
        }
        if (!delta.isEmpty()) {
            const qsizetype room = MaxPromptTextChars - m_currentText.size();
            if (room > 0) {
                const QString kept = delta.size() > room ? delta.left(room) : delta;
                m_currentText += kept;
                Q_EMIT textDelta(kept);
            }
        }
        return;
    }
    if (kind == u"agent_thought_chunk"_s) {
        if (!legacySubtaskParent(update).isEmpty()) {
            return;
        }
        const QString delta = contentBlockText(update.value(u"content"_s));
        if (!delta.isEmpty()) {
            const qsizetype room = MaxPromptThinkingChars - m_currentThinking.size();
            if (room > 0) {
                const QString kept = delta.size() > room ? delta.left(room) : delta;
                m_currentThinking += kept;
                Q_EMIT thinkingDelta(kept);
            }
        }
        return;
    }
    if (kind == u"plan"_s) {
        QJsonArray katePlan;
        const QJsonArray entries = update.value(u"entries"_s).toArray();
        int index = 0;
        for (const QJsonValue &value : entries) {
            const QJsonObject entry = value.toObject();
            const QString description = planEntryText(entry.value(u"content"_s));
            // An entry without any text carries no information; keeping it
            // would render a row of bare glyphs in the todo list.
            if (description.isEmpty()) {
                continue;
            }
            QJsonObject step;
            step.insert(u"id"_s, QString::number(++index));
            step.insert(u"description"_s, description);
            // The statuses are "pending", "in_progress" and "completed" in the
            // spec; agents also send spellings like "in-progress", "started"
            // or "done".
            const QString status = entry.value(u"status"_s).toString().toLower().replace(QChar(u'-'), QChar(u'_'));
            step.insert(u"completed"_s, status == u"completed"_s || status == u"done"_s);
            step.insert(u"inProgress"_s, status == u"in_progress"_s || status == u"started"_s);
            step.insert(u"cancelled"_s, status == u"cancelled"_s || status == u"canceled"_s);
            step.insert(u"blocked"_s, status == u"blocked"_s);
            katePlan.append(step);
        }
        m_currentPlan = katePlan;
        if (m_todosSetter) m_todosSetter(katePlan);
        Q_EMIT planUpdated(katePlan);
        return;
    }
    if (kind == u"tool_call"_s) {
        PermissionRequest request = permissionFromToolCall(update);
        if (request.toolCallId.isEmpty()) {
            // An agent that omits the id would key every later update under
            // "" and leak the entry in m_liveTools; give the call a local id.
            request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
        }
        constexpr int kMaxLiveTools = 128;
        constexpr qsizetype kMaxLiveToolBytes = 8 * 1024 * 1024;
        const qsizetype requestBytes = permissionRequestBytes(request);
        if (!m_liveTools.contains(request.toolCallId)
            && (m_liveTools.size() >= kMaxLiveTools
                || m_liveToolBytes + requestBytes > kMaxLiveToolBytes)) {
            // A broken or hostile agent must not be able to grow the per-turn
            // live-tool maps without bound.
            Q_EMIT logMessage(u"The ACP agent exceeded the live tool memory budget; an oversized tool call was not tracked."_s);
            return;
        }
        if (!m_liveTools.contains(request.toolCallId)) {
            m_liveToolBytes += requestBytes;
        }
        m_liveTools.insert(request.toolCallId, request);
        // Remembered so a later update that omits the id can be filed under
        // the call it belongs to.
        m_lastToolCallId = request.toolCallId;
        linkToolTerminals(request.toolCallId, update.value(u"content"_s));
        QJsonObject function;
        function.insert(u"name"_s, request.toolName);
        // Only a JSON object is a valid arguments payload: extracted plain
        // text (a content-block rawInput) would fail every parse downstream,
        // so it is not passed off as arguments.
        function.insert(u"arguments"_s, request.details.startsWith(u'{') ? request.details : u"{}"_s);
        QJsonObject call;
        call.insert(u"id"_s, request.toolCallId);
        call.insert(u"type"_s, u"function"_s);
        call.insert(u"function"_s, function);
        m_toolCalls.append(call);
        if (!request.parentSubtaskId.isEmpty()) {
            routeFlatSubagentActivity(request.parentSubtaskId, u"→ "_s + request.summary, false);
        }
        Q_EMIT toolStarted(request);
        flushFlatSubagent(request.toolCallId);
        const QString status = update.value(u"status"_s).toString();
        if (isTerminalToolStatus(status)) {
            const QString answer = m_flatSubagentAnswers.take(request.toolCallId);
            m_flatAnswerDelivered.remove(request.toolCallId);
            m_pendingFlatActivity.remove(request.toolCallId);
            m_pendingFlatProgress.remove(request.toolCallId);
            const ToolResult result = completedToolResult(request.toolCallId, request.toolName, update,
                                                          answer.isEmpty() ? m_toolStreamed.value(request.toolCallId) : answer);
            m_liveToolBytes -= permissionRequestBytes(m_liveTools.value(request.toolCallId));
            if (m_liveToolBytes < 0) {
                m_liveToolBytes = 0;
            }
            m_toolStreamBytes -= m_toolStreamed.value(request.toolCallId).size();
            if (m_toolStreamBytes < 0) {
                m_toolStreamBytes = 0;
            }
            m_toolStreamed.remove(request.toolCallId);
            m_toolProgressAt.remove(request.toolCallId);
            m_liveTools.remove(request.toolCallId);
            forgetToolTerminal(request.toolCallId);
            ingestAgentTodo(request, result);
            Q_EMIT toolFinished(result);
        }
        return;
    }
    if (kind == u"tool_call_update"_s) {
        QString toolCallId = update.value(u"toolCallId"_s).toString();
        if (toolCallId.isEmpty()) {
            // An update without an id belongs to the call that was announced
            // last. Keying it under "" instead would file every id-less
            // update under the same entry, so the card would show the last
            // one and the others were lost.
            toolCallId = m_lastToolCallId;
            if (toolCallId.isEmpty()) {
                return;
            }
        }
        const QString status = update.value(u"status"_s).toString();
        PermissionRequest existing = m_liveTools.value(toolCallId);
        if (existing.toolCallId.isEmpty()) {
            constexpr int kMaxLiveTools = 128;
            constexpr qsizetype kMaxLiveToolBytes = 8 * 1024 * 1024;
            existing = permissionFromToolCall(update);
            existing.toolCallId = toolCallId;
            const qsizetype existingBytes = permissionRequestBytes(existing);
            if (m_liveTools.size() >= kMaxLiveTools
                || m_liveToolBytes + existingBytes > kMaxLiveToolBytes) {
                Q_EMIT logMessage(u"The ACP agent exceeded the live tool memory budget; an oversized tool update was not tracked."_s);
                return;
            }
            m_liveToolBytes += existingBytes;
            m_liveTools.insert(toolCallId, existing);
            QJsonObject function;
            function.insert(u"name"_s, existing.toolName);
            function.insert(u"arguments"_s,
                            existing.details.startsWith(u'{') ? existing.details : u"{}"_s);
            QJsonObject call;
            call.insert(u"id"_s, toolCallId);
            call.insert(u"type"_s, u"function"_s);
            call.insert(u"function"_s, function);
            m_toolCalls.append(call);
            Q_EMIT toolStarted(existing);
            flushFlatSubagent(toolCallId);
        }
        // Agents may report a diff, a path or a terminal only in an update, not
        // in the initial tool_call. What the update adds is kept on the live
        // entry and announced, so the card and the review queue catch up.
        linkToolTerminals(toolCallId, update.value(u"content"_s));
        // Some agents reference the terminal by a top-level field instead of a
        // content block; link that too so its output streams into the card.
        if (!update.value(u"terminalId"_s).toString().isEmpty()) {
            linkToolTerminals(toolCallId, QJsonObject{{u"type"_s, u"terminal"_s}, {u"terminalId"_s, update.value(u"terminalId"_s)}});
        }
        QJsonObject detailUpdate = update;
        if (existing.toolName == u"question"_s || existing.toolName == u"suggest"_s
            || existing.toolName == subtaskToolName()) {
            if (update.value(u"name"_s).toString().isEmpty()) {
                detailUpdate.insert(u"name"_s, existing.toolName);
            }
            if (isTerminalToolStatus(status) && existing.toolName != subtaskToolName()) {
                // Completion content is tool output. An update can still
                // supply the question or suggestion through rawInput.
                detailUpdate.remove(u"content"_s);
            }
        }
        const PermissionRequest refreshed = permissionFromToolCall(detailUpdate);
        PermissionRequest merged = mergeToolCallDetails(existing, refreshed);
        // rawInput is a snapshot, and may arrive or change after tool_call.
        // Preserve the most recent complete todo array instead of freezing an
        // earlier partial input (or mistaking result content for arguments).
        if (merged.toolName == u"todo_write"_s) {
            QJsonObject input;
            const QJsonValue raw = update.value(u"rawInput"_s);
            if (raw.isObject()) input = raw.toObject();
            else if (raw.isString()) input = QJsonDocument::fromJson(raw.toString().toUtf8()).object();
            if (input.value(u"todos"_s).isArray()) merged.details = jsonText(input);
        }
        const QString updatedTitle = update.value(u"title"_s).toString().trimmed();
        if (!updatedTitle.isEmpty() && merged.toolName != u"question"_s && merged.toolName != u"suggest"_s
            && updatedTitle != merged.summary) {
            merged.summary = updatedTitle;
        }
        // A parked session/request_permission question can only be answered
        // with one of its advertised optionIds. Never let a later
        // tool_call_update clobber those choices or re-enable freeform input.
        if (m_permissionQuestion && toolCallId == m_permissionRequest.toolCallId) {
            merged.questionOptions = m_permissionRequest.questionOptions;
            merged.allowFreeform = false;
            QJsonObject detailsObj;
            const QJsonDocument detailsDoc = QJsonDocument::fromJson(merged.details.toUtf8());
            if (detailsDoc.isObject()) {
                detailsObj = detailsDoc.object();
            }
            if (!merged.questionText.trimmed().isEmpty()) {
                detailsObj.insert(u"question"_s, merged.questionText);
            }
            detailsObj.insert(u"options"_s, QJsonArray::fromStringList(merged.questionOptions));
            detailsObj.insert(u"allow_freeform"_s, false);
            merged.details = QString::fromUtf8(QJsonDocument(detailsObj).toJson(QJsonDocument::Compact));
        }
        if (merged.describeDiff != existing.describeDiff || merged.resolvedPath != existing.resolvedPath
            || merged.mutatesFiles != existing.mutatesFiles || merged.additionalDiffs != existing.additionalDiffs
            || merged.details != existing.details || merged.summary != existing.summary
            || merged.toolName != existing.toolName || merged.path != existing.path
            || merged.parentSubtaskId != existing.parentSubtaskId
            || merged.questionText != existing.questionText || merged.questionOptions != existing.questionOptions
            || merged.allowFreeform != existing.allowFreeform) {
            existing = merged;
            m_liveTools.insert(toolCallId, existing);
            // Keep the recorded tool call arguments up to date for transcript history.
            for (int i = m_toolCalls.size() - 1; i >= 0; --i) {
                QJsonObject callObj = m_toolCalls.at(i).toObject();
                if (callObj.value(u"id"_s).toString() == toolCallId) {
                    QJsonObject fn = callObj.value(u"function"_s).toObject();
                    fn.insert(u"name"_s, existing.toolName);
                    if (existing.details.startsWith(u'{')) {
                        fn.insert(u"arguments"_s, existing.details);
                    }
                    callObj.insert(u"function"_s, fn);
                    m_toolCalls.replace(i, callObj);
                    break;
                }
            }
            Q_EMIT toolDetailsChanged(existing);
            flushFlatSubagent(toolCallId);
            if (!existing.parentSubtaskId.isEmpty() && !existing.summary.isEmpty()) {
                routeFlatSubagentActivity(existing.parentSubtaskId, existing.summary, false);
            }
        }
        if (isTerminalToolStatus(status)) {

            // Some ACP agents stream command output while the tool runs, then
            // send a terminal status update with no content at all. Keep that
            // last complete stream as the final card output.
            const QString answer = m_flatSubagentAnswers.take(toolCallId);
            m_flatAnswerDelivered.remove(toolCallId);
            m_pendingFlatActivity.remove(toolCallId);
            m_pendingFlatProgress.remove(toolCallId);
            const ToolResult result = completedToolResult(toolCallId, existing.toolName, update,
                                                          answer.isEmpty() ? m_toolStreamed.value(toolCallId) : answer);
            if (!existing.parentSubtaskId.isEmpty()) {
                routeFlatSubagentActivity(existing.parentSubtaskId,
                                          (result.ok ? u"✓ "_s : u"↳ "_s) + existing.summary,
                                          !result.ok && !result.cancelled);
            }
            m_liveToolBytes -= permissionRequestBytes(m_liveTools.value(toolCallId));
            if (m_liveToolBytes < 0) {
                m_liveToolBytes = 0;
            }
            m_liveTools.remove(toolCallId);
            m_toolStreamBytes -= m_toolStreamed.value(toolCallId).size();
            if (m_toolStreamBytes < 0) {
                m_toolStreamBytes = 0;
            }
            m_toolStreamed.remove(toolCallId);
            m_toolProgressAt.remove(toolCallId);
            forgetToolTerminal(toolCallId);
            ingestAgentTodo(existing, result);
            Q_EMIT toolFinished(result);
            return;
        }
        // Still running: the agent is telling us what the tool has done so far.
        // The content array is the whole of what the agent knows, so the latest
        // text replaces whatever was streamed before, exactly like bashProgress
        // does for a native command.
        const QString streamed = existing.toolName == subtaskToolName()
            ? toolOutputText(update) : toolContentText(update.value(u"content"_s));
        // Progress aggregation: some agents send delta chunks, others send
        // cumulative content. Detect and handle both.
        QString finalStreamed = streamed;
        const QString previous = m_toolStreamed.value(toolCallId);
        if (!previous.isEmpty() && !streamed.isEmpty()) {
            if (streamed.startsWith(previous)) {
                // Cumulative: use as-is
                finalStreamed = streamed;
            } else if (previous.endsWith(streamed) || previous.contains(streamed)) {
                // Already included: keep previous
                finalStreamed = previous;
            } else if (streamed.length() < previous.length() && !previous.contains(streamed)) {
                // Possible delta: append
                finalStreamed = previous + streamed;
            } else {
                finalStreamed = streamed;
            }
        }
        if (finalStreamed.isEmpty()) {
            // Some agents only refresh the title mid-flight ("Running tests…").
            // Keep the card's summary current so the header never lies, but
            // there is nothing to stream into the body yet. Announce the new
            // title too: mutating the entry silently left the card header
            // stale until the call finished.
            const QString title = update.value(u"title"_s).toString();
            if (!title.isEmpty() && title != existing.summary) {
                existing.summary = title;
                m_liveTools.insert(toolCallId, existing);
                Q_EMIT toolDetailsChanged(existing);
            }
            return;
        }
        // An agent that repeats the same content word for word must not force a
        // re-render of the whole stream on every heartbeat, and many live tools
        // must not add up to an unbounded stream cache.
        constexpr qsizetype kMaxToolStreamBytes = 8 * 1024 * 1024;
        const QString previousStream = m_toolStreamed.value(toolCallId);
        QString capped = capToolStream(finalStreamed);
        const qsizetype available = qMax<qsizetype>(
            0, kMaxToolStreamBytes - (m_toolStreamBytes - previousStream.size()));
        if (capped.size() > available) {
            capped = capped.left(available);
        }
        if (previousStream == capped) {
            return;
        }
        m_toolStreamBytes += capped.size() - previousStream.size();
        if (m_toolStreamBytes < 0) {
            m_toolStreamBytes = 0;
        }
        m_toolStreamed.insert(toolCallId, capped);
        // A multi-megabyte card update every few milliseconds is expensive even
        // after ChatWidget coalescing. Keep the stored text current but rate
        // limit large progress emissions.
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (capped.size() > 64 * 1024 && now - m_toolProgressAt.value(toolCallId) < 100) {
            return;
        }
        m_toolProgressAt.insert(toolCallId, now);
        if (!existing.parentSubtaskId.isEmpty()) {
            if (m_liveTools.value(existing.parentSubtaskId).toolName == subtaskToolName()) {
                Q_EMIT toolProgress(existing.parentSubtaskId, capped);
            } else if (m_pendingFlatProgress.contains(existing.parentSubtaskId) || m_pendingFlatProgress.size() < 128) {
                m_pendingFlatProgress.insert(existing.parentSubtaskId, capped.left(8192));
            }
        }
        Q_EMIT toolProgress(toolCallId, capped);
        return;
    }
}

PermissionRequest AcpClient::permissionFromToolCall(const QJsonObject &toolCall) const
{
    PermissionRequest request;
    request.toolCallId = toolCall.value(u"toolCallId"_s).toString();
    const QJsonObject claudeMeta = toolCall.value(u"_meta"_s).toObject().value(u"claudeCode"_s).toObject();
    QString rawName = toolCall.value(u"name"_s).toString();
    if (rawName.isEmpty()) {
        rawName = claudeMeta.value(u"toolName"_s).toString();
    }
    request.parentSubtaskId = legacySubtaskParent(toolCall).left(1024);
    request.originalToolName = rawName.isEmpty() ? toolCall.value(u"kind"_s).toString() : rawName;
    request.toolName = request.originalToolName;
    if (request.toolName.isEmpty()) {
        request.toolName = u"tool"_s;
    }
    // Normalize ACP/varied tool names to canonical KateAI names
    request.toolName = canonicalToolName(request.toolName);
    const QString title = toolCall.value(u"title"_s).toString().trimmed();
    const QString kind = toolCall.value(u"kind"_s).toString();
    const QString titleName = title.section(u' ', 0, 0).remove(u':').remove(u'(').remove(u')').toLower();
    const auto delegationName = [](const QString &name) {
        return canonicalToolName(name) == subtaskToolName()
            || name == u"agent"_s || name == u"spawnagent"_s;
    };
    const bool genericName = request.toolName == u"tool"_s || request.toolName == u"other"_s;
    if (delegationName(rawName.toLower()) || delegationName(kind.toLower())
        || (genericName && (kind.isEmpty() || kind == u"other"_s) && delegationName(titleName))) {
        request.toolName = subtaskToolName();
    }
    // Some agents identify UI-only calls by title and a generic tool kind.
    // Titles of named execution tools can contain arbitrary command text.
    if ((request.toolName == u"tool"_s || request.toolName == u"other"_s)
        && (kind.isEmpty() || kind == u"other"_s)) {
        const QString probe = title.toLower();
        if (canonicalToolName(titleName) == u"todo_write"_s) {
            request.toolName = u"todo_write"_s;
        } else if (probe.startsWith(u"suggest"_s) || probe.startsWith(u"propose"_s) || probe.startsWith(u"advice"_s)) {
            request.toolName = u"suggest"_s;
        } else if (probe.startsWith(u"question"_s)
                   || (probe.startsWith(u"ask"_s) && (probe.contains(u"question"_s)
                       || probe.contains(u"user"_s) || probe.contains(u"human"_s)))) {
            request.toolName = u"question"_s;
        }
    }
    request.summary = title;
    if (request.summary.isEmpty()) {
        request.summary = request.originalToolName.isEmpty() ? request.toolName : request.originalToolName;
    }
    request.risk = riskForKind(kind, request.toolName);
    // These two tools only drive Kate's UI. A registry agent often labels them
    // "other", which riskForKind() maps to Execute and would turn into a
    // permission prompt; they must stay Read.
    if (request.toolName == u"question"_s || request.toolName == u"suggest"_s) {
        request.risk = ToolRisk::Read;
    }
    // Every agent names its own tools, so the edit tracker cannot rely on
    // tool names here. The ACP kind is the protocol-level statement of what
    // the call does, and a diff content block proves the agent edited text.
    request.mutatesFiles = kind == u"edit"_s || kind == u"write"_s || kind == u"delete"_s || kind == u"move"_s;

    // --- Locations: the files the agent says the call touches. The first one
    // is the primary file until a diff names another; they are listed after
    // the diffs (see below).
    QStringList locationPaths;
    const QJsonArray locations = toolCall.value(u"locations"_s).toArray();
    for (const QJsonValue &loc : locations) {
        const QJsonObject locObj = loc.toObject();
        QString p = locObj.value(u"path"_s).toString();
        if (p.isEmpty()) p = locObj.value(u"filePath"_s).toString();
        if (p.isEmpty()) p = locObj.value(u"file"_s).toString();
        if (p.isEmpty()) p = locObj.value(u"uri"_s).toString();
        if (p.startsWith(u"file:"_s, Qt::CaseInsensitive)) {
            const QUrl url(p);
            if (url.isLocalFile()) p = url.toLocalFile();
        }
        if (!p.isEmpty() && !locationPaths.contains(p)) {
            locationPaths.append(p);
        }
    }
    if (!locationPaths.isEmpty()) {
        request.path = locationPaths.first();
    }

    // --- Raw input normalization ---
    const QJsonValue rawInput = toolCall.value(u"rawInput"_s);
    QJsonObject normalizedArgs;
    if (rawInput.isObject()) {
        normalizedArgs = rawInput.toObject();
        request.details = jsonText(rawInput);
    } else if (rawInput.isArray()) {
        // Could be content blocks or args array
        const QJsonArray arr = rawInput.toArray();
        // Try to interpret as content blocks
        bool isContent = false;
        for (const QJsonValue &v : arr) {
            if (v.isObject() && v.toObject().contains(u"type"_s)) { isContent = true; break; }
        }
        if (isContent) {
            request.details = toolContentText(rawInput);
        } else {
            // Try to parse each as JSON object and merge
            QJsonObject merged;
            for (const QJsonValue &v : arr) {
                if (v.isObject()) {
                    const QJsonObject o = v.toObject();
                    for (auto it = o.begin(); it != o.end(); ++it) merged.insert(it.key(), it.value());
                }
            }
            if (!merged.isEmpty()) {
                normalizedArgs = merged;
                request.details = jsonText(merged);
            } else {
                request.details = toolContentText(rawInput);
            }
        }
    } else if (rawInput.isString()) {
        const QString s = rawInput.toString();
        const QJsonDocument doc = QJsonDocument::fromJson(s.toUtf8());
        if (doc.isObject()) {
            normalizedArgs = doc.object();
            request.details = jsonText(normalizedArgs);
        } else if (doc.isArray()) {
            request.details = toolContentText(doc.array());
        } else {
            request.details = s;
        }
    } else if (rawInput.isDouble() || rawInput.isBool()) {
        request.details = jsonText(rawInput);
    } else {
        request.details = QString();
    }

    const QString inputDetails = request.details;
    // Codex collaboration calls are operations on a child, not the child's
    // own lifecycle; their completion must not finish the subagent card.
    if (request.toolName == subtaskToolName() && normalizedArgs.contains(u"senderThreadId"_s)) {
        request.toolName = u"delegate"_s;
    }
    if (genericName && (kind.isEmpty() || kind == u"other"_s)
        && (normalizedArgs.value(u"subagent_type"_s).isString()
            || (normalizedArgs.value(u"agent_type"_s).isString()
                && (normalizedArgs.value(u"prompt"_s).isString() || normalizedArgs.value(u"description"_s).isString())))) {
        request.toolName = subtaskToolName();
    }
    // --- Content blocks (diffs, text) ---
    // Every diff the call carries, with the file it edits. The pairs are kept
    // together, so a diff is never attributed to another file.
    struct DiffPart {
        QString path;
        QString oldText;
        QString newText;
        QString diff;
    };
    QList<DiffPart> diffs;
    auto addDiff = [&diffs, &request](const QJsonObject &obj) {
        QString p = obj.value(u"path"_s).toString();
        if (p.isEmpty()) p = obj.value(u"filePath"_s).toString();
        if (p.isEmpty()) p = obj.value(u"file"_s).toString();
        if (p.isEmpty()) p = obj.value(u"uri"_s).toString();
        if (p.startsWith(u"file://"_s)) p = QUrl(p).toLocalFile();
        if (p.isEmpty()) p = request.path;
        QString oldText = obj.value(u"oldText"_s).toString();
        if (oldText.isEmpty()) oldText = obj.value(u"old_text"_s).toString();
        QString newText = obj.value(u"newText"_s).toString();
        if (newText.isEmpty()) newText = obj.value(u"new_text"_s).toString();
        diffs.append({p, oldText, newText, unifiedDiff(p, oldText, newText)});
    };
    const QJsonArray content = toolCall.value(u"content"_s).toArray();
    // If content is a single object (not array), wrap it
    QJsonArray contentArr = content;
    if (contentArr.isEmpty() && toolCall.value(u"content"_s).isObject()) {
        contentArr = QJsonArray{toolCall.value(u"content"_s)};
    }
    QStringList contentTexts;
    for (const QJsonValue &item : contentArr) {
        const QJsonObject obj = item.toObject();
        if (obj.isEmpty()) continue;
        const QString type = obj.value(u"type"_s).toString();
        if (type == u"diff"_s) {
            addDiff(obj);
        } else if (type == u"content"_s || type == u"text"_s || type.isEmpty()) {
            const QString t = contentBlockText(obj.contains(u"content"_s) ? obj.value(u"content"_s) : item);
            if (!t.isEmpty()) {
                contentTexts.append(t);
            }
            // Try to extract text for details if empty
            if (request.details.isEmpty() && !t.isEmpty()) {
                request.details = t;
            }
        }
    }
    const QString contentText = contentTexts.join(u'\n');
    if (request.toolName == subtaskToolName()) {
        // The native child already has a card. A session link represents the
        // parent-side operation, which can finish before the child does.
        for (const QJsonValue &entry : std::as_const(contentArr)) {
            const QJsonObject item = entry.toObject();
            if (item.value(u"type"_s) == u"session"_s
                && m_subagentSessions.contains(item.value(u"sessionId"_s).toString())) {
                request.toolName = u"delegate"_s;
                break;
            }
        }
        if (request.toolName == subtaskToolName()) {
            if (normalizedArgs.isEmpty() && !inputDetails.isEmpty()
                && !inputDetails.startsWith(u'{') && !inputDetails.startsWith(u'[')) {
                normalizedArgs.insert(u"prompt"_s, inputDetails);
            }
            request.details = jsonText(normalizedArgs);
        }
    }
    // Some agents send their diffs in a separate contents list.
    for (const QJsonValue &c : toolCall.value(u"contents"_s).toArray()) {
        const QJsonObject co = c.toObject();
        if (co.value(u"type"_s).toString() == u"diff"_s) {
            addDiff(co);
        }
    }

    // Question and suggestion tools are UI-only, but every agent names and
    // shapes them differently. Normalize the arguments once here so the card,
    // the history, and the transcript rebuild all see the same canonical
    // `question`/`options`/`suggestion`/`path`/`line` fields. This runs after
    // content blocks so a title-only tool_call whose real text lives in a
    // Generic tool_call entries ("other"/"tool") that omit "question" from
    // their name/title still carry question/questions keys in rawInput.
    if ((request.toolName == u"other"_s || request.toolName == u"tool"_s)
        && (normalizedArgs.contains(u"question"_s) || normalizedArgs.contains(u"questions"_s))) {
        request.toolName = u"question"_s;
        request.risk = ToolRisk::Read;
    }

    // content block still gets it.
    if (request.toolName == u"question"_s || request.toolName == u"suggest"_s) {
        QJsonObject semanticArgs = normalizedArgs;
        const QString input = inputDetails.trimmed();
        if (semanticArgs.isEmpty() && !input.isEmpty()) {
            const QJsonDocument doc = QJsonDocument::fromJson(input.toUtf8());
            if (doc.isObject()) {
                semanticArgs = doc.object();
            } else if (!input.startsWith(u'{') && !input.startsWith(u'[')) {
                semanticArgs.insert(u"content"_s, input);
            }
        }
        // A completed call's content is its result. Only use text blocks as
        // input while the call is being announced or updated.
        if (!isTerminalToolStatus(toolCall.value(u"status"_s).toString()) && !contentText.isEmpty()) {
            const QJsonObject contentArgs = normalizeRawInput(contentText);
            if (contentArgs.isEmpty() && !semanticArgs.contains(u"content"_s)) {
                semanticArgs.insert(u"content"_s, contentText);
            }
            for (auto it = contentArgs.constBegin(); it != contentArgs.constEnd(); ++it) {
                if (!semanticArgs.contains(it.key())) {
                    semanticArgs.insert(it.key(), it.value());
                }
            }
        }
        if (request.toolName == u"question"_s) {
            normalizeQuestionMetadata(request, &semanticArgs);
        } else {
            normalizeSuggestionMetadata(request, &semanticArgs);
        }
        normalizedArgs = semanticArgs;
        request.details = jsonText(semanticArgs);
    }

    // apply_patch-style calls carry one unified diff as plain text, often in a
    // text content block or in rawInput. Parse it into per-file diffs so a
    // multi-file patch renders one card entry per file instead of one blob.
    if (diffs.isEmpty()) {
        QString patchText;
        for (const QJsonValue &item : contentArr) {
            const QJsonObject obj = item.toObject();
            const QString type = obj.value(u"type"_s).toString();
            if (type == u"text"_s || type == u"content"_s || type.isEmpty()) {
                const QString t = contentBlockText(obj.contains(u"content"_s) ? obj.value(u"content"_s) : item);
                if (t.contains(u"\n--- "_s) || t.startsWith(u"--- "_s)) {
                    patchText = t;
                    break;
                }
            }
        }
        if (patchText.isEmpty() && (request.details.contains(u"\n--- "_s) || request.details.startsWith(u"--- "_s))) {
            patchText = request.details;
        }
        if (!patchText.isEmpty()) {
            const QList<PatchFile> files = parseUnifiedPatch(patchText);
            for (const PatchFile &file : files) {
                if (file.path.isEmpty() || file.hunks.isEmpty()) {
                    continue;
                }
                QStringList hunkText;
                for (const PatchHunk &hunk : file.hunks) {
                    hunkText.append(u"@@ -%1,%2 +%3,%4 @@"_s.arg(hunk.oldStart).arg(hunk.oldCount).arg(hunk.newStart).arg(hunk.newCount));
                    hunkText.append(hunk.lines);
                }
                const QString diff = u"--- a/%1\n+++ b/%2\n"_s.arg(file.path, file.path) + hunkText.join(u'\n');
                diffs.append({file.path, QString(), QString(), diff});
            }
        }
    }

    // The primary diff is the one for the primary file. When no diff names
    // that file, the first diff's file becomes the primary one.
    auto absolutePath = [this](const QString &p) {
        if (QFileInfo(p).isAbsolute() || m_workspace.isEmpty()) {
            return QDir::cleanPath(p);
        }
        return QDir::cleanPath(QDir(m_workspace).absoluteFilePath(p));
    };
    int primary = -1;
    if (!diffs.isEmpty()) {
        for (int i = 0; i < diffs.size() && primary < 0; ++i) {
            if (!request.path.isEmpty() && absolutePath(diffs.at(i).path) == absolutePath(request.path)) {
                primary = i;
            }
        }
        if (primary < 0) {
            primary = 0;
            request.path = diffs.first().path;
        }
        request.describeDiff = diffs.at(primary).diff;
        request.mutatesFiles = true;
        for (int i = 0; i < diffs.size(); ++i) {
            if (i != primary) {
                request.additionalPaths.append(diffs.at(i).path);
                request.additionalDiffs.append(diffs.at(i).diff);
            }
        }
    }
    // Files a location names without a diff follow the diffs. That keeps
    // additionalPaths and additionalDiffs aligned by index.
    for (const QString &p : std::as_const(locationPaths)) {
        if (absolutePath(p) != absolutePath(request.path) && !request.additionalPaths.contains(p)) {
            request.additionalPaths.append(p);
        }
    }

    // --- Path resolution from args ---
    auto tryPath = [&](const QJsonObject &o, const QString &key) {
        if (request.path.isEmpty()) {
            QString p = o.value(key).toString();
            if (p.startsWith(u"file:"_s, Qt::CaseInsensitive)) {
                const QUrl url(p);
                if (url.isLocalFile()) {
                    p = url.toLocalFile();
                }
            }
            if (!p.isEmpty()) request.path = p;
        }
    };
    if (request.path.isEmpty() && !normalizedArgs.isEmpty()) {
        tryPath(normalizedArgs, u"path"_s);
        tryPath(normalizedArgs, u"Path"_s);
        tryPath(normalizedArgs, u"file_path"_s);
        tryPath(normalizedArgs, u"filePath"_s);
        tryPath(normalizedArgs, u"file"_s);
        tryPath(normalizedArgs, u"File"_s);
        tryPath(normalizedArgs, u"uri"_s);
        tryPath(normalizedArgs, u"target"_s);
        tryPath(normalizedArgs, u"target_file"_s);
        tryPath(normalizedArgs, u"targetFile"_s);
        tryPath(normalizedArgs, u"TargetFile"_s);
        tryPath(normalizedArgs, u"absolute_path"_s);
        tryPath(normalizedArgs, u"AbsolutePath"_s);
        tryPath(normalizedArgs, u"DirectoryPath"_s);
        tryPath(normalizedArgs, u"SearchPath"_s);
        tryPath(normalizedArgs, u"SearchDirectory"_s);
    }
    // Resolve relative paths against workspace
    if (!request.path.isEmpty() && !QFileInfo(request.path).isAbsolute() && !m_workspace.isEmpty()) {
        request.resolvedPath = QDir(m_workspace).absoluteFilePath(request.path);
    } else {
        request.resolvedPath = request.path;
    }

    // --- Args-based diff extraction ---
    QString rawText = request.details;
    if (request.describeDiff.isEmpty() || request.path.isEmpty()) {
        QJsonObject args = normalizedArgs;
        if (args.isEmpty() && !rawText.isEmpty()) {
            ToolCall tempCall;
            tempCall.argumentsJson = rawText;
            QString parseError;
            args = parseToolArgs(tempCall, &parseError);
        }
        if (!args.isEmpty()) {
            if (request.path.isEmpty()) {
                QString p = firstStringField(
                    args, {u"path"_s, u"Path"_s, u"file_path"_s, u"filePath"_s, u"file"_s, u"File"_s,
                           u"target_file"_s, u"targetFile"_s, u"TargetFile"_s,
                           u"absolute_path"_s, u"AbsolutePath"_s, u"uri"_s, u"target"_s,
                           u"DirectoryPath"_s, u"SearchPath"_s, u"SearchDirectory"_s});
                if (p.startsWith(u"file:"_s, Qt::CaseInsensitive)) {
                    const QUrl url(p);
                    if (url.isLocalFile()) {
                        p = url.toLocalFile();
                    }
                }
                if (!p.isEmpty()) {
                    request.path = p;
                    request.resolvedPath = (!QFileInfo(p).isAbsolute() && !m_workspace.isEmpty())
                        ? QDir(m_workspace).absoluteFilePath(p)
                        : p;
                }
            }
            QString oldText = args.value(u"old_string"_s).toString();
            if (oldText.isEmpty()) oldText = args.value(u"oldText"_s).toString();
            if (oldText.isEmpty()) oldText = args.value(u"old"_s).toString();
            if (oldText.isEmpty()) oldText = args.value(u"Target"_s).toString();
            if (oldText.isEmpty()) oldText = args.value(u"TargetContent"_s).toString();
            QString newText = args.value(u"new_string"_s).toString();
            if (newText.isEmpty()) newText = args.value(u"newText"_s).toString();
            if (newText.isEmpty()) newText = args.value(u"new"_s).toString();
            if (newText.isEmpty()) newText = args.value(u"Replacement"_s).toString();
            if (newText.isEmpty()) newText = args.value(u"ReplacementContent"_s).toString();
            if (request.describeDiff.isEmpty() && (!oldText.isEmpty() || !newText.isEmpty())) {
                request.describeDiff = unifiedDiff(request.path, oldText, newText);
                if (!request.path.isEmpty()) request.mutatesFiles = true;
            }
            if (request.describeDiff.isEmpty()) {
                QJsonArray chunks = args.value(u"ReplacementChunks"_s).toArray();
                if (chunks.isEmpty()) chunks = args.value(u"edits"_s).toArray();
                if (chunks.isEmpty()) chunks = args.value(u"chunks"_s).toArray();
                if (!chunks.isEmpty()) {
                    QStringList chunkDiffs;
                    for (const QJsonValue &chunkVal : chunks) {
                        const QJsonObject chunk = chunkVal.toObject();
                        QString cOld = chunk.value(u"old_string"_s).toString();
                        if (cOld.isEmpty()) cOld = chunk.value(u"oldText"_s).toString();
                        if (cOld.isEmpty()) cOld = chunk.value(u"TargetContent"_s).toString();
                        if (cOld.isEmpty()) cOld = chunk.value(u"Target"_s).toString();
                        QString cNew = chunk.value(u"new_string"_s).toString();
                        if (cNew.isEmpty()) cNew = chunk.value(u"newText"_s).toString();
                        if (cNew.isEmpty()) cNew = chunk.value(u"ReplacementContent"_s).toString();
                        if (cNew.isEmpty()) cNew = chunk.value(u"Replacement"_s).toString();
                        if (!cOld.isEmpty() || !cNew.isEmpty()) {
                            chunkDiffs.append(unifiedDiff(request.path, cOld, cNew));
                        }
                    }
                    if (!chunkDiffs.isEmpty()) {
                        request.describeDiff = chunkDiffs.join(u"\n"_s);
                        if (!request.path.isEmpty()) request.mutatesFiles = true;
                    }
                }
            }
            if (request.describeDiff.isEmpty()) {
                QString content = args.value(u"content"_s).toString();
                if (content.isEmpty()) content = args.value(u"contents"_s).toString();
                if (content.isEmpty()) content = args.value(u"Content"_s).toString();
                if (content.isEmpty()) content = args.value(u"CodeContent"_s).toString();
                if (!content.isEmpty() && !request.path.isEmpty()
                    && (request.toolName.trimmed().toLower().contains(u"write"_s)
                        || kind == u"write"_s)) {
                    request.describeDiff = unifiedDiff(request.path, QString(), content);
                    request.mutatesFiles = true;
                }
            }
        }
    }

    // Risk re-evaluation based on canonical name. A file mutation raises a Read
    // risk to Write, but it must never lower an Execute risk: AcceptEdits
    // auto-approves Write, so a command-running tool that also carries a diff
    // block would otherwise run without a prompt, undoing the fail-safe in
    // riskForKind().
    if (request.toolName.contains(u"bash"_s) || request.toolName == u"bash"_s) {
        request.risk = ToolRisk::Execute;
    } else if (request.mutatesFiles && request.risk == ToolRisk::Read) {
        request.risk = ToolRisk::Write;
    }

    // A diff that arrived as a content block is not in the arguments the agent
    // sent, and a restored transcript rebuilds the card from those arguments.
    // Record the diff in the shape the edit tools use, so history restores the
    // same card as the live one.
    if (primary >= 0) {
        QJsonObject args = normalizedArgs;
        if (!args.contains(u"old_string"_s) && !args.contains(u"oldText"_s) && !args.contains(u"content"_s)) {
            const DiffPart &part = diffs.at(primary);
            if (part.oldText.isEmpty()) {
                args.insert(u"content"_s, part.newText);
            } else {
                args.insert(u"old_string"_s, part.oldText);
                args.insert(u"new_string"_s, part.newText);
            }
        }
        if (!args.contains(u"path"_s) && !request.path.isEmpty()) {
            args.insert(u"path"_s, request.path);
        }
        request.details = jsonText(args);
    }

    // Ensure details is valid JSON if possible
    if (request.details.isEmpty() && !normalizedArgs.isEmpty()) {
        request.details = jsonText(normalizedArgs);
    }

    return request;
}

PermissionRequest AcpClient::mergeToolCallDetails(const PermissionRequest &base, const PermissionRequest &other)
{
    PermissionRequest merged = base;
    if (merged.originalToolName.isEmpty() && !other.originalToolName.isEmpty()) {
        // A permission request often repeats only the toolCallId. Without this
        // the call would be keyed under the placeholder name "tool", and an
        // "always allow" would be granted to that name instead of the tool.
        merged.originalToolName = other.originalToolName;
        merged.toolName = other.toolName;
        merged.risk = other.risk;
    } else if ((merged.toolName == u"other"_s || merged.toolName == u"tool"_s)
               && (other.toolName == u"question"_s || other.toolName == u"suggest"_s)) {
        merged.toolName = other.toolName;
        merged.risk = ToolRisk::Read;
    }
    if ((base.toolName == u"tool"_s || base.toolName == u"other"_s)
        && (other.toolName == subtaskToolName() || other.toolName == u"todo_write"_s)) {
        merged.toolName = other.toolName;
        merged.originalToolName = other.originalToolName;
    }
    if (base.toolName == subtaskToolName() && other.toolName == u"delegate"_s) {
        merged.toolName = other.toolName;
    }
    if (merged.parentSubtaskId.isEmpty()) {
        merged.parentSubtaskId = other.parentSubtaskId;
    }
    if (merged.toolCallId.isEmpty()) {
        merged.toolCallId = other.toolCallId;
    }
    if (merged.summary.isEmpty() || merged.summary == merged.toolName || merged.summary == merged.originalToolName) {
        if (!other.summary.isEmpty()) {
            merged.summary = other.summary;
        }
    }
    const auto isEmptyDetails = [](const QString &d) {
        const QString trimmed = d.trimmed();
        return trimmed.isEmpty() || trimmed == u"{}"_s;
    };
    if (isEmptyDetails(merged.details) && !isEmptyDetails(other.details)) {
        merged.details = other.details;
    }
    if (merged.toolName == other.toolName
        && (merged.toolName == u"question"_s || merged.toolName == u"suggest"_s || merged.toolName == subtaskToolName())) {
        QJsonObject args = QJsonDocument::fromJson(merged.details.toUtf8()).object();
        const auto extra = QJsonDocument::fromJson(other.details.toUtf8()).object();
        for (auto it = extra.constBegin(); it != extra.constEnd(); ++it) {
            const QJsonValue previous = args.value(it.key());
            if (previous.isUndefined() || previous.isNull()
                || (previous.isString() && previous.toString().trimmed().isEmpty())
                || (previous.isArray() && previous.toArray().isEmpty())) {
                args.insert(it.key(), it.value());
            }
        }
        // The transcript uses the same semantic arguments as the live card.
        if (merged.toolName == u"question"_s) {
            normalizeQuestionMetadata(merged, &args);
            if (merged.questionText.isEmpty()) {
                merged.questionText = base.questionText.isEmpty() ? other.questionText : base.questionText;
                if (!merged.questionText.isEmpty()) {
                    merged.summary = merged.questionText.left(200);
                    args.insert(u"question"_s, merged.questionText);
                }
            }
            if (merged.questionOptions.isEmpty()) {
                const PermissionRequest &choices = base.questionOptions.isEmpty() ? other : base;
                if (!choices.questionOptions.isEmpty()) {
                    merged.questionOptions = choices.questionOptions;
                    merged.allowFreeform = choices.allowFreeform;
                    args.insert(u"options"_s, QJsonArray::fromStringList(choices.questionOptions));
                    args.insert(u"allow_freeform"_s, choices.allowFreeform);
                }
            }
        } else if (merged.toolName == u"suggest"_s) {
            normalizeSuggestionMetadata(merged, &args);
        }
        if (!args.isEmpty()) {
            merged.details = jsonText(args);
        }
    }
    if (merged.path.isEmpty()) {
        merged.path = other.path;
    }
    if (merged.resolvedPath.isEmpty()) {
        merged.resolvedPath = other.resolvedPath;
    }
    if (merged.describeDiff.isEmpty() && !other.describeDiff.isEmpty()) {
        // The diffs travel together: the primary one and its additional files.
        merged.describeDiff = other.describeDiff;
        merged.additionalDiffs = other.additionalDiffs;
        merged.additionalPaths = other.additionalPaths;
    }
    for (const QString &p : other.additionalPaths) {
        if (p != merged.path && !merged.additionalPaths.contains(p)) {
            merged.additionalPaths.append(p);
        }
    }
    merged.mutatesFiles = merged.mutatesFiles || other.mutatesFiles;
    return merged;
}

void AcpClient::handleRequestPermission(const QJsonValue &id, const QJsonObject &params)
{
    QJsonObject toolCall = params.value(u"toolCall"_s).toObject();
    const QString session = params.value(u"sessionId"_s).toString();
    const auto child = m_subagentSessions.constFind(session);
    if (child != m_subagentSessions.cend()) {
        const QString wireId = toolCall.value(u"toolCallId"_s).toString();
        toolCall.insert(u"toolCallId"_s, u"acp-child-%1:%2:%3"_s.arg(session.size()).arg(session, wireId));
        if (toolCall.value(u"title"_s).toString().isEmpty()) {
            toolCall.insert(u"title"_s, child->tools.value(wireId));
        }
    }
    // The request usually repeats only part of the tool call the agent has
    // already announced. The announced call is the authority on what it is.
    const PermissionRequest live = m_liveTools.value(toolCall.value(u"toolCallId"_s).toString());
    if ((live.toolName == u"question"_s || live.toolName == u"suggest"_s)
        && toolCall.value(u"name"_s).toString().isEmpty()) {
        toolCall.insert(u"name"_s, live.toolName);
    }
    PermissionRequest request = permissionFromToolCall(toolCall);
    if (!live.toolCallId.isEmpty()) {
        request = mergeToolCallDetails(live, request);
    }
    if (request.toolCallId.isEmpty()) {
        request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    if (child != m_subagentSessions.cend() && !child->taskId.isEmpty()) {
        request.parentSubtaskId = child->taskId;
        Q_EMIT subagentActivity(child->taskId, u"Waiting for approval · %1"_s.arg(request.summary), false);
    }
    // Some agents without a dedicated ask-user method tunnel their question
    // through session/request_permission: the options are answer labels, not
    // allow/reject decisions. Present those as a question card; selecting a
    // chip responds with its optionId.
    const QJsonArray options = params.value(u"options"_s).toArray();
    const QStringList answerChoices = optionLabels(options);
    const bool isQuestionCall = request.toolName == u"question"_s
        || !request.questionText.trimmed().isEmpty() || !request.questionOptions.isEmpty();
    const bool asksQuestion = !answerChoices.isEmpty()
        && permissionOptionsAreAnswerChoices(options, request, isQuestionCall);
    // Reply to the previous permission before replacing it. A background
    // question can stay open alongside a regular approval.
    cancelPendingPermission(/*keepBackgroundQuestion=*/!asksQuestion);
    m_subagentPermissionSession = child == m_subagentSessions.cend() ? QString() : session;
    m_permissionRpcId = id;
    m_permissionOptions = options;
    m_permissionRequest = request;
    if (asksQuestion) {
        m_permissionQuestion = true;
        request.toolName = u"question"_s;
        const auto args = QJsonDocument::fromJson(request.details.toUtf8()).object();
        const QString question = questionTextFromToolArguments(params, /*allowFallback=*/false);
        if (!question.isEmpty() && questionTextFromToolArguments(args, /*allowFallback=*/false).isEmpty()) {
            request.questionText = question;
        } else if (request.questionText.isEmpty()) {
            request.questionText = questionTextFromToolArguments(params);
        }
        request.questionOptions = answerChoices;
        request.allowFreeform = false;
        request.risk = ToolRisk::Read;
        request.summary = request.questionText.left(200);
        m_permissionRequest = request;
        if (m_liveTools.contains(request.toolCallId)) {
            m_liveTools.insert(request.toolCallId, request);
        }
        Q_EMIT questionAsked(request);
        return;
    }

    // Whether the request is answered by the user or auto-decided is the
    // AgentLoop's call: it owns the permission policy for every provider.
    Q_EMIT permissionNeeded(request);
}

QString AcpClient::pickPermissionOption(PermissionDecision decision) const
{
    const QString wanted = decision == PermissionDecision::Deny
        ? u"reject_once"_s
        : (decision == PermissionDecision::AllowSession ? u"allow_always"_s : u"allow_once"_s);
    const QString fallback = decision == PermissionDecision::Deny ? u"reject_always"_s : u"allow_once"_s;
    for (const QJsonValue &value : m_permissionOptions) {
        const QJsonObject option = value.toObject();
        const QString kind = option.value(u"kind"_s).toString();
        const QString optionId = option.value(u"optionId"_s).toString();
        if (kind == wanted) {
            return optionId;
        }
    }
    for (const QJsonValue &value : m_permissionOptions) {
        const QJsonObject option = value.toObject();
        if (option.value(u"kind"_s).toString() == fallback) {
            return option.value(u"optionId"_s).toString();
        }
    }
    // Last resort: an option whose kind points the same way as the decision.
    // An agent that advertises only allow_always/reject_always has no
    // allow_once/reject_once, and cancelling then would drop a tool the user
    // explicitly approved. Matching by direction still never inverts the
    // decision, unlike echoing an arbitrary option id.
    const QString direction = decision == PermissionDecision::Deny ? u"reject"_s : u"allow"_s;
    for (const QJsonValue &value : m_permissionOptions) {
        const QJsonObject option = value.toObject();
        const QString optionId = option.value(u"optionId"_s).toString();
        if (!optionId.isEmpty() && option.value(u"kind"_s).toString().startsWith(direction)) {
            return optionId;
        }
    }
    // Nothing on offer points the right way. Guessing an option id for either
    // decision can invert the user's choice: "first" may be an allow option, so
    // approving could refuse and refusing could execute. Return nothing and let
    // resolvePermission() cancel, which keeps the tool call from running
    // without telling the agent it was refused.
    return QString();
}

QString AcpClient::writeGrantKey(const QString &path) const
{
    // fs/write_text_file paths are absolute (pathAllowed enforces it); the
    // approval side resolves relative paths against the workspace. Both sides
    // must agree on one spelling or the grant never matches.
    if (QFileInfo(path).isAbsolute() || m_workspace.isEmpty()) {
        return u"write:"_s + QDir::cleanPath(QDir::fromNativeSeparators(path));
    }
    return u"write:"_s + QDir::cleanPath(QDir(m_workspace).absoluteFilePath(path));
}

QString AcpClient::execGrantKey(const QString &command, const QStringList &args) const
{
    // The command line as one string. terminal/create accepts the command as a
    // string or an argv array plus an args list; the approval side normalises
    // whichever form the agent used to the same key.
    return u"exec:"_s + command + u'\n' + args.join(u'\n');
}

bool AcpClient::ensureMethodPermission(const QString &grantKey, PermissionRequest request,
                                       const QJsonValue &rpcId, const QString &method, const QJsonObject &params)
{
    if (m_sessionGrants.contains(grantKey)) {
        return true;
    }
    if (m_onceGrants.remove(grantKey)) {
        return true;
    }
    // An agent can issue these methods far faster than a user can approve
    // them. Bound the queue so a misbehaving agent cannot grow it without
    // limit; the refused call gets a normal error response.
    constexpr int kMaxParkedMethods = 32;
    constexpr qint64 kMaxParkedBytes = 8 * 1024 * 1024;
    if (m_parkedMethods.size() >= kMaxParkedMethods) {
        replyError(rpcId, kServerError, u"Too many permission requests are queued; retry after they settle."_s);
        return false;
    }
    const qint64 incomingBytes = QJsonDocument(params).toJson(QJsonDocument::Compact).size();
    qint64 parkedBytes = incomingBytes;
    for (const ParkedMethod &queued : std::as_const(m_parkedMethods)) {
        parkedBytes += QJsonDocument(queued.params).toJson(QJsonDocument::Compact).size();
    }
    if (incomingBytes > 2 * 1024 * 1024 || parkedBytes > kMaxParkedBytes) {
        replyError(rpcId, kServerError, u"The queued permission payload is too large."_s);
        return false;
    }
    ParkedMethod parked;
    parked.rpcId = rpcId;
    parked.method = method;
    parked.params = params;
    parked.grantKey = grantKey;
    parked.request = std::move(request);
    m_parkedMethods.append(std::move(parked));
    askNextParkedMethod();
    return false;
}

void AcpClient::askNextParkedMethod()
{
    // One permission question at a time: a parked method is asked only when no
    // agent-initiated request, no pending question, and no other parked method
    // is being answered.
    if (m_activeParked || hasPendingPermission() || m_parkedMethods.isEmpty()
        || (hasPendingQuestion() && pendingBackgroundQuestionId().isEmpty())) {
        return;
    }
    m_activeParked = m_parkedMethods.takeFirst();
    // Copy the request before emitting: a synchronous permission handler (the
    // tests, and any UI that answers immediately) resolves the request from
    // inside permissionNeeded(), which resets m_activeParked. Dereferencing the
    // optional afterwards would crash on the empty value.
    const PermissionRequest request = m_activeParked->request;
    // Tell the transcript the call is parked, not dead: without a progress
    // line an agent waiting on fs/write_text_file looks like a stuck card.
    Q_EMIT toolProgress(request.toolCallId, u"Waiting for approval: %1"_s.arg(request.summary));
    Q_EMIT permissionNeeded(request);
}

void AcpClient::dispatchParkedMethod(const ParkedMethod &parked)
{
    // Re-enters the handler with the grant recorded, so the permission check
    // passes and the call runs (or fails on its own merits).
    if (parked.method == u"fs/write_text_file"_s) {
        handleFsWrite(parked.rpcId, parked.params);
    } else if (parked.method == u"fs/edit_file"_s) {
        handleFsEdit(parked.rpcId, parked.params);
    } else if (parked.method == u"fs/multi_edit_file"_s) {
        handleFsMultiEdit(parked.rpcId, parked.params);
    } else if (parked.method == u"fs/delete_file"_s) {
        handleFsDelete(parked.rpcId, parked.params);
    } else if (parked.method == u"apply_patch"_s) {
        handleApplyPatch(parked.rpcId, parked.params);
    } else if (parked.method == u"terminal/create"_s) {
        handleTerminalCreate(parked.rpcId, parked.params);
    } else if (parked.method == u"debug_set_breakpoint"_s || parked.method == u"debug_step"_s
               || parked.method == u"debug_eval"_s || parked.method == u"debug_session"_s
               || parked.method == u"debug_console"_s || parked.method == u"build_run"_s
               || parked.method == u"terminal_run"_s) {
        handleKateToolMethod(parked.method, parked.rpcId, parked.params);
    } else if (parked.method == u"memory_write"_s) {
        handleHostToolMethod(parked.method, parked.rpcId, parked.params, parked.request.toolCallId);
    }
}

QString AcpClient::pendingSubagentPermissionCallId() const
{
    if (m_activeParked && m_subagentSessions.contains(m_activeParked->params.value(u"sessionId"_s).toString())) {
        return m_activeParked->request.toolCallId;
    }
    return hasPendingPermission() && !m_subagentPermissionSession.isEmpty() ? m_permissionRequest.toolCallId : QString();
}

void AcpClient::cancelParkedMethods(bool keepSubagents, const QString &onlySession)
{
    const auto shouldRefuse = [this, keepSubagents, &onlySession](const ParkedMethod &parked) {
        const QString session = parked.params.value(u"sessionId"_s).toString();
        return (onlySession.isEmpty() || session == onlySession)
            && (!keepSubagents || !m_subagentSessions.contains(session));
    };
    const auto refuse = [this](const ParkedMethod &parked) {
        replyError(parked.rpcId, kServerError, u"Cancelled before it was approved."_s);
        ToolResult result;
        result.toolCallId = parked.request.toolCallId;
        result.name = parked.request.toolName;
        result.ok = false;
        result.cancelled = true;
        result.output = u"Cancelled before it was approved."_s;
        if (m_subagentSessions.contains(parked.params.value(u"sessionId"_s).toString())) {
            Q_EMIT subagentPermissionCancelled(parked.request.toolCallId);
        }
        Q_EMIT toolFinished(result);
    };
    if (m_activeParked && shouldRefuse(*m_activeParked)) {
        refuse(*m_activeParked);
        m_activeParked.reset();
    }
    for (qsizetype i = m_parkedMethods.size(); i > 0; --i) {
        if (shouldRefuse(m_parkedMethods.at(i - 1))) {
            refuse(m_parkedMethods.takeAt(i - 1));
        }
    }
}

void AcpClient::recordApprovalGrants(const PermissionRequest &request, PermissionDecision decision)
{
    // Approving a read request must not mint a write grant for the same path.
    if (request.risk == ToolRisk::Read && !request.mutatesFiles) {
        return;
    }
    QSet<QString> &grants = decision == PermissionDecision::AllowSession ? m_sessionGrants : m_onceGrants;
    auto absolutePath = [this](const QString &p) {
        if (QFileInfo(p).isAbsolute() || m_workspace.isEmpty()) {
            return QDir::cleanPath(QDir::fromNativeSeparators(p));
        }
        return QDir::cleanPath(QDir(m_workspace).absoluteFilePath(p));
    };
    QStringList paths;
    if (!request.resolvedPath.isEmpty()) {
        paths.append(absolutePath(request.resolvedPath));
    }
    if (!request.path.isEmpty()) {
        paths.append(absolutePath(request.path));
    }
    for (const QString &p : request.additionalPaths) {
        paths.append(absolutePath(p));
    }
    paths.removeDuplicates();
    for (const QString &p : std::as_const(paths)) {
        grants.insert(u"write:"_s + p);
    }
    // A command the agent announced in the permission request's raw input
    // covers a terminal/create with the same command line.
    const QJsonDocument doc = QJsonDocument::fromJson(request.details.toUtf8());
    if (!doc.isObject()) {
        return;
    }
    const QJsonObject args = doc.object();
    QJsonValue commandValue = args.value(u"command"_s);
    if (commandValue.isUndefined() || commandValue.isNull()) {
        commandValue = args.value(u"cmd"_s);
    }
    if (commandValue.isUndefined() || commandValue.isNull()) {
        commandValue = args.value(u"CommandLine"_s);
    }
    QStringList argv;
    if (commandValue.isArray()) {
        for (const QJsonValue &value : commandValue.toArray()) {
            argv.append(value.toString());
        }
    } else if (commandValue.isString()) {
        argv.append(commandValue.toString());
    }
    for (const QJsonValue &value : args.value(u"args"_s).toArray()) {
        argv.append(value.toString());
    }
    if (!argv.isEmpty()) {
        grants.insert(execGrantKey(argv.first(), argv.mid(1)));
    }
}

void AcpClient::handleFsRead(const QJsonValue &id, const QJsonObject &params)
{
    QString path = acpPathParam(params);
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute() && !m_workspace.isEmpty()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString error;
    if (!pathAllowed(path, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    // Use the resolved path for the actual read. pathAllowed() canonicalises
    // internally but only returns a bool, so reading the raw path let a
    // symlink swapped in after the check escape the workspace.
    const QString resolved = currentSandbox().resolve(path, &error, false);
    if (resolved.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }
    // Bound the work before reading: an agent can ask a client to read a
    // multi-gigabyte log, and QTextStream::readAll() would copy it several
    // times on the GUI thread. Paginated reads are the supported shape.
    const QFileInfo fileInfo(resolved);
    constexpr qint64 kMaxAcpReadBytes = 16 * 1024 * 1024;
    if (fileInfo.exists() && fileInfo.size() > kMaxAcpReadBytes) {
        replyError(id, kServerError, u"File is larger than 16 MB; read it in line ranges."_s);
        return;
    }
    int line = qMax(0, jsonIntValue(params.value(u"line"_s), 0));
    if (line == 0) {
        line = qMax(0, jsonIntValue(params.value(u"offset"_s), 0));
    }
    const int startLine = qMax(0, jsonIntValue(params.value(u"start_line"_s), jsonIntValue(params.value(u"StartLine"_s), 0)));
    const int endLine = qMax(0, jsonIntValue(params.value(u"end_line"_s), jsonIntValue(params.value(u"EndLine"_s), 0)));
    if (startLine > 0) {
        line = startLine;
    }
    int requestedLimit = jsonIntValue(params.value(u"limit"_s), 0);
    if (requestedLimit == 0 && startLine > 0 && endLine >= startLine) {
        requestedLimit = (endLine - startLine + 1);
    }
    const int limit = requestedLimit <= 0 ? 10000 : qMin(requestedLimit, 10000);

    QStringList page;
    int totalLines = 0;
    if (!m_bridge
        || !m_bridge->readDocumentLines(resolved, line > 0 ? line : 1, limit, &page, &totalLines)) {
        replyError(id, kServerError, u"Could not read %1."_s.arg(path));
        return;
    }
    const int start = line > 0 ? line - 1 : 0;
    // fs/read_text_file returns the file text for the requested slice. Do not
    // append a pagination note: agents parse this as file content (JSON/YAML
    // lockfiles, generated sources) and a note corrupts it.
    QString sliced = (totalLines > 0 && start < totalLines) ? page.join(u'\n') : QString();
    QJsonObject result;
    result.insert(u"content"_s, sliced);
    if (totalLines > start + page.size()) {
        QJsonObject meta;
        meta.insert(u"truncated"_s, true);
        meta.insert(u"totalLines"_s, totalLines);
        meta.insert(u"nextLine"_s, start + page.size() + 1);
        result.insert(u"_meta"_s, meta);
    }
    replyResult(id, result);
}

void AcpClient::handleFsWrite(const QJsonValue &id, const QJsonObject &params)
{
    QString path = acpPathParam(params);
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute() && !m_workspace.isEmpty()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString contentKey;
    for (const QString &k : {u"content"_s, u"Content"_s, u"contents"_s, u"code_content"_s, u"CodeContent"_s, u"text"_s}) {
        if (params.contains(k)) {
            contentKey = k;
            break;
        }
    }
    if (contentKey.isEmpty()) {
        replyError(id, kInvalidParams, u"content is required (pass an empty string to write an empty file)."_s);
        return;
    }
    const QString content = params.value(contentKey).toString();

    // The permission bar is the contract for every write: an approval for this
    // exact path lets the call through, anything else parks it until the user
    // or the policy answers.
    PermissionRequest request;
    request.acpClientMethod = true;
    request.toolName = u"write_file"_s;
    request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.path = path;
    request.resolvedPath = path;
    request.risk = ToolRisk::Write;
    request.mutatesFiles = true;
    request.summary = u"Write %1"_s.arg(path);
    // A permission card should not read a multi-hundred-MB existing file just
    // to show a diff. Above a bounded size the card shows the write summary
    // and the operation can still be approved normally.
    constexpr qint64 kMaxInlineDiffBytes = 8 * 1024 * 1024;
    const QFileInfo existingInfo(path);
    const bool inlineDiffWorthIt = !existingInfo.exists()
        || !existingInfo.isFile()
        || existingInfo.size() <= kMaxInlineDiffBytes;
    if (inlineDiffWorthIt) {
        QString existingForDiff;
        if (m_bridge && m_bridge->readDocument(path, &existingForDiff)) {
            request.describeDiff = unifiedDiff(path, existingForDiff, content);
        } else {
            request.describeDiff = unifiedDiff(path, QString(), content);
        }
    }
    request.details = QString::fromUtf8(QJsonDocument(params).toJson(QJsonDocument::Compact));
    if (!ensureMethodPermission(writeGrantKey(path), std::move(request), id, u"fs/write_text_file"_s, params)) {
        return;
    }
    QString error;
    if (!pathAllowed(path, true, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QString resolved = currentSandbox().resolve(path, &error, true);
    if (resolved.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }
    if (!m_bridge) {
        replyError(id, kInternalError, u"No document bridge is available."_s);
        return;
    }
    if (!m_bridge->writeDocument(resolved, content, &error)) {
        replyError(id, kServerError, error.isEmpty() ? u"Could not write %1."_s.arg(path) : error);
        return;
    }
    replyResult(id, QJsonObject());
}

void AcpClient::handleFsEdit(const QJsonValue &id, const QJsonObject &params)
{
    QString path = acpPathParam(params);
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute() && !m_workspace.isEmpty()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString oldText = params.value(u"old_string"_s).toString();
    if (oldText.isEmpty()) oldText = params.value(u"oldText"_s).toString();
    if (oldText.isEmpty()) oldText = params.value(u"Target"_s).toString();
    if (oldText.isEmpty()) oldText = params.value(u"TargetContent"_s).toString();
    QString newText = params.value(u"new_string"_s).toString();
    if (!params.contains(u"new_string"_s)) {
        if (params.contains(u"newText"_s)) newText = params.value(u"newText"_s).toString();
        else if (params.contains(u"Replacement"_s)) newText = params.value(u"Replacement"_s).toString();
        else if (params.contains(u"ReplacementContent"_s)) newText = params.value(u"ReplacementContent"_s).toString();
    }
    const bool isFullReplacement = oldText.isEmpty()
        && (params.contains(u"code_content"_s) || params.contains(u"CodeContent"_s)
            || params.contains(u"content"_s) || params.contains(u"Content"_s));
    if (isFullReplacement) {
        if (params.contains(u"code_content"_s)) newText = params.value(u"code_content"_s).toString();
        else if (params.contains(u"CodeContent"_s)) newText = params.value(u"CodeContent"_s).toString();
        else if (params.contains(u"content"_s)) newText = params.value(u"content"_s).toString();
        else if (params.contains(u"Content"_s)) newText = params.value(u"Content"_s).toString();
    } else if (path.isEmpty() || oldText.isEmpty()) {
        replyError(id, kInvalidParams, u"edit_file requires path and non-empty old_string."_s);
        return;
    }

    PermissionRequest request;
    request.acpClientMethod = true;
    request.toolName = u"edit_file"_s;
    request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.path = path;
    request.resolvedPath = path;
    request.risk = ToolRisk::Write;
    request.mutatesFiles = true;
    request.summary = u"Edit %1"_s.arg(path);
    constexpr qint64 kMaxInlineDiffBytes = 8 * 1024 * 1024;
    const QFileInfo existingInfo(path);
    const bool inlineDiffWorthIt = !existingInfo.exists()
        || !existingInfo.isFile()
        || existingInfo.size() <= kMaxInlineDiffBytes;
    if (isFullReplacement && m_bridge && inlineDiffWorthIt) {
        QString docBefore;
        if (m_bridge->readDocument(path, &docBefore)) {
            request.describeDiff = unifiedDiff(path, docBefore, newText);
        }
    }
    if (request.describeDiff.isEmpty() && inlineDiffWorthIt) {
        request.describeDiff = unifiedDiff(path, oldText, newText);
    }
    request.details = QString::fromUtf8(QJsonDocument(params).toJson(QJsonDocument::Compact));
    if (!ensureMethodPermission(writeGrantKey(path), std::move(request), id, u"fs/edit_file"_s, params)) {
        return;
    }

    QString error;
    if (!pathAllowed(path, true, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QString resolved = currentSandbox().resolve(path, &error, true);
    if (resolved.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }
    if (!m_bridge) {
        replyError(id, kInternalError, u"No document bridge is available."_s);
        return;
    }
    if (acpFileTooLargeToEdit(resolved, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    QString contents;
    if (!m_bridge->readDocument(resolved, &contents)) {
        replyError(id, kServerError, u"Could not read %1."_s.arg(path));
        return;
    }
    QString updated = contents;
    if (isFullReplacement) {
        updated = newText;
    } else {
        const bool replaceAll = boolishValue(params.value(u"replace_all"_s), false);
        const qsizetype first = contents.indexOf(oldText);
        if (first < 0) {
            replyError(id, kServerError, u"old_string was not found in %1."_s.arg(path));
            return;
        }
        if (!replaceAll && contents.indexOf(oldText, first + oldText.size()) >= 0) {
            replyError(id, kServerError, u"old_string appears more than once in %1; provide more context or set replace_all."_s.arg(path));
            return;
        }
        if (replaceAll) {
            updated.replace(oldText, newText);
        } else {
            updated.replace(first, oldText.size(), newText);
        }
    }
    if (!m_bridge->writeDocumentIfUnchanged(resolved, contents, updated, &error)) {
        replyError(id, kServerError, error.isEmpty() ? u"Could not edit %1."_s.arg(path) : error);
        return;
    }
    QJsonObject result;
    result.insert(u"path"_s, resolved);
    result.insert(u"diff"_s, unifiedDiff(path, contents, updated));
    replyResult(id, result);
}

void AcpClient::handleFsMultiEdit(const QJsonValue &id, const QJsonObject &params)
{
    QString path = acpPathParam(params);
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute() && !m_workspace.isEmpty()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QJsonArray edits = params.value(u"edits"_s).toArray();
    if (edits.isEmpty()) edits = params.value(u"chunks"_s).toArray();
    if (edits.isEmpty()) edits = params.value(u"ReplacementChunks"_s).toArray();
    if (path.isEmpty() || edits.isEmpty()) {
        replyError(id, kInvalidParams, u"multi_edit_file requires path and a non-empty edits array."_s);
        return;
    }

    PermissionRequest request;
    request.acpClientMethod = true;
    request.toolName = u"multi_edit_file"_s;
    request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.path = path;
    request.resolvedPath = path;
    request.risk = ToolRisk::Write;
    request.mutatesFiles = true;
    request.summary = u"Edit %1 (%2 edits)"_s.arg(path).arg(edits.size());
    request.details = QString::fromUtf8(QJsonDocument(params).toJson(QJsonDocument::Compact));
    if (!ensureMethodPermission(writeGrantKey(path), std::move(request), id, u"fs/multi_edit_file"_s, params)) {
        return;
    }

    QString error;
    if (!pathAllowed(path, true, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QString resolved = currentSandbox().resolve(path, &error, true);
    if (resolved.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }
    if (!m_bridge) {
        replyError(id, kInternalError, u"No document bridge is available."_s);
        return;
    }
    if (acpFileTooLargeToEdit(resolved, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    QString original;
    if (!m_bridge->readDocument(resolved, &original)) {
        replyError(id, kServerError, u"Could not read %1."_s.arg(path));
        return;
    }
    QString updated = original;
    for (int i = 0; i < edits.size(); ++i) {
        const QJsonObject edit = edits.at(i).toObject();
        QString oldText = edit.value(u"old_string"_s).toString();
        if (oldText.isEmpty()) oldText = edit.value(u"oldText"_s).toString();
        if (oldText.isEmpty()) oldText = edit.value(u"TargetContent"_s).toString();
        if (oldText.isEmpty()) oldText = edit.value(u"Target"_s).toString();
        QString newText = edit.value(u"new_string"_s).toString();
        if (!edit.contains(u"new_string"_s)) {
            if (edit.contains(u"newText"_s)) newText = edit.value(u"newText"_s).toString();
            else if (edit.contains(u"ReplacementContent"_s)) newText = edit.value(u"ReplacementContent"_s).toString();
            else if (edit.contains(u"Replacement"_s)) newText = edit.value(u"Replacement"_s).toString();
        }
        if (oldText.isEmpty()) {
            replyError(id, kInvalidParams, u"Edit %1 has an empty old_string."_s.arg(i + 1));
            return;
        }
        const bool replaceAll = boolishValue(edit.value(u"replace_all"_s), false);
        const qsizetype first = updated.indexOf(oldText);
        if (first < 0) {
            replyError(id, kServerError, u"Edit %1: old_string was not found in %2."_s.arg(i + 1).arg(path));
            return;
        }
        if (!replaceAll && updated.indexOf(oldText, first + oldText.size()) >= 0) {
            replyError(id, kServerError, u"Edit %1: old_string appears more than once in %2."_s.arg(i + 1).arg(path));
            return;
        }
        if (replaceAll) {
            updated.replace(oldText, newText);
        } else {
            updated.replace(first, oldText.size(), newText);
        }
    }
    if (!m_bridge->writeDocumentIfUnchanged(resolved, original, updated, &error)) {
        replyError(id, kServerError, error.isEmpty() ? u"Could not edit %1."_s.arg(path) : error);
        return;
    }
    QJsonObject result;
    result.insert(u"path"_s, resolved);
    result.insert(u"editsApplied"_s, edits.size());
    result.insert(u"diff"_s, unifiedDiff(path, original, updated));
    replyResult(id, result);
}

void AcpClient::handleFsDelete(const QJsonValue &id, const QJsonObject &params)
{
    QString path = acpPathParam(params);
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute() && !m_workspace.isEmpty()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    if (path.isEmpty()) {
        replyError(id, kInvalidParams, u"delete_file requires path."_s);
        return;
    }

    PermissionRequest request;
    request.acpClientMethod = true;
    request.toolName = u"edit_file"_s;
    request.originalToolName = u"delete_file"_s;
    request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.path = path;
    request.resolvedPath = path;
    request.risk = ToolRisk::Write;
    request.mutatesFiles = true;
    request.summary = u"Delete %1"_s.arg(path);
    if (m_bridge) {
        QString docBefore;
        if (m_bridge->readDocument(path, &docBefore)) {
            request.describeDiff = unifiedDiff(path, docBefore, QString());
        }
    }
    request.details = QString::fromUtf8(QJsonDocument(params).toJson(QJsonDocument::Compact));
    if (!ensureMethodPermission(writeGrantKey(path), std::move(request), id, u"fs/delete_file"_s, params)) {
        return;
    }

    QString error;
    if (!pathAllowed(path, true, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QString resolved = currentSandbox().resolve(path, &error, true);
    if (resolved.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }
    if (!m_bridge) {
        replyError(id, kInternalError, u"No document bridge is available."_s);
        return;
    }
    if (!m_bridge->removeDocument(resolved, &error)) {
        replyError(id, kServerError, error.isEmpty() ? u"Could not delete %1."_s.arg(path) : error);
        return;
    }
    replyResult(id, QJsonObject{{u"path"_s, resolved}});
}

void AcpClient::handleFsListDir(const QJsonValue &id, const QJsonObject &params)
{
    QString path = acpPathParam(params);
    if (path.isEmpty()) {
        path = sessionCwd();
    } else if (!QFileInfo(path).isAbsolute() && !m_workspace.isEmpty()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString error;
    if (!pathAllowed(path, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QString resolved = currentSandbox().resolve(path, &error, false);
    if (resolved.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }
    const QDir dir(resolved);
    if (!dir.exists()) {
        replyError(id, kServerError, u"Directory does not exist: %1"_s.arg(path));
        return;
    }
    const Sandbox sandbox = currentSandbox();
    const QFileInfoList infos = dir.entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden,
                                                  QDir::DirsFirst | QDir::Name);
    QJsonArray entries;
    QStringList lines;
    constexpr int kMaxEntries = 500;
    for (const QFileInfo &info : infos) {
        if (entries.size() >= kMaxEntries) {
            lines.append(u"… (truncated)"_s);
            break;
        }
        const QString entryPath = info.absoluteFilePath();
        if (!sandbox.allowsRead(entryPath, nullptr)) {
            continue;
        }
        QJsonObject item;
        item.insert(u"name"_s, info.fileName());
        item.insert(u"type"_s, info.isDir() ? u"directory"_s : (info.isSymLink() ? u"symlink"_s : u"file"_s));
        if (info.isFile()) {
            item.insert(u"size"_s, info.size());
        }
        entries.append(item);
        lines.append(info.isDir() ? info.fileName() + u'/' : info.fileName());
    }
    QJsonObject result;
    result.insert(u"entries"_s, entries);
    result.insert(u"content"_s, lines.join(u'\n'));
    replyResult(id, result);
}

void AcpClient::handleFsGrep(const QJsonValue &id, const QJsonObject &params)
{
    const QString pattern = firstStringField(params, {u"pattern"_s, u"query"_s, u"Query"_s, u"regex"_s});
    if (pattern.isEmpty()) {
        replyError(id, kInvalidParams, u"grep requires a non-empty pattern."_s);
        return;
    }
    QString root = acpPathParam(params);
    if (root.isEmpty()) {
        root = firstStringField(params, {u"SearchPath"_s, u"SearchDirectory"_s});
    }
    if (root.isEmpty()) {
        root = sessionCwd();
    } else if (!QFileInfo(root).isAbsolute() && !m_workspace.isEmpty()) {
        root = QDir(m_workspace).absoluteFilePath(root);
    }
    QString error;
    if (!pathAllowed(root, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QString resolvedRoot = currentSandbox().resolve(root, &error, false);
    if (resolvedRoot.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }
    const bool caseInsensitive = boolishValue(params.value(u"case_insensitive"_s), false);
    const QRegularExpression regex(
        pattern, caseInsensitive ? QRegularExpression::CaseInsensitiveOption : QRegularExpression::NoPatternOption);
    if (!regex.isValid()) {
        replyError(id, kInvalidParams, u"Invalid regex pattern: %1"_s.arg(regex.errorString()));
        return;
    }
    const QString globFilter = params.value(u"glob"_s).toString().trimmed();
    QRegularExpression globRe;
    if (!globFilter.isEmpty()) {
        globRe = QRegularExpression(QRegularExpression::wildcardToRegularExpression(globFilter));
    }

    const Sandbox sandbox = currentSandbox();
    QStringList filesToSearch;
    const QFileInfo rootInfo(resolvedRoot);
    if (rootInfo.isFile()) {
        filesToSearch.append(resolvedRoot);
    } else {
        static const QSet<QString> skipDirs = {
            u".git"_s, u"node_modules"_s, u"build"_s, u"CMakeFiles"_s, u".cache"_s, u"__pycache"_s,
        };
        QDirIterator it(resolvedRoot, QDir::Files, QDirIterator::Subdirectories);
        constexpr int kMaxFiles = 4000;
        while (it.hasNext() && filesToSearch.size() < kMaxFiles) {
            const QString filePath = it.next();
            const QString rel = QDir(resolvedRoot).relativeFilePath(filePath);
            const QStringList parts = rel.split(u'/');
            bool skipped = false;
            for (int i = 0; i + 1 < parts.size(); ++i) {
                if (skipDirs.contains(parts.at(i))) {
                    skipped = true;
                    break;
                }
            }
            if (skipped || !sandbox.allowsRead(filePath, nullptr)) {
                continue;
            }
            if (globRe.isValid() && !globFilter.isEmpty()
                && !globRe.match(QFileInfo(filePath).fileName()).hasMatch()
                && !globRe.match(rel).hasMatch()) {
                continue;
            }
            filesToSearch.append(filePath);
        }
    }

    QStringList matches;
    constexpr int kMaxMatches = 200;
    constexpr qint64 kMaxSearchFileBytes = 2 * 1024 * 1024;
    for (const QString &filePath : filesToSearch) {
        if (matches.size() >= kMaxMatches) {
            break;
        }
        const QFileInfo fi(filePath);
        if (fi.size() > kMaxSearchFileBytes) {
            continue;
        }
        QFile file(filePath);
        if (!file.open(QIODevice::ReadOnly)) {
            continue;
        }
        const QByteArray raw = file.read(kMaxSearchFileBytes);
        if (raw.contains('\0')) {
            continue; // skip binary files
        }
        const QStringList lines = QString::fromUtf8(raw).split(u'\n');
        const QString rel = m_workspace.isEmpty() ? filePath : QDir(m_workspace).relativeFilePath(filePath);
        for (int lineIdx = 0; lineIdx < lines.size(); ++lineIdx) {
            if (regex.match(lines.at(lineIdx)).hasMatch()) {
                matches.append(u"%1:%2:%3"_s.arg(rel).arg(lineIdx + 1).arg(lines.at(lineIdx)));
                if (matches.size() >= kMaxMatches) {
                    matches.append(u"… (matches truncated)"_s);
                    break;
                }
            }
        }
    }

    QJsonObject result;
    result.insert(u"content"_s, matches.isEmpty() ? u"(no matches)"_s : matches.join(u'\n'));
    result.insert(u"matches"_s, QJsonArray::fromStringList(matches));
    replyResult(id, result);
}

void AcpClient::handleFsGlob(const QJsonValue &id, const QJsonObject &params)
{
    const QString pattern = firstStringField(params, {u"pattern"_s, u"glob"_s, u"Pattern"_s});
    if (pattern.isEmpty()) {
        replyError(id, kInvalidParams, u"glob requires a non-empty pattern."_s);
        return;
    }
    QString root = acpPathParam(params);
    if (root.isEmpty()) {
        root = firstStringField(params, {u"SearchDirectory"_s, u"SearchPath"_s});
    }
    if (root.isEmpty()) {
        root = sessionCwd();
    } else if (!QFileInfo(root).isAbsolute() && !m_workspace.isEmpty()) {
        root = QDir(m_workspace).absoluteFilePath(root);
    }
    QString error;
    if (!pathAllowed(root, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QString resolvedRoot = currentSandbox().resolve(root, &error, false);
    if (resolvedRoot.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }

    // Support `**/` recursive glob patterns cleanly.
    QString rxStr = QRegularExpression::wildcardToRegularExpression(
        pattern, QRegularExpression::UnanchoredWildcardConversion);
    rxStr.replace(u"[^/]*[^/]*/"_s, u"(?:.*/)?"_s);
    rxStr.replace(u"[^/]*[^/]*"_s, u".*"_s);
    const QRegularExpression re(u"\\A(?:"_s + rxStr + u")\\z"_s);

    const Sandbox sandbox = currentSandbox();
    QStringList matched;
    constexpr int kMaxMatches = 500;
    QDirIterator it(resolvedRoot, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext() && matched.size() < kMaxMatches) {
        const QString filePath = it.next();
        const QString rel = QDir(resolvedRoot).relativeFilePath(filePath);
        if (rel.startsWith(u".git/"_s) || rel.contains(u"/.git/"_s)
            || rel.startsWith(u"node_modules/"_s) || rel.contains(u"/node_modules/"_s)) {
            continue;
        }
        if (!sandbox.allowsRead(filePath, nullptr)) {
            continue;
        }
        if (re.match(rel).hasMatch() || (!pattern.contains(u'/') && re.match(QFileInfo(filePath).fileName()).hasMatch())) {
            matched.append(rel);
        }
    }
    std::sort(matched.begin(), matched.end());
    QJsonObject result;
    result.insert(u"files"_s, QJsonArray::fromStringList(matched));
    result.insert(u"content"_s, matched.isEmpty() ? u"(no files matched)"_s : matched.join(u'\n'));
    replyResult(id, result);
}

void AcpClient::handleApplyPatch(const QJsonValue &id, const QJsonObject &params)
{
    const QString patchText = firstStringField(params, {u"patch"_s, u"diff"_s, u"content"_s});
    if (patchText.isEmpty()) {
        replyError(id, kInvalidParams, u"apply_patch requires a non-empty patch string."_s);
        return;
    }
    const QList<PatchFile> files = parseUnifiedPatch(patchText);
    if (files.isEmpty()) {
        replyError(id, kInvalidParams, u"Could not parse a valid unified diff patch."_s);
        return;
    }
    QStringList targetPaths;
    for (const PatchFile &f : files) {
        const QString raw = f.isDelete ? f.oldPath : f.path;
        if (raw.isEmpty()) {
            continue;
        }
        const QString abs = (!QFileInfo(raw).isAbsolute() && !m_workspace.isEmpty())
            ? QDir(m_workspace).absoluteFilePath(raw)
            : raw;
        targetPaths.append(QDir::cleanPath(abs));
    }
    if (targetPaths.isEmpty()) {
        replyError(id, kInvalidParams, u"Patch did not target any files."_s);
        return;
    }

    PermissionRequest request;
    request.acpClientMethod = true;
    request.toolName = u"apply_patch"_s;
    request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.path = targetPaths.first();
    request.resolvedPath = targetPaths.first();
    request.additionalPaths = targetPaths.mid(1);
    request.risk = ToolRisk::Write;
    request.mutatesFiles = true;
    request.summary = u"Apply patch (%1 file(s))"_s.arg(targetPaths.size());
    request.describeDiff = patchText;
    request.details = QString::fromUtf8(QJsonDocument(params).toJson(QJsonDocument::Compact));
    const QString grantKey = u"patch:"_s + targetPaths.join(u'|');
    if (!ensureMethodPermission(grantKey, std::move(request), id, u"apply_patch"_s, params)) {
        return;
    }
    if (!m_bridge) {
        replyError(id, kInternalError, u"No document bridge is available."_s);
        return;
    }

    // Validate every file before writing any of them.
    struct PlannedFile {
        QString resolved;
        QString original;
        QString updated;
        bool isNew = false;
        bool isDelete = false;
    };
    QList<PlannedFile> planned;
    qsizetype plannedChars = 0;
    for (const PatchFile &pf : files) {
        const QString raw = pf.isDelete ? pf.oldPath : pf.path;
        const QString abs = (!QFileInfo(raw).isAbsolute() && !m_workspace.isEmpty())
            ? QDir(m_workspace).absoluteFilePath(raw)
            : raw;
        QString error;
        if (!pathAllowed(abs, true, &error)) {
            replyError(id, kServerError, error);
            return;
        }
        const QString resolved = currentSandbox().resolve(abs, &error, true);
        if (resolved.isEmpty()) {
            replyError(id, kServerError, error);
            return;
        }
        PlannedFile plan;
        plan.resolved = resolved;
        plan.isNew = pf.isNew;
        plan.isDelete = pf.isDelete;
        if (!pf.isNew) {
            if (acpFileTooLargeToEdit(resolved, &error)) {
                replyError(id, kServerError, error);
                return;
            }
            if (!m_bridge->readDocument(resolved, &plan.original)) {
                replyError(id, kServerError, u"Could not read %1."_s.arg(raw));
                return;
            }
        }
        if (!pf.isDelete) {
            QString patchErr;
            plan.updated = applyPatchToContent(plan.original, pf.hunks, &patchErr);
            if (!patchErr.isEmpty()) {
                replyError(id, kServerError, u"Patch failed on %1: %2"_s.arg(raw, patchErr));
                return;
            }
        }
        if (plannedChars + plan.original.size() + plan.updated.size() > MaxPatchWorkingChars) {
            replyError(id, kInvalidParams,
                       u"The patch is too large to validate in memory; split it into smaller patches."_s);
            return;
        }
        plannedChars += plan.original.size() + plan.updated.size();
        planned.append(std::move(plan));
    }

    QStringList appliedPaths;
    for (const PlannedFile &plan : planned) {
        QString error;
        bool ok = false;
        if (plan.isDelete) {
            ok = m_bridge->removeDocument(plan.resolved, &error);
        } else if (plan.isNew) {
            ok = m_bridge->writeDocumentIfMissing(plan.resolved, plan.updated, &error);
        } else {
            ok = m_bridge->writeDocumentIfUnchanged(plan.resolved, plan.original, plan.updated, &error);
        }
        if (!ok) {
            replyError(id, kServerError, error.isEmpty() ? u"Failed writing %1."_s.arg(plan.resolved) : error);
            return;
        }
        appliedPaths.append(plan.resolved);
    }

    QJsonObject result;
    result.insert(u"files"_s, QJsonArray::fromStringList(appliedPaths));
    result.insert(u"content"_s, u"Applied patch to %1 file(s)."_s.arg(appliedPaths.size()));
    replyResult(id, result);
}

void AcpClient::handleExitPlanMode(const QJsonValue &id, const QJsonObject &params)
{
    Q_UNUSED(params);
    Q_EMIT exitPlanModeRequested();
    replyResult(id, QJsonObject{{u"ok"_s, true}});
}

// Kate-specific client method, mirroring the native write_plan_file tool: the
// agent hands over the plan as markdown and Kate files it under its own
// per-workspace temp path, returned in the result so the agent can tell the
// user where to follow along. No sandbox check and no permission prompt — the
// destination is chosen by Kate, not by the agent.
void AcpClient::handleWritePlanFile(const QJsonValue &id, const QJsonObject &params)
{
    const QString content = params.value(u"content"_s).toString();
    if (content.trimmed().isEmpty()) {
        replyError(id, kInvalidParams, u"content must not be empty: pass the full plan as markdown."_s);
        return;
    }
    if (!m_bridge) {
        replyError(id, kInternalError, u"No document bridge is available."_s);
        return;
    }
    const QString path = planFilePath(m_workspace);
    QString error;
    if (!m_bridge->writeDocument(path, content, &error)) {
        replyError(id, kServerError, error.isEmpty() ? u"Could not write the plan file."_s : error);
        return;
    }
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    QJsonObject result;
    result.insert(u"path"_s, path);
    replyResult(id, result);
}

// Kate-specific client method, mirroring the native suggest tool: the agent
// hands over advice instead of making a change, and Kate posts it as a card
// the user can accept or dismiss. Nothing touches the workspace, so there is
// no sandbox check and no permission prompt.
void AcpClient::handleSuggest(const QJsonValue &id, const QJsonObject &params)
{
    bool validLine = false;
    Suggestion suggestion = suggestionFromToolArguments(params, &validLine);
    if (suggestion.text.isEmpty()) {
        replyError(id, kInvalidParams, u"suggestion must not be empty: describe what you are suggesting."_s);
        return;
    }
    if (!validLine) {
        replyError(id, kInvalidParams, u"line must be a 1-based line number, or leave it out."_s);
        return;
    }
    suggestion.path = resolvePath(suggestion.path, m_workspace);

    Q_EMIT suggestionPosted(suggestion);
    replyResult(id, QJsonObject());
}

void AcpClient::handleQueryProjectGraph(const QJsonValue &id, const QJsonObject &params)
{
    if (!m_projectGraph || m_projectGraph->getNodeCount() == 0) {
        replyError(id, kServerError, u"Project graph is not available yet."_s);
        return;
    }

    const QString queryType = params.value(u"query_type"_s).toString().trimmed();
    const QString nodeId = params.value(u"node_id"_s).toString();
    const QString relationship = params.value(u"relationship"_s).toString();
    const QString sourceId = params.value(u"source_id"_s).toString();
    const QString targetId = params.value(u"target_id"_s).toString();

    auto formatNode = [this](const GraphNode *node) {
        if (!node) {
            return QString();
        }
        QString line = u"- %1 [%2]"_s.arg(m_projectGraph->nodeLabel(node), node->type);
        if (node->linesOfCode > 0) {
            line += u" %1 loc"_s.arg(node->linesOfCode);
        }
        const QString symbols = m_projectGraph->nodeSymbols(node);
        if (!symbols.isEmpty()) {
            line += u"; symbols: "_s + symbols;
        }
        return line;
    };

    QStringList lines;
    const QString type = queryType.isEmpty() ? u"summary"_s : queryType;

    if (type == u"summary"_s) {
        lines.append(m_projectGraph->contextSummary(40, 60, 1));
    } else if (type == u"nodes"_s) {
        int shown = 0;
        for (GraphNode *node : m_projectGraph->getAllNodes()) {
            if (!node) {
                continue;
            }
            lines.append(formatNode(node));
            if (++shown >= 150) {
                lines.append(u"... truncated"_s);
                break;
            }
        }
    } else if (type == u"edges"_s) {
        int shown = 0;
        for (auto it = m_projectGraph->getEdges().begin(); it != m_projectGraph->getEdges().end(); ++it) {
            const GraphEdge *edge = it.value();
            if (!edge) {
                continue;
            }
            if (!relationship.isEmpty() && edge->relationship != relationship) {
                continue;
            }
            const GraphNode *source = m_projectGraph->getNode(edge->sourceId);
            const GraphNode *target = m_projectGraph->getNode(edge->targetId);
            lines.append(u"%1 -> %2 (%3)"_s.arg(
                source ? m_projectGraph->nodeLabel(source) : edge->sourceId.left(12),
                target ? m_projectGraph->nodeLabel(target) : edge->targetId.left(12),
                edge->relationship));
            if (++shown >= 150) {
                lines.append(u"... truncated"_s);
                break;
            }
        }
    } else if (type == u"dependencies"_s || type == u"dependents"_s || type == u"find_related"_s) {
        GraphNode *node = nullptr;
        if (!nodeId.isEmpty()) {
            node = m_projectGraph->findNodeByPath(nodeId);
            if (!node) {
                node = m_projectGraph->getNode(nodeId);
            }
            if (!node) {
                for (GraphNode *n : m_projectGraph->getAllNodes()) {
                    if (n && (n->path == nodeId || n->name == nodeId)) {
                        node = n;
                        break;
                    }
                }
            }
        }
        if (!node) {
            replyError(id, kInvalidParams, u"Unknown node: %1"_s.arg(nodeId));
            return;
        }
        lines.append(formatNode(node));
        if (type == u"dependencies"_s) {
            for (const QString &dep : node->dependencies) {
                const GraphNode *depNode = m_projectGraph->getNode(dep);
                lines.append(u"depends on: %1"_s.arg(depNode ? m_projectGraph->nodeLabel(depNode) : dep));
            }
        } else if (type == u"dependents"_s) {
            for (const QString &dep : node->dependents) {
                const GraphNode *depNode = m_projectGraph->getNode(dep);
                lines.append(u"used by: %1"_s.arg(depNode ? m_projectGraph->nodeLabel(depNode) : dep));
            }
        } else {
            for (GraphNode *related : m_projectGraph->findRelatedNodes(node->id, 2)) {
                if (related && related != node) {
                    lines.append(u"related: %1"_s.arg(formatNode(related)));
                }
            }
        }
    } else if (type == u"find_path"_s || type == u"dependency_chain"_s) {
        GraphNode *source = nullptr;
        GraphNode *target = nullptr;
        if (!sourceId.isEmpty()) {
            source = m_projectGraph->findNodeByPath(sourceId);
            if (!source) {
                source = m_projectGraph->getNode(sourceId);
            }
        }
        if (!targetId.isEmpty()) {
            target = m_projectGraph->findNodeByPath(targetId);
            if (!target) {
                target = m_projectGraph->getNode(targetId);
            }
        }
        if (!source || !target) {
            replyError(id, kInvalidParams, u"Need valid source_id and target_id."_s);
            return;
        }
        if (type == u"find_path"_s) {
            const QList<QString> path = m_projectGraph->findImportPaths(source->id, target->id);
            if (path.isEmpty()) {
                lines.append(u"No import path found."_s);
            } else {
                QStringList labels;
                for (const QString &nodeId : path) {
                    const GraphNode *node = m_projectGraph->getNode(nodeId);
                    labels.append(node ? m_projectGraph->nodeLabel(node) : nodeId);
                }
                lines.append(labels.join(u" -> "_s));
            }
        } else {
            const QList<GraphNode *> chain = m_projectGraph->getDependencyChain(source->id, target->id);
            if (chain.isEmpty()) {
                lines.append(u"No dependency chain found."_s);
            } else {
                for (GraphNode *node : chain) {
                    lines.append(formatNode(node));
                }
            }
        }
    } else {
        replyError(id, kInvalidParams, u"Unknown query_type. Use summary, nodes, edges, dependencies, dependents, find_related, find_path, or dependency_chain."_s);
        return;
    }

    QJsonObject result;
    result.insert(u"content"_s, lines.join(u'\n'));
    replyResult(id, result);
}

// Kate-specific client method, mirroring the native lsp_diagnostics tool: the
// agent asks for language-server/editor diagnostics and Kate answers from its
// LSP bridge. Read-only, so no sandbox write check and no permission prompt.
void AcpClient::handleLspDiagnostics(const QJsonValue &id, const QJsonObject &params)
{
    if (!m_lsp || !m_lsp->isAvailable()) {
        replyError(id, kServerError,
                   u"No language server available: Kate's LSP plugin is not loaded. Run a build or lint command instead."_s);
        return;
    }

    QString path = params.value(u"path"_s).toString().trimmed();
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute()) {
        // Agents may send a workspace-relative path; the native tool resolves
        // against the workspace, so do the same here.
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    if (!path.isEmpty()) {
        QString error;
        if (!pathAllowed(path, false, &error)) {
            replyError(id, kServerError, error);
            return;
        }
    }

    static const auto severityName = [](int severity) {
        switch (severity) {
        case 1:
            return u"error"_s;
        case 2:
            return u"warning"_s;
        case 3:
            return u"info"_s;
        default:
            return u"hint"_s;
        }
    };
    const QString severityFilter = params.value(u"severity"_s).toString().trimmed().toLower();
    int minSeverity = 4;
    if (severityFilter == u"error"_s) {
        minSeverity = 1;
    } else if (severityFilter == u"warning"_s) {
        minSeverity = 2;
    } else if (severityFilter == u"info"_s || severityFilter == u"information"_s) {
        minSeverity = 3;
    }

    const QList<LspDiagnostic> diags = m_lsp->diagnostics(path);
    QStringList lines;
    int errors = 0;
    int warnings = 0;
    for (const LspDiagnostic &d : diags) {
        if (d.severity > minSeverity) {
            continue;
        }
        if (d.severity == 1) {
            ++errors;
        } else if (d.severity == 2) {
            ++warnings;
        }
        QString rel = QDir(m_workspace).relativeFilePath(d.path);
        if (rel.isEmpty()) {
            rel = d.path;
        }
        lines.append(u"%1:%2:%3: %4: %5%6"_s
                         .arg(rel)
                         .arg(d.line)
                         .arg(d.column > 0 ? d.column : 1)
                         .arg(severityName(d.severity))
                         .arg(d.message)
                         .arg(d.source.isEmpty() ? QString() : u" [%1]"_s.arg(d.source)));
    }
    std::sort(lines.begin(), lines.end());
    lines.prepend(u"%1 error(s), %2 warning(s)%3"_s
                      .arg(errors)
                      .arg(warnings)
                      .arg(path.isEmpty() ? u" in the workspace"_s : u" in %1"_s.arg(QDir(m_workspace).relativeFilePath(path))));
    if (path.isEmpty()) {
        const QStringList messages = m_lsp->recentMessages(5);
        if (!messages.isEmpty()) {
            lines.append(u"Recent LSP messages:"_s);
            for (const QString &m : messages) {
                lines.append(u"  "_s + m);
            }
        }
    }

    QJsonObject result;
    result.insert(u"content"_s, lines.join(u'\n'));
    replyResult(id, result);
}

void AcpClient::handleLspSymbols(const QJsonValue &id, const QJsonObject &params)
{
    if (!m_lsp || !m_lsp->isAvailable()) {
        replyError(id, kServerError,
                   u"No language server available: Kate's LSP plugin is not loaded. Use grep or query_project_graph instead."_s);
        return;
    }
    QString path = params.value(u"path"_s).toString().trimmed();
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString error;
    if (!pathAllowed(path, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QList<LspSymbol> symbols = m_lsp->documentSymbols(path);
    QStringList lines;
    if (symbols.isEmpty()) {
        lines.append(u"No symbols reported for %1 (no language server running for this file, or none found)."_s.arg(path));
    } else {
        for (const LspSymbol &s : symbols) {
            lines.append(u"%1: %2 %3"_s.arg(s.line).arg(s.kind, s.name));
        }
    }
    QJsonObject result;
    result.insert(u"content"_s, lines.join(u'\n'));
    replyResult(id, result);
}

void AcpClient::handleLspHover(const QJsonValue &id, const QJsonObject &params)
{
    if (!m_lsp || !m_lsp->isAvailable()) {
        replyError(id, kServerError,
                   u"No language server available: Kate's LSP plugin is not loaded."_s);
        return;
    }
    QString path = params.value(u"path"_s).toString().trimmed();
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString error;
    if (!pathAllowed(path, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const int line = qMax(1, jsonIntValue(params.value(u"line"_s), 1));
    const int column = qMax(1, jsonIntValue(params.value(u"column"_s), 1));
    const QString hover = m_lsp->hover(path, line, column);
    QJsonObject result;
    result.insert(u"content"_s, hover.isEmpty() ? u"No hover information at %1:%2:%3."_s.arg(path).arg(line).arg(column) : hover);
    replyResult(id, result);
}

void AcpClient::handleLspDefinition(const QJsonValue &id, const QJsonObject &params)
{
    if (!m_lsp || !m_lsp->isAvailable()) {
        replyError(id, kServerError,
                   u"No language server available: Kate's LSP plugin is not loaded."_s);
        return;
    }
    QString path = params.value(u"path"_s).toString().trimmed();
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString error;
    if (!pathAllowed(path, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const int line = qMax(1, jsonIntValue(params.value(u"line"_s), 1));
    const int column = qMax(1, jsonIntValue(params.value(u"column"_s), 1));
    const QList<LspLocation> defs = m_lsp->definitions(path, line, column);
    QStringList lines;
    if (defs.isEmpty()) {
        lines.append(u"No definition found at %1:%2:%3."_s.arg(path).arg(line).arg(column));
    } else {
        for (const LspLocation &loc : defs) {
            lines.append(u"%1:%2:%3"_s.arg(loc.path).arg(loc.line).arg(loc.column));
        }
    }
    QJsonObject result;
    result.insert(u"content"_s, lines.join(u'\n'));
    replyResult(id, result);
}

void AcpClient::handleLspReferences(const QJsonValue &id, const QJsonObject &params)
{
    if (!m_lsp || !m_lsp->isAvailable()) {
        replyError(id, kServerError,
                   u"No language server available: Kate's LSP plugin is not loaded."_s);
        return;
    }
    QString path = params.value(u"path"_s).toString().trimmed();
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString error;
    if (!pathAllowed(path, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const int line = qMax(1, jsonIntValue(params.value(u"line"_s), 1));
    const int column = qMax(1, jsonIntValue(params.value(u"column"_s), 1));
    const bool includeDeclaration = params.value(u"include_declaration"_s).toBool(true);
    const QList<LspLocation> refs = m_lsp->references(path, line, column, includeDeclaration);
    QStringList lines;
    if (refs.isEmpty()) {
        lines.append(u"No references found at %1:%2:%3."_s.arg(path).arg(line).arg(column));
    } else {
        for (const LspLocation &loc : refs) {
            lines.append(u"%1:%2:%3"_s.arg(loc.path).arg(loc.line).arg(loc.column));
        }
    }
    QJsonObject result;
    result.insert(u"content"_s, lines.join(u'\n'));
    replyResult(id, result);
}

void AcpClient::handleLspCodeActions(const QJsonValue &id, const QJsonObject &params)
{
    if (!m_lsp || !m_lsp->isAvailable()) {
        replyError(id, kServerError,
                   u"No language server available: Kate's LSP plugin is not loaded."_s);
        return;
    }
    QString path = params.value(u"path"_s).toString().trimmed();
    if (!path.isEmpty() && !QFileInfo(path).isAbsolute()) {
        path = QDir(m_workspace).absoluteFilePath(path);
    }
    QString error;
    if (!pathAllowed(path, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const int line = qMax(1, jsonIntValue(params.value(u"line"_s), 1));
    const int column = qMax(1, jsonIntValue(params.value(u"column"_s), 1));
    const QStringList actions = m_lsp->codeActions(path, line, column);
    QStringList lines;
    if (actions.isEmpty()) {
        lines.append(u"No code actions offered at %1:%2:%3."_s.arg(path).arg(line).arg(column));
    } else {
        for (int i = 0; i < actions.size(); ++i) {
            lines.append(u"%1. %2"_s.arg(i + 1).arg(actions.at(i)));
        }
    }
    QJsonObject result;
    result.insert(u"content"_s, lines.join(u'\n'));
    replyResult(id, result);
}

void AcpClient::handleKateToolMethod(const QString &toolName, const QJsonValue &id, const QJsonObject &params)
{
    ToolRunner runner(currentSandbox(), m_bridge);
    runner.setTimeoutMs(m_settings.bashTimeoutMs);
    runner.setProjectGraph(m_projectGraph);
    runner.setLspProvider(m_lsp);
    runner.setDebugProvider(m_debug);
    runner.setEcosystemProvider(m_ecosystem);

    ToolCall call;
    call.id = u"acp-kate-%1"_s.arg(id.toVariant().toString());
    call.name = toolName;
    call.arguments = params;

    PermissionRequest req = runner.describe(call);
    req.acpClientMethod = true;
    if (req.risk != ToolRisk::Read) {
        const QString grantKey = u"kateai:%1:%2"_s.arg(toolName, req.summary);
        if (!ensureMethodPermission(grantKey, req, id, toolName, params)) {
            return;
        }
    }

    const ToolResult res = runner.run(call);
    m_lastParkedToolResult = res;
    if (!res.ok) {
        replyError(id, kServerError, res.output.isEmpty() ? u"Tool execution failed."_s : res.output);
        return;
    }
    QJsonObject payload;
    payload.insert(u"content"_s, res.output);
    payload.insert(u"ok"_s, true);
    replyResult(id, payload);
}

void AcpClient::handleThink(const QJsonValue &id, const QJsonObject &params)
{
    QString thought = params.value(u"thought"_s).toString().trimmed();
    if (thought.isEmpty()) {
        thought = params.value(u"text"_s).toString().trimmed();
    }
    if (thought.isEmpty()) {
        thought = params.value(u"content"_s).toString().trimmed();
    }
    if (!thought.isEmpty()) {
        Q_EMIT thinkingDelta(thought + u'\n');
    }
    replyResult(id, QJsonObject{{u"ok"_s, true}});
}

void AcpClient::handleHostToolMethod(const QString &toolName,
                                     const QJsonValue &id,
                                     const QJsonObject &params,
                                     const QString &trackedToolCallId)
{
    if (!m_hostToolHandler) {
        replyError(id, kServerError, u"Kate AI host tool '%1' is not available in this session."_s.arg(toolName));
        return;
    }

    if (toolName == u"memory_write"_s) {
        PermissionRequest req;
        req.toolCallId = trackedToolCallId.isEmpty()
            ? u"acp-host-%1"_s.arg(id.toVariant().toString())
            : trackedToolCallId;
        req.toolName = toolName;
        req.risk = ToolRisk::Write;
        req.mutatesFiles = true;
        req.acpClientMethod = true;
        const QString noteName = params.value(u"name"_s).toString().trimmed();
        req.summary = noteName.isEmpty()
            ? u"Write memory note"_s
            : u"Write memory note: %1"_s.arg(noteName);
        req.details = QString::fromUtf8(QJsonDocument(params).toJson(QJsonDocument::Indented));
        const QString grantKey = u"kateai:memory_write:%1"_s.arg(noteName);
        if (!ensureMethodPermission(grantKey, req, id, toolName, params)) {
            return;
        }
    }

    constexpr int kMaxPendingHostRpcs = 64;
    if (m_pendingHostRpcs.size() >= kMaxPendingHostRpcs) {
        replyError(id, kServerError, u"Too many concurrent Kate AI host tool calls are in flight."_s);
        return;
    }
    const QString token = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_pendingHostRpcs.insert(token, id);
    QPointer<AcpClient> self(this);
    m_hostToolHandler(toolName, params, trackedToolCallId,
                      [self, token, toolName, trackedToolCallId](bool ok, const QString &output) {
                          if (!self) {
                              return;
                          }
                          if (!self->m_pendingHostRpcs.contains(token)) {
                              return;
                          }
                          const QJsonValue rpcId = self->m_pendingHostRpcs.take(token);
                          if (!trackedToolCallId.isEmpty()) {
                              ToolResult res;
                              res.toolCallId = trackedToolCallId;
                              res.name = toolName;
                              res.ok = ok;
                              res.output = output;
                              self->m_lastParkedToolResult = res;
                          }
                          if (!ok) {
                              self->replyError(rpcId, kServerError,
                                               output.isEmpty() ? u"Tool execution failed."_s : output);
                              return;
                          }
                          QJsonObject payload;
                          payload.insert(u"content"_s, output);
                          payload.insert(u"ok"_s, true);
                          self->replyResult(rpcId, payload);
                      });
}

void AcpClient::cancelPendingHostRpcs()
{
    if (m_pendingHostRpcs.isEmpty()) {
        return;
    }
    const QHash<QString, QJsonValue> pending = m_pendingHostRpcs;
    m_pendingHostRpcs.clear();
    if (m_shuttingDown) {
        return;
    }
    for (auto it = pending.constBegin(); it != pending.constEnd(); ++it) {
        replyError(it.value(), kServerError, u"Cancelled before the host tool finished."_s);
    }
}

// Kate extension client method, mirroring the native question tool: the agent
// hands over the question and Kate parks the RPC until the user answers, which
// is what makes asking work over ACP — v1 has no other ask-user channel. The
// answer is the RPC result.
void AcpClient::handleAskUser(const QJsonValue &id, const QJsonObject &params)
{
    const QString question = questionTextFromToolArguments(params);
    const QStringList options = questionOptionsFromToolArguments(params);
    const bool allowFreeform = questionAllowFreeformFromToolArguments(params, true);
    askUser(id, question, options, allowFreeform, std::nullopt, params.value(u"sessionId"_s).toString());
}

// ACP v2 draft elicitation: same ask-user flow under the standardized method.
void AcpClient::handleElicitationCreate(const QJsonValue &id, const QJsonObject &params)
{
    // URL elicitation needs a completion callback and browser flow; Kate
    // implements the form variant, so decline the URL variant rather than
    // sending a free-text answer with the wrong shape.
    if (params.value(u"mode"_s).toString() == u"url"_s) {
        QJsonObject result;
        result.insert(u"action"_s, u"cancel"_s);
        replyResult(id, result);
        return;
    }
    QString question = params.value(u"message"_s).toString().trimmed();
    QStringList options;
    const QJsonObject schema = params.value(u"requestedSchema"_s).toObject();
    const QString schemaType = schema.value(u"type"_s).toString();
    if (!schema.value(u"properties"_s).isObject() || (!schemaType.isEmpty() && schemaType != u"object"_s)
        || (schema.contains(u"required"_s) && !schema.value(u"required"_s).isArray())) {
        replyError(id, kInvalidParams, u"Expected an object form with properties and an optional required list."_s);
        return;
    }
    const QJsonObject properties = schema.value(u"properties"_s).toObject();
    const QJsonValue codex = params.value(u"_meta"_s).toObject().value(u"codex"_s);
    ElicitationForm form;
    form.background = codex.toObject().value(u"delivery"_s).toString() == u"async"_s;
    if (schema.value(u"properties"_s).isObject() && properties.isEmpty() && schema.value(u"required"_s).toArray().isEmpty()) {
        form.acknowledgement = true;
        if (question.isEmpty()) question = u"Confirm the request."_s;
        askUser(id, question, {u"Continue"_s, u"Decline"_s}, false, std::move(form), params.value(u"sessionId"_s).toString());
        return;
    }
    QJsonArray required = schema.value(u"required"_s).toArray();
    if (required.size() > 32 || properties.size() > 64) {
        Q_EMIT logMessage(u"The agent requested a form with too many fields."_s);
        replyResult(id, QJsonObject{{u"action"_s, u"cancel"_s}});
        return;
    }
    QSet<QString> requiredNames;
    for (const QJsonValue &entry : required) requiredNames.insert(entry.toString());
    // A single typed field also needs JSON boolean/number output, not a string.
    if (required.isEmpty() && properties.size() == 1) {
        const QString key = properties.constBegin().key();
        const QString type = properties.value(key).toObject().value(u"type"_s).toString();
        if (type == u"boolean"_s || type == u"number"_s || type == u"integer"_s) required.append(key);
    }
    QJsonArray fields = required;
    for (auto it = properties.constBegin(); it != properties.constEnd(); ++it) {
        const QJsonObject noteMeta = it.value().toObject().value(u"_meta"_s).toObject().value(u"codex"_s).toObject();
        const bool pairedNote = codex.isObject() && noteMeta.value(u"role"_s) == u"user_note"_s
            && properties.contains(noteMeta.value(u"questionId"_s).toString());
        if (!pairedNote && !requiredNames.contains(it.key()) && !fields.contains(it.key())) fields.append(it.key());
    }
    if (!fields.isEmpty()) {
        // Ask required fields first and offer an explicit skip for optional
        // fields, then return one complete response.
        QSet<QString> seen;
        for (const QJsonValue &entry : fields) {
            const QString key = entry.toString();
            const QJsonObject definition = properties.value(key).toObject();
            QString type = definition.value(u"type"_s).toString();
            if (type.isEmpty() && (definition.value(u"enum"_s).isArray() || definition.value(u"oneOf"_s).isArray())) type = u"string"_s;
            const bool supportedType = type == u"string"_s || type == u"number"_s || type == u"integer"_s
                || type == u"boolean"_s || type == u"array"_s;
            if (key.isEmpty() || key.size() > 1024 || seen.contains(key) || definition.isEmpty() || !supportedType) {
                if (!requiredNames.contains(key)) continue;
                Q_EMIT logMessage(u"The agent requested a form with unsupported required fields."_s);
                replyResult(id, QJsonObject{{u"action"_s, u"cancel"_s}});
                return;
            }
            seen.insert(key);
            ElicitationField field;
            field.property = key;
            field.required = requiredNames.contains(key);
            field.type = type;
            field.schema = definition;
            field.secret = definition.value(u"_meta"_s).toObject().value(u"codex"_s).toObject().value(u"isSecret"_s).toBool();
            if (codex.isObject()) {
                for (auto it = properties.constBegin(); it != properties.constEnd(); ++it) {
                    const QJsonObject note = it.value().toObject().value(u"_meta"_s).toObject().value(u"codex"_s).toObject();
                    if (note.value(u"role"_s) == u"user_note"_s && note.value(u"questionId"_s) == key) {
                        field.noteProperty = it.key();
                        break;
                    }
                }
            }
            field.question = definition.value(u"title"_s).toString().trimmed();
            if (field.question.isEmpty()) field.question = definition.value(u"description"_s).toString().trimmed();
            if (field.question.isEmpty()) field.question = key;
            field.question = field.question.left(8192);
            bool validChoices = true;
            const QJsonObject choiceSchema = type == u"array"_s ? definition.value(u"items"_s).toObject() : definition;
            const QString choiceType = choiceSchema.value(u"type"_s).toString();
            if (type == u"array"_s && (choiceSchema.isEmpty() || (!choiceType.isEmpty() && choiceType != u"string"_s)
                || (!choiceSchema.value(u"enum"_s).isArray() && !choiceSchema.value(u"anyOf"_s).isArray()))) validChoices = false;
            if (type == u"boolean"_s) {
                field.options = {u"Yes"_s, u"No"_s};
                field.values.insert(u"Yes"_s, true);
                field.values.insert(u"No"_s, false);
            } else {
                const QString choicesKey = type == u"array"_s ? u"anyOf"_s : u"oneOf"_s;
                const QJsonArray enumValues = choiceSchema.value(choicesKey).isArray()
                    ? QJsonArray() : choiceSchema.value(u"enum"_s).toArray();
                const QJsonArray enumNames = choiceSchema.value(u"enumNames"_s).toArray();
                for (qsizetype i = 0; i < enumValues.size(); ++i) {
                    const QJsonValue value = enumValues.at(i);
                    const QString label = i < enumNames.size() ? enumNames.at(i).toString() : value.toString();
                    if (!value.isString() || label.isEmpty() || label.size() > 1024 || field.values.contains(label) || field.options.size() >= 100) {
                        validChoices = false;
                        break;
                    }
                    field.options.append(label);
                    field.values.insert(label, value);
                }
                for (const QJsonValue &item : choiceSchema.value(choicesKey).toArray()) {
                    const QJsonObject choice = item.toObject();
                    const QJsonValue value = choice.value(u"const"_s);
                    const QString label = choice.value(u"title"_s).toString(value.toString());
                    if (!field.noteProperty.isEmpty() && value == u"None of the above"_s) {
                        field.noteChoice = value.toString();
                    } else if (!value.isString() || label.isEmpty() || label.size() > 1024 || field.values.contains(label) || field.options.size() >= 100) {
                        validChoices = false;
                        break;
                    } else {
                        field.options.append(label);
                        field.values.insert(label, value);
                    }
                }
            }
            if (!validChoices || ((type == u"array"_s || definition.value(u"enum"_s).isArray() || definition.value(u"oneOf"_s).isArray()) && field.options.isEmpty() && field.noteChoice.isEmpty())) {
                if (!field.required) continue;
                Q_EMIT logMessage(u"The agent requested a form with unsupported choices."_s);
                replyResult(id, QJsonObject{{u"action"_s, u"cancel"_s}});
                return;
            }
            if (form.fields.size() >= 32) {
                Q_EMIT logMessage(u"The agent requested a form with too many supported fields."_s);
                replyResult(id, QJsonObject{{u"action"_s, u"cancel"_s}});
                return;
            }
            form.fields.append(field);
        }
        if (form.fields.isEmpty()) {
            form.acknowledgement = true;
            if (question.isEmpty()) question = u"Confirm the request."_s;
            askUser(id, question, {u"Continue"_s, u"Decline"_s}, false, std::move(form), params.value(u"sessionId"_s).toString());
            return;
        }
        if (!codex.isObject() && !question.isEmpty() && !form.fields.first().question.contains(question, Qt::CaseInsensitive)) {
            form.fields.first().question += u"\n\n"_s + question.left(8192);
        }
        const ElicitationField &first = form.fields.first();
        const QString firstQuestion = first.question;
        const QStringList firstOptions = first.options;
        const bool firstFreeform = firstOptions.isEmpty() || !first.noteChoice.isEmpty();
        askUser(id, firstQuestion, firstOptions, firstFreeform, std::move(form), params.value(u"sessionId"_s).toString());
        return;
    }
    // The card displays one field. Keep its title, choices, and response key
    // together when the schema also contains an optional note or other fields.
    for (const QJsonValue &value : schema.value(u"required"_s).toArray()) {
        const QString key = value.toString();
        if (properties.contains(key)) {
            form.property = key;
            break;
        }
    }
    if (form.property.isEmpty() && !properties.isEmpty()) {
        form.property = properties.constBegin().key();
    }
    const QJsonObject property = properties.value(form.property).toObject();
    const QString title = property.value(u"title"_s).toString().trimmed();
    if (!title.isEmpty()) {
        if (codex.isObject() || question.isEmpty()) {
            question = title;
        } else if (!question.contains(title, Qt::CaseInsensitive)) {
            question = title + u"\n\n"_s + question;
        }
    }
    if (codex.isObject()) {
        for (auto it = properties.constBegin(); it != properties.constEnd(); ++it) {
            const QJsonObject field = it.value().toObject();
            const auto meta = field.value(u"_meta"_s).toObject().value(u"codex"_s).toObject();
            if (meta.value(u"role"_s).toString() == u"user_note"_s
                && meta.value(u"questionId"_s).toString() == form.property) {
                form.noteProperty = it.key();
                break;
            }
        }
    }
    for (const QJsonValue &value : property.value(u"enum"_s).toArray()) {
        const QString label = value.toString();
        if (!label.isEmpty() && !form.values.contains(label)) {
            options.append(label);
            form.values.insert(label, label);
        }
    }
    // Titled single-select choices carry the response value and chip label separately.
    for (const QJsonValue &value : property.value(u"oneOf"_s).toArray()) {
        const QJsonObject option = value.toObject();
        const QString choice = option.value(u"const"_s).toString();
        const QString label = option.value(u"title"_s).toString(choice);
        if (!form.noteProperty.isEmpty() && choice == u"None of the above"_s) {
            // The card already has a text input for this choice.
            form.noteChoice = choice;
        } else if (!label.isEmpty() && !choice.isEmpty() && !form.values.contains(label)) {
            options.append(label);
            form.values.insert(label, choice);
        }
    }
    const bool allowFreeform = options.isEmpty() || !form.noteChoice.isEmpty();
    askUser(id, question, options, allowFreeform, std::move(form), params.value(u"sessionId"_s).toString());
}

void AcpClient::presentElicitationField(const QString &validationMessage)
{
    if (!m_questionForm || m_questionForm->fields.isEmpty()) return;
    const ElicitationField &field = m_questionForm->fields.at(m_questionForm->fieldIndex);
    PermissionRequest request;
    request.toolName = u"question"_s;
    request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.risk = ToolRisk::Read;
    request.questionText = validationMessage.isEmpty() ? field.question : field.question + u"\n\n"_s + validationMessage;
    request.questionOptions = field.options;
    request.allowFreeform = field.options.isEmpty() || !field.noteChoice.isEmpty();
    request.questionAllowSkip = !field.required;
    request.questionSecret = field.secret;
    request.questionMultiSelect = field.type == u"array"_s;
    request.questionPreserveText = field.type == u"string"_s;
    request.summary = request.questionText.left(200);
    request.details = jsonText(QJsonObject{{u"question"_s, request.questionText},
                                          {u"options"_s, QJsonArray::fromStringList(request.questionOptions)},
                                          {u"allow_freeform"_s, request.allowFreeform}});
    m_questionRequest = request;
    Q_EMIT questionAsked(request);
}

void AcpClient::askUser(const QJsonValue &id, const QString &question, const QStringList &options, bool allowFreeform,
                        std::optional<ElicitationForm> form, const QString &sessionId)
{
    if (question.isEmpty()) {
        replyError(id, kInvalidParams, u"question must not be empty: state what you are asking the user."_s);
        return;
    }
    if (form && form->background
        && (hasPendingPermission() || m_activeParked
            || (hasPendingQuestion() && pendingBackgroundQuestionId().isEmpty()))) {
        replyResult(id, QJsonObject{{u"action"_s, u"cancel"_s}});
        return;
    }
    // A permission request and a question are both blocking UI cards. Only one
    // may be on screen; cancel the permission rather than leaving a stale
    // approval card that could be clicked later.
    if (hasPendingPermission()) {
        cancelPendingPermission();
    }
    // Only one question can be on screen at a time: answer a previous parked
    // question as cancelled before parking this one, or the agent blocks on it.
    cancelPendingQuestion(false);
    m_subagentQuestionSession = m_subagentSessions.contains(sessionId) ? sessionId : QString();
    m_questionRpcId = id;
    m_questionForm = std::move(form);
    PermissionRequest request;
    request.toolName = u"question"_s;
    request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.risk = ToolRisk::Read;
    request.questionText = question;
    request.questionOptions = options;
    request.allowFreeform = allowFreeform;
    request.questionAllowSkip = m_questionForm && !m_questionForm->fields.isEmpty() && !m_questionForm->fields.first().required;
    request.questionSecret = m_questionForm && !m_questionForm->fields.isEmpty() && m_questionForm->fields.first().secret;
    request.questionMultiSelect = m_questionForm && !m_questionForm->fields.isEmpty() && m_questionForm->fields.first().type == u"array"_s;
    request.questionPreserveText = m_questionForm && !m_questionForm->fields.isEmpty() && m_questionForm->fields.first().type == u"string"_s;
    request.summary = question.left(200);
    QJsonArray optionsJson;
    for (const QString &option : options) {
        optionsJson.append(option);
    }
    QJsonObject detailsObj;
    detailsObj.insert(u"question"_s, question);
    detailsObj.insert(u"options"_s, optionsJson);
    detailsObj.insert(u"allow_freeform"_s, allowFreeform);
    request.details = QString::fromUtf8(QJsonDocument(detailsObj).toJson(QJsonDocument::Compact));
    m_questionRequest = request;
    Q_EMIT questionAsked(request);
}

void AcpClient::ingestAgentTodo(const PermissionRequest &request, const ToolResult &result)
{
    if (!result.ok || !request.parentSubtaskId.isEmpty() || canonicalToolName(request.toolName) != u"todo_write"_s) {
        return;
    }
    const QJsonObject args = QJsonDocument::fromJson(request.details.toUtf8()).object();
    const QJsonValue value = args.value(u"todos"_s);
    if (!value.isArray()) return;
    QJsonArray stored;
    for (const QJsonValue &item : value.toArray()) {
        const QJsonObject todo = item.toObject();
        QString description = todo.value(u"content"_s).toString().trimmed();
        if (description.isEmpty()) description = todo.value(u"description"_s).toString().trimmed();
        if (description.isEmpty()) return;
        const QString status = todo.value(u"status"_s).toString().trimmed().toLower().replace(u'-', u'_');
        if (!status.isEmpty() && status != u"pending"_s && status != u"in_progress"_s && status != u"completed"_s
            && status != u"cancelled"_s && status != u"canceled"_s && status != u"blocked"_s) return;
        const QString id = todo.value(u"id"_s).toString();
        stored.append(QJsonObject{{u"id"_s, id.isEmpty() ? QString::number(stored.size() + 1) : id},
                                  {u"description"_s, description},
                                  {u"cancelled"_s, status == u"cancelled"_s || status == u"canceled"_s},
                                  {u"blocked"_s, status == u"blocked"_s},
                                  {u"completed"_s, status == u"completed"_s},
                                  {u"inProgress"_s, status == u"in_progress"_s}});
    }
    if (m_todosSetter) m_todosSetter(stored);
    Q_EMIT todosChanged(stored);
}

void AcpClient::handleTodoWrite(const QJsonValue &id, const QJsonObject &params)
{
    const QJsonArray todos = params.value(u"todos"_s).toArray();
    if (todos.isEmpty()) {
        replyError(id, kInvalidParams, u"todos must be a non-empty array of {content, status}."_s);
        return;
    }
    QJsonArray stored;
    int index = 0;
    for (const QJsonValue &value : todos) {
        const QJsonObject todo = value.toObject();
        const QString content = todo.value(u"content"_s).toString().trimmed();
        if (content.isEmpty()) {
            replyError(id, kInvalidParams, u"Every todo needs a content string (item %1 is empty)."_s.arg(index + 1));
            return;
        }
        QString status = todo.value(u"status"_s).toString().trimmed().toLower().replace(u'-', u'_');
        if (status.isEmpty()) {
            status = u"pending"_s;
        }
        if (status != u"pending"_s && status != u"in_progress"_s && status != u"completed"_s) {
            replyError(id, kInvalidParams,
                       u"Invalid status '%1' for todo %2: use pending, in_progress, or completed."_s.arg(status, content.left(40)));
            return;
        }
        QJsonObject step;
        step.insert(u"id"_s, QString::number(++index));
        step.insert(u"description"_s, content);
        step.insert(u"completed"_s, status == u"completed"_s);
        step.insert(u"inProgress"_s, status == u"in_progress"_s);
        stored.append(step);
    }
    if (m_todosSetter) {
        m_todosSetter(stored);
    }
    Q_EMIT todosChanged(stored);
    QJsonObject result;
    result.insert(u"content"_s, u"Task list updated (%1 item(s))."_s.arg(stored.size()));
    result.insert(u"todos"_s, stored);
    replyResult(id, result);
}

void AcpClient::handleTodoRead(const QJsonValue &id, const QJsonObject &params)
{
    Q_UNUSED(params)
    const QJsonArray todos = m_todosGetter ? m_todosGetter() : QJsonArray();
    QStringList lines;
    if (todos.isEmpty()) {
        lines.append(u"(no todos yet)"_s);
    } else {
        for (const QJsonValue &value : todos) {
            const QJsonObject todo = value.toObject();
            const QString status = todo.value(u"completed"_s).toBool() ? u"completed"_s
                                   : todo.value(u"cancelled"_s).toBool() ? u"cancelled"_s
                                   : todo.value(u"blocked"_s).toBool() ? u"blocked"_s
                                   : (todo.value(u"inProgress"_s).toBool() ? u"in_progress"_s : u"pending"_s);
            lines.append(u"- [%1] %2"_s.arg(status, todo.value(u"description"_s).toString()));
        }
    }
    QJsonObject result;
    result.insert(u"content"_s, lines.join(u'\n'));
    result.insert(u"todos"_s, todos);
    replyResult(id, result);
}


bool AcpClient::pathAllowed(const QString &path, bool forWrite, QString *error) const
{
    if (path.trimmed().isEmpty() || !QFileInfo(path).isAbsolute()) {
        if (error) {
            *error = u"ACP file paths must be absolute."_s;
        }
        return false;
    }
    const Sandbox sandbox = currentSandbox();
    if (forWrite) {
        return sandbox.allowsWrite(path, error);
    }
    return sandbox.allowsRead(path, error);
}

Sandbox AcpClient::currentSandbox() const
{
    return Sandbox(m_workspace, m_settings.sandbox, m_settings.extraDenyGlobs, m_settings.allowReadsOutsideWorkspace);
}

void AcpClient::handleTerminalCreate(const QJsonValue &id, const QJsonObject &params)
{
    if (m_settings.sandbox == SandboxProfile::ReadOnly) {
        replyError(id, kServerError, u"Terminals are disabled in the read-only sandbox."_s);
        return;
    }
    QString command;
    QStringList args;
    const QJsonValue rawCommand = params.value(u"command"_s);
    if (rawCommand.isArray()) {
        const QJsonArray argv = rawCommand.toArray();
        for (const QJsonValue &value : argv) {
            if (command.isEmpty()) {
                command = value.toString();
            } else {
                args.append(value.toString());
            }
        }
    } else {
        command = rawCommand.toString();
    }
    const QJsonArray rawArgs = params.value(u"args"_s).toArray();
    for (const QJsonValue &value : rawArgs) {
        args.append(value.toString());
    }
    if (command.trimmed().isEmpty()) {
        replyError(id, kInvalidParams, u"terminal/create requires a command."_s);
        return;
    }

    // Same contract as the native bash tool: running a command needs an
    // approval for this exact command line first.
    PermissionRequest request;
    request.acpClientMethod = true;
    request.toolName = u"bash"_s;
    request.toolCallId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    request.risk = ToolRisk::Execute;
    request.summary = args.isEmpty() ? command : command + u' ' + args.join(u' ');
    request.details = QString::fromUtf8(QJsonDocument(params).toJson(QJsonDocument::Compact));
    if (!ensureMethodPermission(execGrantKey(command, args), std::move(request), id, u"terminal/create"_s, params)) {
        return;
    }

    QString cwd = params.value(u"cwd"_s).toString().trimmed();
    if (cwd.isEmpty()) {
        cwd = sessionCwd();
    } else if (cwd.startsWith(u"file:"_s, Qt::CaseInsensitive)) {
        const QUrl url(cwd);
        if (url.isLocalFile()) {
            cwd = url.toLocalFile();
        }
    }
    QString error;
    if (!pathAllowed(cwd, false, &error)) {
        replyError(id, kServerError, error);
        return;
    }
    const QString resolvedCwd = currentSandbox().resolve(cwd, &error, false);
    if (resolvedCwd.isEmpty()) {
        replyError(id, kServerError, error);
        return;
    }
    const Sandbox sandbox = currentSandbox();

    auto *term = new Terminal;
    term->sessionId = params.value(u"sessionId"_s).toString();
    if (term->sessionId.isEmpty()) {
        term->sessionId = m_sessionId;
    }
    term->id = u"term_%1"_s.arg(m_nextTerminal++);
    // Honour the agent's requested limit, including a small one. Zero/negative
    // would otherwise disable the cap; use the documented 1 MiB default for
    // those, and a 4 MiB ceiling for memory safety.
    const int requestedLimit = params.value(u"outputByteLimit"_s).toInt(1024 * 1024);
    term->outputByteLimit = requestedLimit <= 0 ? 1024 * 1024 : qMin(requestedLimit, 1024 * 1024);
    term->process = new QProcess(this);
    term->process->setProcessChannelMode(QProcess::MergedChannels);
#ifdef Q_OS_UNIX
    // Same session trick as the native bash tool: terminal/kill has to take
    // down everything the command started, not just the shell we launched.
    term->process->setChildProcessModifier([]() {
        ::setsid();
    });
#endif
    term->process->setWorkingDirectory(resolvedCwd);
    // Terminal commands run on behalf of a remote agent. Start from the
    // sandbox's scrubbed environment so ambient provider credentials and
    // session channels are not inherited implicitly; the agent can request
    // specific variables explicitly through `env`.
    QProcessEnvironment env = sandbox.profile() == SandboxProfile::Off
        ? sanitizedProcessEnvironment()
        : sandbox.processEnvironment();
    const QJsonObject extra = envValueToObject(params.value(u"env"_s));
    for (auto it = extra.begin(); it != extra.end(); ++it) {
        env.insert(it.key(), it.value().toString());
    }
    term->process->setProcessEnvironment(env);

    // The lambdas look the terminal up by id instead of capturing the raw
    // pointer: the process outlives the Terminal (it is parented to the
    // client), so after a release a late signal would dereference freed
    // memory. A released terminal is simply absent from the map.
    const QString termId = term->id;
    connect(term->process, &QProcess::readyRead, this, [this, termId] {
        Terminal *term = m_terminals.value(termId);
        if (!term || !term->process) {
            return;
        }
        appendTerminalOutput(term, term->process->readAll());
    });
    connect(term->process, &QProcess::finished, this, [this, termId](int exitCode, QProcess::ExitStatus) {
        markTerminalExited(m_terminals.value(termId), exitCode, QString());
    });
    connect(term->process, &QProcess::errorOccurred, this, [this, termId](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            markTerminalExited(m_terminals.value(termId), 127, QString());
        }
    });

    QString wrapError;
    QStringList wrapped;
    if (args.isEmpty()) {
        // A lone command string is a shell line. Pass it as one `-c` argument
        // so inner quotes stay part of the script.
        wrapped = sandbox.wrapCommand(command, &wrapError, resolvedCwd);
    } else {
        // ACP argv stays argv. wrapArgv never rewrites this into `bash -c '…'`.
        wrapped = sandbox.wrapArgv(command, args, &wrapError, resolvedCwd);
    }
    if (wrapped.isEmpty()) {
        replyError(id, kServerError, wrapError.isEmpty() ? u"Failed to wrap the terminal command."_s : wrapError);
        delete term->process;
        delete term;
        return;
    }

    // Agents are not required to call terminal/release. Bound the retained
    // terminals so a long session cannot accumulate processes and output
    // buffers indefinitely; reclaim the oldest exited one first.
    constexpr int kMaxRetainedTerminals = 8;
    while (m_terminals.size() >= kMaxRetainedTerminals) {
        auto victim = m_terminals.end();
        for (auto it = m_terminals.begin(); it != m_terminals.end(); ++it) {
            if (it.value() && it.value()->exited) {
                victim = it;
                break;
            }
        }
        if (victim == m_terminals.end()) {
            break;
        }
        Terminal *old = victim.value();
        m_terminals.erase(victim);
        const QString linkedTool = m_terminalTools.take(old->id);
        if (!linkedTool.isEmpty()) {
            m_toolTerminals.remove(linkedTool);
        }
        if (old->process) {
            old->process->deleteLater();
        }
        delete old;
    }
    if (m_terminals.size() >= kMaxRetainedTerminals) {
        replyError(id, kServerError, u"Too many terminals are open; release one before creating another."_s);
        delete term->process;
        delete term;
        return;
    }

    m_terminals.insert(term->id, term);
    term->process->start(wrapped.first(), wrapped.mid(1));
    QJsonObject result;
    result.insert(u"terminalId"_s, term->id);
    replyResult(id, result);
}

void AcpClient::handleTerminalOutput(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(u"terminalId"_s).toString();
    Terminal *term = m_terminals.value(terminalId);
    if (!term || !term->process) {
        replyError(id, kServerError, u"Unknown terminal '%1'."_s.arg(terminalId));
        return;
    }
    appendTerminalOutput(term, term->process->readAll());
    QJsonObject result;
    result.insert(u"output"_s, QString::fromUtf8(term->output));
    result.insert(u"truncated"_s, term->truncated);
    if (term->exited) {
        QJsonObject status;
        status.insert(u"exitCode"_s, term->exitCode);
        if (term->signal.isEmpty()) {
            status.insert(u"signal"_s, QJsonValue::Null);
        } else {
            status.insert(u"signal"_s, term->signal);
        }
        result.insert(u"exitStatus"_s, status);
    }
    replyResult(id, result);
}

void AcpClient::handleTerminalWait(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(u"terminalId"_s).toString();
    Terminal *term = m_terminals.value(terminalId);
    if (!term || !term->process) {
        replyError(id, kServerError, u"Unknown terminal '%1'."_s.arg(terminalId));
        return;
    }
    if (term->exited) {
        QJsonObject result;
        result.insert(u"exitCode"_s, term->exitCode);
        if (term->signal.isEmpty()) {
            result.insert(u"signal"_s, QJsonValue::Null);
        } else {
            result.insert(u"signal"_s, term->signal);
        }
        replyResult(id, result);
        return;
    }
    term->waiters.append(id);
}

void AcpClient::handleTerminalKill(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(u"terminalId"_s).toString();
    Terminal *term = m_terminals.value(terminalId);
    if (!term || !term->process) {
        replyError(id, kServerError, u"Unknown terminal '%1'."_s.arg(terminalId));
        return;
    }
    killTerminal(term, false);
    replyResult(id, QJsonObject());
}

void AcpClient::handleTerminalRelease(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(u"terminalId"_s).toString();
    Terminal *term = m_terminals.take(terminalId);
    if (!term || !term->process) {
        // The entry was taken out of the map, so it must be freed even when
        // the command has to fail.
        delete term;
        replyError(id, kServerError, u"Unknown terminal '%1'."_s.arg(terminalId));
        return;
    }
    killTerminal(term, true);
    term->process->deleteLater();
    delete term;
    const QString linkedTool = m_terminalTools.take(terminalId);
    if (!linkedTool.isEmpty()) {
        m_toolTerminals.remove(linkedTool);
    }
    replyResult(id, QJsonObject());
}

void AcpClient::handleTerminalSendInput(const QJsonValue &id, const QJsonObject &params)
{
    const QString terminalId = params.value(u"terminalId"_s).toString();
    Terminal *term = m_terminals.value(terminalId);
    if (!term || !term->process) {
        replyError(id, kServerError, u"Unknown terminal '%1'."_s.arg(terminalId));
        return;
    }
    if (term->exited || term->process->state() == QProcess::NotRunning) {
        replyError(id, kServerError, u"Terminal '%1' has already exited."_s.arg(terminalId));
        return;
    }
    const QString input = params.contains(u"input"_s)
        ? params.value(u"input"_s).toString()
        : params.value(u"data"_s).toString();
    const QByteArray bytes = input.toUtf8();
    qsizetype written = 0;
    while (written < bytes.size()) {
        const qint64 n = term->process->write(bytes.constData() + written, bytes.size() - written);
        if (n <= 0) {
            replyError(id, kServerError, u"Could not write to terminal '%1'."_s.arg(terminalId));
            return;
        }
        written += n;
    }
    if (boolishValue(params.value(u"eof"_s), false)) {
        term->process->closeWriteChannel();
    }
    replyResult(id, QJsonObject{{u"bytesWritten"_s, static_cast<qint64>(written)}});
}

void AcpClient::appendTerminalOutput(Terminal *term, const QByteArray &chunk)
{
    if (chunk.isEmpty()) {
        return;
    }
    term->output.append(chunk);
    if (term->outputByteLimit > 0
        && term->output.size() > term->outputByteLimit + 64 * 1024) {
        // Trim in blocks rather than calling right() on every chunk once the
        // cap is reached; a chatty command would otherwise copy the whole
        // retained buffer for every new fragment.
        term->truncated = true;
        int drop = term->output.size() - term->outputByteLimit;
        while (drop < term->output.size()
               && (static_cast<unsigned char>(term->output.at(drop)) & 0xC0) == 0x80) {
            ++drop;
        }
        term->output.remove(0, drop);
    }
    // A terminal embedded in a running tool call shows its output in that card
    // while the command runs. Decoding and emitting the whole accumulated
    // buffer on every chunk was quadratic; a small output still updates
    // immediately, a large one is coalesced to ~10 updates/second.
    const auto owner = m_terminalTools.constFind(term->id);
    if (owner != m_terminalTools.constEnd() || !term->subagentTaskId.isEmpty()) {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (term->output.size() <= 4096 || now - term->lastProgressMs >= 100) {
            term->lastProgressMs = now;
            if (owner != m_terminalTools.constEnd()) {
                const QString text = QString::fromUtf8(term->output);
                m_toolStreamed.insert(owner.value(), capToolStream(text));
                Q_EMIT toolProgress(owner.value(), text);
            } else {
                publishSubagentTerminal(*term);
            }
        }
    }
}

void AcpClient::linkSubagentTerminals(const QString &sessionId, const QString &taskId, const QJsonValue &content)
{
    const QJsonArray blocks = content.isArray() ? content.toArray() : QJsonArray{content};
    for (const QJsonValue &item : blocks) {
        const QJsonObject block = item.toObject();
        if (block.value(u"type"_s) != u"terminal"_s) {
            continue;
        }
        Terminal *terminal = m_terminals.value(block.value(u"terminalId"_s).toString());
        if (terminal && terminal->sessionId == sessionId && terminal->subagentTaskId != taskId) {
            terminal->subagentTaskId = taskId;
            publishSubagentTerminal(*terminal);
        }
    }
}

void AcpClient::publishSubagentTerminal(const Terminal &terminal)
{
    const auto child = m_subagentSessions.constFind(terminal.sessionId);
    if (child != m_subagentSessions.cend() && !child->taskId.isEmpty()
        && child->taskId == terminal.subagentTaskId && !terminal.output.isEmpty()) {
        Q_EMIT toolProgress(child->taskId, QString::fromUtf8(terminal.output.right(12000)));
    }
}

void AcpClient::linkToolTerminals(const QString &toolCallId, const QJsonValue &content)
{
    if (toolCallId.isEmpty() || (!content.isArray() && !content.isObject())) {
        return;
    }
    const QJsonArray blocks = content.isArray() ? content.toArray() : QJsonArray{content};
    for (const QJsonValue &item : blocks) {
        const QJsonObject block = item.toObject();
        if (block.value(u"type"_s).toString() != u"terminal"_s) {
            continue;
        }
        const QString terminalId = block.value(u"terminalId"_s).toString();
        if (terminalId.isEmpty() || m_terminalTools.contains(terminalId)) {
            continue;
        }
        // A tool can switch terminals; remove the reverse link of the old one
        // or it keeps streaming into a card that no longer owns it.
        const QString previousTerminal = m_toolTerminals.value(toolCallId);
        if (!previousTerminal.isEmpty() && previousTerminal != terminalId) {
            m_terminalTools.remove(previousTerminal);
        }
        m_terminalTools.insert(terminalId, toolCallId);
        m_toolTerminals.insert(toolCallId, terminalId);
        // The command may have printed before the agent announced the terminal
        // in a tool call; that output belongs in the card as well.
        if (const Terminal *term = m_terminals.value(terminalId)) {
            if (!term->output.isEmpty()) {
                const QString text = capToolStream(QString::fromUtf8(term->output));
                m_toolStreamed.insert(toolCallId, text);
                Q_EMIT toolProgress(toolCallId, text);
            }
        }
    }
}

void AcpClient::forgetToolTerminal(const QString &toolCallId)
{
    const QString terminalId = m_toolTerminals.take(toolCallId);
    if (!terminalId.isEmpty()) {
        m_terminalTools.remove(terminalId);
    }
}

void AcpClient::markTerminalExited(Terminal *term, int exitCode, const QString &signal)
{
    if (!term || term->exited) {
        return;
    }
    term->exited = true;
    term->exitCode = exitCode;
    term->signal = signal;
    if (term->process) {
        appendTerminalOutput(term, term->process->readAll());
    }
    // Always publish the final buffer, even when the throttle skipped the
    // last chunk.
    if (const auto owner = m_terminalTools.constFind(term->id); owner != m_terminalTools.constEnd()) {
        const QString text = QString::fromUtf8(term->output);
        m_toolStreamed.insert(owner.value(), capToolStream(text));
        Q_EMIT toolProgress(owner.value(), text);
    } else if (!term->subagentTaskId.isEmpty()) {
        publishSubagentTerminal(*term);
    }
    const QList<QJsonValue> waiters = term->waiters;
    term->waiters.clear();
    for (const QJsonValue &waiter : waiters) {
        QJsonObject result;
        result.insert(u"exitCode"_s, term->exitCode);
        if (term->signal.isEmpty()) {
            result.insert(u"signal"_s, QJsonValue::Null);
        } else {
            result.insert(u"signal"_s, term->signal);
        }
        replyResult(waiter, result);
    }
}

void AcpClient::killTerminal(Terminal *term, bool release)
{
    if (!term || !term->process) {
        return;
    }
    // Disconnect signals to prevent callbacks after process deletion
    term->process->disconnect(this);
    if (term->process->state() != QProcess::NotRunning) {
#ifdef Q_OS_UNIX
        // The process leads its own session (see handleTerminalCreate), so the
        // negative pid reaches the whole tree. If setsid() failed there is no
        // such group and this is a no-op, leaving terminate() below to reap
        // the child itself. The pid is captured before the kill: once the
        // process is reaped, processId() no longer reports it.
        const qint64 pid = term->process->processId();
        if (pid > 0) {
            ::kill(-static_cast<pid_t>(pid), SIGTERM);
        }
#endif
        term->process->terminate();
        if (!term->process->waitForFinished(200)) {
            term->process->kill();
            term->process->waitForFinished(300);
        }
#ifdef Q_OS_UNIX
        // A grandchild that ignored SIGTERM must not outlive the terminal.
        if (pid > 0) {
            ::kill(-static_cast<pid_t>(pid), SIGKILL);
        }
#endif
    }
    if (!term->exited) {
        markTerminalExited(term, term->process->exitCode(), QString());
    }
    Q_UNUSED(release);
}

void AcpClient::releaseAllTerminals()
{
    const auto terminals = m_terminals;
    m_terminals.clear();
    for (Terminal *term : terminals) {
        killTerminal(term, true);
        if (term->process) {
            term->process->deleteLater();
        }
        delete term;
    }
}

void AcpClient::failAll(const QString &error)
{
    // Callbacks below may try to issue follow-up requests (model fallback,
    // config retry). Reject those instead of letting them add a live request
    // after the map was cleared; such a request would outlive the process and
    // fire its timeout against the next session.
    m_failingAll = true;
    // A prompt queued while the handshake was still starting must not be
    // replayed into the next turn after a failure.
    m_queued.clear();
    // A permission request in flight must still be answered, or the agent waits
    // on it for as long as the process lives.
    cancelPendingPermission();
    cancelPendingHostRpcs();
    // Tool calls still open when the turn dies would otherwise sit in the
    // transcript as cards that never finish.
    finishLiveTools(error);
    disconnectSubagents(error);
    const auto pending = m_pending;
    m_pending.clear();
    for (const Pending &item : pending) {
        if (item.timeout) {
            item.timeout->stop();
            item.timeout->deleteLater();
        }
        if (item.done) {
            item.done(QJsonObject(), error);
        }
    }
    if (m_promptId != 0) {
        m_promptId = 0;
    }
    m_failingAll = false;
}

void AcpClient::finishPrompt(const QString &stopReason, const QString &error)
{
    m_promptId = 0;
    // Once-grants are per-turn consent. Keeping them let an approval from an
    // earlier turn auto-approve a matching write/command later, before the
    // active mode ever got a chance to inspect it.
    m_onceGrants.clear();
    // Parked requests from a background child remain answerable.
    cancelParkedMethods(/*keepSubagents=*/true);
    if (pendingBackgroundQuestionId().isEmpty() || !error.isEmpty()
        || stopReason == u"cancelled"_s || stopReason == u"refusal"_s) {
        cancelPendingQuestion();
    }
    cancelPendingHostRpcs();
    // The turn is over, so a pending cancellation grace window must not fire.
    if (m_cancelGraceTimer) {
        m_cancelGraceTimer->stop();
        m_cancelGraceTimer->deleteLater();
        m_cancelGraceTimer = nullptr;
    }
    if (!error.isEmpty()) {
        // Tool cards still open belong to the turn that just failed; close
        // them now instead of letting the next turn's finishLiveTools emit
        // them as orphan results.
        finishLiveTools(error);
        Q_EMIT failed(error);
        return;
    }
    if (!m_liveTools.isEmpty()) {
        finishLiveTools(u"The turn ended before this tool reported completion."_s);
    }
    Q_EMIT promptFinished(stopReason.isEmpty() ? u"end_turn"_s : stopReason, m_currentText, m_toolCalls);
    if (!m_queued.isEmpty() && m_state == State::Ready) {
        const QueuedPrompt next = m_queued.takeFirst();
        sendPromptNow(next.text);
    }
}

bool AcpClient::isTransientAgentError(const QString &error) const
{
    const QString lower = error.toLower();
    // Phrasings agents report when their own HTTP stream to the model
    // provider breaks mid-response. Rust agents surface hyper/reqwest
    // transport errors ("peer closed connection without sending complete
    // message body (incomplete chunked read)"), Node agents surface
    // undici/Socket errors. Auth and protocol failures are deliberately not
    // listed: retrying them only repeats the same failure.
    return lower.contains(u"peer closed connection"_s)
        || lower.contains(u"incomplete chunked read"_s)
        || lower.contains(u"incomplete message body"_s)
        || lower.contains(u"incomplete headers"_s)
        || lower.contains(u"connection reset"_s)
        || lower.contains(u"connection closed"_s)
        || lower.contains(u"connection error"_s)
        || lower.contains(u"broken pipe"_s)
        || lower.contains(u"epipe"_s)
        || lower.contains(u"socket hang up"_s)
        || lower.contains(u"fetch failed"_s)
        || lower.contains(u"unexpected eof"_s)
        || lower.contains(u"unexpected end of stream"_s)
        || lower.contains(u"timed out"_s)
        || lower.contains(u"timeout"_s)
        || lower.contains(u"network error"_s)
        || lower.contains(u"temporarily unavailable"_s)
        || lower.contains(u"overloaded"_s)
        || lower.contains(u"rate limit"_s)
        || lower.contains(u"too many requests"_s)
        || lower.contains(u"service unavailable"_s)
        || lower.contains(u"bad gateway"_s)
        || lower.contains(u"gateway timeout"_s)
        || lower.contains(u"model unreachable"_s)
        || lower.contains(u"remote end closed connection"_s)
        || lower.contains(u"error 502"_s)
        || lower.contains(u"error 503"_s)
        || lower.contains(u"error 504"_s)
        || lower.contains(u"internal server error"_s);
}

bool AcpClient::scheduleTurnRetry(const QString &error)
{
    if (!isTransientAgentError(error)) {
        return false;
    }
    m_retryIsOutputLimit = false;
    return scheduleTurnRetryWithMessage(u"The ACP agent hit a transient error (%1)."_s.arg(error.simplified().left(120)));
}

bool AcpClient::scheduleOutputLimitRetry()
{
    m_retryIsOutputLimit = true;
    return scheduleTurnRetryWithMessage(u"The ACP agent hit its model output token limit before finishing."_s);
}

bool AcpClient::scheduleTurnRetryWithMessage(const QString &reason)
{
    if (!m_settings.enableAutoRetry || m_shuttingDown || m_state != State::Ready || m_sessionId.isEmpty()) {
        return false;
    }
    const int maxAttempts = qMax(1, m_settings.maxRetryAttempts);
    if (m_turnRetryAttempt >= maxAttempts) {
        return false;
    }
    ++m_turnRetryAttempt;

    int delaySeconds = qMax(1, m_settings.baseRetryDelaySeconds);
    if (m_settings.retryStrategy.compare(u"fixed"_s, Qt::CaseInsensitive) != 0) {
        // Exponential backoff: base, 2*base, 4*base... The shift is bounded so
        // the doubling cannot overflow.
        delaySeconds = qMin(delaySeconds << qMin(m_turnRetryAttempt - 1, 8), 3600);
    }
    const int cap = m_settings.maxRetryDelaySeconds > 0 ? m_settings.maxRetryDelaySeconds : 300;
    delaySeconds = qMin(delaySeconds, cap);

    // The text streamed before the failure belongs to the attempt that
    // failed. The retry restarts the turn, so the transcript must drop it.
    if (!m_currentText.isEmpty()) {
        m_currentText.clear();
        Q_EMIT textReset();
    }
    m_promptId = 0;

    const QString message = u"%1 Retrying in %2s (attempt %3 of %4)."_s
                                .arg(reason)
                                .arg(delaySeconds)
                                .arg(m_turnRetryAttempt)
                                .arg(maxAttempts);
    Q_EMIT retryStatus(message, m_turnRetryAttempt, maxAttempts, delaySeconds);
    Q_EMIT logMessage(message);

    if (m_turnRetryTimer) {
        m_turnRetryTimer->stop();
        m_turnRetryTimer->deleteLater();
        m_turnRetryTimer = nullptr;
    }
    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, this, &AcpClient::executeTurnRetry);
    timer->start(delaySeconds * 1000);
    m_turnRetryTimer = timer;
    m_turnRetryPending = true;
    return true;
}

void AcpClient::executeTurnRetry()
{
    m_turnRetryPending = false;
    if (m_shuttingDown || m_state != State::Ready || m_sessionId.isEmpty() || m_promptId != 0) {
        // The process died or the turn was closed some other way (its failure
        // was already reported); a retry would inject a turn nobody asked for.
        return;
    }
    const int attempt = m_turnRetryAttempt;
    const QString retryPrompt = turnRetryPrompt();
    sendPromptNow(retryPrompt);
    // sendPromptNow resets the budget for a fresh turn; the retries spent on
    // this one must survive it.
    m_turnRetryAttempt = attempt;
}

void AcpClient::stopTurnRetry()
{
    if (m_turnRetryTimer) {
        m_turnRetryTimer->stop();
        m_turnRetryTimer->deleteLater();
        m_turnRetryTimer = nullptr;
    }
    m_turnRetryPending = false;
}

QString AcpClient::turnRetryPrompt() const
{
    // The failed turn is already part of the agent's session, so the retry asks
    // it to continue instead of replaying the whole request. Agents that roll
    // a failed turn back still see the task through the reminder.
    QString prompt;
    if (m_retryIsOutputLimit) {
        // The turn ended at the model output limit, typically while the agent
        // generated one oversized tool call — a whole large file in a single
        // write. The cut-off completion never ran, so the task is still open;
        // steer the continuation to bound each tool call so it can finish.
        prompt = u"[KateAI] Your previous turn was cut off because it reached the model output token limit "
                 u"before it finished — typically while producing a single oversized tool call, like a whole "
                 u"large file in one write. Continue the user's task from where it stopped; do not repeat "
                 u"steps that already completed. If the task involves writing a large file, do not send one "
                 u"full-file write in a single tool call: create the file with the first chunk, then append "
                 u"the remaining sections with several smaller write or edit tool calls, a few hundred lines "
                 u"at a time, verifying each chunk before continuing. If no file is involved, give a shorter, "
                 u"more focused answer. "_s;
    } else {
        prompt = u"[KateAI] Your previous turn was interrupted by a transient network error before it "
                 u"finished. Continue the user's task from the point where it stopped; do not repeat "
                 u"steps that already completed. "_s;
        if (acpAgentIsMistralVibe(m_settings)) {
            // Mistral Vibe can hit its model output limit while producing a single
            // large file-write tool call. On retry, steer it to bound each tool
            // call so it can make progress instead of generating the same oversized
            // payload again.
            prompt += u"For large files, split the work into small, incremental edits or writes. Do not send one "
                      u"full-file write in a single tool call; verify each chunk before continuing. "_s;
        }
    }
    const QString original = m_taskPrompt.simplified();
    if (original.length() > 1000) {
        prompt += u"If nothing was started yet, the request was: "_s + original.left(1000) + u"…"_s;
    } else if (!original.isEmpty()) {
        prompt += u"If nothing was started yet, the request was: "_s + original;
    }
    return prompt;
}

} // namespace KateAi
