/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "chatwidget.h"

#include "acpinstall.h"
#include "agenttext.h"
#include "chattheme.h"
#include "contextmanager.h"
#include "permissionbar.h"
#include "promptedit.h"
#include "turnstatus.h"
#include "sessionstore.h"
#include "settings.h"
#include "toolcallwidget.h"
#include "subtaskwidget.h"
#include "subtaskdock.h"
#include "inspectorpanel.h"
#include "suggestionwidget.h"
#include "questionwidget.h"
#include "todowidget.h"
#include "edittracker.h"
#include "harness/models.h"
#include "llmclient.h"
#include "harness/retainedcost.h"
#include "tools.h"
#include "transcriptlayout.h"
#include "transcriptvirtualizer.h"
#include "checkpoint.h"
#include "mcp.h"
#include "modes.h"
#include "types.h"
#include "voiceinput.h"

#include <KLocalizedString>

#include <QAction>
#include <QActionGroup>
#include <QClipboard>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QGraphicsOpacityEffect>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QScreen>
#include <QFrame>
#include <QShortcut>
#include <QCursor>
#include <QFontMetrics>
#include <QPlainTextEdit>
#include <QPropertyAnimation>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollBar>
#include <QScrollArea>
#include <QStyle>
#include <QTextBrowser>
#include <QTabWidget>
#include <QTextDocument>
#include <QJsonDocument>
#include <QUrl>
#include <QSet>
#include <QTimer>
#include <QtMath>
#include <QVBoxLayout>
#include <QWidgetAction>
#include <QUuid>

#include <algorithm>
#include <functional>
#include <memory>

using namespace Qt::Literals::StringLiterals;

namespace {

QString progressiveDots(int tick)
{
    const int n = (tick % 3) + 1;
    return QString(n, u'.') + QString(3 - n, QChar(0x2007));
}

// The two pills share one text builder. The brain glyph is lifted out of the
// pill's 600 weight into its own regular-weight span: emoji fonts rarely carry
// a bold face, and the synthesised bold Qt falls back to renders the glyph at
// the wrong size, which is what made the thinking indicator read as broken.
QString indicatorText(const QString &glyph, const QString &label, const QString &dots)
{
    return QStringLiteral("<span style=\"font-weight: 400;\">%1</span>  %2%3").arg(glyph, label, dots);
}

QString thinkingPillText(const QString &dots)
{
    // A QString, never a QChar: the brain is above the BMP, and QChar(int)
    // asserts on a debug build and stores a lone surrogate on a release one,
    // which is what made the thinking pill read as a broken glyph (and took
    // the panel down on a debug build).
    return indicatorText(u"\U0001F9E0"_s, i18n("Thinking"), dots);
}

// Reads the suggest tool's arguments off a request. The card is built from this
// while the tool is still running, so the parsing lives here rather than being
// repeated in the handler that only sees the finished result.
static KateAi::Suggestion suggestionFromRequest(const KateAi::PermissionRequest &request)
{
    KateAi::Suggestion suggestion;
    const QJsonDocument argsDoc = QJsonDocument::fromJson(request.details.toUtf8());
    if (!argsDoc.isNull() && argsDoc.isObject()) {
        const QJsonObject args = argsDoc.object();
        suggestion.text = KateAi::suggestionTextFromToolArguments(args);
        suggestion.path = KateAi::firstStringToolArgument(
            args, {u"path"_s, u"file_path"_s, u"filePath"_s, u"file"_s, u"target"_s, u"uri"_s});
        if (suggestion.path.startsWith(u"file://"_s)) {
            suggestion.path = QUrl(suggestion.path).toLocalFile();
        }
        // The model often sends numbers as strings ("5"); toInt() silently
        // yields 0 for those and drops the anchor.
        const QJsonValue lineValue = args.contains(u"line"_s)
            ? args.value(u"line"_s)
            : (args.contains(u"start_line"_s) ? args.value(u"start_line"_s) : args.value(u"startLine"_s));
        if (lineValue.isDouble()) {
            suggestion.line = lineValue.toInt();
        } else if (lineValue.isString()) {
            suggestion.line = lineValue.toString().trimmed().toInt();
        } else {
            suggestion.line = 0;
        }
    }
    // ToolRunner fills path separately; prefer arguments, fall back to it.
    if (suggestion.path.isEmpty() && !request.path.isEmpty()) {
        suggestion.path = request.path;
    }
    // ACP agents can send the advice as plain text or only a title. Never let
    // the branch above drop the one thing the card exists to show.
    if (suggestion.text.trimmed().isEmpty() && !request.details.trimmed().isEmpty()
        && !request.details.trimmed().startsWith(u'{')) {
        suggestion.text = request.details.trimmed();
    }
    if (suggestion.text.trimmed().isEmpty()
        && !request.summary.isEmpty()
        && request.summary != request.toolName
        && request.summary != request.originalToolName) {
        suggestion.text = request.summary;
    }
    return suggestion;
}

// Tools whose effects land in a file, and therefore the ones the edit tracker
// needs to know about. The mutating-tool list was open-coded in four separate
// places (working label, tool tracking, transcript rebuild, risk colouring) and
// had already drifted: an unlisted mutator meant a silent gap in the review
// queue.
bool isFileMutatingTool(const QString &toolName)
{
    const QString canonical = KateAi::canonicalToolName(toolName);
    // Native names plus the OpenCode ACP aliases (write, edit, patch), which
    // the edit tracker also learns about through mutatesFiles on live cards;
    // this list drives risk colouring and the working label, where the ACP
    // kind is not available.
    if (canonical == u"write_file"_s || canonical == u"edit_file"_s || canonical == u"multi_edit_file"_s
        || canonical == u"apply_patch"_s) {
        return true;
    }
    return toolName == u"multi_replace_file_content"_s
        || toolName == u"fs/write_text_file"_s || toolName == u"fs/write_file"_s
        || toolName == u"fs/append_file"_s || toolName == u"fs/edit_file"_s
        || toolName == u"fs/multi_edit_file"_s || toolName == u"fs/str_replace_editor"_s
        || toolName == u"fs/delete_file"_s || toolName == u"fs/remove_file"_s
        || toolName == u"fs/move_file"_s || toolName == u"fs/rename_file"_s
        || toolName == u"write"_s || toolName == u"edit"_s || toolName == u"str_replace"_s
        || toolName == u"str_replace_editor"_s || toolName == u"apply_patch"_s || toolName == u"patch"_s;
}

// The welcome screen's suggestion chips share one style; kept in a function so
// restyleWelcomeWidget() can re-apply it after a theme change.
QString welcomeChipStyle()
{
    return QStringLiteral(
        "QPushButton {"
        "  background-color: %1;"
        "  color: %2;"
        "  border: 1px solid %3;"
        "  border-radius: 8px;"
        "  padding: 8px 12px;"
        "  font-size: 12px;"
        "  text-align: left;"
        "}"
        "QPushButton:hover {"
        "  background-color: %4;"
        "  border-color: %5;"
        "  color: %2;"
        "}")
        .arg(KateAi::ChatTheme::surfaceBg(), KateAi::ChatTheme::textPrimary(), KateAi::ChatTheme::border(),
             KateAi::ChatTheme::hoverBg(), KateAi::ChatTheme::borderStrong());
}

// One string out of a tool's JSON arguments, from the first key that is
// present and non-empty. Tools spell the same thing several ways ("path" in
// KateAI, "file_path" in the ACP schema), so the caller passes its synonyms.
QString jsonArg(const QString &details, const QStringList &keys)
{
    if (details.isEmpty()) {
        return QString();
    }
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(details.toUtf8(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        return QString();
    }
    const QJsonObject args = doc.object();
    for (const QString &key : keys) {
        const QString value = args.value(key).toString().trimmed();
        if (!value.isEmpty()) {
            return value;
        }
    }
    return QString();
}

// Elides the middle of a long value, keeping the head that identifies it and
// the tail that disambiguates it. A command or path cut at one end reads as a
// different one entirely.
QString elideMiddle(QString text, int max)
{
    // QChar-wrapped: a bare u'\n' is char16_t, and Qt versions without a
    // replace(char16_t, char16_t, ...) overload resolve the call ambiguously
    // (seen on the Qt 6.8 in Ubuntu plucky; newer Qt accepts it directly).
    text = text.simplified().replace(QChar(u'\n'), QChar(u' '), Qt::CaseInsensitive);
    text.replace(u"  "_s, u" "_s);
    if (max <= 4) {
        return text.left(qMax(0, max));
    }
    if (text.size() <= max) {
        return text;
    }
    const int head = max / 2 - 1;
    return text.left(head) + u"\u2026"_s + text.right(max - head - 1);
}

// Makes a path relative to the workspace when it sits inside it. The absolute
// path starts with `/home/<user>/projects/...`, which pushes the actual
// location off the end of a narrow status line.
QString shortPath(const QString &path, const QString &workspace)
{
    if (path.isEmpty()) {
        return QString();
    }
    if (!workspace.isEmpty() && path.startsWith(workspace + u'/')) {
        return path.mid(workspace.size() + 1);
    }
    return path;
}

QString toolTargetLabel(const QString &toolName, const KateAi::PermissionRequest &request, const QString &workspace)
{
    // What the call is aimed at. The request's own `path` is the reliable one
    // because ToolRunner fills it in; the arguments are the fallback for
    // ACP calls, which Kate does not get to name itself.
    QString path = request.path;
    if (path.isEmpty()) {
        path = jsonArg(request.details, {u"path"_s, u"Path"_s, u"file_path"_s, u"filePath"_s, u"file"_s, u"File"_s,
                                        u"TargetFile"_s, u"AbsolutePath"_s, u"DirectoryPath"_s,
                                        u"SearchPath"_s, u"SearchDirectory"_s,
                                        u"dir_path"_s, u"dirPath"_s, u"directory"_s,
                                        u"root_path"_s, u"rootPath"_s});
    }

    const bool searches = toolName == u"grep"_s || toolName == u"glob"_s || toolName == u"web_search"_s
        || toolName == u"websearch"_s || toolName == u"query_project_graph"_s || toolName == u"search"_s;
    QString pattern = jsonArg(request.details, {u"pattern"_s, u"Pattern"_s, u"query"_s, u"Query"_s, u"regex"_s, u"question"_s});
    if (pattern.isEmpty()) {
        pattern = request.summary.trimmed();
    }
    if (searches && !pattern.isEmpty()) {
        // The pattern is the useful half of a search; the scope qualifies it.
        pattern = elideMiddle(pattern, 48);
        const QString scope = path.isEmpty() ? QString() : u" " % i18n("in %1", shortPath(path, workspace));
        return i18n("for \u201C%1\u201D%2", pattern, scope);
    }

    const QString command = jsonArg(request.details, {u"command"_s, u"CommandLine"_s, u"cmd"_s, u"script"_s});
    if (!command.isEmpty()) {
        return u" " % elideMiddle(command, 64);
    }

    const QString url = jsonArg(request.details, {u"url"_s, u"Url"_s, u"link"_s});
    if (!url.isEmpty()) {
        return u" " % elideMiddle(url, 64);
    }

    if (!path.isEmpty()) {
        return u" " % elideMiddle(shortPath(path, workspace), 64);
    }
    return QString();
}

QString workingLabelForTool(const QString &toolName, const KateAi::PermissionRequest &request, const QString &workspace)
{
    // Plain verbs, no emoji: this line re-renders on every tool call and sits
    // at the very bottom of the transcript, where pictograms read as noise.
    // The verb names what is happening; the target names what it is happening
    // to, which is the half the user needs to tell two reads apart.
    const QString target = toolTargetLabel(toolName, request, workspace);
    if (isFileMutatingTool(toolName) || toolName == u"edit"_s || toolName == u"str_replace"_s
        || toolName == u"write"_s || toolName == u"delete"_s || toolName == u"patch"_s) {
        return i18n("Editing") + target;
    }
    if (toolName == u"read_file"_s || toolName == u"fs/read_text_file"_s || toolName == u"read"_s) {
        return i18n("Reading") + target;
    }
    if (toolName == u"grep"_s || toolName == u"glob"_s || toolName == u"web_search"_s
        || toolName == u"websearch"_s || toolName == u"query_project_graph"_s || toolName == u"search"_s) {
        return i18n("Searching") + target;
    }
    if (toolName == u"list_dir"_s || toolName == u"list"_s) {
        return i18n("Listing") + target;
    }
    if (toolName == u"bash"_s || toolName == u"execute"_s || toolName.startsWith(u"terminal/"_s)) {
        return i18n("Running") + target;
    }
    if (toolName == u"webfetch"_s || toolName == u"web_fetch"_s) {
        return i18n("Fetching") + target;
    }
    if (toolName == u"task"_s || toolName == u"todowrite"_s || toolName == u"todoread"_s) {
        return i18n("Working") + target;
    }

    const QString canonical = KateAi::canonicalToolName(toolName);
    if (canonical == u"todo_write"_s || canonical == u"todo_read"_s) {
        return i18n("Updating the task list");
    }
    if (canonical == u"think"_s) {
        return i18n("Thinking");
    }
    if (canonical == u"exit_plan_mode"_s) {
        return i18n("Leaving plan mode");
    }

    if (canonical == u"question"_s) {
        return i18n("Waiting for your answer");
    }

    return i18n("Working") + target;
}

// "+++ b//home/..." is an absolute path prefixed with "b/", so the path starts
// at the slash. "+++ b/src/main.cpp" yields the relative path.
QString diffPathFromOutput(const QString &output)
{
    const QStringList lines = output.split(u'\n');
    QString fromOld;
    for (const QString &line : lines) {
        if (line.startsWith(u"+++ b/"_s)) {
            const QString path = line.mid(6).trimmed();
            if (!path.isEmpty() && path != u"/dev/null"_s) {
                return path;
            }
        }
        if (fromOld.isEmpty() && line.startsWith(u"--- a/"_s)) {
            const QString path = line.mid(6).trimmed();
            if (!path.isEmpty() && path != u"/dev/null"_s) {
                fromOld = path;
            }
        }
    }
    return fromOld;
}

// Stored tool results are text only; there is no ok/cancelled flag in the
// transcript schema. These are the exact markers both the loop and the UI write
// when a call never produced an answer, so a restored card can say "cancelled"
// instead of painting it as a successful (green) result.
bool restoredResultWasCancelled(const QString &output)
{
    const QString text = output.trimmed();
    if (text.isEmpty()) {
        return false;
    }
    const QString lower = text.toLower();
    return lower.startsWith(u"the tool call was cancelled before it ran"_s)
        || lower.startsWith(u"stopped before it finished"_s)
        || lower.contains(u"cancelled before it finished"_s)
        || lower.startsWith(u"cancelled: turn stopped"_s);
}

// ACP advertises slash commands as {name, description} objects, but older
// agents and extensions use "command" for the name. Both the live notification
// and the per-agent cache go through this one converter so they cannot drift.
QList<KateAi::PromptCommand> promptCommandsFromJson(const QJsonArray &commands)
{
    QList<KateAi::PromptCommand> result;
    for (const QJsonValue &value : commands) {
        const QJsonObject command = value.toObject();
        KateAi::PromptCommand promptCommand;
        promptCommand.name = command.value(u"name"_s).toString();
        if (promptCommand.name.isEmpty()) {
            promptCommand.name = command.value(u"command"_s).toString();
        }
        promptCommand.name = promptCommand.name.trimmed();
        promptCommand.description = command.value(u"description"_s).toString().simplified();
        if (!promptCommand.name.isEmpty()) {
            result.append(promptCommand);
        }
    }
    return result;
}

// The commands the agent advertised the last time it ran. A fresh window has
// no live session yet, so this is what lets "/" show the real list (with
// descriptions) from the first keystroke instead of after the first turn.
QList<KateAi::PromptCommand> cachedAcpCommands(const KateAi::Settings &settings, const QString &agentId)
{
    if (agentId.isEmpty()) {
        return {};
    }
    const QJsonDocument doc = QJsonDocument::fromJson(settings.acpAgentCommands.toUtf8());
    if (!doc.isObject()) {
        return {};
    }
    return promptCommandsFromJson(doc.object().value(agentId).toArray());
}

// Returns the command cache with one agent's list replaced. The caller compares
// the result with the stored value before persisting, so an agent that repeats
// the same list on every turn does not churn the settings file.
QString withCachedAcpCommands(const QString &cache, const QString &agentId, const QJsonArray &commands)
{
    QJsonDocument doc = QJsonDocument::fromJson(cache.toUtf8());
    QJsonObject all = doc.isObject() ? doc.object() : QJsonObject();
    all.insert(agentId, commands);
    return QString::fromUtf8(QJsonDocument(all).toJson(QJsonDocument::Compact));
}
} // namespace

namespace KateAi
{

ChatWidget::ChatWidget(QWidget *parent)
    : QWidget(parent)
    // Start pinned to the bottom. The scrollbar only reports valueChanged once
    // it actually moves, so a `true` here survived until the user's first scroll
    // and made the opening tool cards and thinking blocks of the very first turn
    // show a "jump to latest" button instead of following along.
    , m_userScrolledUp(false)
{
    m_sessionSaveTimer = new QTimer(this);
    m_sessionSaveTimer->setSingleShot(true);
    // A long turn can finish tools many times per second. Serializing the
    // whole transcript on every one of those saves is the largest avoidable
    // disk cost in a long session. Turn boundaries still save immediately.
    // Crash-recovery snapshot while a turn is streaming. The completed turn is
    // saved synchronously in the turnFinished handler, so this only has to
    // bound how much work a crash can lose; 15 s cuts the full-conversation
    // serialisation peak to a third without changing normal save behavior.
    m_sessionSaveTimer->setInterval(15000);
    connect(m_sessionSaveTimer, &QTimer::timeout, this, [this]() {
        if (m_sessionDirty) {
            saveCurrentConversation();
        }
    });

    // A stable name the panel stylesheet can select: a class selector like
    // `ChatWidget { ... }` never matches, because Qt compares it against the
    // qualified class name (KateAi::ChatWidget), so the panel background would
    // silently not paint.
    setObjectName(u"chatWidget"_s);

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    // 1. Header. Deliberately thin: a title, then the actions that apply to the
    // whole thread. The controls that shape the next turn (mode, model,
    // reasoning effort) live with the composer instead, next to the input.
    m_toolbar = new QWidget(this);
    m_toolbar->setObjectName(u"headerBar"_s);
    auto *toolbarLayout = new QHBoxLayout(m_toolbar);
    toolbarLayout->setContentsMargins(12, 8, 12, 8);
    toolbarLayout->setSpacing(6);

    m_threadTitle = new QLabel(i18n("New Thread"), this);
    toolbarLayout->addWidget(m_threadTitle);

    toolbarLayout->addStretch();

    // Unified Model Selector button. Created here so its menu is wired in one
    // place, but added to the composer further down.
    m_modelSelector = new QPushButton(this);
    m_modelSelector->setCursor(Qt::PointingHandCursor);
    m_modelSelector->setFixedHeight(26);
    m_modelSelector->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    // Long provider or model names must not push the send button off the row.
    m_modelSelector->setMaximumWidth(190);

        // Mode selector — Code / Ask / Architect / Debug / Orchestrator + custom.
        m_modeButton = new QPushButton(this);
            m_modeButton->setCursor(Qt::PointingHandCursor);
            m_modeButton->setToolTip(i18n("Agent mode"));
                // A fixed height is what makes the pill radius land exactly on the
                // cap height; left to the layout the chips ended up subtly squared.
                m_modeButton->setFixedHeight(26);
                connect(m_modeButton, &QPushButton::clicked, this, &ChatWidget::showModeMenu);

        // Permission mode. The edit tracker that follows a file change only exists
        // in "Accept edits", so this has to be reachable from the composer: buried
        // two levels down in the settings menu it read as a feature that had
        // stopped working.
        m_permissionButton = new QPushButton(this);
        m_permissionButton->setCursor(Qt::PointingHandCursor);
        m_permissionButton->setFixedHeight(26);
        m_permissionButton->setToolTip(i18n("Permission mode"));
        connect(m_permissionButton, &QPushButton::clicked, this, &ChatWidget::showPermissionMenu);
        refreshPermissionButton();

            // MCP servers status button.
        m_mcpButton = new QPushButton(this);
        m_mcpButton->setCursor(Qt::PointingHandCursor);
        m_mcpButton->setFixedSize(28, 28);
        m_mcpButton->setToolTip(i18n("MCP servers"));
        connect(m_mcpButton, &QPushButton::clicked, this, &ChatWidget::showMcpMenu);
        toolbarLayout->addWidget(m_mcpButton);

        // Checkpoints button.
        m_checkpointButton = new QPushButton(QIcon::fromTheme(u"document-save"_s), QString(), this);
        m_checkpointButton->setCursor(Qt::PointingHandCursor);
        m_checkpointButton->setFixedSize(28, 28);
        m_checkpointButton->setToolTip(i18n("Checkpoints"));
        connect(m_checkpointButton, &QPushButton::clicked, this, &ChatWidget::showCheckpointMenu);
        toolbarLayout->addWidget(m_checkpointButton);

        // Agent team: shows how many sub-agents are running right now.
        m_teamButton = new QPushButton(this);
        m_teamButton->setCursor(Qt::PointingHandCursor);
        m_teamButton->setFixedHeight(26);
        m_teamButton->setMinimumWidth(96);
        connect(m_teamButton, &QPushButton::clicked, this, &ChatWidget::showTeamMenu);
        toolbarLayout->addWidget(m_teamButton);

        // The indicator flashes through theme colours while sub-agents run --
        // the same stylesheet-swap trick the transcript pills use, which costs
        // less than a graphics effect. Created before updateTeamButton() so
        // the timer is valid when updateTeamButton() may call stop() on it.
        m_teamFlashTimer = new QTimer(this);
        m_teamFlashTimer->setInterval(460);
        connect(m_teamFlashTimer, &QTimer::timeout, this, [this] {
            m_teamFlashTick = (m_teamFlashTick + 1) % 3;
            styleTeamButton();
        });

        updateTeamButton();

    // Reasoning effort chooser button — sits right next to the model label
    // in the chat input area so the user can pick an effort level at a glance.
    m_reasoningEffort = new QPushButton(this);
    // Height only: a fixed width clipped the label ("Auto" rendered as "Au").
    m_reasoningEffort->setFixedHeight(26);
    m_reasoningEffort->setCursor(Qt::PointingHandCursor);
    m_reasoningEffort->setToolTip(i18n("Reasoning effort"));
    m_reasoningEffort->setVisible(true);
    connect(m_reasoningEffort, &QPushButton::clicked, this, &ChatWidget::showReasoningEffortMenu);

    // Conversation History button
    m_historyButton = new QPushButton(QIcon::fromTheme(u"view-history"_s), QString(), this);
    m_historyButton->setToolTip(i18n("Conversation History"));
    m_historyButton->setFixedSize(28, 28);
    m_historyButton->setCursor(Qt::PointingHandCursor);
    connect(m_historyButton, &QPushButton::clicked, this, &ChatWidget::showConversationHistory);
    toolbarLayout->addWidget(m_historyButton);

    // New Chat button
    m_newChat = new QPushButton(QIcon::fromTheme(u"list-add"_s), QString(), this);
    m_newChat->setToolTip(i18n("New Thread"));
    m_newChat->setFixedSize(28, 28);
    m_newChat->setCursor(Qt::PointingHandCursor);
    toolbarLayout->addWidget(m_newChat);

    // Settings / Configure button
    m_configure = new QPushButton(QIcon::fromTheme(u"settings-configure"_s), QString(), this);
    m_configure->setToolTip(i18n("Settings"));
    m_configure->setFixedSize(28, 28);
    m_configure->setCursor(Qt::PointingHandCursor);
    toolbarLayout->addWidget(m_configure);

    root->addWidget(m_toolbar);

    // Hidden controls retained for internal logic & backward compatibility
    m_provider = new QComboBox(this);
    m_provider->setVisible(false);
    m_model = new QComboBox(this);
    m_model->setEditable(true);
    m_model->setInsertPolicy(QComboBox::NoInsert);
    m_model->setVisible(false);

    m_permission = new QComboBox(this);
    m_permission->setVisible(false);
    m_permission->addItem(permissionModeLabel(PermissionMode::Ask), permissionModeId(PermissionMode::Ask));
    m_permission->addItem(permissionModeLabel(PermissionMode::AcceptEdits), permissionModeId(PermissionMode::AcceptEdits));
    m_permission->addItem(permissionModeLabel(PermissionMode::AlwaysApprove), permissionModeId(PermissionMode::AlwaysApprove));

    m_sandbox = new QComboBox(this);
    m_sandbox->setVisible(false);
    m_sandbox->addItem(sandboxProfileLabel(SandboxProfile::Workspace), sandboxProfileId(SandboxProfile::Workspace));
    m_sandbox->addItem(sandboxProfileLabel(SandboxProfile::ReadOnly), sandboxProfileId(SandboxProfile::ReadOnly));
    m_sandbox->addItem(sandboxProfileLabel(SandboxProfile::Strict), sandboxProfileId(SandboxProfile::Strict));
    m_sandbox->addItem(sandboxProfileLabel(SandboxProfile::Off), sandboxProfileId(SandboxProfile::Off));

    m_mode = new QComboBox(this);
    m_mode->setVisible(false);
    populateModes();

    m_thinking = new QPushButton(this);
    m_thinking->setCheckable(true);

    m_stop = new QPushButton(this);
    m_stop->setVisible(false);
    m_stop->setEnabled(false);

    // 2. Zed-style Transcript Area (Scroll Area with Cards & Tool Widgets)
    m_scrollArea = new QScrollArea(this);
    m_scrollArea->setWidgetResizable(true);
    m_scrollArea->setFrameShape(QFrame::NoFrame);
    m_scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    // The floating overlays (thinking/working pills, jump-to-latest) are
    // positioned in pixels against the scroll area's height. The panel's own
    // resize is not the only thing that moves that height: the edit tracker's
    // "Hide files" collapses its list inside the same vertical layout without
    // touching the panel, so the overlays have to follow the scroll area's
    // Resize events too or they hang where the bottom used to be.
    m_scrollArea->installEventFilter(this);

    m_transcriptContainer = new QWidget(m_scrollArea);
    m_transcriptContainer->setObjectName(u"transcript"_s);
    m_transcriptLayout = new QVBoxLayout(m_transcriptContainer);
    m_transcriptLayout->setContentsMargins(14, 14, 14, 14);
    m_transcriptLayout->setSpacing(10);
    m_transcriptLayout->setAlignment(Qt::AlignTop);
    m_scrollArea->setAlignment(Qt::AlignLeft | Qt::AlignTop);

    // Top-down transcript: oldest at the top, newest above the live status
    // row, slack collected below the conversation. Inserting after a leading
    // stretch put every new user turn at the bottom of the viewport and made
    // tool-card disclosures appear to open upward.
    m_transcriptLayout->addWidget(createWelcomeWidget());
    m_transcriptLayout->addStretch();

    m_transcriptVirtualizer = new TranscriptVirtualizer(m_scrollArea, m_transcriptLayout, 256, this);
    connect(m_transcriptVirtualizer, &TranscriptVirtualizer::entryWillEvict, this,
            [this](const QString &, QWidget *widget) { releaseVirtualTranscriptWidget(widget); });
    connect(m_transcriptVirtualizer, &TranscriptVirtualizer::viewportUpdated, this,
            [this]() {
                applyTranscriptCollapse();
                if (m_toolCardsOverride == ToolCardsOverride::Auto) {
                    for (ToolCallWidget *card : std::as_const(m_toolCallOrder)) {
                        if (!card) {
                            continue;
                        }
                        const auto state = m_toolExpansionState.constFind(card->toolCallId());
                        if (state != m_toolExpansionState.cend()) {
                            card->setExpanded(state.value());
                        }
                    }
                }
                reflowTranscriptMedia();
            });

    // Live thinking/working indicators float over the transcript's bottom
    // left corner; they are not part of the transcript's flow.
    m_indicatorsRow = createIndicatorsRow();
    m_scrollArea->setWidget(m_transcriptContainer);
    root->addWidget(m_scrollArea, 1);

    QTimer::singleShot(0, this, [thisWeak = QPointer<ChatWidget>(this)]() {
        if (thisWeak) {
            thisWeak->forceScrollToBottom();
        }
    });

    m_scrollToBottomBtn = new QPushButton(QIcon::fromTheme(u"go-down"_s), i18n("Jump to latest"), m_scrollArea);
    m_scrollToBottomBtn->setCursor(Qt::PointingHandCursor);
    m_scrollToBottomBtn->hide();
    connect(m_scrollToBottomBtn, &QPushButton::clicked, this, &ChatWidget::forceScrollToBottom);

    connect(m_scrollArea->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int value) {
        auto *sb = m_scrollArea->verticalScrollBar();
        const bool following = transcriptShouldFollowTail(value, sb->maximum());
        if (following) {
            // Only update if we were previously scrolled up
            // This prevents flickering when we're already at the bottom
            if (m_userScrolledUp) {
                m_userScrolledUp = false;
                if (m_scrollToBottomBtn && m_scrollToBottomBtn->isVisible()) {
                    animateScrollButtonHide();
                }
            }
        } else {
            m_userScrolledUp = true;
        }
    });

    connect(m_scrollArea->verticalScrollBar(), &QScrollBar::rangeChanged, this, [this](int min, int max) {
        Q_UNUSED(min);
        auto *sb = m_scrollArea->verticalScrollBar();
        if (!sb) {
            return;
        }
        if (m_pinnedViewportWidget) {
            applyPinnedViewport();
        } else if (!m_userScrolledUp) {
            // Keep scrollbar fixed at bottom - set immediately and also schedule after layout
            sb->setValue(max);
            QTimer::singleShot(0, this, [thisWeak = QPointer<ChatWidget>(this), sb]() {
                if (thisWeak && sb && !thisWeak->m_userScrolledUp && !thisWeak->m_pinnedViewportWidget) {
                    sb->setValue(sb->maximum());
                }
            });
        } else if (!transcriptShouldFollowTail(sb->value(), max)) {
            if (m_scrollToBottomBtn) {
                animateScrollButtonShow();
                m_scrollToBottomBtn->raise();
            }
        } else if (m_scrollToBottomBtn && m_scrollToBottomBtn->isVisible()) {
            // The tail grew back into view under the user (a collapsed card, a
            // narrower panel). Nothing is hidden any more, so retire the button.
            m_userScrolledUp = false;
            animateScrollButtonHide();
        }
    });

    // 3. Intent dock. Everything that requires the user to press something --
    // sub-agent cards with their Cancel, and the Allow / Deny strip -- is
    // pinned here, directly above the input. In the transcript these scrolled
    // away from the controls and left the agent apparently stuck while the
    // decision sat off-screen.
    m_intentDock = new QWidget(this);
    m_intentDock->setObjectName(u"intentDock"_s);
    m_intentDockLayout = new QVBoxLayout(m_intentDock);
    m_intentDockLayout->setContentsMargins(10, 6, 10, 0);
    m_intentDockLayout->setSpacing(6);
    m_intentDock->hide();
    // The sub-agent slot: tabs over the one card on show. It is only put into
    // the dock's layout when the first sub-agent starts, so an approval row
    // keeps its place in the strip while no agent is running.
    m_subtaskDock = new SubtaskDock(m_intentDock);
    root->addWidget(m_intentDock);

    // The todo dock: the running plan, pinned to the bottom of the chat so it
    // stays in sight while the transcript scrolls. The widget hides itself
    // while no plan is set, so the strip costs nothing when idle.
    m_todoWidget = new TodoWidget(this);
    m_todoWidget->setContentsMargins(12, 4, 12, 0);
    root->addWidget(m_todoWidget);

    // 5. Composer
    auto *composerContainer = new QWidget(this);
    composerContainer->setObjectName(u"composerContainer"_s);
    m_composerContainer = composerContainer;
    auto *composerLayout = new QVBoxLayout(composerContainer);
    composerLayout->setContentsMargins(12, 10, 12, 10);
    composerLayout->setSpacing(6);

    // Workspace switch notice: the topmost strip of the composer. Kate
    // opening another folder switches the agent's workspace; the change is
    // announced here because this is where the user is about to type.
    m_workspaceBanner = new QLabel(composerContainer);
    m_workspaceBanner->setWordWrap(true);
    m_workspaceBanner->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_workspaceBanner->hide();
    composerLayout->addWidget(m_workspaceBanner);

    // Info bar for API messages (retries, errors) - shown above composer
    m_infoBar = new QLabel(composerContainer);
    m_infoBar->setWordWrap(true);
    m_infoBar->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_infoBar->hide();
    composerLayout->addWidget(m_infoBar);

    // Permission Bar (Zed-style Inline Consent) - positioned right above the input
    m_permissionBar = new PermissionBar(composerContainer);
    m_permissionBar->setObjectName(u"PermissionBar"_s);
    composerLayout->addWidget(m_permissionBar);

    // Edit Tracker (for AcceptEdits permission mode) - compact bar above input
    m_editTracker = new EditTracker(composerContainer);
    composerLayout->addWidget(m_editTracker);

    auto *composerCard = new QWidget(composerContainer);
    composerCard->setObjectName(u"composerCard"_s);
    m_composerCard = composerCard;
    auto *composerCardLayout = new QVBoxLayout(composerCard);
    composerCardLayout->setContentsMargins(10, 8, 8, 8);
    composerCardLayout->setSpacing(2);

    m_prompt = new PromptEdit(composerCard);
    // The slash-command list is an overlay of the whole panel: it has to cover
    // the transcript above the composer, not just the input card. Parenting it
    // to the chat widget (rather than to the top-level window) also keeps it in
    // front of the panel's own children once raised.
    m_prompt->setCommandPopupHost(this);
    composerCardLayout->addWidget(m_prompt);

    auto *bottomRow = new QHBoxLayout;
    bottomRow->setContentsMargins(4, 2, 2, 0);
    bottomRow->setSpacing(6);

    // Mode and model live with the input rather than in the thread header.
    // They decide what happens to the text about to be typed, so they belong
    // next to it; up in the header they read as thread-wide settings.
    bottomRow->addWidget(m_modeButton);
    bottomRow->addWidget(m_permissionButton);
    bottomRow->addWidget(m_modelSelector);
    bottomRow->addWidget(m_reasoningEffort);
    // Thinking mode is a mode, not an action, so it groups with the other
    // settings on the left. Parked beside send it read as a second, competing
    // call to action.
    bottomRow->addWidget(m_thinking);

    bottomRow->addStretch();

    // Thinking mode toggle button
    m_thinking->setParent(composerCard);
    m_thinking->setVisible(true);
    m_thinking->setCheckable(true);
    m_thinking->setFixedSize(26, 26);
    m_thinking->setCursor(Qt::PointingHandCursor);
    m_thinking->setToolTip(i18n("Toggle thinking mode"));
    updateThinkingButtonStyle();

    m_send = new QPushButton(composerCard);
    m_send->setFixedSize(30, 30);
    m_send->setCursor(Qt::PointingHandCursor);
    updateSendButtonState();
    bottomRow->addWidget(m_send);

    composerCardLayout->addLayout(bottomRow);
    composerLayout->addWidget(composerCard);

    // The status strip is now a live widget: keyboard hint while idle, elapsed
    // time and current activity while a turn runs.
    m_turnStatus = new TurnStatus(composerContainer);
    m_turnStatus->setIdleText(i18n("Enter to send · Shift+Enter for a new line · Ctrl+Alt+V for voice"));
    m_turnStatus->setMinimumHeight(18);

    // The context readout shares the strip below the input card, pinned to its
    // right edge. It used to sit in the card's control row, which made it read
    // as part of the composer buttons and squeezed the model selector.
    auto *statusRow = new QHBoxLayout;
    statusRow->setContentsMargins(0, 0, 0, 0);
    statusRow->setSpacing(8);
    statusRow->addWidget(m_turnStatus, 1);

    m_tokenCount = new QLabel(composerContainer);
    m_tokenCount->setObjectName(u"tokenCount"_s);
    m_tokenCount->hide();
    statusRow->addWidget(m_tokenCount, 0, Qt::AlignRight | Qt::AlignVCenter);

    composerLayout->addLayout(statusRow);
    connect(m_turnStatus, &TurnStatus::scrollToLatestRequested, this, &ChatWidget::forceScrollToBottom);

    root->addWidget(composerContainer);

    // Voice capture, noise removal, and transcription pipeline
    m_voiceInput = new VoiceInput(this);
    m_micRefreshTimer = new QTimer(this);
    m_micRefreshTimer->setInterval(8000);
    connect(m_micRefreshTimer, &QTimer::timeout, this, [this]() {
        if (m_voiceInput && !m_voiceInput->isActive()) {
            m_voiceInput->refreshMicrophoneAvailability();
        }
    });
    m_micRefreshTimer->start();

    connect(m_voiceInput, &VoiceInput::microphoneAvailabilityChanged, this, [this](bool, const QString &) {
        updateVoicePromptUi();
    });
    connect(m_voiceInput, &VoiceInput::stateChanged, this, [this](VoiceInput::State state) {
        updateVoicePromptUi();
        if (!m_turnStatus) {
            return;
        }
        switch (state) {
        case VoiceInput::State::Recording:
            m_turnStatus->flash(i18n("Listening (0:00)… click mic or press Ctrl+Alt+V to send, Esc to cancel"), false);
            break;
        case VoiceInput::State::Denoising:
            m_turnStatus->flash(i18n("Removing background noise…"), false);
            break;
        case VoiceInput::State::Transcribing:
            m_turnStatus->flash(i18n("Transcribing voice prompt…"), false);
            break;
        case VoiceInput::State::Idle:
            if (!m_agent.isBusy()) {
                m_turnStatus->reset();
                m_turnStatus->setIdleText(i18n("Enter to send · Shift+Enter for a new line · Ctrl+Alt+V for voice"));
            }
            break;
        }
    });
    connect(m_voiceInput, &VoiceInput::recordingTick, this, [this](int elapsedMs) {
        const int totalSec = std::max(0, elapsedMs / 1000);
        const QString dur = QStringLiteral("%1:%2").arg(totalSec / 60).arg(totalSec % 60, 2, 10, QLatin1Char('0'));
        if (m_turnStatus) {
            m_turnStatus->flash(
                i18n("Listening (%1)… click mic or press Ctrl+Alt+V to send, Esc to cancel", dur), false);
        }
        if (m_prompt) {
            m_prompt->setVoiceVisualState(
                PromptEdit::VoiceVisualState::Recording,
                i18n("Recording (%1) — click or press Ctrl+Alt+V to stop and send, Esc to cancel", dur));
        }
    });
    connect(m_voiceInput, &VoiceInput::transcribed, this, [this](const QString &text) {
        const QString clean = text.trimmed();
        if (clean.isEmpty()) {
            showInfoMessage(i18n("No speech was detected in the recording."), false);
            return;
        }
        if (m_prompt) {
            const QString existing = m_prompt->toPlainText().trimmed();
            m_prompt->setPlainText(existing.isEmpty() ? clean : (existing + u" "_s + clean));
            m_prompt->moveCursor(QTextCursor::End);
        }
        updateSendButtonState();
        if (m_settings.voiceAutoSend && !m_agent.isBusy() && !m_approvalPending()) {
            submit();
        } else {
            if (m_prompt) {
                m_prompt->setFocus();
            }
            if (m_turnStatus && !m_agent.isBusy()) {
                m_turnStatus->flash(i18n("Voice prompt transcribed — press Enter to send"), false);
            }
        }
    });
    connect(m_voiceInput, &VoiceInput::errorOccurred, this, [this](const QString &message) {
        showInfoMessage(message, true);
        updateVoicePromptUi();
    });
    connect(m_voiceInput, &VoiceInput::cancelled, this, [this]() {
        updateVoicePromptUi();
        if (m_turnStatus && !m_agent.isBusy()) {
            m_turnStatus->flash(i18n("Voice prompt cancelled"), false);
        }
    });

    // Signal connections
    connect(m_prompt, &PromptEdit::submitRequested, this, &ChatWidget::submit);
    connect(m_prompt, &PromptEdit::voiceRequested, this, &ChatWidget::toggleVoicePrompt);
    connect(m_prompt, &PromptEdit::escapePressed, this, [this]() {
        if (m_voiceInput && m_voiceInput->isActive()) {
            m_voiceInput->cancel();
            return;
        }
        if (m_agent.isBusy()) {
            m_permissionBar->hideBar();
            m_agent.abort();
            updateSendButtonState();
        }
    });
    connect(m_prompt, &QPlainTextEdit::textChanged, this, [this]() {
        if (!m_agent.isBusy()) {
            updateSendButtonState();
        }
    });

    connect(m_send, &QPushButton::clicked, this, [this]() {
        if (m_agent.isBusy()) {
            m_permissionBar->hideBar();
            m_agent.abort();
            updateSendButtonState();
        } else {
            submit();
        }
    });

    connect(m_newChat, &QPushButton::clicked, this, &ChatWidget::newChat);

    // Keyboard shortcuts for the transcript. These drive things a repeated
    // turn produces a lot of -- tool cards to read through, disclosures to
    // open and close -- which mouse work turns into a chore once a transcript
    // holds a dozen cards. Window context, so they work wherever inside the
    // panel focus happens to be (including the prompt).
    auto *expandAllShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_E), this);
    expandAllShortcut->setObjectName(u"shortcutExpandAll"_s);
    connect(expandAllShortcut, &QShortcut::activated, this, &ChatWidget::toggleAllToolCards);

    auto *prevCardShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_Up), this);
    prevCardShortcut->setObjectName(u"shortcutPrevToolCard"_s);
    connect(prevCardShortcut, &QShortcut::activated, this, [this]() {
        focusToolCard(-1);
    });

    auto *nextCardShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_Down), this);
    nextCardShortcut->setObjectName(u"shortcutNextToolCard"_s);
    connect(nextCardShortcut, &QShortcut::activated, this, [this]() {
        focusToolCard(1);
    });

    auto *thinkingShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_T), this);
    thinkingShortcut->setObjectName(u"shortcutToggleThinking"_s);
    connect(thinkingShortcut, &QShortcut::activated, this, &ChatWidget::toggleThinking);

    auto *planModeShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_P), this);
    planModeShortcut->setObjectName(u"shortcutTogglePlanMode"_s);
    connect(planModeShortcut, &QShortcut::activated, this, &ChatWidget::togglePlanMode);

    // Model cycling mirrors the ArrowUp/ArrowDown pair the model popup uses,
    // so the same gesture that steps through tool cards steps through models.
    auto *prevModelShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_Left), this);
    prevModelShortcut->setObjectName(u"shortcutPrevModel"_s);
    connect(prevModelShortcut, &QShortcut::activated, this, [this]() {
        cycleModel(-1);
    });
    auto *nextModelShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_Right), this);
    nextModelShortcut->setObjectName(u"shortcutNextModel"_s);
    connect(nextModelShortcut, &QShortcut::activated, this, [this]() {
        cycleModel(1);
    });

    // Panel-scoped voice prompt shortcut (window-wide Ctrl+Alt+V is registered
    // on Kate's KActionCollection so both shortcuts remain unambiguous).
    auto *voiceShortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::ALT | Qt::Key_M), this);
    voiceShortcut->setContext(Qt::WidgetWithChildrenShortcut);
    voiceShortcut->setObjectName(u"shortcutVoicePrompt"_s);
    connect(voiceShortcut, &QShortcut::activated, this, &ChatWidget::toggleVoicePrompt);
    connect(m_configure, &QPushButton::clicked, this, &ChatWidget::showSettingsMenu);
    connect(m_modelSelector, &QPushButton::clicked, this, &ChatWidget::showModelMenu);
    connect(m_permissionBar, &PermissionBar::decided, this, [this](PermissionDecision decision) {
        m_agent.resolvePermission(decision);
    });

    connect(m_provider, &QComboBox::currentIndexChanged, this, [this]() {
        if (m_updatingCombos || m_provider->currentData().isNull()) {
            return;
        }
        m_settings.provider = providerFromId(m_provider->currentData().toString());
        m_preferredProvider = m_settings.provider;
        refreshModels();
        updateModelSelectorLabel();
        updateTokenDisplay();
        updateReasoningEffortButton();
        m_agent.setSettings(m_settings);
        if (providerSupportsModelListing(m_settings.provider)
            && !m_modelCatalog.contains(m_settings.provider)
            && !m_agent.isFetchingModels(m_settings.provider)) {
            m_agent.fetchModels(m_settings.provider);
        }
        Q_EMIT settingsChanged(m_settings);
    });

    connect(m_model, &QComboBox::currentTextChanged, this, [this](const QString &text) {
        if (m_updatingCombos || text.trimmed().isEmpty()) {
            return;
        }
        switch (m_settings.provider) {
        case Provider::OpenAI:
            m_settings.openaiModel = text.trimmed();
            break;
        case Provider::OpenRouter:
            m_settings.openrouterModel = text.trimmed();
            break;
        case Provider::DeepSeek:
            m_settings.deepseekModel = text.trimmed();
            break;
        case Provider::OpenAICompatible:
            m_settings.openaiCompatibleModel = text.trimmed();
            break;
        case Provider::ClaudeCompatible:
            m_settings.claudeCompatibleModel = text.trimmed();
            break;
        case Provider::OpenCode:
            m_settings.opencodeModel = text.trimmed();
            break;
        case Provider::Kilo:
            m_settings.kiloModel = text.trimmed();
            break;
        case Provider::Acp:
            m_settings.acpModel = text.trimmed();
            break;
        case Provider::Grok:
        default:
            m_settings.grokModel = text.trimmed();
            break;
        }
        updateModelSelectorLabel();
        updateTokenDisplay();
        updateReasoningEffortButton();
        m_agent.setSettings(m_settings);
        Q_EMIT settingsChanged(m_settings);
    });

    connect(m_permission, &QComboBox::currentIndexChanged, this, [this]() {
        if (m_updatingCombos) return;
        m_settings.permissionMode = permissionModeFromId(m_permission->currentData().toString());
        m_agent.setSettings(m_settings);
        refreshPermissionButton();
        Q_EMIT settingsChanged(m_settings);
    });

    connect(m_sandbox, &QComboBox::currentIndexChanged, this, [this]() {
        if (m_updatingCombos) return;
        m_settings.sandbox = sandboxProfileFromId(m_sandbox->currentData().toString());
        m_agent.setSettings(m_settings);
        Q_EMIT settingsChanged(m_settings);
    });

    connect(m_mode, &QComboBox::currentIndexChanged, this, [this]() {
        if (m_updatingCombos) return;
        applyMode(m_mode->currentData().toString());
    });

    connect(m_thinking, &QPushButton::toggled, this, [this](bool checked) {
        m_settings.thinkingMode = checked;
        m_agent.setSettings(m_settings);
        Q_EMIT settingsChanged(m_settings);
        updateThinkingButtonStyle();
    });

    // Agent signals
    connect(&m_agent, &AgentLoop::userMessage, this, [this](const QString &text) {
        // Keep the transcript append-only across turns. If a prior response
        // still has a live card for any reason (for example, an abort raced a
        // coalesced render), finalize it before placing the next user's card.
        freezeStreaming();
        addUserMessage(text);
        saveCurrentConversation();
    });
    connect(&m_agent, &AgentLoop::thinkingDelta, this, [this](const QString &delta) {
        scheduleSessionSave();
        if (!m_activeAssistantWidget) {
            setStreaming(m_streamText);
        }
        if (m_thinkingBrowser) {
            appendThinkingDelta(delta);
            if (!m_answerStarted) {
                scrollToBottom();
            }
        }
        // In the answer phase late reasoning is buffered for the transcript but
        // must not restart the thinking pill next to the streaming answer.
        if (!m_answerStarted) {
            setThinkingIndicator(true);
        }
    });
    connect(&m_agent, &AgentLoop::thinkingFinished, this, [this](const QString &text) {
        // Stop thinking indicator BEFORE adding thinking block so that
        // addThinkingBlock sees m_isThinking == false and flushes the pacer
        // instead of starting a new pacing animation.
        setThinkingIndicator(false);
        addThinkingBlock(text);
    });
    connect(&m_agent, &AgentLoop::orchestrationPhaseChanged, this,
            [this](const QString &role, const QString &provider, const QString &model,
                   const QString &reason) {
                if (role.isEmpty()) {
                    return;
                }
                QString label = role.left(1).toUpper() + role.mid(1);
                QString text = i18n("%1 · %2 / %3", label, provider, model);
                if (!reason.trimmed().isEmpty()) {
                    text += u" — "_s + reason;
                }
                addActivityMessage(text);
            });
    connect(&m_agent, &AgentLoop::planUpdated, this, &ChatWidget::showTodoList);
    connect(&m_agent, &AgentLoop::planUpdated, this, [this](const QJsonArray &) {
        scheduleSessionSave();
    });
    // The agent finished planning and called exit_plan_mode: leave plan mode
    // so the next turn may edit. Outside plan mode this is a no-op.
    connect(&m_agent, &AgentLoop::exitPlanModeRequested, this, [this]() {
        if (m_settings.planMode) {
            togglePlanMode();
        }
    });
    connect(&m_agent, &AgentLoop::assistantDelta, this, [this](const QString &delta) {
        scheduleSessionSave();
        // Reasoning stays open for the whole turn. Collapsing it when the answer
        // started hid the only record of what the agent was doing. It is
        // flushed (not just stopped) first, so everything the agent reasoned
        // before answering is on screen before the answer starts arriving.
        m_answerStarted = true;
        flushThinkingPacer();
        setThinkingIndicator(false);
        // Append in place, bounded to protect UI memory on pathological streams.
        constexpr qsizetype kMaxStreamTextChars = 2 * 1024 * 1024;
        const qsizetype room = kMaxStreamTextChars - m_streamText.size();
        if (room > 0) {
            m_streamText += (delta.size() > room ? delta.left(room) : delta);
        }
        setStreaming(m_streamText);
    });
    connect(&m_agent, &AgentLoop::assistantReset, this, [this]() {
        // The streamed text belonged to a failed attempt and is replaced by the
        // retry. Drop it, otherwise the transcript shows both. The retry may
        // reason again, so it starts back in the reasoning phase.
        m_answerStarted = false;
        m_streamText.clear();
        if (m_activeAssistantBrowser) {
            setMarkdownContent(m_activeAssistantBrowser, closedMarkdown(m_streamText), ChatTheme::messageCss());
        }
    });
    connect(&m_agent, &AgentLoop::assistantFinished, this, [this](const QString &text) {
        Q_UNUSED(text);
        freezeStreaming();
        setWorkingIndicator(false);
    });
    connect(&m_agent, &AgentLoop::activityUpdated, this, &ChatWidget::addActivityMessage);

    // An ACP agent suggested something through Kate's client method. There is no
    // tool call to key the card on, so the id is generated here; the card is
    // identical to the one the native suggest tool produces.
    connect(&m_agent, &AgentLoop::suggestionPosted, this, [this](const Suggestion &suggestion) {
        addSuggestionCard(QUuid::createUuid().toString(QUuid::WithoutBraces), suggestion);
    });

    // Tool visibility signals (Zed-style inline tool-call cards)
    connect(&m_agent, &AgentLoop::toolStarted, this, [this](const PermissionRequest &request) {
        scheduleSessionSave();
        freezeStreaming();
        m_workingLabelBase = workingLabelForTool(request.toolName, request, m_agent.workspace());
        setWorkingIndicator(true);
        m_turnStatus->setActivity(m_workingLabelBase);
        if (m_workingIndicator && m_isWorking) {
            m_workingIndicator->setText(indicatorText(QChar(0x26A1), m_workingLabelBase, progressiveDots(m_indicatorTick)));
        }

        // A sub-agent is a long-running operation with its own live status, so
        // it gets a dedicated card instead of the flat tool-call card. The card
        // carries a Cancel button, which makes it something the user may need
        // to act on, so it lives in the intent dock above the input rather than
        // down in the transcript. Both Kate's own sub-agent loops (native or
        // ACP _kateai/new_task) and an ACP agent's built-in task/subagent tool
        // get a live sub-agent card.
        if (canonicalToolName(request.toolName) == subtaskToolName()) {
            auto *subtaskWidget = new SubtaskWidget(request.toolCallId, m_intentDock);
            connect(subtaskWidget, &SubtaskWidget::cancelRequested, this, [this](const QString &taskId) {
                m_agent.cancelSubtask(taskId);
            });
            wireSubtaskWorktreeActions(subtaskWidget);
            m_subtaskWidgets.insert(request.toolCallId, subtaskWidget);
            m_subtaskOrder.append(subtaskWidget);
            // Sub-agent cards are full transcript widgets; keep the recent
            // ones after a very long orchestration session.
            constexpr int kMaxSubtaskCards = 40;
            while (m_subtaskOrder.size() > kMaxSubtaskCards
                   && !(m_transcriptVirtualizer && m_transcriptVirtualizer->isActive())) {
                int victimIndex = -1;
                for (int i = 0; i < m_subtaskOrder.size(); ++i) {
                    SubtaskWidget *candidate = m_subtaskOrder.at(i);
                    if (candidate && !candidate->isRunning()) {
                        victimIndex = i;
                        break;
                    }
                }
                if (victimIndex < 0) {
                    break;
                }
                SubtaskWidget *victim = m_subtaskOrder.takeAt(victimIndex);
                m_subtaskWidgets.remove(victim->taskId());
                m_subtaskAnchors.remove(victim->taskId());
                if (m_subtaskDock) {
                    m_subtaskDock->removeCard(victim);
                }
                if (m_transcriptLayout) {
                    m_transcriptLayout->removeWidget(victim);
                }
                victim->hide();
                victim->setParent(nullptr);
                victim->deleteLater();
            }
            // Where the sub-agent's card belongs in the transcript once it
            // retires: right below whatever was last when it started.
            m_subtaskAnchors.insert(request.toolCallId, lastTranscriptContentWidget());
            addIntentWidget(subtaskWidget);
            // For an ACP agent's own task/subagent tool (where Kate does not
            // own the child AgentLoop), initialize the card immediately from
            // the tool call arguments so it shows the agent name, mode, task,
            // and live progress instead of waiting for subtaskStarted(). If
            // Kate's own _kateai/new_task handler starts right after,
            // subtaskStarted() overwrites this with the exact team profile.
            if (usesAcpNative(m_settings) && !m_agent.runningSubtaskIds().contains(request.toolCallId)) {
                QString agentName;
                QString modeId;
                QString desc;
                const QJsonDocument argsDoc = QJsonDocument::fromJson(request.details.toUtf8());
                if (argsDoc.isObject()) {
                    const QJsonObject args = argsDoc.object();
                    agentName = firstStringToolArgument(args, {u"agent"_s, u"subagent_type"_s, u"subagent"_s, u"name"_s});
                    modeId = firstStringToolArgument(args, {u"mode"_s});
                    desc = firstStringToolArgument(args, {u"description"_s, u"prompt"_s, u"task"_s});
                }
                if (desc.isEmpty() && request.summary != request.toolName && request.summary != request.originalToolName) {
                    desc = request.summary;
                }
                subtaskWidget->startAgent(agentName, modeId, desc);
            }
            return;
        }

        // A suggestion is advice, not work, so it must not get the generic tool
        // card: that would render its arguments as a JSON blob. The card is
        // still built now, while the tool runs, so the advice is on screen as
        // it is posted rather than only once the call has reported back; the
        // parsed arguments are stashed as well, so a failure can be reported
        // against this same card instead of a second one appearing.
        //
        // The name is compared canonically: an agent may hand its advice over
        // as suggestion, propose or advice, and the restored card already
        // matches on the canonical name. A live call that answered to a
        // different name got the generic card and a JSON blob instead of the
        // advice it was carrying.
        if (canonicalToolName(request.toolName) == u"suggest"_s) {
            const Suggestion suggestion = suggestionFromRequest(request);
            m_pendingSuggestions.insert(request.toolCallId, suggestion);
            if (!suggestion.text.isEmpty()) {
                addSuggestionCard(request.toolCallId, suggestion, true);
            }
            return;
        }

        ToolCallWidget *toolWidget = m_toolCallWidgets.value(request.toolCallId);
        if (!toolWidget) {
            toolWidget = new ToolCallWidget(request.toolCallId, m_transcriptContainer);
            toolWidget->setToolInfo(request.toolName, request.summary, request.risk);
            toolWidget->setDescribeDiff(request.describeDiff);
            toolWidget->setFilePath(request.path);
            toolWidget->setDurationVisible(true);
            m_toolCallWidgets.insert(request.toolCallId, toolWidget);
            m_toolCallOrder.append(toolWidget);
            connect(toolWidget, &ToolCallWidget::expandedChanged, this, [this, toolWidget](bool) {
                pinWidgetInViewport(toolWidget);
                QTimer::singleShot(240, this, [thisWeak = QPointer<ChatWidget>(this)]() {
                    if (thisWeak) {
                        thisWeak->m_pinnedViewportWidget = nullptr;
                    }
                });
            });
            connect(toolWidget, &ToolCallWidget::openFileRequested, this, [this](const QString &path, int line){ Q_EMIT openFileAtLineRequested(path, line); });
            appendTranscriptWidget(toolWidget);
        }
        toolWidget->setRunning();
        // What the call is working on, up in the body while it runs. A question
        // is the one tool whose payload is prose rather than arguments, so its
        // card carries the question instead of a JSON blob of it. The tool name
        // is compared canonically: an agent may ask under ask_user & friends.
        if (canonicalToolName(request.toolName) == u"question"_s) {
            QString asked = request.questionText;
            if (asked.trimmed().isEmpty()) {
                const QJsonDocument doc = QJsonDocument::fromJson(request.details.toUtf8());
                if (doc.isObject()) {
                    asked = questionTextFromToolArguments(doc.object());
                }
            }
            if (asked.trimmed().isEmpty() && request.summary != request.toolName
                && request.summary != request.originalToolName) {
                asked = request.summary;
            }
            // Kept for the finished card: setFinished clears the running input,
            // and the card would otherwise show the answer without the question
            // that produced it.
            m_questionTexts.insert(request.toolCallId, asked);
            toolWidget->setRunningInput(asked);
        } else {
            toolWidget->setRunningInput(request.details);
        }
        applyTranscriptCollapse();

        // Track write/edit tool calls for edit tracking. The pre-edit snapshot
        // has to be taken here, at toolStarted, because that is the last moment
        // before the tool runs: by toolFinished the file on disk already holds
        // the new content.
        //
        // Native turns are tracked in AcceptEdits mode, where per-call approval
        // was traded for a review queue. ACP turns are tracked in every mode:
        // the agent runs as its own process and its tool calls are only gated
        // when it chooses to ask, so without this an agent that never calls
        // session/request_permission edits the workspace with no review
        // surface at all. ACP tool names vary per agent, so that half is
        // recognised by the mutatesFiles flag rather than by name.
        const bool editTracking = m_settings.permissionMode == PermissionMode::AcceptEdits
            || usesAcpNative(m_settings);
        if (editTracking && (isFileMutatingTool(request.toolName) || request.mutatesFiles
                             || !request.describeDiff.isEmpty())) {
            // Primary file
            const QString workspace = m_agent.workspace();
            const auto trackerPath = [&workspace](const QString &raw) {
                if (raw.isEmpty() || workspace.isEmpty() || QFileInfo(raw).isAbsolute()) {
                    return raw;
                }
                return QDir::cleanPath(QDir(workspace).absoluteFilePath(raw));
            };
            PendingEdit pending;
            pending.toolName = request.toolName;
            pending.path = trackerPath(request.resolvedPath.isEmpty() ? request.path : request.resolvedPath);
            pending.diff = request.describeDiff;
            pending.existed = m_agent.documentBridge()
                && m_agent.documentBridge()->readDocument(pending.path, &pending.oldContent);
            m_pendingToolCalls.insert(request.toolCallId, pending);

            // Additional files (multi-file ACP edits / apply_patch). The
            // protocol paths are often workspace-relative; the tracker and
            // document bridge need absolute paths or they would resolve
            // against the process CWD and snapshot/revert the wrong file.
            for (int i = 0; i < request.additionalPaths.size(); ++i) {
                const QString ap = trackerPath(request.additionalPaths.at(i));
                if (ap.isEmpty() || ap == pending.path) continue;
                PendingEdit addPending;
                addPending.toolName = request.toolName;
                addPending.path = ap;
                if (i < request.additionalDiffs.size()) addPending.diff = request.additionalDiffs.at(i);
                addPending.existed = m_agent.documentBridge()
                    && m_agent.documentBridge()->readDocument(addPending.path, &addPending.oldContent);
                // Store with a derived id
                m_pendingToolCalls.insert(request.toolCallId + u"_add"_s + QString::number(i), addPending);
            }
        }

        scrollToBottom();
    });

    connect(&m_agent, &AgentLoop::toolFinished, this, [this](const ToolResult &result) {
        scheduleSessionSave();
        // The suggestion card was posted while its tool ran, so it is already on
        // screen: a success settles it, and a failure has to land on that same
        // card rather than advise the user on something that never arrived.
        if (m_pendingSuggestions.contains(result.toolCallId)) {
            const Suggestion suggestion = m_pendingSuggestions.take(result.toolCallId);
            Suggestion finalSuggestion = suggestion;
            if (finalSuggestion.text.trimmed().isEmpty() && result.ok) {
                const QString out = result.output.trimmed();
                if (!out.isEmpty() && out != u"Suggestion recorded."_s) {
                    finalSuggestion.text = out;
                }
            }
            if (auto *card = m_suggestionWidgets.value(result.toolCallId)) {
                if (result.ok) {
                    card->setSuggestion(finalSuggestion.text, finalSuggestion.path, finalSuggestion.line);
                } else {
                    card->setError(result.output);
                }
                applyTranscriptCollapse();
                scrollToBottom();
            } else if (result.ok && !finalSuggestion.text.isEmpty()) {
                addSuggestionCard(result.toolCallId, finalSuggestion);
            } else if (!result.ok) {
                addSuggestionErrorCard(result.toolCallId, result.output);
            }
        }
        if (auto *subtaskWidget = m_subtaskWidgets.value(result.toolCallId)) {
            subtaskWidget->finishAgent(result);
            // Done: the card no longer needs the user's attention, so hand it
            // back to the transcript instead of letting it sit above the
            // input. It returns to where the sub-agent started, so the thread
            // keeps its time order.
            retireIntentWidget(subtaskWidget, m_subtaskAnchors.take(result.toolCallId));
        }
        if (auto *widget = m_toolCallWidgets.value(result.toolCallId)) {
            // Use rawOutput for UI display (clean execution output), fall back to output for compatibility
            ToolResult displayResult = result;
            if (!result.rawOutput.isEmpty()) {
                displayResult.output = result.rawOutput;
            }
            // A question's payload is prose, not arguments: setFinished clears
            // the running input, so without this the finished card shows only
            // the answer and the question that prompted it is lost. The
            // restored card keeps it (see restoreHistoricalTool); a live card
            // has to read the same.
            const QString asked = m_questionTexts.take(result.toolCallId);
            if (!asked.trimmed().isEmpty()) {
                if (displayResult.output.trimmed().isEmpty()) {
                    displayResult.output = asked;
                } else if (!displayResult.output.contains(asked.left(40))) {
                    displayResult.output = asked + u"\n\n— Answer: "_s + displayResult.output;
                }
            }
            widget->setFinished(displayResult);
        }
        ++m_completedToolCount;
        m_turnStatus->setCompletedToolCount(m_completedToolCount);

        // Handle edit tracking for AcceptEdits mode, and for every mode while
        // an ACP agent drives the turn. A tool that did not succeed must not
        // enter the queue: there is nothing to keep or revert, and showing a
        // "pending" row for a failed write invited the user to approve a
        // change that never landed.
        if (m_settings.permissionMode == PermissionMode::AcceptEdits || usesAcpNative(m_settings)) {
            // Process primary + any additional pending edits for this tool call
            QStringList keysToProcess;
            keysToProcess.append(result.toolCallId);
            for (auto kit = m_pendingToolCalls.begin(); kit != m_pendingToolCalls.end(); ++kit) {
                if (kit.key().startsWith(result.toolCallId + u"_add"_s)) {
                    keysToProcess.append(kit.key());
                }
            }
            for (const QString &key : keysToProcess) {
                auto it = m_pendingToolCalls.find(key);
                if (it == m_pendingToolCalls.end()) continue;
                const PendingEdit pending = it.value();
                if (result.ok) {
                    QString newContent;
                    constexpr qint64 kMaxTrackedEditBytes = 4 * 1024 * 1024;
                    const QFileInfo trackedInfo(pending.path);
                    if (m_agent.documentBridge()
                        && (!trackedInfo.exists() || !trackedInfo.isFile()
                            || trackedInfo.size() <= kMaxTrackedEditBytes)) {
                        m_agent.documentBridge()->readDocument(pending.path, &newContent);
                    }
                    m_editTracker->addEdit(pending.path, pending.toolName, pending.diff,
                                           pending.oldContent, newContent, !pending.existed);
                    Q_EMIT agentEditedFile(pending.path);
                }
                m_pendingToolCalls.erase(it);
            }
        }

        // Hide working indicator if no more tools are running
        bool anyRunning = false;
        for (auto *widget : m_toolCallWidgets) {
            if (widget && widget->isRunning()) {
                anyRunning = true;
                break;
            }
        }
        if (!anyRunning) {
            setWorkingIndicator(false);
        }
        applyTranscriptCollapse();
        scrollToBottom();
    });

    connect(&m_agent, &AgentLoop::toolDetailsChanged, this, [this](const PermissionRequest &request) {
        // A running ACP tool reported its diff or path after it started. The
        // card shows it now, and the review entry catches up: a call announced
        // without a path/diff cannot be tracked until the update supplies them.
        if (auto *widget = m_toolCallWidgets.value(request.toolCallId)) {
            if (!request.describeDiff.isEmpty()) {
                widget->setDescribeDiff(request.describeDiff);
            }
            if (!request.path.isEmpty()) {
                widget->setFilePath(request.path);
            }
        }

        // ACP agents often announce a question or suggest tool with empty
        // rawInput ("{}") and deliver the real question/options or suggestion
        // text in a later tool_call_update. Refresh the live cards so they
        // never stay blank or generic.
        const QString canonical = canonicalToolName(request.toolName);
        if (canonical == u"question"_s) {
            QJsonObject args;
            const QJsonDocument argsDoc = QJsonDocument::fromJson(request.details.toUtf8());
            if (argsDoc.isObject()) {
                args = argsDoc.object();
            }
            QString asked = request.questionText.trimmed();
            if (asked.isEmpty() && !args.isEmpty()) {
                asked = questionTextFromToolArguments(args);
            }
            if (asked.isEmpty() && !request.details.trimmed().isEmpty()
                && !request.details.trimmed().startsWith(u'{')) {
                asked = request.details.trimmed();
            }
            if (asked.isEmpty() && !request.summary.isEmpty()
                && request.summary != request.toolName && request.summary != request.originalToolName) {
                asked = request.summary;
            }
            if (!asked.isEmpty()) {
                m_questionTexts.insert(request.toolCallId, asked);
                if (auto *toolWidget = m_toolCallWidgets.value(request.toolCallId)) {
                    toolWidget->setRunningInput(asked);
                }
            }
            if (auto *qCard = m_questionWidgets.value(request.toolCallId); qCard && !qCard->isAnswered()) {
                const bool hadExplicitOptions = !request.questionOptions.isEmpty();
                QStringList options = request.questionOptions;
                if (options.isEmpty() && !args.isEmpty()) {
                    options = questionOptionsFromToolArguments(args);
                }
                bool allowFreeform = request.allowFreeform;
                if (options.isEmpty()) {
                    allowFreeform = true;
                } else if (!hadExplicitOptions
                           && (args.contains(u"allow_freeform"_s) || args.contains(u"allowFreeform"_s))) {
                    allowFreeform = questionAllowFreeformFromToolArguments(args, request.allowFreeform);
                }
                if (!asked.isEmpty() || !options.isEmpty()) {
                    qCard->setQuestion(asked.isEmpty() ? i18n("The agent is waiting for your answer.") : asked,
                                       options, allowFreeform);
                }
            }
        } else if (canonical == u"suggest"_s) {
            const Suggestion updated = suggestionFromRequest(request);
            if (!updated.text.isEmpty() || !updated.path.isEmpty()) {
                m_pendingSuggestions.insert(request.toolCallId, updated);
                if (auto *sCard = m_suggestionWidgets.value(request.toolCallId)) {
                    if (!updated.text.isEmpty()) {
                        sCard->setSuggestion(updated.text, updated.path, updated.line);
                        sCard->setRunning();
                    }
                } else if (!updated.text.isEmpty()) {
                    addSuggestionCard(request.toolCallId, updated, true);
                }
            }
        } else if (canonical == subtaskToolName()) {
            if (auto *subtask = m_subtaskWidgets.value(request.toolCallId);
                subtask && subtask->isRunning() && !m_agent.runningSubtaskIds().contains(request.toolCallId)) {
                if (!request.summary.isEmpty() && request.summary != request.toolName
                    && request.summary != request.originalToolName) {
                    subtask->appendActivity(request.summary, false);
                }
            }
        }

        const QString workspace = m_agent.workspace();
        const auto trackerPath = [&workspace](const QString &raw) {
            if (raw.isEmpty() || workspace.isEmpty() || QFileInfo(raw).isAbsolute()) {
                return raw;
            }
            return QDir::cleanPath(QDir(workspace).absoluteFilePath(raw));
        };
        // A pending edit only needs the old bytes to support Reject/Undo. Do
        // not read a multi-megabyte file just to retain a second copy; refusal
        // to revert is safer than an OOM, and the checkpoint remains available.
        const auto readOldContent = [this](const QString &path, QString *out) {
            constexpr qint64 kMaxPendingBaselineBytes = 4 * 1024 * 1024;
            const QFileInfo info(path);
            if (info.exists() && info.isFile() && info.size() > kMaxPendingBaselineBytes) {
                return true;
            }
            return m_agent.documentBridge()
                && m_agent.documentBridge()->readDocument(path, out);
        };

        auto pending = m_pendingToolCalls.find(request.toolCallId);
        const bool editTracking = m_settings.permissionMode == PermissionMode::AcceptEdits
            || usesAcpNative(m_settings);
        constexpr int kMaxPendingToolCalls = 64;
        if (pending == m_pendingToolCalls.end() && editTracking && !request.path.isEmpty()
            && m_pendingToolCalls.size() < kMaxPendingToolCalls
            && (request.mutatesFiles || !request.describeDiff.isEmpty())) {
            PendingEdit created;
            created.toolName = request.toolName;
            created.path = trackerPath(request.resolvedPath.isEmpty() ? request.path : request.resolvedPath);
            created.diff = request.describeDiff;
            created.existed = readOldContent(created.path, &created.oldContent);
            m_pendingToolCalls.insert(request.toolCallId, created);
            pending = m_pendingToolCalls.find(request.toolCallId);
        }
        if (pending != m_pendingToolCalls.end()) {
            if (pending->path.isEmpty() && !request.path.isEmpty()) {
                pending->path = trackerPath(request.resolvedPath.isEmpty() ? request.path : request.resolvedPath);
                pending->existed = readOldContent(pending->path, &pending->oldContent);
            }
            if (pending->diff.isEmpty()) {
                pending->diff = request.describeDiff;
            }
        }

        if (editTracking) {
            const QString primaryPath = pending != m_pendingToolCalls.end()
                ? pending->path
                : trackerPath(request.resolvedPath.isEmpty() ? request.path : request.resolvedPath);
            for (int i = 0; i < request.additionalPaths.size(); ++i) {
                const QString path = trackerPath(request.additionalPaths.at(i));
                if (path.isEmpty() || path == primaryPath) {
                    continue;
                }
                const QString key = request.toolCallId + u"_add"_s + QString::number(i);
                auto extra = m_pendingToolCalls.find(key);
                if (extra == m_pendingToolCalls.end()
                    && m_pendingToolCalls.size() < kMaxPendingToolCalls) {
                    PendingEdit addPending;
                    addPending.toolName = request.toolName;
                    addPending.path = path;
                    addPending.existed = readOldContent(path, &addPending.oldContent);
                    if (i < request.additionalDiffs.size()) {
                        addPending.diff = request.additionalDiffs.at(i);
                    }
                    m_pendingToolCalls.insert(key, addPending);
                } else if (extra->diff.isEmpty() && i < request.additionalDiffs.size()) {
                    extra->diff = request.additionalDiffs.at(i);
                }
            }
        }
    });
    connect(&m_agent, &AgentLoop::noticeRaised, this, [this](const QString &text) {
        showInfoMessage(text, false);
    });

    // Approval now happens on the card that triggered it. permissionNeeded fires
    // before toolStarted, so the card is created here and later reused by the
    // toolStarted handler instead of a second card appearing. Concurrent
    // sub-agents can ask at the same time; only one strip fits in the dock, so
    // the rest wait instead of cancelling the request already on screen.
    connect(&m_agent, &AgentLoop::permissionNeeded, this, [this](const PermissionRequest &request) {
        enqueuePermissionRequest(request);
    });
    connect(&m_agent, &AgentLoop::permissionCancelled, this, [this](const QString &toolCallId) {
        retirePermissionRequest(toolCallId);
    });

    connect(&m_agent, &AgentLoop::statusChanged, this, [this](const QString &status) {
        m_turnStatus->setIdleText(i18n("Enter to send · Shift+Enter for a new line · Ctrl+Alt+V for voice"));
        m_prompt->setEnabled(!m_approvalPending());
        updateSendButtonState();
        Q_UNUSED(status)
    });

    // Drive the status strip from the stable turn vocabulary. Tool/ACP signals
    // still provide the specific activity text; these are the phases where no
    // other signal has described what the turn is waiting on.
    connect(&m_agent, &AgentLoop::turnStateChanged, this, [this](const QString &turnId, const QString &stateId) {
        if (turnId != m_agent.turnId()) {
            return; // a late event from a turn the user already left
        }
        using TurnState = AgentLoop::TurnState;
        if (stateId == AgentLoop::turnStateId(TurnState::Preparing)) {
            m_turnStatus->setActivity(i18n("Starting…"));
        } else if (stateId == AgentLoop::turnStateId(TurnState::AwaitingModel)) {
            m_turnStatus->setActivity(i18n("Waiting for the model"));
        } else if (stateId == AgentLoop::turnStateId(TurnState::Cancelling)) {
            m_turnStatus->setActivity(i18n("Stopping…"));
        }
        // Terminal states settle the strip through turnFinished below.
    });

    // The question tool stops the turn until the user answers, so its card goes
    // straight into the intent dock: an answer typed into a card that scrolled
    // out of sight is an answer nobody gives.
    connect(&m_agent, &AgentLoop::questionAsked, this, [this](const PermissionRequest &request) {
        showQuestionCard(request);
    });
    connect(&m_agent, &AgentLoop::subtaskQuestionAsked, this,
            [this](const QString &taskId, const PermissionRequest &request) {
                m_subtaskQuestionTaskIds.insert(request.toolCallId, taskId);
                showQuestionCard(request);
            });
    connect(&m_agent, &AgentLoop::subtaskQuestionCancelled, this,
            [this](const QString &taskId, const QString &toolCallId) {
                for (auto it = m_subtaskQuestionTaskIds.begin(); it != m_subtaskQuestionTaskIds.end();) {
                    if (it.value() == taskId && (toolCallId.isEmpty() || it.key() == toolCallId)) {
                        removeQuestionCard(it.key());
                        it = m_subtaskQuestionTaskIds.erase(it);
                    } else {
                        ++it;
                    }
                }
            });
    // The parked RPC was closed internally (a newer question, a permission
    // request, or a stop). Retire the old card so it cannot answer the next RPC.
    connect(m_agent.acpClient(), &AcpClient::questionCancelled, this, [this](const QString &toolCallId) {
        removeQuestionCard(toolCallId);
    });
    connect(&m_agent, &AgentLoop::questionCancelled, this, &ChatWidget::removeQuestionCard);

    // Live tool output. Every chunk is forwarded to the card, so a long command
    // reads as it runs; a chatty one is coalesced onto a timer, because
    // re-rendering the whole accumulated text on every chunk is quadratic in
    // output size and the final result replaces the stream anyway.
    //
    // The timer is started only while idle. QTimer::start() restarts an active
    // single-shot timer, so a stream faster than the interval never painted
    // until the tool paused — which, for a command that keeps printing, is
    // when it finishes. The chunk already in hand is flushed immediately; the
    // timer then absorbs the rest of the burst.
    connect(&m_agent, &AgentLoop::toolProgress, this, [this](const QString &toolCallId, const QString &partial) {
        m_pendingProgress.insert(toolCallId, partial);
        if (!m_progressTimer) {
            m_progressTimer = new QTimer(this);
            m_progressTimer->setSingleShot(true);
            m_progressTimer->setInterval(50);
            connect(m_progressTimer, &QTimer::timeout, this, &ChatWidget::flushToolProgress);
        }
        // Large streamed outputs are expensive to re-HTML on every tick.
        // Only change the interval while the timer is stopped: setInterval()
        // on a running timer restarts it, which would starve a steady stream
        // exactly like the old restart-on-every-chunk bug.
        if (!m_progressTimer->isActive()) {
            m_progressTimer->setInterval(partial.size() > 20000 ? 150 : 50);
            flushToolProgress();
            m_progressTimer->start();
        }
    });

    connect(&m_agent, &AgentLoop::contextCompacted, this, [this](int before, int after) {
        updateTokenDisplay();
        // The transcript is left alone: it is the user's record of the thread.
        // Only what the next request is built from has been reclaimed.
        showInfoMessage(i18n("Context reset: about %1 of %2 tokens reclaimed. Earlier turns are now carried as a summary.",
                             before - after, before),
                        false);
    });

    connect(&m_agent, &AgentLoop::failed, this, [this](const QString &error) {
        freezeStreaming();
        if (!m_acpModelsLoading.isEmpty()) {
            m_acpModelsLoading.clear();
            if (m_modelPopup) {
                fillModelResultList();
            }
        }
        showInfoMessage(i18n("Error: %1", error), true);
        updateSendButtonState();
    });

    // Slash commands advertised by the live ACP agent. They are offered as an
    // in-input hint: typing "/" as the first character opens a filtered list
    // above the cursor, with each command's description.
    connect(m_agent.acpClient(), &AcpClient::availableCommandsChanged, this, [this](const QJsonArray &commands) {
        const QList<PromptCommand> advertised = promptCommandsFromJson(commands);
        // A stop or a session reset clears the live list; fall back to the
        // agent's cache so "/" keeps working while the next session starts.
        m_prompt->setSlashCommands(advertised.isEmpty() && usesAcpNative(m_settings)
                                       ? cachedAcpCommands(m_settings, m_settings.acpAgentId)
                                       : advertised);
        if (usesAcpNative(m_settings)) {
            m_acpCommandsAgentId = m_settings.acpAgentId;
        }
        if (advertised.isEmpty() || !usesAcpNative(m_settings) || m_settings.acpAgentId.isEmpty()) {
            return;
        }
        // Remember the list for the next window. Commands belong to the agent,
        // not to one conversation, so the key is the agent id.
        const QJsonDocument doc = QJsonDocument::fromJson(m_settings.acpAgentCommands.toUtf8());
        const QJsonObject all = doc.isObject() ? doc.object() : QJsonObject();
        if (all.value(m_settings.acpAgentId).toArray() == commands) {
            return;
        }
        m_settings.acpAgentCommands = withCachedAcpCommands(m_settings.acpAgentCommands, m_settings.acpAgentId, commands);
        Q_EMIT settingsChanged(m_settings);
    });

    // Retry status from LlmClient - show in info bar with bright brown/orange
    connect(m_agent.client(), &LlmClient::retryStatus, this, [this](const QString &message, int attempt, int maxAttempts, int delaySeconds) {
        Q_UNUSED(message);
        showInfoMessage(i18n("Retrying in %1s (attempt %2/%3)...", delaySeconds, attempt, maxAttempts), false);
    });

    // Same for the automatic retry of a transiently failed ACP turn.
    connect(m_agent.acpClient(), &AcpClient::retryStatus, this, [this](const QString &message, int attempt, int maxAttempts, int delaySeconds) {
        Q_UNUSED(message);
        showInfoMessage(i18n("Retrying in %1s (attempt %2/%3)...", delaySeconds, attempt, maxAttempts), false);
    });

    connect(m_agent.client(), &LlmClient::retryScheduled, this, [this](int attempt, int maxAttempts, int delaySeconds) {
        Q_UNUSED(attempt);
        Q_UNUSED(maxAttempts);
        Q_UNUSED(delaySeconds);
        // Could show a persistent retry indicator if needed
    });

    connect(&m_agent, &AgentLoop::turnFinished, this, [this]() {
        // Freeze the live card first, whatever ended the turn. A stop does
        // not emit assistantFinished, so without this the streaming card
        // stays active: the thinking pacer and the coalesced render timer
        // keep typing into it for a few more moments after Stop, and the
        // next turn streams its answer into that stale card -- which by then
        // sits in the middle of the transcript, above the newer user
        // message, breaking the time order of the whole thread.
        freezeStreaming();
        m_prompt->setEnabled(true);
        updateSendButtonState();
        m_prompt->setFocus();
        setThinkingIndicator(false);
        setWorkingIndicator(false);
        // A tool that was still in flight when the turn ended (a stop pressed
        // while a command ran, a budget cut) can never report back: the loop
        // drops its result. Its card must not sit "running" forever, so
        // settle whatever is left as cancelled.
        for (auto it = m_toolCallWidgets.begin(); it != m_toolCallWidgets.end(); ++it) {
            ToolCallWidget *card = it.value();
            if (card && card->isRunning()) {
                ToolResult cancelled;
                cancelled.toolCallId = it.key();
                cancelled.name = card->toolName();
                cancelled.ok = false;
                cancelled.cancelled = true;
                cancelled.output = i18n("Stopped before it finished.");
                card->setFinished(cancelled);
            }
        }
        // A turn that ended with a question still on screen (abort, budget stop)
        // must not leave it docked: nothing can answer it now. The exception is
        // an agent-side ACP question, whose answer starts a fresh turn.
        clearQuestionCards(m_agent.pendingAcpToolQuestionId());
        // A queued approval belonged to a turn that has ended; there is no
        // request left to route its answer to.
        m_queuedPermissionRequests.clear();
        if (ToolCallWidget *card = m_toolCallWidgets.value(m_activePermissionCallId)) {
            card->cancelApproval();
        }
        m_activePermissionCallId.clear();
        // Tool payloads that never produced a result are no longer routable;
        // drop them instead of retaining one entry per aborted call.
        m_questionTexts.clear();
        m_subtaskQuestionTaskIds.clear();
        m_pendingSuggestions.clear();
        m_pendingProgress.clear();
        // An edit whose result never arrived can no longer be reviewed. Drop
        // the snapshot now instead of retaining a full old file until the next
        // conversation switch.
        m_pendingToolCalls.clear();
        // The dock lost contents without a dock-aware call above: a cleared
        // question, and approval rows hidden together with the cards that
        // carried them. Recompute, or the strip stays on screen over the
        // composer with nothing in it -- the first thing the next prompt sees.
        updateIntentDockVisibility();
        // Refresh the context readout at the end of a turn: during one it would
        // recompute an estimate over a history that is still growing, and the
        // number the user acts on is the one for the next request.
        updateTokenDisplay();
        // Settle the status strip back to its idle hint now the turn is over.
        m_turnStatus->setBusy(false);
        // Save the completed conversation as the active restore point.
        saveCurrentConversation();
        // A theme change that landed mid-turn deferred its transcript rebuild
        // until now; the agent is idle, so it is safe to repaint everything.
        if (m_themeRefreshPending) {
            m_themeRefreshPending = false;
            rebuildTranscript();
        }
    });

    // Modes, MCP and checkpoints
    connect(&m_agent, &AgentLoop::modesChanged, this, [this] {
        populateModes();
        refreshModeButton();
    });
    connect(&m_agent, &AgentLoop::mcpStatusChanged, this, [this](const QString &summary) {
        Q_UNUSED(summary)
        updateMcpButton();
    });
    connect(&m_agent, &AgentLoop::mcpToolsChanged, this, [this] {
        updateMcpButton();
    });
    connect(&m_agent, &AgentLoop::mcpLogMessage, this, [this](const QString &message) {
        qWarning().noquote() << u"Kate AI MCP:"_s << message;
    });
    connect(&m_agent, &AgentLoop::checkpointCreated, this, [this](const QString &id, const QString &label) {
        Q_UNUSED(id)
        showInfoMessage(i18n("Checkpoint saved: %1", label.isEmpty() ? i18n("auto") : label), false);
    });
    connect(&m_agent, &AgentLoop::checkpointFailed, this, [this](const QString &error) {
        qWarning().noquote() << u"Kate AI checkpoint:"_s << error;
    });
    connect(&m_agent, &AgentLoop::checkpointRestored, this, [this](const QString &id) {
        showInfoMessage(i18n("Restored checkpoint %1.", id.left(8)), false);
        Q_EMIT aboutToSubmit(); // Re-read the workspace so Kate sees the rollback.
    });
    connect(&m_agent, &AgentLoop::subtaskStarted, this, [this](const QString &taskId, const QString &agentId, const QString &agentName, const QString &modeId, const QString &description) {
        Q_UNUSED(agentId)
        // Create the card on demand if it was not already created in toolStarted
        // (for example, a forked skill launched under the "skill" tool name).
        SubtaskWidget *widget = m_subtaskWidgets.value(taskId);
        if (!widget) {
            widget = new SubtaskWidget(taskId, m_intentDock);
            connect(widget, &SubtaskWidget::cancelRequested, this, [this](const QString &id) {
                m_agent.cancelSubtask(id);
            });
            wireSubtaskWorktreeActions(widget);
            m_subtaskWidgets.insert(taskId, widget);
            m_subtaskOrder.append(widget);
            m_subtaskAnchors.insert(taskId, lastTranscriptContentWidget());
            addIntentWidget(widget);
        }
        widget->startAgent(agentName, modeId, description);
        m_turnStatus->setSubtaskCount(m_agent.runningSubtaskCount());
        updateTeamButton();
        forceScrollToBottom();
    });
    connect(&m_agent, &AgentLoop::subtaskActivity, this, [this](const QString &taskId, const QString &line, bool isError) {
        if (auto *widget = m_subtaskWidgets.value(taskId)) {
            widget->appendActivity(line, isError);
        }
    });
    connect(&m_agent, &AgentLoop::subtaskMessageDelta, this, [this](const QString &taskId, const QString &delta) {
        if (auto *widget = m_subtaskWidgets.value(taskId)) {
            widget->appendMessageDelta(delta);
        }
    });
    connect(&m_agent, &AgentLoop::subtaskProgress, this, [this](const QString &taskId, const QString &partial) {
        if (auto *widget = m_subtaskWidgets.value(taskId)) {
            widget->setPartialOutput(partial);
        }
        forceScrollToBottom();
    });
    connect(&m_agent, &AgentLoop::subtaskFinished, this, [this](const QString &taskId, bool ok) {
        Q_UNUSED(taskId)
        Q_UNUSED(ok)
        m_turnStatus->setSubtaskCount(m_agent.runningSubtaskCount());
        updateTeamButton();
        // The record (including a worktree patch path) changed when the child
        // finished. Persist it promptly, not only when the parent turn ends.
        scheduleSessionSave();
    });
    connect(&m_agent, &AgentLoop::subtaskWorktreeReady, this,
            [this](const QString &taskId, const QString &worktreePath, const QStringList &files) {
                Q_UNUSED(worktreePath)
                if (auto *widget = m_subtaskWidgets.value(taskId)) {
                    widget->setWorktreeReady(files);
                }
                scheduleSessionSave();
            });
    connect(&m_agent, &AgentLoop::turnFinished, this, &ChatWidget::markRunningSubtasksAbandoned);

    // Edit tracker signals
    connect(m_editTracker, &EditTracker::editAccepted, this, [this](const QString &path, const QString &toolName,
                                                                     const QString &newContent) {
        Q_UNUSED(toolName);
        Q_UNUSED(newContent);
        // In disk mode there is nothing to write: in AcceptEdits the file was
        // already written when the tool ran, so accepting only settles it in
        // the queue. In buffer mode the accepted change is still unsaved in
        // the open document, and keeping it means saving it now.
        if (m_agent.documentBridge()) {
            QString error;
            if (!m_agent.documentBridge()->saveDocumentIfOpen(path, &error)) {
                showInfoMessage(i18n("Could not save %1: %2", QFileInfo(path).fileName(), error), true);
                return;
            }
        }
        showInfoMessage(i18n("Kept changes to %1", QFileInfo(path).fileName()), false);
    });
    connect(m_editTracker, &EditTracker::editRestored, this, [this](const QString &path, const QString &toolName,
                                                                    const QString &newContent,
                                                                    const QString &expectedContent) {
        Q_UNUSED(toolName);
        if (!m_agent.documentBridge()) {
            showInfoMessage(i18n("Cannot restore edit for %1: document bridge not available", path), true);
            return;
        }
        QString current;
        const bool exists = m_agent.documentBridge()->readDocument(path, &current);
        if (expectedContent.isNull()) {
            // The rejection deleted a file the agent had created. Only
            // re-create it if it is still absent.
            if (exists) {
                showInfoMessage(i18n("Cannot restore %1: the file exists again", QFileInfo(path).fileName()), true);
                return;
            }
        } else if (!exists || current != expectedContent) {
            showInfoMessage(i18n("Cannot restore %1: it changed after the rejection", QFileInfo(path).fileName()), true);
            return;
        }
        QString error;
        if (!m_agent.documentBridge()->writeDocument(path, newContent, &error)) {
            showInfoMessage(i18n("Could not restore %1: %2", QFileInfo(path).fileName(), error), true);
            return;
        }
        if (!m_agent.documentBridge()->saveDocumentIfOpen(path, &error)) {
            showInfoMessage(i18n("Could not save %1: %2", QFileInfo(path).fileName(), error), true);
            return;
        }
        showInfoMessage(i18n("Restored the edit to %1", QFileInfo(path).fileName()), false);
    });
    connect(m_editTracker, &EditTracker::editRejected, this, [this](const QString &path, const QString &toolName,
                                                                    const QString &oldContent) {
        Q_UNUSED(toolName);
        if (!m_agent.documentBridge()) {
            showInfoMessage(i18n("Cannot revert edit for %1: document bridge not available", path), true);
            return;
        }
        if (oldContent.isNull()) {
            // The pre-edit content was never read. Writing it would empty the
            // file, which is worse than leaving the edit in place.
            showInfoMessage(i18n("Cannot revert edit for %1: the previous content is unknown", QFileInfo(path).fileName()), true);
            return;
        }
        QString error;
        if (m_agent.documentBridge()->restoreDocument(path, oldContent, &error)) {
            showInfoMessage(i18n("Edit reverted for %1", QFileInfo(path).fileName()), false);
        } else {
            showInfoMessage(i18n("Failed to revert edit for %1: %2", QFileInfo(path).fileName(), error), true);
        }
    });
    // Rejecting an edit to a file the agent created has to remove the file.
    // Writing the empty pre-edit content back instead would leave a zero-byte
    // file behind, which is worse than the file never having existed.
    connect(m_editTracker, &EditTracker::fileCreatedThenRejected, this, [this](const QString &path) {
        QString error;
        const bool removed = m_agent.documentBridge()
            ? m_agent.documentBridge()->removeDocument(path, &error)
            : QFile::remove(path);
        if (!removed) {
            showInfoMessage(i18n("Failed to delete %1: %2", QFileInfo(path).fileName(), error), true);
            return;
        }
        showInfoMessage(i18n("Deleted %1", QFileInfo(path).fileName()), false);
        Q_EMIT aboutToSubmit(); // Let Kate reload so the buffer matches the disk again.
    });
    connect(m_editTracker, &EditTracker::statusMessage, this, &ChatWidget::showInfoMessage);
    // Re-emitted so the view can retire its in-editor banners when the queue
    // the banners point at settles.
    connect(m_editTracker, &EditTracker::editsChanged, this, &ChatWidget::pendingEditsChanged);
    // A review is read where the rest of the work is read: the .diff file the
    // tracker lays out is opened as a document in the editor, with the editor's
    // own diff highlighting, rather than in a separate window.
    connect(m_editTracker, &EditTracker::previewDiffRequested, this, [this](const QString &previewPath) {
        Q_EMIT openFileAtLineRequested(previewPath, 0);
    });

    connect(&m_agent, &AgentLoop::modelsReceived, this, [this](Provider provider, const QStringList &models) {
        const bool keepExistingAcpCatalog = provider == Provider::Acp && models.isEmpty()
            && m_modelCatalog.contains(Provider::Acp) && !m_modelCatalog.value(Provider::Acp).isEmpty();
        if (provider == Provider::Acp && !keepExistingAcpCatalog) {
            m_acpModelCatalogAgentId = m_settings.acpAgentId;
        }
        if (!keepExistingAcpCatalog) {
            // An empty ACP report must not wipe a catalogue we already have.
            // A session that simply didn't advertise models yet used to replace
            // the list the user was looking at with nothing.
            m_modelCatalog.insert(provider, models);
        }
        // The live client only knows the agent the settings point at. A click
        // on a different installed agent probes that agent on its own, and this
        // signal must not clear that probe's in-flight flag.
        if (provider == Provider::Acp
            && m_acpModelsLoading == m_settings.acpAgentId
            && !m_acpModelProbe) {
            m_acpModelsLoading.clear();
        }
        const QString prevModel = modelFor(m_settings).trimmed();
        refreshProviders();
        updateModelSelectorLabel();
        updateTokenDisplay();
        updateReasoningEffortButton();
        if (provider != Provider::Acp && provider == m_settings.provider) {
            const QString currentModel = modelFor(m_settings).trimmed();
            if (prevModel.isEmpty() && !currentModel.isEmpty()) {
                m_agent.fetchModelMetadata(provider, currentModel);
            }
        }

        // Persist the live ACP catalogue and follow the agent's selected model
        // once a set_config_option / set_model round trip has settled.
        if (provider == Provider::Acp) {
            bool changed = false;
            if (!models.isEmpty()) {
                QJsonDocument doc = QJsonDocument::fromJson(m_settings.acpAgentModels.toUtf8());
                QJsonObject agentModels = doc.isObject() ? doc.object() : QJsonObject();
                QJsonArray modelsArray;
                for (const QString &model : models) {
                    modelsArray.append(model);
                }
                if (agentModels.value(m_settings.acpAgentId) != modelsArray) {
                    agentModels.insert(m_settings.acpAgentId, modelsArray);
                    m_settings.acpAgentModels = QString::fromUtf8(QJsonDocument(agentModels).toJson(QJsonDocument::Compact));
                    changed = true;
                }
            }
            // Mistral Vibe is pinned to the configured model: the client
            // pushes it back whenever the agent reports another one. Adopting
            // the live model here would let the agent's own global model
            // state switch the selection under the user.
            const bool followAgentModel = !acpAgentIsMistralVibe(m_settings)
                || m_settings.acpModel.trimmed().isEmpty();
            if (followAgentModel && m_agent.acpClient() && !m_agent.acpClient()->modelChangePending()) {
                const QString live = m_agent.acpClient()->currentModelId();
                if (!live.isEmpty() && m_settings.acpModel != live) {
                    m_settings.acpModel = live;
                    changed = true;
                }
            }
            if (changed) {
                Q_EMIT settingsChanged(m_settings);
            }
        }
        if (m_modelPopup) {
            fillModelResultList();
        }
    });

    connect(&m_agent, &AgentLoop::modelsFailed, this, [this](Provider provider, const QString &error) {
        // Keep a previously populated catalogue if a background refresh fails
        // transiently; only clear an empty/missing entry.
        if (m_modelCatalog.value(provider).isEmpty()) {
            m_modelCatalog.remove(provider);
        }
        refreshProviders();
        updateModelSelectorLabel();
        if (m_modelPopup) {
            fillModelResultList();
        }
        if (provider == m_settings.provider) {
            m_turnStatus->flash(i18n("Model list unavailable: %1", error), true);
        }
    });

    connect(&m_agent, &AgentLoop::effortsReceived, this, [this](const QStringList &efforts) {
        m_acpEfforts = efforts;
        m_acpCurrentEffort = m_agent.acpClient() ? m_agent.acpClient()->currentEffortId() : QString();
        updateReasoningEffortButton();
    });

    connect(&m_agent, &AgentLoop::modelMetadataUpdated, this, [this](Provider provider) {
        if (provider == m_settings.provider) {
            updateModelSelectorLabel();
            updateTokenDisplay();
            updateReasoningEffortButton();
        }
    });

    // One pass installs every theme-derived stylesheet; restylePanel() is the
    // same path a theme change takes later, so construction and retheme cannot
    // drift apart.
    restylePanel();
    updateModelSelectorLabel();
    updateTokenDisplay();
    updateVoicePromptUi();
    if (m_voiceInput) {
        m_voiceInput->refreshMicrophoneAvailability();
    }

    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
                this, &ChatWidget::saveCurrentConversation);
    }
}

ChatWidget::~ChatWidget()
{
    if (m_sessionSaveTimer) {
        m_sessionSaveTimer->stop();
    }
    stopThinkingPacer();
    if (m_indicatorTimer) {
        m_indicatorTimer->stop();
    }
    if (m_streamHeightTimer) {
        m_streamHeightTimer->stop();
    }
    if (m_micRefreshTimer) {
        m_micRefreshTimer->stop();
    }
    if (m_voiceInput) {
        m_voiceInput->disconnect(this);
        m_voiceInput->cancel();
    }

    // Tear the model popup down here, while the members it resets still live.
    // QObject deletes child widgets only once the members are gone (the base
    // class destructor runs last), so a popup left to that point runs its
    // destroyed() handler on freed members and corrupts the heap.
    if (m_modelPopup) {
        delete m_modelPopup;
        m_modelPopup = nullptr;
    }

    if (m_acpModelProbe) {
        m_acpModelProbe->disconnect(this);
        m_acpModelProbe->stop();
        m_acpModelProbe = nullptr;
    }

    // Also save here for widget teardown paths that do not close the app.
    saveCurrentConversation();

    // The agent's signals are disconnected first: abort() emits turnFinished,
    // and the handler would rebuild the transcript while the widget is being
    // destroyed.
    disconnect(&m_agent, nullptr, this, nullptr);
    disconnect(m_agent.client(), nullptr, this, nullptr);
    m_agent.abort();
    if (m_scrollArea && m_scrollArea->verticalScrollBar()) {
        disconnect(m_scrollArea->verticalScrollBar(), nullptr, this, nullptr);
    }
    if (m_scrollToBottomBtn) {
        disconnect(m_scrollToBottomBtn, nullptr, this, nullptr);
        m_scrollToBottomBtn->setGraphicsEffect(nullptr);
    }
    if (m_prompt) {
        disconnect(m_prompt, nullptr, this, nullptr);
    }
}

void ChatWidget::saveCurrentConversation()
{
    // A load restores another conversation into the widget. Saving while that
    // is happening would write the loaded state under the conversation id we
    // are leaving.
    if (m_loadingConversation) {
        return;
    }
    const SessionStore::SessionData sessionData = m_agent.sessionData();
    if (sessionData.messages.isEmpty()) {
        m_sessionDirty = false;
        return;
    }

    if (m_currentConversationId.isEmpty()) {
        m_currentConversationId = SessionStore::getActiveConversationId();
        if (m_currentConversationId.isEmpty()) {
            m_currentConversationId = SessionStore::createNewConversation();
        }
    }
    m_agent.setConversationId(m_currentConversationId);

    const bool isNew = SessionStore::saveConversation(
        m_currentConversationId, sessionData, QString(),
        m_settings.maxSavedConversations);
    // The payload on disk now matches the in-memory conversation. A failed
    // save leaves the flag set so the next tick retries.
    m_sessionDirty = false;
    // The number of conversations only changes when one is created or
    // deleted. A save of an existing conversation keeps the cached count, so
    // the button is repainted without a query.
    if (isNew) {
        m_historyCount = -1;
        updateHistoryButton();
    }
}

void ChatWidget::scheduleSessionSave()
{
    if (!m_loadingConversation && m_sessionSaveTimer) {
        m_sessionDirty = true;
        // The timer is single-shot. Restarting it on every chunk would keep
        // pushing the deadline away while the answer streams, so nothing would
        // ever be saved while the turn is in progress -- exactly the case the
        // save exists for. The timer is therefore only started when it is not
        // already running.
        if (!m_sessionSaveTimer->isActive()) {
            m_sessionSaveTimer->start();
        }
    }
}

void ChatWidget::addUserMessage(const QString &text)
{
    // Drop the welcome widget. deleteLater() left it parented and in the layout
    // until the event loop ran, so for a frame the empty-state hero sat directly
    // above the first real message with its suggestion chips still clickable;
    // clicking one of those fired a second prompt out of a dead widget.
    if (auto *welcome = m_transcriptContainer->findChild<QWidget *>(u"welcomeWidget"_s)) {
        m_transcriptLayout->removeWidget(welcome);
        delete welcome;
    }

    // A new user message starts a new turn, so reasoning rendered in the
    // previous turn's cards no longer counts as already shown. Reconstructing
    // an offscreen historical row must not alter the live turn's reasoning.
    if (!(m_transcriptVirtualizer && m_transcriptVirtualizer->isMaterializing())) {
        m_thinkingShownEarlierInTurn.clear();
    }

    // Auto-update thread title on the first user message
    if (m_threadTitle && m_threadTitle->text() == i18n("New Thread")) {
        QString title = text.trimmed().split(u'\n').first();
        if (title.length() > 32) {
            title = title.left(30) + u"…";
        }
        m_threadTitle->setText(title);
    }

    auto *card = new QWidget(m_transcriptContainer);
    card->setObjectName(u"userCard"_s);
    card->setStyleSheet(ChatTheme::userCard());
    auto *cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(12, 9, 12, 9);
    cardLayout->setSpacing(4);

    auto *headerLayout = new QHBoxLayout;
    headerLayout->setContentsMargins(0, 0, 0, 0);

    auto *header = new QLabel(i18n("You"), card);
    header->setStyleSheet(QStringLiteral("QLabel { color: %1; font-size: 10px; font-weight: 600; "
                                         "letter-spacing: 0.6px; border: none; background: transparent; }")
                              .arg(ChatTheme::userCardText()));
    headerLayout->addWidget(header);
    headerLayout->addStretch();

    auto *copyBtn = createCopyButton(text, card);
    headerLayout->addWidget(copyBtn);
    cardLayout->addLayout(headerLayout);

    // User turns must show the exact text that was sent. Parsing arbitrary,
    // potentially very large prompts as Markdown can collapse or omit lines
    // in the transcript; plain text preserves every character and newline.
    auto *msgLabel = new QTextBrowser(card);
    msgLabel->setObjectName(u"userMessageBody"_s);
    msgLabel->setOpenExternalLinks(false);
    connect(msgLabel, &QTextBrowser::anchorClicked, this, [](const QUrl &url) { openSafeExternalUrl(url); });
    msgLabel->setFrameShape(QFrame::NoFrame);
    msgLabel->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    msgLabel->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    msgLabel->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    msgLabel->setStyleSheet(QStringLiteral(
        "QTextBrowser { background: transparent; border: none; padding: 0px; color: %1;"
        " font-family: sans-serif; font-size: 13px; }").arg(ChatTheme::userCardText()));
    msgLabel->setPlainText(text);
    // The pinned height has to follow the width the transcript finally gives
    // the browser. A long prompt is laid out at a provisional width first and
    // is re-wrapped when the card is placed; a height measured before that
    // re-wrap clips the bottom of the message. The resize filter re-fits it.
    msgLabel->installEventFilter(this);
    cardLayout->addWidget(msgLabel);

    card->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    appendTranscriptWidget(card);
    // QTextEdit's size hint is the scroll-area default (~192px) and does not
    // follow the document, so a one-line prompt was a tall empty box and a long
    // one was clipped. Hug the wrapped text. The viewport is often 0 until the
    // layout runs, so a live message reflows once that width exists. A history
    // rebuild fits every body in one pass instead of scheduling one per card.
    fitUserMessageBody(msgLabel);
    if (!m_loadingConversation
        && !(m_transcriptVirtualizer && m_transcriptVirtualizer->isMaterializing())) {
        forceScrollToBottom();
        QTimer::singleShot(0, this, [thisWeak = QPointer<ChatWidget>(this)]() {
            if (thisWeak) {
                thisWeak->reflowTranscriptMedia();
            }
        });
    }
    if (!(m_transcriptVirtualizer && m_transcriptVirtualizer->isMaterializing())) {
        updateTokenDisplay();
    }
}

void ChatWidget::addActivityMessage(const QString &text)
{
    // Skip retry messages - they are shown in the info bar above the composer
    if (text.startsWith(u"Retrying in "_s)) {
        return;
    }
    auto *pill = new QLabel(escape(text), m_transcriptContainer);
    pill->setObjectName(u"activityPill"_s);
    pill->setStyleSheet(ChatTheme::hintLabel());
    appendTranscriptWidget(pill);
    m_activityPills.append(pill);
    constexpr int kMaxActivityPills = 50;
    while (m_activityPills.size() > kMaxActivityPills) {
        QLabel *oldest = m_activityPills.takeFirst();
        if (!oldest) {
            continue;
        }
        if (m_transcriptLayout) {
            m_transcriptLayout->removeWidget(oldest);
        }
        oldest->hide();
        oldest->setParent(nullptr);
        oldest->deleteLater();
    }
    scrollToBottom();
}

void ChatWidget::setStreaming(const QString &text)
{
    m_isStreaming = true;
    m_streamText = text;
    if (m_activeAssistantWidget && !m_activeAssistantBrowser) {
        m_activeAssistantWidget = nullptr;
    }
    if (!m_activeAssistantWidget) {
        m_activeAssistantWidget = new QWidget(m_transcriptContainer);
        m_activeAssistantWidget->setObjectName(u"assistantCard"_s);
        m_activeAssistantWidget->setStyleSheet(ChatTheme::assistantCard());
        auto *layout = new QVBoxLayout(m_activeAssistantWidget);
        layout->setContentsMargins(2, 2, 2, 2);
        layout->setSpacing(6);

        auto *headerLayout = new QHBoxLayout;
        headerLayout->setContentsMargins(0, 0, 0, 0);

        // A persistent badge distinguishes the primary Kate AI turn from
        // delegated-agent cards, while the adjacent dot still carries the live
        // streaming state.
        auto *header = new QLabel(i18n("✦  Kate AI"), m_activeAssistantWidget.data());
        header->setStyleSheet(ChatTheme::roleHeader());
        headerLayout->addWidget(header);

        // The pulse is the only moving part in an assistant turn, so it marks
        // "still streaming" without the whole block flickering.
        m_activeAssistantPulse = new QLabel(QStringLiteral("●"), m_activeAssistantWidget);
        m_activeAssistantPulse->setStyleSheet(QStringLiteral("QLabel { color: %1; font-size: 9px; padding-left: 4px; }")
                                                 .arg(ChatTheme::accent()));
        headerLayout->addWidget(m_activeAssistantPulse);
        headerLayout->addStretch();

        m_activeAssistantCopyBtn = createCopyButton(QString(), m_activeAssistantWidget);
        headerLayout->addWidget(m_activeAssistantCopyBtn);
        layout->addLayout(headerLayout);

        QTextBrowser *thinkingBrowser = nullptr;
        QPushButton *thinkingToggle = nullptr;
        m_thinkingBlock = createThinkingBlock(m_activeAssistantWidget, thinkingBrowser, thinkingToggle, true);
        m_thinkingBrowser = thinkingBrowser;
        m_thinkingToggle = thinkingToggle;
        m_thinkingBlock->hide();
        layout->addWidget(m_thinkingBlock);

        // The plan's todo list lives in the dock above the composer, not in
        // this card: it has to stay in sight while the answer scrolls.

        m_activeAssistantBrowser = new QTextBrowser(m_activeAssistantWidget);
        m_activeAssistantBrowser->setObjectName(u"assistantBrowser"_s);
        m_activeAssistantBrowser->setOpenExternalLinks(false);
        connect(m_activeAssistantBrowser, &QTextBrowser::anchorClicked, this,
                [](const QUrl &url) { openSafeExternalUrl(url); });
        m_activeAssistantBrowser->setFrameShape(QFrame::NoFrame);
        m_activeAssistantBrowser->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        m_activeAssistantBrowser->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        m_activeAssistantBrowser->setStyleSheet(
            QStringLiteral("background: transparent; color: %1; border: none; padding: 0px;").arg(ChatTheme::textPrimary()));
        // The stylesheet rides on the rendered document (see makeMarkdownDocument),
        // not on the browser: setDocument() replaces the browser's own document.

        layout->addWidget(m_activeAssistantBrowser);
        m_activeAssistantWidget->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
        appendTranscriptWidget(m_activeAssistantWidget);
        m_isStreaming = true;
        syncIndicatorAnimation();
    }

    if (!m_activeAssistantBrowser) {
        return;
    }
    // Do not rebuild the document here. Doing so on every chunk made a long
    // answer quadratic -- once the context window was full each chunk cost
    // >100 ms of markdown + syntax-highlight on the UI thread, which starved
    // the event loop and froze the panel. scheduleStreamRender() coalesces the
    // rebuild onto a timer instead.
    scheduleStreamRender();
}

void ChatWidget::scheduleStreamRender()
{
    if (!m_streamRenderTimer) {
        m_streamRenderTimer = new QTimer(this);
        m_streamRenderTimer->setSingleShot(true);
        m_streamRenderTimer->setInterval(50);
        connect(m_streamRenderTimer, &QTimer::timeout, this, &ChatWidget::flushStreamRender);
    }
    // Restarting is safe because it is single-shot: a burst of chunks collapses
    // into one rebuild, while a steady stream still renders ~20 times a second,
    // which is well past the eye's ability to notice on text arriving. A very
    // long answer costs more per rebuild, so back off the rate as it grows.
    // Only set the interval while stopped: setInterval() on a running timer
    // restarts it, which would starve a continuous stream.
    if (!m_streamRenderTimer->isActive()) {
        const int length = m_streamText.size();
        // Big answers cost proportionally more per full markdown rebuild. Keep
        // the final result identical, but stop rebuilding a pathological
        // answer several times per second.
        const int interval = length > 500000 ? 1000
            : (length > 200000 ? 500
               : (length > 60000 ? 200 : (length > 20000 ? 100 : 50)));
        m_streamRenderTimer->setInterval(interval);
        m_streamRenderTimer->start();
    }
}

void ChatWidget::flushStreamRender()
{
    if (m_streamRenderTimer) {
        m_streamRenderTimer->stop();
    }
    if (!m_activeAssistantBrowser) {
        return;
    }
    setMarkdownContent(m_activeAssistantBrowser, closedMarkdown(m_streamText), ChatTheme::messageCss());
    scheduleStreamHeightUpdate();
}

void ChatWidget::startThinkingPacer()
{
    if (!m_thinkingPacerTimer) {
        m_thinkingPacerTimer = new QTimer(this);
        m_thinkingPacerTimer->setInterval(50);
        connect(m_thinkingPacerTimer, &QTimer::timeout, this, [this]() {
            if (!m_thinkingBrowser || m_thinkingBuffer.isEmpty()) {
                stopThinkingPacer();
                return;
            }
            const int targetLen = m_thinkingBuffer.length();
            if (m_thinkingPacedLength >= targetLen) {
                if (!m_isThinking) {
                    stopThinkingPacer();
                }
                return;
            }

            const int remaining = targetLen - m_thinkingPacedLength;
            int step = 1;
            if (remaining > 300) {
                step = std::max(10, remaining / 12);
            } else if (remaining > 100) {
                step = std::max(4, remaining / 20);
            } else if (remaining > 30) {
                step = std::max(2, remaining / 25);
            } else {
                step = 1;
            }

            m_thinkingPacedLength = std::min(m_thinkingPacedLength + step, targetLen);
            updateThinkingDisplay();
        });
    }
    if (!m_thinkingPacerTimer->isActive()) {
        m_thinkingPacerTimer->start();
    }
}

void ChatWidget::stopThinkingPacer()
{
    if (m_thinkingPacerTimer && m_thinkingPacerTimer->isActive()) {
        m_thinkingPacerTimer->stop();
    }
}

void ChatWidget::flushThinkingPacer()
{
    stopThinkingPacer();
    m_thinkingPacedLength = m_thinkingBuffer.length();
    updateThinkingDisplay();
}

void ChatWidget::updateThinkingDisplay()
{
    if (!m_thinkingBrowser) {
        return;
    }
    const QString displayed = m_thinkingBuffer.left(m_thinkingPacedLength);
    QString markdown = displayed;
    // Compatible endpoints sometimes wrap reasoning in a JSON envelope even
    // though this view expects the reasoning text itself. Decode known text
    // fields after a complete object arrives; preserve unrelated JSON verbatim.
    QJsonParseError parseError;
    const QJsonDocument json = QJsonDocument::fromJson(displayed.trimmed().toUtf8(), &parseError);
    if (parseError.error == QJsonParseError::NoError && json.isObject()) {
        const QJsonObject object = json.object();
        for (const QString &key : {u"thinking"_s, u"reasoning"_s, u"analysis"_s, u"thought"_s,
                                   u"content"_s, u"text"_s, u"message"_s, u"answer"_s, u"summary"_s}) {
            const QJsonValue value = object.value(key);
            if (value.isString()) {
                markdown = value.toString();
                break;
            }
        }
    }
    setMarkdownContent(m_thinkingBrowser, closedMarkdown(markdown), ChatTheme::thinkingCss());
    if (m_thinkingBlock && !m_thinkingBuffer.isEmpty()) {
        m_thinkingBlock->show();
    }
    applyThinkingState(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle, m_thinkingExpanded);
}

void ChatWidget::addThinkingBlock(const QString &text)
{
    // Hidden reasoning may arrive before the first visible text delta, so
    // ensure the active assistant widget (and its thinking/plan blocks) exist.
    if (!m_activeAssistantWidget) {
        setStreaming(m_streamText);
    }
    if (!m_thinkingBrowser || !m_thinkingBlock) {
        return;
    }
    // The loop re-reports the whole turn's reasoning here (ACP does it when
    // the answer text starts). A tool freeze may already have rendered the
    // part that streamed before the tool into an earlier, frozen card, and
    // the live pacer may already hold part of it in this one. Only what has
    // not been shown yet belongs in this card, or the same reasoning reads
    // twice in two bubbles of one turn.
    QString unseen = text;
    if (!m_thinkingShownEarlierInTurn.isEmpty() && unseen.startsWith(m_thinkingShownEarlierInTurn)) {
        unseen = unseen.mid(m_thinkingShownEarlierInTurn.length());
    }
    if (!m_thinkingBuffer.isEmpty() && unseen.startsWith(m_thinkingBuffer)) {
        unseen = unseen.mid(m_thinkingBuffer.length());
    }
    if (unseen.isEmpty()) {
        // Everything this re-report carries is already on screen.
        return;
    }
    if (!m_thinkingBuffer.isEmpty() && text.startsWith(m_thinkingBuffer)) {
        m_thinkingBuffer += unseen;
    } else {
        m_thinkingBuffer = unseen;
    }
    m_thinkingBlock->show();
    registerThinkingBlock(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle);
    if (m_answerStarted) {
        // The answer is already streaming. Keep this reasoning in the buffer
        // and render it when the card freezes instead of writing it next to
        // the answer.
    } else if (!m_isThinking) {
        flushThinkingPacer();
    } else {
        startThinkingPacer();
    }
    applyThinkingState(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle, m_thinkingExpanded);
    applyTranscriptCollapse();
    scrollToBottom();
}

void ChatWidget::appendThinkingDelta(const QString &delta)
{
    m_thinkingBuffer += delta;
    if (m_thinkingBlock && registerThinkingBlock(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle)) {
        applyTranscriptCollapse();
    }
    // Only auto-expand if the user hasn't manually collapsed the thinking block.
    // We track this via m_thinkingExpanded - if it's false, the user explicitly collapsed.
    // Once the answer has started, later reasoning is buffered for the final
    // transcript but not paced in: reasoning and answer must stay sequential.
    if (m_thinkingExpanded && !m_answerStarted) {
        startThinkingPacer();
    }
}

void ChatWidget::renderThinkingHtml()
{
    flushThinkingPacer();
}

void ChatWidget::collapseThinkingBlock()
{
    if (!m_thinkingBlock) {
        return;
    }
    m_thinkingBlock->show();
    applyThinkingState(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle, false);
}

void ChatWidget::toggleThinking()
{
    if (!m_thinkingBlock || !m_thinkingBrowser) {
        return;
    }
    applyThinkingState(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle, !m_thinkingExpanded);
}

QWidget *ChatWidget::createThinkingBlock(QWidget *parent, QTextBrowser *&browser, QPushButton *&toggle, bool initiallyExpanded)
{
    auto *block = new QWidget(parent);
    auto *tbLayout = new QVBoxLayout(block);
    tbLayout->setContentsMargins(0, 0, 0, 0);
    tbLayout->setSpacing(0);

    auto *tbHeader = new QHBoxLayout;
    toggle = new QPushButton(u"\u25b8 "_s + i18n("Reasoning"), block);
    toggle->setFlat(true);
    toggle->setCursor(Qt::PointingHandCursor);
    toggle->setStyleSheet(ChatTheme::toggleLink());
    tbHeader->addWidget(toggle);
    tbHeader->addStretch();
    tbLayout->addLayout(tbHeader);

    browser = new QTextBrowser(block);
    browser->setObjectName(u"reasoningBrowser"_s);
    browser->setReadOnly(true);
    browser->setFrameShape(QFrame::NoFrame);
    browser->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    browser->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    browser->setStyleSheet(QStringLiteral("QTextBrowser { background: transparent; color: %1; border: none;"
                                         " font-size: 12px; padding: 6px 8px; }")
                             .arg(ChatTheme::textPrimary()));
    // The pinned height is re-fit whenever the layout gives the browser a new
    // width: a fit measured at a pre-layout width is what leaves empty space
    // below the text (see fitReasoningBrowser()).
    browser->installEventFilter(this);

    // Passed with the rendered document below; a stylesheet set here would be
    // discarded by setDocument().
    QPalette pal = browser->palette();
    pal.setColor(QPalette::Text, QColor(ChatTheme::textPrimary()));
    pal.setColor(QPalette::Base, Qt::transparent);
    browser->setPalette(pal);
    tbLayout->addWidget(browser);

    connect(toggle, &QPushButton::clicked, this, [this, block, browser, toggle]() {
        const bool expanding = browser && !browser->isVisible();
        pinWidgetInViewport(block);
        applyThinkingState(block, browser, toggle, expanding);
        if (m_thinkingBlock == block) {
            m_thinkingExpanded = expanding;
        }
        QTimer::singleShot(240, this, [thisWeak = QPointer<ChatWidget>(this)]() {
            if (thisWeak) {
                thisWeak->m_pinnedViewportWidget = nullptr;
            }
        });
    });

    applyThinkingState(block, browser, toggle, initiallyExpanded);
    return block;
}

// Re-fits a reasoning browser's pinned height. The document wraps at the
// browser's width, so the height is only correct for the width it was measured
// at: a fit that ran before the block was laid out (the block is created
// hidden, and its width only becomes real once the transcript layout runs)
// keeps the stale narrow wrap, and the block then shows far more space below
// the text than the text needs -- "sometimes", because whether the one-shot
// re-fit in applyThinkingState() sees a laid-out width is a matter of timing.
void ChatWidget::fitReasoningBrowser(QTextBrowser *browser)
{
    if (!browser || !browser->isVisible()) {
        return;
    }
    // The viewport can still be narrow while the widget is being shown.
    // Keep the same minimum width used by the document fit so the browser
    // does not get pinned to an undersized, transient layout.
    const int width = std::max(120, browser->viewport()->width());
    browser->document()->setTextWidth(width);
    // Only re-pin when the height actually moved: an unconditional
    // setFixedHeight() invalidates the transcript layout and repaints the
    // whole conversation. It also keeps the resize filter from looping.
    const int docH = std::max(48, qCeil(browser->document()->size().height()) + 20);
    if (browser->height() != docH) {
        browser->setFixedHeight(docH);
    }
}

bool ChatWidget::eventFilter(QObject *watched, QEvent *event)
{
    // The scroll area resizes without the panel resizing (the edit tracker's
    // "Hide files" toggle collapses its list inside the shared vertical
    // layout), and the floating overlays are pinned to the scroll area's
    // bottom in pixels. Reposition them on every scroll-area resize, or they
    // stay suspended where the bottom of the transcript used to be.
    if (event->type() == QEvent::Resize && watched == m_scrollArea) {
        updateScrollButtonPosition();
        updateIndicatorsPosition();
    }
    // Pinned-height browsers have to follow the width the layout gives them.
    // A fit measured at a provisional width re-wraps at the real one; without
    // this re-fit the text is either clipped or sits in a box with empty space
    // below it. The browser's own resizeEvent has not run yet when the filter
    // sees the event, so the new size is taken from the event itself.
    if (event->type() == QEvent::Resize) {
        if (auto *browser = qobject_cast<QTextBrowser *>(watched)) {
            if (browser->objectName() == u"reasoningBrowser"_s) {
                fitReasoningBrowser(browser);
            } else if (browser->objectName() == u"userMessageBody"_s) {
                const int width = static_cast<QResizeEvent *>(event)->size().width()
                    - 2 * browser->frameWidth();
                fitUserMessageBody(browser, width);
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ChatWidget::applyThinkingState(QWidget *block, QTextBrowser *browser, QPushButton *toggle, bool expanded)
{
    if (!block) {
        return;
    }
    if (m_thinkingBlock == block) {
        m_thinkingExpanded = expanded;
    }
    if (toggle) {
        toggle->setText((expanded ? u"\u25be "_s : u"\u25b8 "_s) + i18n("Reasoning"));
        toggle->show();
    }
    const int headerH = toggle ? std::max(22, toggle->sizeHint().height()) : 22;
    if (expanded) {
        block->setMinimumHeight(0);
        block->setMaximumHeight(QWIDGETSIZE_MAX);
    }
    if (browser) {
        if (expanded) {
            browser->show();
            fitReasoningBrowser(browser);
            // The first fit runs before the layout has given the browser its
            // real width; this second pass runs after the layout request that
            // showing the block posted, and the resize filter covers
            // everything after that.
            QPointer<QTextBrowser> browserWeak(browser);
            QTimer::singleShot(0, browser, [this, browserWeak]() {
                if (browserWeak) {
                    fitReasoningBrowser(browserWeak);
                }
            });
        } else {
            browser->hide();
        }
    }
    if (!expanded) {
        block->setMinimumHeight(headerH);
        block->setMaximumHeight(headerH);
    }
}

// The plan's todo list lives in the dock above the composer (created with
// the widget), so a plan update arriving before the streaming card exists --
// or a restore with no streaming turn at all -- has somewhere to land.
void ChatWidget::showTodoList(const QJsonArray &plan)
{
    if (!m_todoWidget) {
        return;
    }
    // The "show plan as checklist" setting was stored but never consulted:
    // the list showed even with it off. An empty plan has nothing to show,
    // and setTodos() hides the dock itself.
    if (!m_settings.showPlanAsChecklist || plan.isEmpty()) {
        m_todoWidget->setTodos(QJsonArray());
        return;
    }
    m_todoWidget->setTodos(plan);
}

void ChatWidget::freezeStreaming()
{
    if (m_streamHeightTimer) {
        m_streamHeightTimer->stop();
    }
    // Drop any coalesced rebuild; the block below renders the final text
    // synchronously, so a pending one would only duplicate the work.
    if (m_streamRenderTimer) {
        m_streamRenderTimer->stop();
    }
    if (m_activeAssistantBrowser && !m_streamText.isEmpty()) {
        // The live renderer closes an unterminated code fence, so the frozen
        // card has to do the same. Otherwise a reply is rendered differently
        // after a restart than it was while it streamed.
        setMarkdownContent(m_activeAssistantBrowser, closedMarkdown(m_streamText), ChatTheme::messageCss());
        const int docH = std::max(30, static_cast<int>(m_activeAssistantBrowser->document()->size().height()) + 16);
        if (m_activeAssistantBrowser->height() != docH) {
            m_activeAssistantBrowser->setFixedHeight(docH);
        }
    } else if (m_activeAssistantBrowser) {
        // A thinking-only segment froze before any answer text arrived: the
        // empty browser is a blank QTextEdit size hint (a ~190px hole) inside
        // the card. The history rebuild hides the same browser, so the live
        // freeze has to as well.
        m_activeAssistantBrowser->hide();
    }
    if (m_activeAssistantCopyBtn) {
        m_activeAssistantCopyBtn->setProperty("copyText", m_streamText);
        m_activeAssistantCopyBtn = nullptr;
    }
    flushThinkingPacer();
    if (m_thinkingBlock && !m_thinkingBuffer.isEmpty()) {
        m_thinkingBlock->show();
        applyThinkingState(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle, true);
    }
    // Whatever this card revealed is on screen now; the loop re-reports the
    // full turn's reasoning when the answer text starts, and that re-report
    // must not draw this part again inside the next card.
    constexpr qsizetype kMaxTrackedThinkingChars = 1024 * 1024;
    const qsizetype thinkingRoom = kMaxTrackedThinkingChars - m_thinkingShownEarlierInTurn.size();
    if (thinkingRoom > 0) {
        m_thinkingShownEarlierInTurn += (m_thinkingBuffer.size() > thinkingRoom
                                             ? m_thinkingBuffer.left(thinkingRoom)
                                             : m_thinkingBuffer);
    }
    // A card with neither answer text nor reasoning is pure chrome: a header
    // and a copy button around nothing, sitting in the middle of the thread.
    // Nothing of the turn is lost by dropping it.
    if (m_activeAssistantWidget && m_streamText.isEmpty() && m_thinkingBuffer.isEmpty()) {
        QWidget *empty = m_activeAssistantWidget;
        if (m_transcriptLayout) {
            m_transcriptLayout->removeWidget(empty);
        }
        empty->deleteLater();
    }
    m_isStreaming = false;
    if (m_activeAssistantPulse) {
        m_activeAssistantPulse->hide();
        m_activeAssistantPulse = nullptr;
    }
    clearStreamingPointers();
    applyTranscriptCollapse();
    syncIndicatorAnimation();
}

void ChatWidget::scrollToBottom()
{
    if (!m_scrollArea) {
        return;
    }
    auto *sb = m_scrollArea->verticalScrollBar();
    const bool canScroll = sb && !transcriptShouldFollowTail(sb->value(), sb->maximum());
    if (m_userScrolledUp && canScroll) {
        if (m_scrollToBottomBtn) {
            animateScrollButtonShow();
            m_scrollToBottomBtn->raise();
        }
        return;
    }
    if (m_userScrolledUp && !canScroll) {
        // Nothing left below, so the "jump to latest" affordance has nothing to
        // offer. Leaving it up parked the button over the newest message.
        m_userScrolledUp = false;
        if (m_scrollToBottomBtn && m_scrollToBottomBtn->isVisible()) {
            animateScrollButtonHide();
        }
    }
    forceScrollToBottom();
}

void ChatWidget::pinWidgetInViewport(QWidget *widget)
{
    // Only pin if user has scrolled up. If they're at the bottom, let the
    // normal follow-tail behavior keep them there.
    if (!m_userScrolledUp) {
        return;
    }
    m_pinnedViewportWidget = widget;
    m_pinnedViewportOffset = 0;
    if (!widget || !m_scrollArea || !m_scrollArea->viewport()) {
        return;
    }
    m_pinnedViewportOffset = widget->mapTo(m_scrollArea->viewport(), QPoint(0, 0)).y();
}

void ChatWidget::applyPinnedViewport()
{
    if (!m_pinnedViewportWidget || !m_scrollArea || !m_scrollArea->viewport()) {
        return;
    }
    auto *sb = m_scrollArea->verticalScrollBar();
    if (!sb) {
        return;
    }
    // Only apply pinned viewport if user has scrolled up. If they're at the bottom,
    // let the normal follow-tail behavior keep them there.
    if (!m_userScrolledUp) {
        return;
    }
    const int newY = m_pinnedViewportWidget->mapTo(m_scrollArea->viewport(), QPoint(0, 0)).y();
    sb->setValue(sb->value() + (newY - m_pinnedViewportOffset));
    m_pinnedViewportOffset = m_pinnedViewportWidget->mapTo(m_scrollArea->viewport(), QPoint(0, 0)).y();
}

void ChatWidget::forceScrollToBottom()
{
    if (m_pinnedViewportWidget) {
        // If user explicitly requests scroll to bottom, clear the pinned widget
        // and scroll to bottom normally
        m_pinnedViewportWidget = nullptr;
    }
    m_userScrolledUp = false;
    if (m_scrollToBottomBtn) {
        m_scrollToBottomBtn->hide();
    }
    if (!m_scrollArea) {
        return;
    }
    auto *sb = m_scrollArea->verticalScrollBar();
    if (!sb) {
        return;
    }
    // Move now instead of relying only on a deferred timer: this runs many times
    // per second while a response streams in, and leaving the viewport on stale
    // geometry until the timer fires is what makes the transcript jump.
    sb->setValue(sb->maximum());
    // Re-pin once Qt has flushed the pending layout. A user may scroll away
    // before this deferred callback runs, so do not apply a stale request then.
    QTimer::singleShot(0, this, [thisWeak = QPointer<ChatWidget>(this)]() {
        if (thisWeak && thisWeak->m_scrollArea && !thisWeak->m_userScrolledUp
            && !thisWeak->m_pinnedViewportWidget) {
            auto *bar = thisWeak->m_scrollArea->verticalScrollBar();
            bar->setValue(bar->maximum());
        }
    });
}

void ChatWidget::setThinkingIndicator(bool show)
{
    if (!m_thinkingIndicator) {
        return;
    }
    if (show && !m_isThinking) {
        m_isThinking = true;
        m_indicatorTick = 0;
        m_thinkingIndicator->setText(thinkingPillText(progressiveDots(0)));
        m_thinkingIndicator->setStyleSheet(ChatTheme::thinkingPill());
        m_thinkingIndicator->show();
        tickIndicators();
    } else if (!show && m_isThinking) {
        m_isThinking = false;
        m_thinkingIndicator->hide();
        if (m_thinkingToggle && m_thinkingBlock) {
            applyThinkingState(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle, m_thinkingExpanded);
        }
    }
    syncIndicatorsOverlay();
    syncIndicatorAnimation();
}

void ChatWidget::setWorkingIndicator(bool show)
{
    if (!m_workingIndicator) {
        return;
    }
    if (show && !m_isWorking) {
        m_isWorking = true;
        if (m_workingLabelBase.isEmpty()) {
            m_workingLabelBase = i18n("Working");
        }
        m_workingIndicator->setText(indicatorText(QChar(0x26A1), m_workingLabelBase, progressiveDots(0)));
        m_workingIndicator->show();
        tickIndicators();
    } else if (!show && m_isWorking) {
        m_isWorking = false;
        m_workingIndicator->hide();
    }
    syncIndicatorsOverlay();
    syncIndicatorAnimation();
}

void ChatWidget::syncIndicatorAnimation()
{
    const bool need = m_isThinking || m_isWorking || m_isStreaming;
    if (!m_indicatorTimer) {
        m_indicatorTimer = new QTimer(this);
        m_indicatorTimer->setInterval(380);
        connect(m_indicatorTimer, &QTimer::timeout, this, &ChatWidget::tickIndicators);
    }
    if (need) {
        if (!m_indicatorTimer->isActive()) {
            m_indicatorTimer->start();
        }
    } else if (m_indicatorTimer->isActive()) {
        m_indicatorTimer->stop();
    }
}

void ChatWidget::tickIndicators()
{
    m_indicatorTick = (m_indicatorTick + 1) & 1023;
    const QString dots = progressiveDots(m_indicatorTick);

    if (m_isThinking && m_thinkingIndicator) {
        m_thinkingIndicator->setText(thinkingPillText(dots));
        // The pulse is a stylesheet swap, not an opacity effect: a graphics
        // effect forces the pill through an offscreen surface, and colour-emoji
        // glyphs (the brain) do not survive that trip.
        m_thinkingIndicator->setStyleSheet(m_indicatorTick % 2 == 0 ? ChatTheme::thinkingPill() : ChatTheme::thinkingPillDim());
        if (m_thinkingToggle && m_thinkingBlock) {
            const QString arrow = m_thinkingExpanded ? u"\u25be "_s : u"\u25b8 "_s;
            m_thinkingToggle->setText(arrow + i18n("Reasoning") + dots);
        }
    }

    if (m_isWorking && m_workingIndicator) {
        if (m_workingLabelBase.isEmpty()) {
            m_workingLabelBase = i18n("Working");
        }
        m_workingIndicator->setText(indicatorText(QChar(0x26A1), m_workingLabelBase, dots));
        m_workingIndicator->setStyleSheet(m_indicatorTick % 2 == 1 ? ChatTheme::workingPill() : ChatTheme::workingPillDim());
    }

    if (m_activeAssistantPulse) {
        m_activeAssistantPulse->setVisible(m_isStreaming && (m_indicatorTick % 2 == 0));
    }

    const int frame = m_indicatorTick % 4;
    for (const auto &widget : m_toolCallOrder) {
        if (widget && widget->isRunning()) {
            widget->setActivityFrame(frame);
        }
    }
}

bool ChatWidget::registerThinkingBlock(QWidget *block, QTextBrowser *browser, QPushButton *toggle)
{
    if (!block) {
        return false;
    }
    for (const auto &entry : m_thinkingBlocks) {
        if (entry.block == block) {
            return false;
        }
    }
    m_thinkingBlocks.append({block, browser, toggle});
    return true;
}

void ChatWidget::applyTranscriptCollapse()
{
    const int keep = m_settings.maxExpandedToolCards;
    const bool expandAll = keep <= 0;

    for (int i = m_thinkingBlocks.size() - 1; i >= 0; --i) {
        if (m_thinkingBlocks.at(i).block.isNull()) {
            m_thinkingBlocks.removeAt(i);
        }
    }
    // Reasoning blocks carry their own browser/document too. Keep recent
    // turns and drop the oldest ones once the transcript is very long. As with
    // tool cards, count content as well as cards: a few long reasoning blocks
    // cost more than many short ones.
    constexpr int kMaxRetainedThinkingBlocks = 200;
    // A character budget described a QTextDocument as if it were a plain
    // string. Express the ceiling in bytes and convert it once through the
    // shared cost factor instead.
    constexpr double kMaxRetainedThinkingBytes = 24.0 * 1024 * 1024;
    const qsizetype kMaxRetainedThinkingChars =
        RetainedCost::richCharsForBudget(kMaxRetainedThinkingBytes);
    qsizetype thinkingChars = 0;
    for (const auto &entry : std::as_const(m_thinkingBlocks)) {
        if (entry.browser) {
            thinkingChars += entry.browser->document()->characterCount();
        }
    }
    // The live block is still receiving deltas and the newest entry is the one
    // the next update will target. Pruning either mid-stream left
    // m_thinkingBrowser null and silently dropped the rest of the reasoning. A
    // single oversized live block is therefore allowed to exceed the budget.
    const bool virtualized = m_transcriptVirtualizer && m_transcriptVirtualizer->isActive();
    for (int i = 0; !virtualized && i < m_thinkingBlocks.size()
         && (m_thinkingBlocks.size() > kMaxRetainedThinkingBlocks
             || thinkingChars > kMaxRetainedThinkingChars);) {
        const ThinkingBlockRef entry = m_thinkingBlocks.at(i);
        const bool protectedEntry = entry.block == m_thinkingBlock
            || i == m_thinkingBlocks.size() - 1;
        if (protectedEntry) {
            ++i;
            continue;
        }
        m_thinkingBlocks.removeAt(i);
        if (entry.browser) {
            thinkingChars -= entry.browser->document()->characterCount();
        }
        if (entry.block) {
            entry.block->hide();
            entry.block->setParent(nullptr);
            entry.block->deleteLater();
        }
    }
    // Reasoning is part of the turn, not a disclosure the transcript budget
    // is allowed to close. Every block stays expanded.
    for (int i = m_thinkingBlocks.size() - 1; i >= 0; --i) {
        const ThinkingBlockRef &entry = m_thinkingBlocks.at(i);
        applyThinkingState(entry.block, entry.browser, entry.toggle, true);
    }

    for (int i = m_toolCallOrder.size() - 1; i >= 0; --i) {
        if (m_toolCallOrder.at(i).isNull()) {
            m_toolCallOrder.removeAt(i);
        }
    }
    int toolBudget = expandAll ? m_toolCallOrder.size() : keep;
    for (int i = m_toolCallOrder.size() - 1; i >= 0; --i) {
        ToolCallWidget *widget = m_toolCallOrder.at(i);
        if (!widget) {
            continue;
        }
        if (m_toolCardsOverride != ToolCardsOverride::Auto) {
            // The user asked for all of them, or none of them. This wins over
            // the budget and over the "an edit opens itself" rule, because a
            // single stubborn card is exactly what someone pressing "collapse
            // all" is trying to get rid of.
            widget->setExpanded(m_toolCardsOverride == ToolCardsOverride::ExpandAll);
            continue;
        }
        if (widget->isFileEditTool() || widget->isRunning()) {
            widget->setExpanded(true);
            continue;
        }
        if (expandAll || toolBudget > 0) {
            widget->setExpanded(true);
            if (!expandAll) {
                --toolBudget;
            }
        } else {
            widget->setExpanded(false);
        }
    }
    pruneOldTranscriptCards();
}

void ChatWidget::pruneOldTranscriptCards()
{
    if (m_transcriptVirtualizer && m_transcriptVirtualizer->isActive()) {
        return;
    }
    // Every tool card owns a QTextBrowser and its document. A long session
    // could otherwise retain thousands of them, so the oldest finished cards
    // are dropped from the live widget tree once a retention cap is passed.
    // The caps are both a card count and an approximate content size: a
    // handful of 80 KB command outputs costs more memory than a hundred short
    // reads, and the count alone cannot see that. The session still has the
    // history and rebuilds it on reload.
    constexpr int kMaxRetainedToolCards = 400;
    // Same correction as the reasoning blocks: the cap is a byte budget, and a
    // card's document costs more per retained character than one.
    constexpr double kMaxRetainedToolBytes = 64.0 * 1024 * 1024;
    constexpr qsizetype kMaxRetainedToolChars =
        RetainedCost::richCharsForBudget(kMaxRetainedToolBytes);
    qsizetype toolChars = 0;
    for (ToolCallWidget *widget : std::as_const(m_toolCallOrder)) {
        if (widget) {
            toolChars += widget->retainedChars();
        }
    }
    for (int i = 0; i < m_toolCallOrder.size()
         && (m_toolCallOrder.size() > kMaxRetainedToolCards || toolChars > kMaxRetainedToolChars);) {
        ToolCallWidget *widget = m_toolCallOrder.at(i);
        if (!widget || widget->isRunning()) {
            ++i;
            continue;
        }
        if (m_pinnedViewportWidget == widget) {
            m_pinnedViewportWidget = nullptr;
        }
        toolChars -= widget->retainedChars();
        m_toolCallWidgets.remove(widget->toolCallId());
        m_toolCallOrder.removeAt(i);
        m_focusedToolCardIndex = -1;
        widget->hide();
        widget->setParent(nullptr);
        widget->deleteLater();
    }

    // Text turns are lighter than tool cards but still unbounded. Keep the
    // recent user/assistant cards and let the session restore the rest. This
    // must run even when the tool-card count is under its cap: a chat that
    // never calls a tool would otherwise keep every message card forever.
    if (!m_transcriptLayout) {
        return;
    }
    constexpr int kMaxRetainedTextCards = 300;
    constexpr qsizetype kMaxRetainedTextChars = 4 * 1024 * 1024;
    // The rendered body is the memory-heavy part of a text card. Count the
    // browsers rather than only the card count, so a few very long answers are
    // bounded like many short ones.
    const auto bodyChars = [](QWidget *widget) {
        qsizetype chars = 0;
        for (const QTextBrowser *browser : widget->findChildren<QTextBrowser *>()) {
            chars += browser->document()->characterCount();
        }
        return chars;
    };
    int textCards = 0;
    qsizetype textChars = 0;
    for (int i = 0; i < m_transcriptLayout->count(); ++i) {
        QWidget *widget = m_transcriptLayout->itemAt(i) ? m_transcriptLayout->itemAt(i)->widget() : nullptr;
        if (widget && (widget->objectName() == u"userCard"_s || widget->objectName() == u"assistantCard"_s)) {
            ++textCards;
            textChars += bodyChars(widget);
        }
    }
    for (int i = 0; i < m_transcriptLayout->count()
         && (textCards > kMaxRetainedTextCards || textChars > kMaxRetainedTextChars);) {
        QLayoutItem *item = m_transcriptLayout->itemAt(i);
        QWidget *widget = item ? item->widget() : nullptr;
        if (!widget || (widget->objectName() != u"userCard"_s && widget->objectName() != u"assistantCard"_s)
            || widget == m_activeAssistantWidget || widget == m_pinnedViewportWidget) {
            ++i;
            continue;
        }
        --textCards;
        textChars -= bodyChars(widget);
        m_transcriptLayout->takeAt(i);
        widget->hide();
        widget->setParent(nullptr);
        widget->deleteLater();
        delete item;
    }
}

void ChatWidget::setAllToolCardsExpanded(bool expanded)
{
    m_toolCardsOverride = expanded ? ToolCardsOverride::ExpandAll : ToolCardsOverride::CollapseAll;
    applyTranscriptCollapse();
}

bool ChatWidget::allToolCardsExpanded() const
{
    if (m_toolCardsOverride == ToolCardsOverride::ExpandAll) {
        return true;
    }
    if (m_toolCardsOverride == ToolCardsOverride::CollapseAll) {
        return false;
    }
    // No override in force: the budget answers, and a budget of zero or less
    // means "everything" in this codebase.
    return m_settings.maxExpandedToolCards <= 0;
}

void ChatWidget::toggleAllToolCards()
{
    setAllToolCardsExpanded(!allToolCardsExpanded());
}

int ChatWidget::focusedToolCardIndex() const
{
    return m_focusedToolCardIndex;
}

void ChatWidget::togglePlanMode()
{
    m_settings.planMode = !m_settings.planMode;
    m_agent.setSettings(m_settings);
    Q_EMIT settingsChanged(m_settings);
    refreshModeButton();
    // Plan mode is invisible until the next turn starts, so the strip has to
    // say what just happened or the shortcut looks like a no-op.
    if (m_turnStatus) {
        m_turnStatus->flash(m_settings.planMode ? i18n("Plan mode on: read-only turn") : i18n("Plan mode off"),
                            false);
    }
}

bool ChatWidget::cycleModel(int delta)
{
    if (delta == 0) {
        return false;
    }
    const QStringList models = pickerModelsFor(m_settings, m_settings.provider, m_modelCatalog.value(m_settings.provider));
    if (models.size() < 2) {
        if (m_turnStatus) {
            m_turnStatus->flash(i18n("No other model to switch to"), false);
        }
        return false;
    }
    // The configured model is the only safe "where am I" mark: the combo box
    // shows it, but its text is a display label that may differ from the id.
    const QString current = modelFor(m_settings);
    int index = models.indexOf(current);
    if (index < 0) {
        // Unknown model: treat it as just past the last entry so a forward
        // step lands on the first model rather than skipping one.
        index = delta > 0 ? -1 : 0;
    }
    const int next = (index + delta + models.size()) % models.size();
    selectModel(m_settings.provider, models.at(next));
    if (m_turnStatus) {
        m_turnStatus->flash(i18n("Model: %1", models.at(next)), false);
    }
    return true;
}

void ChatWidget::focusToolCard(int delta)
{
    const bool virtualized = m_transcriptVirtualizer && m_transcriptVirtualizer->isActive();
    QStringList keys;
    QHash<QString, QString> liveRoutes;
    if (virtualized) {
        keys = m_transcriptVirtualizer->toolAliases();
        int liveIndex = 0;
        for (const auto &card : m_toolCallOrder) {
            if (card && !m_transcriptVirtualizer->containsWidget(card)) {
                const QString alias = u"live:%1#%2"_s.arg(card->toolCallId()).arg(liveIndex++);
                keys.append(alias);
                liveRoutes.insert(alias, card->toolCallId());
            }
        }
    } else {
        for (int i = m_toolCallOrder.size() - 1; i >= 0; --i) {
            if (m_toolCallOrder.at(i).isNull()) {
                m_toolCallOrder.removeAt(i);
            }
        }
        for (const auto &card : m_toolCallOrder) {
            if (card) {
                keys.append(card->toolCallId());
            }
        }
    }
    const int count = keys.size();
    if (count == 0 || delta == 0) {
        return;
    }
    int index = m_focusedToolCardIndex;
    if (index < 0 || index >= count) {
        index = delta > 0 ? -1 : count;
    }
    index += delta;
    index = qBound(0, index, count - 1);
    m_focusedToolCardIndex = index;
    const QString key = keys.at(index);
    ToolCallWidget *card = nullptr;
    if (virtualized) {
        if (liveRoutes.contains(key)) {
            card = m_toolCallWidgets.value(liveRoutes.value(key));
        } else {
            QWidget *target = m_transcriptVirtualizer->ensureAliasVisible(key);
            card = qobject_cast<ToolCallWidget *>(target);
            if (!card) {
                const QString widgetKey = m_transcriptVirtualizer->toolWidgetKey(key);
                if (!widgetKey.isEmpty()) {
                    card = m_toolCallWidgets.value(widgetKey);
                }
            }
        }
    } else {
        card = m_toolCallWidgets.value(key);
    }
    if (!card) {
        return;
    }
    card->setExpanded(true);
    m_toolExpansionState.insert(card->toolCallId(), true);
    card->flashAttention();
    if (m_scrollArea) {
        m_scrollArea->ensureWidgetVisible(card, 24, 40);
    }
}

void ChatWidget::updateScrollButtonPosition()
{
    if (!m_scrollToBottomBtn || !m_scrollArea) {
        return;
    }
    const int btnW = m_scrollToBottomBtn->sizeHint().width() + 16;
    const int btnH = 28;
    const int x = (m_scrollArea->width() - btnW) / 2;
    const int y = m_scrollArea->height() - btnH - 12;
    m_scrollToBottomBtn->setGeometry(x, y, btnW, btnH);
    m_scrollToBottomBtn->raise();
}

void ChatWidget::animateScrollButtonShow()
{
    if (!m_scrollToBottomBtn) {
        return;
    }
    m_scrollToBottomBtn->show();
    updateScrollButtonPosition();
    m_scrollToBottomBtn->raise();

    auto *effect = qobject_cast<QGraphicsOpacityEffect *>(m_scrollToBottomBtn->graphicsEffect());
    if (!effect) {
        effect = new QGraphicsOpacityEffect(m_scrollToBottomBtn);
        m_scrollToBottomBtn->setGraphicsEffect(effect);
    }
    if (effect->opacity() >= 0.99) {
        return;
    }
    effect->setOpacity(0.0);

    auto *anim = new QPropertyAnimation(effect, "opacity", effect);
    anim->setDuration(150);
    anim->setStartValue(0.0);
    anim->setEndValue(1.0);
    anim->setEasingCurve(QEasingCurve::OutCubic);
    anim->start(QAbstractAnimation::DeleteWhenStopped);
}

void ChatWidget::animateScrollButtonHide()
{
    if (!m_scrollToBottomBtn || !m_scrollToBottomBtn->isVisible()) {
        return;
    }

    auto *effect = qobject_cast<QGraphicsOpacityEffect *>(m_scrollToBottomBtn->graphicsEffect());
    if (!effect) {
        m_scrollToBottomBtn->hide();
        return;
    }

    auto *anim = new QPropertyAnimation(effect, "opacity", effect);
    anim->setDuration(150);
    anim->setStartValue(effect->opacity());
    anim->setEndValue(0.0);
    anim->setEasingCurve(QEasingCurve::InCubic);
    QPointer<QPushButton> btn = m_scrollToBottomBtn;
    connect(anim, &QPropertyAnimation::finished, effect, [btn]() {
        if (btn) {
            btn->hide();
        }
    });
    anim->start(QAbstractAnimation::DeleteWhenStopped);
}

void ChatWidget::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    updateScrollButtonPosition();
    updateIndicatorsPosition();
    reflowTranscriptMedia();
    // The docked sub-agent cards are capped to a fraction of the panel, so the
    // cap follows the panel.
    applySubtaskHeightBudget();
}

void ChatWidget::setNetworkManager(QNetworkAccessManager *network)
{
    m_agent.setNetworkManager(network);
    if (m_voiceInput) {
        m_voiceInput->setNetworkManager(network);
    }
}

void ChatWidget::setCompletionWords(const QStringList &words)
{
    if (m_prompt) {
        m_prompt->setCompletionWords(words);
    }
}

QPushButton *ChatWidget::createCopyButton(const QString &textToCopy, QWidget *parent)
{
    auto *btn = new QPushButton(i18n("Copy"), parent);
    btn->setProperty("copyText", textToCopy);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setFixedHeight(22);
    const QString normalStyle = QStringLiteral(
        u"QPushButton {"
        u"  color: %1;"
        u"  background-color: transparent;"
        u"  border: 1px solid %2;"
        u"  border-radius: 4px;"
        u"  padding: 2px 8px;"
        u"  font-size: 11px;"
        u"}"
        u"QPushButton:hover {"
        u"  color: %3;"
        u"  background-color: %4;"
        u"  border-color: %5;"
        u"}")
        .arg(ChatTheme::textMuted(), ChatTheme::border(), ChatTheme::textPrimary(),
             ChatTheme::hoverBg(), ChatTheme::borderStrong());
    btn->setStyleSheet(normalStyle);

    connect(btn, &QPushButton::clicked, this, [btn, normalStyle, this]() {
        QString text = btn->property("copyText").toString();
        if (text.isEmpty()) {
            text = m_streamText;
        }
        if (QClipboard *clipboard = QGuiApplication::clipboard()) {
            clipboard->setText(text);
        }
        btn->setText(i18n("✓ Copied"));
        btn->setStyleSheet(
            QStringLiteral(
                u"QPushButton {"
                u"  color: %1;"
                u"  background-color: %2;"
                u"  border: 1px solid %1;"
                u"  border-radius: 4px;"
                u"  padding: 2px 8px;"
                u"  font-size: 11px;"
                u"}")
            .arg(ChatTheme::success(), ChatTheme::tinted(ChatTheme::success(), 0.10)));
        QTimer::singleShot(2000, btn, [btnWeak = QPointer<QPushButton>(btn), normalStyle]() {
            if (btnWeak) {
                btnWeak->setText(i18n("Copy"));
                btnWeak->setStyleSheet(normalStyle);
            }
        });
    });
    return btn;
}

QWidget *ChatWidget::createWelcomeWidget()
{
    auto *welcome = new QWidget(m_transcriptContainer);
    welcome->setObjectName(u"welcomeWidget"_s);
    // Tracked so a theme change can re-style the empty-state hero; a QPointer,
    // because the first user message deletes it.
    m_welcomeWidget = welcome;
    auto *wLayout = new QVBoxLayout(welcome);
    wLayout->setContentsMargins(16, 16, 16, 12);
    wLayout->setSpacing(8);
    wLayout->setAlignment(Qt::AlignHCenter | Qt::AlignTop);

    auto *wIcon = new QLabel(welcome);
    wIcon->setAlignment(Qt::AlignCenter);
    wIcon->setPixmap(QIcon::fromTheme(u"dialog-information"_s).pixmap(26, 26));
    wLayout->addWidget(wIcon);

    auto *wTitle = new QLabel(i18n("Kate AI Agent"), welcome);
    wTitle->setObjectName(u"welcomeTitle"_s);
    wTitle->setAlignment(Qt::AlignCenter);
    wTitle->setStyleSheet(QStringLiteral("QLabel { color: %1; font-size: 15px; font-weight: 600; }")
                              .arg(ChatTheme::textPrimary()));
    wLayout->addWidget(wTitle);

    auto *wSub = new QLabel(i18n("Ask questions, edit code, and explore your workspace."), welcome);
    wSub->setObjectName(u"welcomeSubtitle"_s);
    wSub->setAlignment(Qt::AlignCenter);
    wSub->setStyleSheet(QStringLiteral("QLabel { color: %1; font-size: 12px; margin-bottom: 8px; }")
                            .arg(ChatTheme::textMuted()));
    wLayout->addWidget(wSub);

    // Starter suggestion chips
    auto *chipsLayout = new QVBoxLayout;
    chipsLayout->setSpacing(6);

    // Suggestion chips. Deliberately unadorned: the wording is the affordance, and
    // a row of coloured pictograms competed with the transcript below it.
    const struct Suggestion {
        QString title;
        QString prompt;
    } suggestions[] = {
        {i18n("Explain active file"), i18n("Explain the active file and its architecture.")},
        {i18n("Find bugs & edge cases"), i18n("Inspect the current code for bugs, edge cases, and potential improvements.")},
        {i18n("Generate tests"), i18n("Write comprehensive unit tests for the code in this file.")}
    };

    for (const auto &s : suggestions) {
        auto *btn = new QPushButton(s.title, welcome);
        btn->setObjectName(u"welcomeChip"_s);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setStyleSheet(welcomeChipStyle());
        connect(btn, &QPushButton::clicked, this, [this, prompt = s.prompt]() {
            ask(prompt);
        });
        chipsLayout->addWidget(btn);
    }

    wLayout->addLayout(chipsLayout);
    welcome->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    return welcome;
}

// The live "Thinking" / "Working" indicators. They float over the transcript's
// very bottom left corner -- bare, small text on the panel rather than boxed
// pills in the flow, so they read as a corner tick instead of a card and never
// push the conversation around.
QWidget *ChatWidget::createIndicatorsRow()
{
    auto *row = new QWidget(m_scrollArea);
    row->setObjectName(u"indicatorsContainer"_s);
    // An overlay, not a transcript row: clicks pass through to whatever sits
    // underneath it.
    row->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);

    m_thinkingIndicator = new QLabel(thinkingPillText(progressiveDots(0)), row);
    m_thinkingIndicator->setObjectName(u"thinkingIndicator"_s);
    m_thinkingIndicator->setTextFormat(Qt::RichText);
    m_thinkingIndicator->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_thinkingIndicator->setStyleSheet(ChatTheme::thinkingPill());
    m_thinkingIndicator->hide();
    layout->addWidget(m_thinkingIndicator, 0, Qt::AlignLeft | Qt::AlignVCenter);

    m_workingLabelBase = i18n("Working");
    m_workingIndicator = new QLabel(indicatorText(QChar(0x26A1), m_workingLabelBase, progressiveDots(0)), row);
    m_workingIndicator->setObjectName(u"workingIndicator"_s);
    m_workingIndicator->setTextFormat(Qt::RichText);
    m_workingIndicator->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_workingIndicator->setStyleSheet(ChatTheme::workingPill());
    m_workingIndicator->hide();
    layout->addWidget(m_workingIndicator, 0, Qt::AlignLeft | Qt::AlignVCenter);

    layout->addStretch();
    row->hide();
    return row;
}

// Pins the indicator strip to the transcript's bottom left corner, flush with
// the bottom edge so it sits on top of the panel's bottom border.
void ChatWidget::updateIndicatorsPosition()
{
    if (!m_indicatorsRow || !m_scrollArea) {
        return;
    }
    const QSize hint = m_indicatorsRow->sizeHint();
    const int w = hint.width();
    const int h = hint.height();
    m_indicatorsRow->setGeometry(0, m_scrollArea->height() - h, w, h);
    m_indicatorsRow->raise();
}

// The strip shows when either indicator does, and follows the panel when it
// is resized. The children are asked with isHidden() rather than isVisible():
// while the strip itself is hidden, a freshly shown child still reports
// isVisible() == false, and the strip would never turn back on.
void ChatWidget::syncIndicatorsOverlay()
{
    if (!m_indicatorsRow) {
        return;
    }
    const bool anyVisible = (m_thinkingIndicator && !m_thinkingIndicator->isHidden())
        || (m_workingIndicator && !m_workingIndicator->isHidden());
    m_indicatorsRow->setVisible(anyVisible);
    if (anyVisible) {
        updateIndicatorsPosition();
    }
}

int ChatWidget::transcriptInsertIndex() const
{
    if (m_transcriptVirtualizer && m_transcriptVirtualizer->isActive()) {
        return m_transcriptVirtualizer->appendIndex();
    }
    if (!m_transcriptLayout) {
        return 0;
    }
    // Messages grow downward: before the trailing stretch (slack below the
    // conversation). The live indicators float over the scroll area, not in
    // the flow, so nothing else has to be stepped around.
    int spacerIndex = -1;
    for (int i = 0; i < m_transcriptLayout->count(); ++i) {
        QLayoutItem *item = m_transcriptLayout->itemAt(i);
        if (item && item->spacerItem() && spacerIndex < 0) {
            spacerIndex = i;
        }
    }
    return transcriptInsertIndexFor(TranscriptAnchor::Top, spacerIndex, -1,
                                    m_transcriptLayout->count());
}

void ChatWidget::releaseVirtualTranscriptWidget(QWidget *widget)
{
    if (!widget) {
        return;
    }
    if (auto *card = qobject_cast<ToolCallWidget *>(widget)) {
        constexpr int kMaxToolExpansionEntries = 2048;
        if (m_toolExpansionState.size() >= kMaxToolExpansionEntries
            && !m_toolExpansionState.contains(card->toolCallId())) {
            m_toolExpansionState.erase(m_toolExpansionState.begin());
        }
        m_toolExpansionState.insert(card->toolCallId(), card->isExpanded());
        if (m_toolCallWidgets.value(card->toolCallId()) == card) {
            m_toolCallWidgets.remove(card->toolCallId());
        }
        m_toolCallOrder.removeAll(card);
        if (m_pinnedViewportWidget == card) {
            m_pinnedViewportWidget = nullptr;
        }
    } else if (auto *card = qobject_cast<SubtaskWidget *>(widget)) {
        if (m_subtaskWidgets.value(card->taskId()) == card) {
            m_subtaskWidgets.remove(card->taskId());
        }
        m_subtaskOrder.removeAll(card);
        for (auto it = m_subtaskAnchors.begin(); it != m_subtaskAnchors.end();) {
            if (it.value() == card) {
                it = m_subtaskAnchors.erase(it);
            } else {
                ++it;
            }
        }
    } else if (auto *card = qobject_cast<SuggestionWidget *>(widget)) {
        if (m_suggestionWidgets.value(card->suggestionId()) == card) {
            m_suggestionWidgets.remove(card->suggestionId());
        }
        m_suggestionOrder.removeAll(card);
    } else if (auto *card = qobject_cast<QuestionWidget *>(widget)) {
        if (m_questionWidgets.value(card->questionCallId()) == card) {
            m_questionWidgets.remove(card->questionCallId());
        }
        m_questionOrder.removeAll(card);
    }
    for (int i = m_thinkingBlocks.size() - 1; i >= 0; --i) {
        const ThinkingBlockRef &ref = m_thinkingBlocks.at(i);
        if (ref.block == widget || (ref.block && widget->isAncestorOf(ref.block))) {
            m_thinkingBlocks.removeAt(i);
        }
    }
    if (m_welcomeWidget == widget) {
        m_welcomeWidget = nullptr;
    }
}

void ChatWidget::appendTranscriptWidget(QWidget *widget)
{
    if (!m_transcriptLayout || !widget) {
        return;
    }
    if (m_transcriptVirtualizer && m_transcriptVirtualizer->isMaterializing()) {
        m_transcriptVirtualizer->appendToCurrent(widget);
        return;
    }
    if (m_transcriptVirtualizer && m_transcriptVirtualizer->isActive()) {
        m_transcriptLayout->insertWidget(m_transcriptVirtualizer->appendIndex(), widget);
        return;
    }
    m_transcriptLayout->insertWidget(transcriptInsertIndex(), widget);
    // A restored conversation can hold thousands of cards. Waiting for the
    // end of rebuildTranscript() to prune would build every one of them first
    // and make the restore peak, not the steady state, the memory high-water
    // mark. Trim in batches as the transcript grows.
    //
    // Prune only every `kPruneBatch` cards, not on every append: the check
    // walks every retained card, so running it above the threshold on each
    // insert made a long restore quadratic. The caps still bound memory; this
    // only delays the next check by at most one batch.
    constexpr int kPruneThreshold = 512;
    constexpr int kPruneBatch = 128;
    if (m_transcriptLayout->count() >= m_nextTranscriptPrune) {
        pruneOldTranscriptCards();
        m_nextTranscriptPrune = qMax(kPruneThreshold,
                                     m_transcriptLayout->count() + kPruneBatch);
    }
}

void ChatWidget::addIntentWidget(QWidget *widget)
{
    if (!m_intentDockLayout || !widget) {
        return;
    }
    // Sub-agents share one slot in the dock: a tab strip over the single card
    // that is on show. They used to stack, and a handful of delegations pushed
    // the composer off the screen.
    if (auto *card = qobject_cast<SubtaskWidget *>(widget); card && m_subtaskDock) {
        if (m_intentDockLayout->indexOf(m_subtaskDock) < 0) {
            // Appended like any other dock widget, so the newest thing to need
            // the user stays nearest the input.
            m_intentDockLayout->addWidget(m_subtaskDock);
        }
        m_subtaskDock->addCard(card);
        applySubtaskHeightBudget();
        updateIntentDockVisibility();
        return;
    }
    m_intentDockLayout->addWidget(widget);
    updateIntentDockVisibility();
}

void ChatWidget::moveToIntentDock(QWidget *widget, int index)
{
    if (!m_intentDockLayout || !widget) {
        return;
    }
    // insertWidget() reparents, so the widget keeps its identity, styling and
    // signal connections; only its position changes.
    if (index < 0 || index > m_intentDockLayout->count()) {
        index = m_intentDockLayout->count();
    }
    m_intentDockLayout->insertWidget(index, widget);
    widget->show();
    updateIntentDockVisibility();
}

QWidget *ChatWidget::lastTranscriptContentWidget() const
{
    if (m_transcriptVirtualizer && m_transcriptVirtualizer->isActive()) {
        return m_transcriptVirtualizer->lastWidget();
    }
    if (!m_transcriptLayout) {
        return nullptr;
    }
    const int growth = transcriptInsertIndex();
    for (int i = growth - 1; i >= 0; --i) {
        QLayoutItem *item = m_transcriptLayout->itemAt(i);
        if (item && item->widget()) {
            return item->widget();
        }
    }
    return nullptr;
}

void ChatWidget::retireIntentWidget(QWidget *widget, QWidget *anchor)
{
    if (!widget) {
        return;
    }
    if (auto *card = qobject_cast<SubtaskWidget *>(widget)) {
        // Back out of the tab strip, and back to full height: as a transcript
        // card it may be as tall as its own content again.
        if (m_subtaskDock) {
            m_subtaskDock->removeCard(card);
        }
        card->setHeightBudget(0);
    }
    if (m_intentDockLayout) {
        m_intentDockLayout->removeWidget(widget);
    }
    // Back into the transcript, reparented as a normal message so the finished
    // result stays part of the thread. A card that began earlier in the turn
    // belongs where it began: retiring at the growth point would drop it
    // below everything that happened after it, and the transcript would read
    // in the wrong time order -- most visibly when Stop retires every running
    // sub-agent at once. The anchor is the transcript's last card when the
    // operation started; when it is gone (cleared, rebuilt) the growth point
    // is the only sensible position left.
    if (anchor && m_transcriptLayout && m_transcriptLayout->indexOf(anchor) >= 0) {
        m_transcriptLayout->insertWidget(m_transcriptLayout->indexOf(anchor) + 1, widget);
    } else {
        appendTranscriptWidget(widget);
    }
    // insertWidget() reparents, and reparenting hides: a card that was docked
    // while the dock itself was on its way out would otherwise land in the
    // transcript flagged hidden and never paint there. It is part of the
    // thread now, so show it explicitly.
    widget->show();
    updateIntentDockVisibility();
}

void ChatWidget::applySubtaskHeightBudget()
{
    if (!m_subtaskDock) {
        return;
    }
    // The docked card shares a strip with approvals and sits over the input, so
    // it may not grow like a transcript card. Give it a third of the panel (at
    // least 220px when the panel is tall enough, capped at half the panel) so
    // both the task blurb and the live activity log stay readable inside it.
    const int panelHeight = height();
    const int budget = panelHeight > 0
        ? qMin(qMax(120, panelHeight / 2), qMax(220, panelHeight / 3))
        : 0;
    m_subtaskDock->setHeightBudget(budget);
}

void ChatWidget::updateIntentDockVisibility()
{
    if (!m_intentDock || !m_intentDockLayout) {
        return;
    }
    // Driven by whether anything is actually on screen, not by whether the
    // layout is merely non-empty: a resolved approval hides its row but leaves
    // it parented here.
    //
    // isHidden() rather than isVisible(): a child of a hidden dock reports
    // isVisible() == false, so testing visibility here would mean the dock could
    // never bring itself back.
    for (int i = 0; i < m_intentDockLayout->count(); ++i) {
        QLayoutItem *item = m_intentDockLayout->itemAt(i);
        if (item && item->widget() && !item->widget()->isHidden()) {
            m_intentDock->show();
            return;
        }
    }
    m_intentDock->hide();
}

void ChatWidget::clearIntentDock()
{
    if (!m_intentDockLayout) {
        return;
    }
    while (QLayoutItem *item = m_intentDockLayout->takeAt(0)) {
        if (QWidget *widget = item->widget()) {
            // An approval row was reparented into the dock, so it is no longer
            // a child of its tool card. Null the owner's pointer first, or the
            // card keeps a dangling m_approvalRow after this delete.
            for (auto *card : std::as_const(m_toolCallWidgets)) {
                if (card && card->approvalRow() == widget) {
                    card->detachApprovalRow();
                    break;
                }
            }
            if (widget == m_subtaskDock) {
                // The host outlives the conversation: the cards inside it are
                // owned by m_subtaskWidgets and swept by the caller just below,
                // so drop them from the strip without deleting anything and
                // leave the (now empty) host out of the dock until a sub-agent
                // starts again.
                m_subtaskDock->clearCards();
            } else {
                delete widget;
            }
        }
        delete item;
    }
    updateIntentDockVisibility();
}

void ChatWidget::showWorkspaceNotice(const QString &workspace)
{
    if (!m_workspaceBanner) {
        return;
    }
    const QString path = QDir::toNativeSeparators(workspace.trimmed());
    if (path.isEmpty()) {
        return;
    }
    m_workspaceBanner->setText(
        i18n("Workspace switched to <b>%1</b>. Kate AI now works in this folder — "
             "agent context, checkpoints, MCP servers and completions follow it.", path));
    applyWorkspaceBannerStyle();
    m_workspaceBanner->show();
    m_workspaceBanner->raise();
    // The same quiet fade as the info bar's transient notices: it announces
    // the switch, it does not camp on the composer. A later notice replaces
    // the text, and only the matching text is hidden by an older timer.
    QTimer::singleShot(12000, this, [thisWeak = QPointer<ChatWidget>(this), path]() {
        if (thisWeak && thisWeak->m_workspaceBanner && thisWeak->m_workspaceBanner->text().contains(path)) {
            thisWeak->m_workspaceBanner->hide();
        }
    });
}

void ChatWidget::applyWorkspaceBannerStyle()
{
    if (!m_workspaceBanner) {
        return;
    }
    // Informational, not a warning: the accent colour reads as "state
    // changed", while the info bar's warning tint stays reserved for
    // retries and errors.
    const QString colour = ChatTheme::accent();
    m_workspaceBanner->setStyleSheet(
        QStringLiteral("QLabel { color: %1; font-size: 12px; font-weight: 600; padding: 8px 12px;"
                       " background-color: %2; border: 1px solid %3; border-radius: 8px; }")
            .arg(colour, ChatTheme::tinted(colour, 0.10), ChatTheme::tinted(colour, 0.35)));
}

void ChatWidget::showContextReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Context"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.contextReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showUsageReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Usage"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.usageReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showPromptReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Prompt"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.promptReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showMemoryReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Memory"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.memoryReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showToolsReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Tools"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.toolsReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showSkillsReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Skills"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.skillsReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showInspector()
{
    if (!m_agent.harnessFlags().inspector) {
        showInfoMessage(i18n("The harness inspector is disabled (flag 'inspector')."), true);
        return;
    }
    if (!m_inspector) {
        m_inspector = new InspectorPanel(&m_agent, this);
    }
    m_inspector->refresh();
    m_inspector->show();
    m_inspector->raise();
    m_inspector->activateWindow();
}

void ChatWidget::showVerificationReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Verification"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.verificationReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showPolicyReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Policy"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.policyReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showHooksReport()
{
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Hooks"));
    box.setIcon(QMessageBox::Information);
    box.setTextFormat(Qt::PlainText);
    box.setText(m_agent.hooksReport());
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showTraceReport()
{
    const QString conversation = m_agent.conversationId();
    const QString fileName = conversation.isEmpty()
        ? u"kateai-trace.jsonl"_s
        : u"kateai-trace-%1.jsonl"_s.arg(conversation);
    const QString path = QDir(QDir::tempPath()).filePath(fileName);
    const QString spanName = conversation.isEmpty()
        ? u"kateai-spans.jsonl"_s
        : u"kateai-spans-%1.jsonl"_s.arg(conversation);
    const QString spanPath = QDir(QDir::tempPath()).filePath(spanName);
    QString error;
    const bool ok = m_agent.exportTrace(path, &error);
    QString spanError;
    const bool spansOk = m_agent.exportTelemetry(spanPath, &spanError);
    QMessageBox box(this);
    box.setWindowTitle(i18n("Kate AI Trace"));
    box.setIcon(ok ? QMessageBox::Information : QMessageBox::Warning);
    box.setTextFormat(Qt::PlainText);
    QString text = ok ? i18n("Exported the harness event log to:\n%1", path)
                      : i18n("Could not export the trace:\n%1", error);
    text += spansOk ? i18n("\n\nExported the span trace to:\n%1", spanPath)
                    : i18n("\n\nCould not export the span trace:\n%1", spanError);
    box.setText(text);
    box.setStandardButtons(QMessageBox::Close);
    box.exec();
}

void ChatWidget::showInfoMessage(const QString &message, bool isError){
    if (!m_infoBar) {
        return;
    }
    m_infoBarMessage = message;
    m_infoBarIsError = isError;
    applyInfoBarStyle();
    m_infoBar->setText(message);
    m_infoBar->show();

    // Auto-hide after 10 seconds for retries, keep errors visible until dismissed
    if (!isError) {
        QTimer::singleShot(10000, this, [thisWeak = QPointer<ChatWidget>(this), message]() {
            if (thisWeak && thisWeak->m_infoBar && thisWeak->m_infoBar->text() == message) {
                thisWeak->m_infoBar->hide();
                thisWeak->m_infoBarMessage.clear();
            }
        });
    }
}

void ChatWidget::applyInfoBarStyle()
{
    if (!m_infoBar) {
        return;
    }
    if (!m_infoBarMessage.isEmpty()) {
        // Errors read in the theme's danger colour, transient notices (retries,
        // checkpoint confirmations) in its warning colour. The bar sits on the
        // window chrome, so the message carries its own tinted surface -- plain
        // coloured text would lose contrast on a window colour whose lightness
        // differs from the chat palette's.
        const QString colour = m_infoBarIsError ? ChatTheme::danger() : ChatTheme::warning();
        m_infoBar->setStyleSheet(
            QStringLiteral("QLabel { color: %1; font-size: 12px; font-weight: bold; padding: 8px 12px;"
                           " background-color: %2; border: 1px solid %3; border-radius: 8px; }")
                .arg(colour, ChatTheme::tinted(colour, 0.10), ChatTheme::tinted(colour, 0.35)));
    } else {
        m_infoBar->setStyleSheet(ChatTheme::infoBar());
    }
}

void ChatWidget::applyTheme()
{
    restylePanel();
    if (m_agent.isBusy()) {
        // Rebuilding mid-turn would tear down the live stream and the docked
        // approval/question cards. Restyle what is on screen now; the finished
        // messages are repainted once the turn ends.
        m_themeRefreshPending = true;
        return;
    }
    m_themeRefreshPending = false;
    // Message bodies bake the palette into their documents at render time, so
    // the only way to repaint them is to rebuild the transcript from the
    // agent's message list.
    rebuildTranscript();
}

void ChatWidget::restylePanel()
{
    // The panel root paints the theme's backdrop: the chat UI follows the
    // theme instead of showing the window's default background between the
    // chrome widgets. Scoped to the root's ID selector — a bare QWidget
    // selector would cascade the panel background onto every descendant,
    // including the transparent containers inside cards.
    setAttribute(Qt::WA_StyledBackground, true);
    setStyleSheet(QStringLiteral("#chatWidget { background-color: %1; color: %2; }")
                      .arg(ChatTheme::panelBg(), ChatTheme::textPrimary()));

    if (m_toolbar) {
        m_toolbar->setStyleSheet(ChatTheme::headerBar());
    }
    if (m_threadTitle) {
        m_threadTitle->setStyleSheet(ChatTheme::headerTitle());
    }
    for (auto *chip : {m_modelSelector, m_modeButton, m_permissionButton}) {
        if (chip) {
            chip->setStyleSheet(ChatTheme::chipButton());
        }
    }
    // The header bar's icon buttons sit on window chrome, so they use the
    // window-chrome colours, which follow the editor theme in inherit mode.
    // The agent-team button is excluded: it owns a state-dependent style
    // (it flashes while sub-agents run), which updateTeamButton() re-applies.
    for (auto *btn : {m_mcpButton, m_checkpointButton, m_historyButton, m_newChat, m_configure}) {
        if (btn) {
            btn->setStyleSheet(ChatTheme::headerIconButton());
        }
    }
    if (m_teamButton) {
        updateTeamButton();
    }
    if (m_scrollArea) {
        m_scrollArea->setStyleSheet(ChatTheme::scrollArea());
    }
    if (m_transcriptContainer) {
        m_transcriptContainer->setStyleSheet(ChatTheme::transcript());
    }
    if (m_scrollToBottomBtn) {
        m_scrollToBottomBtn->setStyleSheet(ChatTheme::jumpToLatest());
    }
    if (m_intentDock) {
        m_intentDock->setStyleSheet(ChatTheme::intentDock());
    }
    if (m_composerContainer) {
        // The strip around the input is window chrome: it carries the
        // window-chrome colours, while the input card inside it carries the
        // chat palette surfaces.
        m_composerContainer->setStyleSheet(
            QStringLiteral("QWidget#composerContainer { background-color: %1; border-top: 1px solid %2; }")
                .arg(ChatTheme::windowBg(), ChatTheme::windowBorder()));
    }
    applyInfoBarStyle();
    applyWorkspaceBannerStyle();
    if (m_composerCard) {
        m_composerCard->setStyleSheet(ChatTheme::composerCard());
    }
    if (m_prompt) {
        m_prompt->setStyleSheet(ChatTheme::promptInput());
        m_prompt->applyTheme();
    }
    if (m_permissionBar) {
        m_permissionBar->applyStyle();
    }
    if (m_editTracker) {
        m_editTracker->applyStyle();
    }
    if (m_turnStatus) {
        m_turnStatus->applyStyle();
    }
    if (m_thinkingIndicator) {
        // Respect the pulse phase: the tick timer swaps between the bright and
        // dim sheets, so applying the theme mid-pulse should not reset to bright.
        m_thinkingIndicator->setStyleSheet(m_indicatorTick % 2 == 0 ? ChatTheme::thinkingPill() : ChatTheme::thinkingPillDim());
    }
    if (m_workingIndicator) {
        m_workingIndicator->setStyleSheet(m_indicatorTick % 2 == 1 ? ChatTheme::workingPill() : ChatTheme::workingPillDim());
    }
    if (m_tokenCount) {
        // updateTokenDisplay() re-derives the pill from the current usage; when
        // the pill is not up yet, keep the quiet label style.
        if (m_tokenCount->isVisible()) {
            updateTokenDisplay();
        } else {
            m_tokenCount->setStyleSheet(ChatTheme::tokenLabel());
        }
    }
    // State-driven controls derive their stylesheet from the palette.
    updateThinkingButtonStyle();
    updateSendButtonState();
    updateReasoningEffortButton();

    restyleWelcomeWidget();
    restyleLiveCards();

    // The in-flight answer re-renders on the next chunk with the new palette;
    // re-render it now so a theme change is visible even while the model is
    // thinking between chunks.
    if (m_isStreaming && m_activeAssistantBrowser && !m_streamText.isEmpty()) {
        setMarkdownContent(m_activeAssistantBrowser, closedMarkdown(m_streamText), ChatTheme::messageCss());
    }

    // Re-polish so the new stylesheets take effect immediately.
    style()->unpolish(this);
    style()->polish(this);
    update();
}

void ChatWidget::restyleWelcomeWidget()
{
    if (!m_welcomeWidget) {
        return;
    }
    if (auto *title = m_welcomeWidget->findChild<QLabel *>(u"welcomeTitle"_s)) {
        title->setStyleSheet(QStringLiteral("QLabel { color: %1; font-size: 15px; font-weight: 600; }")
                                 .arg(ChatTheme::textPrimary()));
    }
    if (auto *sub = m_welcomeWidget->findChild<QLabel *>(u"welcomeSubtitle"_s)) {
        sub->setStyleSheet(QStringLiteral("QLabel { color: %1; font-size: 12px; margin-bottom: 8px; }")
                               .arg(ChatTheme::textMuted()));
    }
    for (auto *chip : m_welcomeWidget->findChildren<QPushButton *>(u"welcomeChip"_s)) {
        chip->setStyleSheet(welcomeChipStyle());
    }
}

void ChatWidget::restyleLiveCards()
{
    // Cards already in the transcript or the intent dock re-derive their
    // stylesheets in place.
    for (auto *card : m_toolCallWidgets) {
        if (card) {
            card->applyStyle();
        }
    }
    for (const auto &card : m_subtaskOrder) {
        if (card) {
            card->applyStyle();
        }
    }
    if (m_subtaskDock) {
        m_subtaskDock->applyStyle();
    }
    for (auto *card : m_suggestionOrder) {
        if (card) {
            card->applyStyle();
        }
    }
    for (const auto &card : m_questionOrder) {
        if (card) {
            card->applyStyle();
        }
    }
    // Thinking blocks: the disclosure toggle and the browser chrome are plain
    // widgets; the document CSS re-renders with the next pacer tick for the
    // live block.
    for (const auto &ref : m_thinkingBlocks) {
        if (ref.toggle) {
            ref.toggle->setStyleSheet(ChatTheme::toggleLink());
        }
        if (ref.browser) {
            ref.browser->setStyleSheet(
                QStringLiteral("QTextBrowser { background: transparent; color: %1; border: none;"
                               " font-size: 12px; padding: 6px 8px; }")
                    .arg(ChatTheme::textPrimary()));
            QPalette pal = ref.browser->palette();
            pal.setColor(QPalette::Text, QColor(ChatTheme::textPrimary()));
            pal.setColor(QPalette::Base, Qt::transparent);
            ref.browser->setPalette(pal);
        }
    }
    // The live assistant turn's chrome.
    if (m_activeAssistantWidget) {
        m_activeAssistantWidget->setStyleSheet(ChatTheme::assistantCard());
    }
    if (m_activeAssistantPulse) {
        m_activeAssistantPulse->setStyleSheet(QStringLiteral("QLabel { color: %1; font-size: 9px; padding-left: 4px; }")
                                                  .arg(ChatTheme::accent()));
    }
    if (m_activeAssistantBrowser) {
        m_activeAssistantBrowser->setStyleSheet(
            QStringLiteral("background: transparent; color: %1; border: none; padding: 0px;").arg(ChatTheme::textPrimary()));
    }
    if (m_todoWidget) {
        m_todoWidget->applyStyle();
    }
}

void ChatWidget::setSettings(const Settings &settings)
{
    // A theme change repaints the panel; everything else only reconfigures.
    // Comparing the theme fields (rather than repainting on every settings
    // change) keeps UI-driven settings emissions -- thinking toggle, mode
    // switch -- from rebuilding the transcript under the user.
    const bool themeChanged = settings.themeSource != m_settings.themeSource
        || settings.themePreset != m_settings.themePreset
        || settings.themeOverrides != m_settings.themeOverrides;

    // The "/" hint belongs to the ACP composer. It is shown as soon as an ACP
    // agent is selected, not only after a live session advertised its command
    // list: a restored conversation starts with no process running, and the
    // hint would otherwise be missing until the first turn finished.
    const bool acpCommands = usesAcpNative(settings);
    m_prompt->setSlashCommandHintEnabled(acpCommands);
    // Commands arrive with a live session, which a freshly opened window does
    // not have. Seed the composer from the agent's cached list so "/" opens the
    // real menu right away; a non-ACP provider must not keep offering the
    // outgoing agent's commands.
    if (!acpCommands) {
        m_prompt->setSlashCommands({});
        m_acpCommandsAgentId.clear();
    } else {
        const QList<PromptCommand> cached = cachedAcpCommands(settings, settings.acpAgentId);
        // An empty cache on an unchanged agent must not wipe a list the live
        // session just advertised; an agent switch still clears the old one.
        if (!cached.isEmpty() || m_acpCommandsAgentId != settings.acpAgentId) {
            m_prompt->setSlashCommands(cached);
            m_acpCommandsAgentId = settings.acpAgentId;
        }
    }

    Settings updated = settings;
    // Detect ACP agent configuration changes and invalidate the cached model list
    // so the next model picker opens a fresh fetch (Zed-style dynamic loading).
    if (usesAcpNative(updated) && usesAcpNative(m_settings)) {
        // Compare fields directly instead of XORing hashes to avoid collisions
        const bool agentChanged = m_settings.acpAgentId != updated.acpAgentId
            || m_settings.acpCommand != updated.acpCommand
            || m_settings.acpArgs != updated.acpArgs
            || m_settings.acpApiKeyEnv != updated.acpApiKeyEnv;
        if (agentChanged) {
            QJsonDocument doc = QJsonDocument::fromJson(updated.acpAgentModels.toUtf8());
            QJsonObject agentModels = doc.isObject() ? doc.object() : QJsonObject();
            agentModels.remove(updated.acpAgentId);
            updated.acpAgentModels = QString::fromUtf8(QJsonDocument(agentModels).toJson(QJsonDocument::Compact));
        }
    }

    // Any provider whose API key, endpoint URL, or OpenCode plan changed must
    // drop its cached catalogue and dynamic ModelProfiles entries so we refetch
    // models and live context windows from the new target.
    QSet<Provider> invalidatedProviders;
    for (Provider provider : {Provider::Grok, Provider::OpenAI, Provider::OpenRouter,
                              Provider::DeepSeek, Provider::OpenAICompatible,
                              Provider::ClaudeCompatible, Provider::Kilo,
                              Provider::OpenCode}) {
        Settings oldP = m_settings;
        oldP.provider = provider;
        Settings newP = updated;
        newP.provider = provider;
        const bool changed = apiKeyFor(oldP).trimmed() != apiKeyFor(newP).trimmed()
            || providerBaseUrl(oldP).trimmed() != providerBaseUrl(newP).trimmed()
            || (provider == Provider::OpenCode && m_settings.opencodePlan != updated.opencodePlan);
        if (changed) {
            m_modelCatalog.remove(provider);
            ModelProfiles::clearRegisteredModels(provider);
            invalidatedProviders.insert(provider);
        }
    }

    m_settings = updated;
    m_preferredProvider = updated.provider;

    const bool wasUpdatingCombos = m_updatingCombos;
    m_updatingCombos = true;
    const int permIndex = m_permission->findData(permissionModeId(updated.permissionMode));
    if (permIndex >= 0) {
        m_permission->setCurrentIndex(permIndex);
    }
    const int sandboxIndex = m_sandbox->findData(sandboxProfileId(updated.sandbox));
    if (sandboxIndex >= 0) {
        m_sandbox->setCurrentIndex(sandboxIndex);
    }
    const int modeIndex = m_mode->findData(updated.agentMode);
    if (modeIndex >= 0) {
        m_mode->setCurrentIndex(modeIndex);
    }
    refreshModeButton();
    refreshPermissionButton();
    m_thinking->setChecked(updated.thinkingMode);
    updateThinkingButtonStyle();
    updateReasoningEffortButton();
    m_updatingCombos = wasUpdatingCombos;

    // Propagate settings to agent
    m_agent.setSettings(updated);
    if (m_voiceInput) {
        m_voiceInput->setSettings(updated);
    }
    refreshProviders();
    updateModelSelectorLabel();
    updateTokenDisplay();
    updateReasoningEffortButton();
    updateMcpButton();

    if (themeChanged) {
        // The caller (KateAiView) has already run ChatTheme::loadTheme() with
        // these settings, so the palette globals hold the new theme.
        applyTheme();
    }

    for (Provider provider : {Provider::Grok, Provider::OpenAI, Provider::OpenRouter, Provider::DeepSeek, Provider::OpenAICompatible, Provider::ClaudeCompatible, Provider::Kilo, Provider::Acp, Provider::OpenCode}) {
        if (!providerSupportsModelListing(provider) || !providerIsSelectable(updated, provider)) {
            continue;
        }
        if (!m_modelCatalog.contains(provider)
            && (invalidatedProviders.contains(provider) || !m_agent.isFetchingModels(provider))) {
            m_agent.fetchModels(provider);
        }
    }
    if (!usesAcpNative(updated)
        && updated.provider != Provider::Acp
        && m_modelCatalog.contains(updated.provider)
        && !modelFor(updated).trimmed().isEmpty()
        && !ModelProfiles::hasRegisteredModels(updated.provider)) {
        m_agent.fetchModelMetadata(updated.provider, modelFor(updated));
    }
}

void ChatWidget::applyProviderToCombos()
{
    refreshModels();
    updateModelSelectorLabel();
    updateTokenDisplay();
}

void ChatWidget::refreshProviders()
{
    const bool wasUpdating = m_updatingCombos;
    m_updatingCombos = true;
    m_provider->clear();
    for (Provider provider : {Provider::Grok, Provider::OpenAI, Provider::OpenRouter, Provider::DeepSeek, Provider::OpenAICompatible, Provider::ClaudeCompatible, Provider::Kilo, Provider::Acp, Provider::OpenCode}) {
        // Only show provider if it has a valid API key configured
        Settings providerSettings = m_settings;
        providerSettings.provider = provider;
        if (providerIsSelectable(m_settings, provider)) {
            m_provider->addItem(providerLabel(provider), providerId(provider));
        }
    }
    int index = m_provider->findData(providerId(m_preferredProvider));
    if (index < 0) {
        index = m_provider->findData(providerId(m_settings.provider));
    }
    if (index >= 0) {
        m_provider->setCurrentIndex(index);
        m_settings.provider = providerFromId(m_provider->currentData().toString());
        m_preferredProvider = m_settings.provider;
    } else if (m_provider->count() > 0) {
        m_provider->setCurrentIndex(0);
        m_settings.provider = providerFromId(m_provider->currentData().toString());
        m_preferredProvider = m_settings.provider;
    } else {
        m_provider->addItem(i18n("Configure an API key…"), QVariant());
        m_provider->setCurrentIndex(0);
    }
    m_provider->setEnabled(m_provider->count() > 0);
    m_updatingCombos = wasUpdating;
    refreshModels();
    updateModelSelectorLabel();
    updateTokenDisplay();
    m_agent.setSettings(m_settings);
}

void ChatWidget::refreshModels()
{
    const bool wasUpdating = m_updatingCombos;
    m_updatingCombos = true;
    m_model->clear();
    // Live catalogue plus the configured model, so ACP (no listing endpoint)
    // and a model that has not landed in the fetch yet still appear selected.
    const QStringList models = pickerModelsFor(m_settings, m_settings.provider,
                                               m_modelCatalog.value(m_settings.provider));
    m_model->addItems(models);
    m_model->setEnabled(!models.isEmpty() || !providerSupportsModelListing(m_settings.provider));

    // Prefer the model already stored in settings. Only fall back to the first
    // entry in the list when no model has been chosen yet. Overwriting a valid
    // selection is wrong for providers like OpenRouter whose live catalog is
    // much larger than the hard-coded defaults — otherwise picking a model
    // from the menu gets reset as soon as the catalog is cleared and
    // re-fetched (settingsChanged → setSettings → refreshModels).
    const QString currentModel = modelFor(m_settings).trimmed();
    const int index = currentModel.isEmpty() ? -1 : m_model->findText(currentModel);
    if (index >= 0) {
        m_model->setCurrentIndex(index);
    } else if (currentModel.isEmpty() && !models.isEmpty()) {
        m_model->setCurrentIndex(0);
        const QString selectedModel = models.at(0);
        switch (m_settings.provider) {
            case Provider::OpenAI:
                m_settings.openaiModel = selectedModel;
                break;
            case Provider::OpenRouter:
                m_settings.openrouterModel = selectedModel;
                break;
            case Provider::DeepSeek:
                m_settings.deepseekModel = selectedModel;
                break;
            case Provider::OpenAICompatible:
                m_settings.openaiCompatibleModel = selectedModel;
                break;
            case Provider::ClaudeCompatible:
                m_settings.claudeCompatibleModel = selectedModel;
                break;
            case Provider::OpenCode:
                m_settings.opencodeModel = selectedModel;
                break;
            case Provider::Kilo:
                m_settings.kiloModel = selectedModel;
                break;
            case Provider::Acp:
                m_settings.acpModel = selectedModel;
                break;
            case Provider::Grok:
            default:
                m_settings.grokModel = selectedModel;
                break;
        }
    } else {
        // Keep the stored model even if it is not in the (possibly incomplete)
        // list yet — e.g. right after catalog clear while fetchModels is in flight.
        m_model->setCurrentIndex(-1);
        if (!currentModel.isEmpty() && m_model->isEditable()) {
            m_model->setEditText(currentModel);
        }
    }
    m_updatingCombos = wasUpdating;
    updateModelSelectorLabel();
    updateTokenDisplay();
}
void ChatWidget::updateModelSelectorLabel()
{
    if (!m_modelSelector) return;
    if (m_settings.orchestration.enabled) {
        const QString planner = m_settings.orchestration.planner.model.trimmed();
        const QString executor = m_settings.orchestration.executor.model.trimmed();
        const QString label = u"Orchestrator · %1 → %2"_s.arg(
            planner.isEmpty() ? i18n("planner") : planner,
            executor.isEmpty() ? i18n("executor") : executor);
        m_modelSelector->setText(label + QChar(0x25BE));
        QStringList parts{i18n("Planner: %1 / %2",
                               providerLabel(m_settings.orchestration.planner.provider), planner)};
        parts.append(i18n("Executor: %1 / %2",
                          providerLabel(m_settings.orchestration.executor.provider), executor));
        parts.append(i18n("Replans per turn: %1", m_settings.orchestration.maxReplans));
        m_modelSelector->setToolTip(parts.join(u"  ·  "_s));
        return;
    }

    // The chip sits in a narrow row next to the mode chip, so it carries the
    // model alone. The provider (and the raw reasoning level) move into the
    // tooltip, where there is room for them and nobody has to read them twice.
    const QString model = modelFor(m_settings).trimmed();
    QString label = model;
    if (label.isEmpty() && providerIsSelectable(m_settings, m_settings.provider)) {
        // ACP has no catalogue, so the configured provider itself is the
        // selection until a model id is typed in settings.
        label = m_settings.provider == Provider::Acp
            ? acpAgentDisplayName(m_settings)
            : providerLabel(m_settings.provider);
    }
    if (label.isEmpty()) {
        label = i18n("Select model");
    }
    // Show a loading glyph while ACP models are being fetched live.
    if (usesAcpNative(m_settings) && m_acpModelsLoading == m_settings.acpAgentId) {
        label += i18n("  ...");
    }
    m_modelSelector->setText(label + QChar(0x25BE));

    QStringList parts{providerLabel(m_settings.provider)};
    if (!model.isEmpty()) {
        parts.append(model);
    }
    int ctxWindow = m_settings.contextWindow;
    if (ctxWindow <= 0 && usesAcpNative(m_settings) && m_agent.acpClient()
        && m_agent.acpClient()->contextWindowSize() > 0) {
        ctxWindow = static_cast<int>(m_agent.acpClient()->contextWindowSize());
    }
    if (ctxWindow <= 0 && !model.isEmpty()) {
        ctxWindow = ContextManager::contextWindowFor(m_settings.provider, model);
    }
    if (ctxWindow > 0) {
        const QString ctxLabel = ctxWindow >= 1000000
            ? QStringLiteral("%1M ctx").arg(QString::number(ctxWindow / 1000000.0, 'f', ctxWindow % 1000000 == 0 ? 0 : 1))
            : QStringLiteral("%1k ctx").arg(ctxWindow / 1000);
        parts.append(ctxLabel);
    }
    if (!m_settings.reasoningEffort.isEmpty()) {
        parts.append(i18n("Reasoning: %1", m_settings.reasoningEffort));
    }
    m_modelSelector->setToolTip(parts.join(u"  ·  "_s));
}


void ChatWidget::updateTokenDisplay()
{
    if (!m_tokenCount) {
        return;
    }
    // A transcript rebuild renders the restored history card by card. Its
    // updateTokenDisplay() calls must not compact that history: doing so
    // mid-rebuild replaced the messages being rendered and left the newest
    // answer out of the transcript. rebuildTranscript() updates the readout
    // once, after every card is in place.
    if (m_renderingTranscript) {
        return;
    }
    // What belongs here is how full the context window is, not the model name
    // (which duplicates the chip two buttons to the left) and not the raw token
    // count (which means nothing without the denominator). Both are already
    // computed for the request that is actually sent, so reuse them rather than
    // keeping a second estimate that can disagree with the real budget.
    int window = m_settings.contextWindow;
    if (window <= 0 && usesAcpNative(m_settings) && m_agent.acpClient()
        && m_agent.acpClient()->contextWindowSize() > 0) {
        window = static_cast<int>(m_agent.acpClient()->contextWindowSize());
    }
    if (window <= 0) {
        window = ContextManager::contextWindowFor(m_settings.provider, modelFor(m_settings));
    }
    if (window <= 0) {
        m_tokenCount->setText(QString());
        m_tokenCount->hide();
        return;
    }

    int tokens = ContextManager::estimateTokens(m_agent.messages());
    // A full window resets itself: fold the history into a summary as soon as
    // the readout would reach 100%, so the next request is never built from a
    // spent window. Mid-turn the agent already compacts on its own when the
    // provider rejects the request, so leave a busy turn alone; compactContext()
    // also declines when there is nothing worth reclaiming.
    if ((tokens * 100) / window >= 100 && !m_agent.isBusy() && m_agent.compactContext()) {
        // compactContext() emits contextCompacted synchronously, which re-enters
        // here with the shorter history; recompute so the label settles on the
        // new figure rather than the full window this pass started from.
        tokens = ContextManager::estimateTokens(m_agent.messages());
    }

    const int percent = qBound(0, (tokens * 100) / window, 100);
    m_tokenCount->setText(i18n("%1% ctx", percent));
    m_tokenCount->setToolTip(i18n("Context: about %1 of %2 tokens used (%3%). Older turns compact automatically so prompting continues.",
                                  tokens, window, percent));
    // The background is the same colour as the text at low opacity, so the pill
    // follows the theme instead of a hard-coded copy of the default palette.
    QString colour = ChatTheme::success();
    QString bg = ChatTheme::tinted(colour, 0.16);
    if (percent >= 90) {
        colour = ChatTheme::danger();
        bg = ChatTheme::tinted(colour, 0.18);
    } else if (percent >= 70) {
        colour = ChatTheme::warning();
        bg = ChatTheme::tinted(colour, 0.18);
    } else if (percent >= 40) {
        colour = ChatTheme::accent();
        bg = ChatTheme::tinted(colour, 0.16);
    }
    m_tokenCount->setStyleSheet(
        QStringLiteral("QLabel { color: %1; font-size: 11px; font-family: monospace; font-weight: 600;"
                       " background-color: %2; border: 1px solid %1; border-radius: 10px; padding: 2px 8px; }")
            .arg(colour, bg));
    m_tokenCount->show();
}

void ChatWidget::updateThinkingButtonStyle()
{
    if (!m_thinking) return;
    // An on/off toggle, not a status light. The earlier version filled the
    // button with solid green, which made it the loudest thing in the composer
    // and pulled the eye away from the send button it sits next to.
    m_thinking->setIcon(QIcon());
    if (m_thinking->isChecked()) {
        m_thinking->setText(QStringLiteral("\u2726")); // filled diamond
        m_thinking->setToolTip(i18n("Thinking mode is on"));
        m_thinking->setStyleSheet(
            QStringLiteral(
                "QPushButton { color: %3; background-color: %1; border: none;"
                " border-radius: 13px; padding: 0; }"
                "QPushButton:hover { background-color: %2; }")
            .arg(ChatTheme::accent(), ChatTheme::accentHover(), ChatTheme::textOn(ChatTheme::accent())));
    } else {
        m_thinking->setText(QStringLiteral("\u2727")); // hollow diamond
        m_thinking->setToolTip(i18n("Toggle thinking mode"));
        m_thinking->setStyleSheet(ChatTheme::iconButton());
    }
}

void ChatWidget::updateReasoningEffortButton()
{
    if (!m_reasoningEffort) return;

    const bool supports = modelSupportsReasoningEffort();

    QString text;
    QString toolTip;
    if (usesAcpNative(m_settings)) {
        const QString forced = m_settings.acpEffort.trimmed();
        if (forced.isEmpty()) {
            text = i18n("Auto");
            toolTip = m_acpCurrentEffort.isEmpty()
                ? i18n("Agent effort level: Auto (agent default)")
                : i18n("Agent effort level: %1 (agent default)", m_acpCurrentEffort);
        } else {
            text = forced;
            toolTip = i18n("Agent effort level: %1 (forced)", forced);
        }
    } else if (m_settings.reasoningEffort.isEmpty()) {
        text = QStringLiteral("Auto");
        const ModelProfile activeProfile = ModelProfiles::resolve(m_settings.provider, modelFor(m_settings));
        if (supports) {
            toolTip = i18n("Reasoning effort: Auto (provider default)");
        } else if (activeProfile.known && activeProfile.supportsReasoning) {
            toolTip = i18n("Reasoning is built-in for this model (effort level is not configurable)");
        } else {
            toolTip = i18n("Reasoning effort: not supported by this model");
        }
    } else if (m_settings.reasoningEffort == u"none"_s || m_settings.reasoningEffort == u"off"_s) {
        text = i18n("Off");
        toolTip = i18n("Reasoning effort: Off");
    } else if (m_settings.reasoningEffort == u"on"_s) {
        text = i18n("On");
        toolTip = i18n("Reasoning effort: On");
    } else if (m_settings.reasoningEffort == u"minimal"_s) {
        text = i18n("Minimal");
        toolTip = i18n("Reasoning effort: Minimal");
    } else if (m_settings.reasoningEffort == u"low"_s) {
        text = i18n("Low");
        toolTip = i18n("Reasoning effort: Low");
    } else if (m_settings.reasoningEffort == u"medium"_s) {
        text = i18n("Medium");
        toolTip = i18n("Reasoning effort: Medium");
    } else if (m_settings.reasoningEffort == u"high"_s) {
        text = i18n("High");
        toolTip = i18n("Reasoning effort: High");
    } else if (m_settings.reasoningEffort == u"xhigh"_s) {
        text = i18n("Extra high");
        toolTip = i18n("Reasoning effort: Extra high");
    } else if (m_settings.reasoningEffort == u"max"_s) {
        text = i18n("Max");
        toolTip = i18n("Reasoning effort: Max");
    } else {
        text = m_settings.reasoningEffort;
        toolTip = i18n("Reasoning effort: %1", m_settings.reasoningEffort);
    }

    const QString configuredEffort = m_settings.reasoningEffort.trimmed();
    const QStringList supportedEfforts = ModelProfiles::reasoningEfforts(
        m_settings.provider, modelFor(m_settings));
    if (!usesAcpNative(m_settings) && !configuredEffort.isEmpty() && !supportedEfforts.isEmpty()
        && !supportedEfforts.contains(configuredEffort)) {
        const QString resolved = ModelProfiles::resolveReasoningEffort(
            m_settings.provider, modelFor(m_settings), configuredEffort);
        if (resolved.isEmpty()) {
            toolTip += i18n(" — not offered by this model, so it is not sent");
        } else {
            toolTip += i18n(" — mapped to %1 for this model", resolved);
        }
    }

    m_reasoningEffort->setText(text);
    m_reasoningEffort->setToolTip(toolTip);

    // Same pill as the mode and model chips, so the three read as one control
    // group. An unsupported model is dimmed rather than hidden: hiding it moved
    // the send button sideways every time the model changed.
    if (!supports) {
        m_reasoningEffort->setStyleSheet(
            QStringLiteral(
                "QPushButton {"
                "  background-color: transparent;"
                "  color: %4;"
                "  border: 1px solid %1;"
                "  border-radius: 13px;"
                "  padding: 3px 10px;"
                "  font-size: 11px;"
                "}"
                "QPushButton:hover { border-color: %2; color: %3; }")
            .arg(ChatTheme::border(), ChatTheme::borderStrong(), ChatTheme::textMuted(),
                 ChatTheme::mixColors(ChatTheme::textMuted(), ChatTheme::panelBg(), 50)));
        return;
    }
    if (m_settings.reasoningEffort.isEmpty()) {
        m_reasoningEffort->setStyleSheet(
            QStringLiteral(
                "QPushButton {"
                "  background-color: %1;"
                "  color: %2;"
                "  border: 1px solid %3;"
                "  border-radius: 13px;"
                "  padding: 3px 10px;"
                "  font-size: 11px;"
                "}"
                "QPushButton:hover { background-color: %4; }")
            .arg(ChatTheme::cardBg(), ChatTheme::textMuted(), ChatTheme::border(), ChatTheme::hoverBg()));
    } else {
        m_reasoningEffort->setStyleSheet(
            QStringLiteral(
                "QPushButton {"
                "  background-color: %1;"
                "  color: %3;"
                "  border: 1px solid %2;"
                "  border-radius: 13px;"
                "  padding: 3px 10px;"
                "  font-size: 11px;"
                "  font-weight: 600;"
                "}"
                "QPushButton:hover { background-color: %2; }")
            .arg(ChatTheme::accent(), ChatTheme::accentHover(), ChatTheme::textOn(ChatTheme::accent())));
    }
}

bool ChatWidget::modelSupportsReasoningEffort() const
{
    // A native ACP agent exposes its effort/thought levels as session config
    // options. Always offer the control: clicking it triggers a fetch when
    // the levels have not arrived yet, and the menu lists the configured
    // level even before the session advertises anything.
    if (usesAcpNative(m_settings)) {
        return true;
    }

    const QString model = modelFor(m_settings).toLower();
    const Provider provider = m_settings.provider;

    // The provider's catalogue or family resolver publishes the exact effort
    // levels the active model accepts. Models with built-in non-configurable
    // reasoning (e.g. grok-4 on xAI or deepseek-reasoner on DeepSeek) return an
    // empty effort list so we do not offer levels the provider would reject.
    const ModelProfile profile = ModelProfiles::resolve(provider, modelFor(m_settings));
    if (profile.known) {
        return !ModelProfiles::reasoningEfforts(provider, modelFor(m_settings)).isEmpty();
    }

    // Model names are no longer matched against a hard-coded list. The only
    // signal used here is the fetched catalogue: if the provider listed the
    // model, and its name advertises reasoning, offer the control. A model the
    // catalogue has not returned simply does not get the menu, which is the
    // honest answer rather than a guess from a stale list.
    const QStringList models = m_modelCatalog.value(provider);
    const QString wanted = model.toLower();
    for (const QString &candidate : models) {
        if (candidate.toLower() != wanted) {
            continue;
        }
        const QString lower = candidate.toLower();
        return lower.contains(u"reason"_s) || lower.startsWith(u"o1"_s) || lower.startsWith(u"o3"_s)
            || lower.startsWith(u"o4"_s) || lower.contains(u"think"_s);
    }

    return false;
}

void ChatWidget::showReasoningEffortMenu()
{
    if (!m_reasoningEffort) {
        return;
    }
    if (usesAcpNative(m_settings)) {
        // No session yet: start the ACP client so it advertises its effort
        // levels, then the next click (or the auto-reopen below) shows the
        // menu. A forced level survives without a session, so only fetch
        // when nothing is configured either.
        if (m_acpEfforts.isEmpty() && m_settings.acpEffort.trimmed().isEmpty()) {
            m_agent.fetchAcpModels();
            showInfoMessage(i18n("Connecting to agent to get reasoning levels…"), false);
            return;
        }
        showAcpEffortMenu();
        return;
    }
    if (!modelSupportsReasoningEffort()) {
        return;
    }

    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    auto *reasoningGroup = new QActionGroup(&menu);
    // Prefer the levels the model actually advertises (OpenCode publishes
    // low/medium/high/xhigh/max per model). Keep the generic set as a fallback
    // and always include the configured value so it can be cleared.
    QStringList levels = ModelProfiles::reasoningEfforts(m_settings.provider,
                                                         modelFor(m_settings));
    if (levels.isEmpty()) {
        levels = {u"minimal"_s, u"low"_s, u"medium"_s, u"high"_s};
    }
    const QString configured = m_settings.reasoningEffort.trimmed();
    if (!configured.isEmpty() && !levels.contains(configured)) {
        levels.prepend(configured);
    }
    auto levelLabel = [](const QString &level) {
        if (level == u"none"_s || level == u"off"_s) {
            return i18n("Off");
        }
        if (level == u"on"_s) {
            return i18n("On");
        }
        if (level == u"minimal"_s) {
            return i18n("Minimal");
        }
        if (level == u"low"_s) {
            return i18n("Low");
        }
        if (level == u"medium"_s) {
            return i18n("Medium");
        }
        if (level == u"high"_s) {
            return i18n("High");
        }
        if (level == u"xhigh"_s) {
            return i18n("Extra high");
        }
        if (level == u"max"_s) {
            return i18n("Max");
        }
        return level;
    };

    auto addLevel = [&](const QString &level, const QString &label) {
        auto *action = menu.addAction(label);
        action->setCheckable(true);
        action->setChecked(configured == level);
        action->setData(level);
        reasoningGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, effort = level]() {
            m_settings.reasoningEffort = effort;
            updateReasoningEffortButton();
            updateModelSelectorLabel();
            m_agent.setSettings(m_settings);
            Q_EMIT settingsChanged(m_settings);
        });
    };

    addLevel(QString(), i18n("Auto (provider default)"));
    int index = 1;
    for (const QString &level : std::as_const(levels)) {
        addLevel(level, QStringLiteral("%1  %2").arg(index++).arg(levelLabel(level)));
    }

    menu.exec(m_reasoningEffort->mapToGlobal(QPoint(0, m_reasoningEffort->height() + 2)));
}

void ChatWidget::showAcpEffortMenu()
{
    // The agent's advertised levels are the menu; Auto releases control back
    // to the agent's own default. A configured level the agent has not (yet)
    // advertised stays listed so the choice survives an unlisted session.
    QStringList efforts = m_acpEfforts;
    const QString forced = m_settings.acpEffort.trimmed();
    if (!forced.isEmpty() && !efforts.contains(forced)) {
        efforts.append(forced);
    }

    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    auto *group = new QActionGroup(&menu);
    auto *autoAction = menu.addAction(i18n("Auto (agent default)"));
    autoAction->setCheckable(true);
    autoAction->setChecked(forced.isEmpty());
    group->addAction(autoAction);
    connect(autoAction, &QAction::triggered, this, [this]() {
        m_settings.acpEffort.clear();
        updateReasoningEffortButton();
        m_agent.setSettings(m_settings);
        Q_EMIT settingsChanged(m_settings);
    });

    for (const QString &effort : efforts) {
        auto *action = menu.addAction(effort);
        action->setCheckable(true);
        action->setChecked(forced == effort);
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, effort]() {
            m_settings.acpEffort = effort;
            m_acpCurrentEffort = effort;
            updateReasoningEffortButton();
            // setSettings pushes the level onto the live session; an agent
            // without one keeps its own level and gets it at the next start.
            m_agent.setSettings(m_settings);
            Q_EMIT settingsChanged(m_settings);
        });
    }

    menu.exec(m_reasoningEffort->mapToGlobal(QPoint(0, m_reasoningEffort->height() + 2)));
}

void ChatWidget::showModelMenu()
{
    if (m_modelPopup) {
        m_modelPopup->close();
        m_modelPopup = nullptr;
    }
    m_modelFilter.clear();
    m_modelMenuSelection = -1;

    auto *popup = new QFrame(this, Qt::Popup | Qt::FramelessWindowHint);
    popup->setObjectName(u"modelPopup"_s);
    popup->setAttribute(Qt::WA_DeleteOnClose);
    popup->setFocusPolicy(Qt::NoFocus);
    popup->setStyleSheet(ChatTheme::popupMenu());
    m_modelPopup = popup;

    auto *root = new QVBoxLayout(popup);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    auto *filterEdit = new QLineEdit(popup);
    m_modelFilterEdit = filterEdit;
    filterEdit->setPlaceholderText(i18n("Filter models..."));
    filterEdit->setClearButtonEnabled(true);
    filterEdit->setMinimumWidth(400);
    filterEdit->setStyleSheet(ChatTheme::lineEdit());
    root->addWidget(filterEdit);

    auto *pickerTabs = new QTabWidget(popup);
    m_modelPickerTabs = pickerTabs;
    auto *modelsPage = new QWidget(pickerTabs);
    auto *modelsLayout = new QVBoxLayout(modelsPage);
    modelsLayout->setContentsMargins(0, 0, 0, 0);
    auto *list = new QListWidget(modelsPage);
    m_modelResultList = list;
    list->setObjectName(u"modelResults"_s);
    list->setUniformItemSizes(true);
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setFocusPolicy(Qt::NoFocus);
    list->setMinimumHeight(140);
    modelsLayout->addWidget(list);
    pickerTabs->addTab(modelsPage, i18n("Models"));
    auto *acpPage = new QWidget(pickerTabs);
    auto *acpLayout = new QVBoxLayout(acpPage);
    acpLayout->setContentsMargins(0, 0, 0, 0);
    auto *acpList = new QListWidget(acpPage);
    m_acpAgentResultList = acpList;
    acpList->setObjectName(u"acpAgents"_s);
    acpList->setUniformItemSizes(true);
    acpList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    acpList->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    acpList->setSelectionMode(QAbstractItemView::SingleSelection);
    acpList->setFocusPolicy(Qt::NoFocus);
    acpLayout->addWidget(acpList);
    pickerTabs->addTab(acpPage, i18n("ACP Agents"));
    root->addWidget(pickerTabs, 1);

    // Clear model view mode when switching tabs
    connect(pickerTabs, &QTabWidget::currentChanged, this, [this](int index) {
        if (index == 1) {
            // Switched to ACP Agents tab - clear model view mode
            m_acpAgentModelViewAgentId.clear();
            m_acpAgentModelViewAgentName.clear();
            fillModelResultList();
        }
    });

    connect(filterEdit, &QLineEdit::textChanged, this, [this](const QString &text) {
        m_modelFilter = text;
        applyModelMenuFilter();
    });
    // Show one installed agent's models. Deferred: the click that asked for
    // this is still inside QListWidget::mouseReleaseEvent, and filling the
    // model list deletes the item that release is holding.
    const auto openAcpAgentModels = [this](QString agentName, QString agentId) {
        if (agentId.isEmpty()) {
            const QJsonArray installed = QJsonDocument::fromJson(m_settings.acpInstalledAgents.toUtf8()).array();
            for (const QJsonValue &value : installed) {
                const QJsonObject agent = value.toObject();
                if (agent.value(u"name"_s).toString() == agentName) {
                    agentId = agent.value(u"id"_s).toString();
                    break;
                }
            }
        }
        QTimer::singleShot(0, this, [this, agentId, agentName]() {
            if (!m_modelPopup) {
                return;
            }
            if (agentId.isEmpty()) {
                selectModel(Provider::Acp, agentName);
                return;
            }
            m_acpAgentModelViewAgentId = agentId;
            m_acpAgentModelViewAgentName = agentName;
            if (m_modelPickerTabs) {
                m_modelPickerTabs->setCurrentIndex(0);
            }
            requestAcpAgentModels(agentId);
            fillModelResultList();
        });
    };
    const auto activateCurrent = [this, openAcpAgentModels]() {
        QListWidget *activeList = m_modelPickerTabs && m_modelPickerTabs->currentIndex() == 1
            ? m_acpAgentResultList.data() : m_modelResultList.data();
        if (!activeList) {
            return;
        }
        QListWidgetItem *item = activeList->currentItem();
        if (!item) {
            for (int i = 0; i < activeList->count(); ++i) {
                auto *candidate = activeList->item(i);
                if (candidate && candidate->flags().testFlag(Qt::ItemIsEnabled)
                    && candidate->data(Qt::UserRole).isValid()
                    && candidate->data(Qt::UserRole).toInt() >= 0) {
                    item = candidate;
                    break;
                }
            }
        }
        if (!item) {
            return;
        }
        int userRole = item->data(Qt::UserRole).toInt();
        if (userRole == -2) {
            // Back button clicked - return to ACP agents list
            m_acpAgentModelViewAgentId.clear();
            m_acpAgentModelViewAgentName.clear();
            if (m_modelPickerTabs) {
                m_modelPickerTabs->setCurrentIndex(1); // Switch to ACP Agents tab
            }
            fillModelResultList();
            return;
        }
        if (userRole == -3) {
            const bool configured = m_settings.orchestration.planner.isValid()
                && m_settings.orchestration.executor.isValid();
            if (configured) {
                m_settings.orchestration.enabled = true;
                m_agent.setSettings(m_settings);
                Q_EMIT settingsChanged(m_settings);
                updateModelSelectorLabel();
            } else {
                Q_EMIT configureRequested();
            }
            if (m_modelPopup) {
                m_modelPopup->close();
            }
            return;
        }
        if (userRole < 0) {
            return;
        }
        if (m_modelPickerTabs && m_modelPickerTabs->currentIndex() == 1) {
            openAcpAgentModels(item->data(Qt::UserRole + 1).toString(),
                               item->data(Qt::UserRole + 2).toString());
        } else {
            // Check if this is an ACP agent model selection (has agentId in UserRole+2)
            QString agentId = item->data(Qt::UserRole + 2).toString();
            if (!agentId.isEmpty() && userRole == static_cast<int>(Provider::Acp)) {
                // Select the ACP agent and its model
                selectAcpAgentAndModel(agentId, item->data(Qt::UserRole + 1).toString());
            } else {
                selectModel(static_cast<Provider>(userRole),
                            item->data(Qt::UserRole + 1).toString());
            }
        }
    };
    connect(filterEdit, &QLineEdit::returnPressed, this, activateCurrent);
    connect(list, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) {
        if (!item) {
            return;
        }
        int userRole = item->data(Qt::UserRole).toInt();
        if (userRole == -2) {
            // Back button clicked - return to ACP agents list
            m_acpAgentModelViewAgentId.clear();
            m_acpAgentModelViewAgentName.clear();
            if (m_modelPickerTabs) {
                m_modelPickerTabs->setCurrentIndex(1); // Switch to ACP Agents tab
            }
            fillModelResultList();
            return;
        }
        if (userRole == -3) {
            const bool configured = m_settings.orchestration.planner.isValid()
                && m_settings.orchestration.executor.isValid();
            if (configured) {
                m_settings.orchestration.enabled = true;
                m_agent.setSettings(m_settings);
                Q_EMIT settingsChanged(m_settings);
                updateModelSelectorLabel();
            } else {
                Q_EMIT configureRequested();
            }
            if (m_modelPopup) {
                m_modelPopup->close();
            }
            return;
        }
        if (userRole < 0) {
            return;
        }
        // Check if this is an ACP agent model selection (has agentId in UserRole+2)
        QString agentId = item->data(Qt::UserRole + 2).toString();
        if (!agentId.isEmpty() && userRole == static_cast<int>(Provider::Acp)) {
            // Select the ACP agent and its model
            selectAcpAgentAndModel(agentId, item->data(Qt::UserRole + 1).toString());
        } else {
            selectModel(static_cast<Provider>(userRole),
                        item->data(Qt::UserRole + 1).toString());
        }
    });
    connect(acpList, &QListWidget::itemClicked, this, [this, openAcpAgentModels](QListWidgetItem *item) {
        if (!item || item->data(Qt::UserRole).toInt() < 0) return;
        // Copy the identity off the item before doing any work. Rebuilding the
        // list (or switching tabs) deletes the item, and QListWidget is still
        // inside the mouse-release that emitted this click. Touching the item
        // after that, or letting the release land on the models list that just
        // replaced it, selected the wrong row and never asked the agent for models.
        openAcpAgentModels(item->data(Qt::UserRole + 1).toString(),
                           item->data(Qt::UserRole + 2).toString());
    });

    auto *nextModel = new QShortcut(QKeySequence(Qt::Key_Down), popup);
    nextModel->setContext(Qt::WidgetWithChildrenShortcut);
    connect(nextModel, &QShortcut::activated, this, [this]() {
        moveModelMenuSelection(1);
    });
    auto *prevModel = new QShortcut(QKeySequence(Qt::Key_Up), popup);
    prevModel->setContext(Qt::WidgetWithChildrenShortcut);
    connect(prevModel, &QShortcut::activated, this, [this]() {
        moveModelMenuSelection(-1);
    });

    auto *configBtn = new QPushButton(i18n("Configure Providers & Models…"), popup);
    configBtn->setObjectName(u"modelPopupConfig"_s);
    configBtn->setCursor(Qt::PointingHandCursor);
    configBtn->setFlat(true);
    connect(configBtn, &QPushButton::clicked, this, [this]() {
        if (m_modelPopup) {
            m_modelPopup->close();
        }
        Q_EMIT configureRequested();
    });
    root->addWidget(configBtn);

    connect(popup, &QWidget::destroyed, this, [this]() {
        m_modelFilter.clear();
        m_acpAgentModelViewAgentId.clear();
        m_acpAgentModelViewAgentName.clear();
        m_modelFilterEdit = nullptr;
        m_modelResultList = nullptr;
        m_acpAgentResultList = nullptr;
        m_modelPickerTabs = nullptr;
        m_modelPopup = nullptr;
        m_modelMenuSelection = -1;
    });

    if (usesAcpNative(m_settings)) {
        requestAcpAgentModels(m_settings.acpAgentId);
    }
    for (Provider p : {Provider::Grok, Provider::OpenAI, Provider::OpenRouter,
                       Provider::DeepSeek, Provider::OpenAICompatible,
                       Provider::ClaudeCompatible, Provider::Kilo,
                       Provider::OpenCode}) {
        if (providerIsSelectable(m_settings, p)
            && providerSupportsModelListing(p)
            && !m_modelCatalog.contains(p)
            && !m_agent.isFetchingModels(p)) {
            m_agent.fetchModels(p);
        }
    }
    fillModelResultList();
    positionModelMenu();
    popup->show();
    filterEdit->setFocus(Qt::ActiveWindowFocusReason);
}

void ChatWidget::positionModelMenu()
{
    if (!m_modelPopup || !m_modelSelector) {
        return;
    }

    const QRect screen = m_modelSelector->screen()
        ? m_modelSelector->screen()->availableGeometry()
        : QRect(0, 0, 1280, 800);
    const QPoint btnTopLeft = m_modelSelector->mapToGlobal(QPoint(0, 0));
    constexpr int gap = 4;
    const int panelWidth = qMax(width() - 16, m_modelSelector->width() + 80);
    const int width = qBound(420, qMax(m_modelPopup->sizeHint().width(), panelWidth), 760);
    const int availableAbove = qMax(160, btnTopLeft.y() - screen.top() - gap);
    const int height = qMin(qMax(m_modelPopup->sizeHint().height(), 220), qMin(420, availableAbove));
    m_modelPopup->resize(width, height);

    QPoint pos(btnTopLeft.x(), btnTopLeft.y() - m_modelPopup->height() - gap);
    if (pos.x() + width > screen.right()) {
        pos.setX(screen.right() - width);
    }
    if (pos.x() < screen.left()) {
        pos.setX(screen.left());
    }
    if (pos.y() < screen.top()) {
        pos.setY(screen.top());
    }
    m_modelPopup->move(pos);
}

void ChatWidget::fillModelResultList()
{
    if (!m_modelResultList) {
        return;
    }

    const QString filter = m_modelFilter.trimmed();
    const bool filtering = !filter.isEmpty();
    const QString currentModel = modelFor(m_settings).trimmed();

    QSignalBlocker blocker(m_modelResultList);
    m_modelResultList->clear();

    // If we're viewing models for a specific ACP agent, show only those models
    if (!m_acpAgentModelViewAgentId.isEmpty()) {
        // Add a back button to return to agent list
        auto *backItem = new QListWidgetItem(i18n("← Back to ACP Agents"));
        backItem->setData(Qt::UserRole, -2); // Special value for back navigation
        backItem->setForeground(QColor(ChatTheme::accent()));
        QFont backFont = backItem->font();
        backFont.setItalic(true);
        backItem->setFont(backFont);
        m_modelResultList->addItem(backItem);

        // Add header showing which agent's models we're viewing
        auto *header = new QListWidgetItem(i18n("Models for %1", m_acpAgentModelViewAgentName));
        header->setFlags(Qt::NoItemFlags);
        header->setData(Qt::UserRole, -1);
        QFont font = header->font();
        font.setBold(true);
        header->setFont(font);
        header->setForeground(QColor(ChatTheme::textMuted()));
        m_modelResultList->addItem(header);

        // The live catalogue wins only when it actually has models. An empty
        // entry (a session that has not advertised any yet) used to hide the
        // per-agent cache and the list the click had just fetched.
        QStringList models = acpAgentAvailableModels(settingsForAcpAgent(m_acpAgentModelViewAgentId),
                                                     m_acpAgentModelViewAgentId);
        if (m_acpAgentModelViewAgentId == m_settings.acpAgentId) {
            const QStringList live = m_modelCatalog.value(Provider::Acp);
            if (m_acpModelCatalogAgentId == m_acpAgentModelViewAgentId && !live.isEmpty()) {
                models = live;
            }
            if (!m_settings.acpModel.isEmpty() && !models.contains(m_settings.acpModel)) {
                models.prepend(m_settings.acpModel);
            }
        }

        int matches = 0;
        QListWidgetItem *select = nullptr;
        constexpr int kMaxVisibleMatches = 250;

        if (!filtering) {
            if (models.isEmpty()) {
                const bool loading = m_acpModelsLoading == m_acpAgentModelViewAgentId;
                auto *empty = new QListWidgetItem(loading
                    ? i18n("Fetching models from agent…")
                    : i18n("No models advertised by this agent"));
                empty->setFlags(Qt::NoItemFlags);
                empty->setData(Qt::UserRole, -1);
                empty->setForeground(QColor(ChatTheme::textMuted()));
                m_modelResultList->addItem(empty);
            } else {
                for (const QString &model : models) {
                    auto *item = new QListWidgetItem(model);
                    item->setData(Qt::UserRole, static_cast<int>(Provider::Acp));
                    item->setData(Qt::UserRole + 1, model);
                    item->setData(Qt::UserRole + 2, m_acpAgentModelViewAgentId); // Store agent ID
                    if (m_settings.provider == Provider::Acp && m_settings.acpAgentId == m_acpAgentModelViewAgentId && (currentModel == model || (currentModel.isEmpty() && select == nullptr))) {
                        select = item;
                    }
                    m_modelResultList->addItem(item);
                }
            }
        } else {
            for (const QString &model : models) {
                if (matches >= kMaxVisibleMatches) {
                    break;
                }
                const QString display = model.isEmpty() ? i18n("Configured endpoint") : model;
                if (!display.contains(filter, Qt::CaseInsensitive)
                    && !m_acpAgentModelViewAgentName.contains(filter, Qt::CaseInsensitive)) {
                    continue;
                }
                auto *item = new QListWidgetItem(u"%1  ·  %2"_s.arg(m_acpAgentModelViewAgentName, display));
                item->setData(Qt::UserRole, static_cast<int>(Provider::Acp));
                item->setData(Qt::UserRole + 1, model);
                item->setData(Qt::UserRole + 2, m_acpAgentModelViewAgentId); // Store agent ID
                if (m_settings.provider == Provider::Acp && m_settings.acpAgentId == m_acpAgentModelViewAgentId && (currentModel == model || (currentModel.isEmpty() && select == nullptr))) {
                    select = item;
                }
                m_modelResultList->addItem(item);
                ++matches;
            }
            if (matches >= kMaxVisibleMatches) {
                auto *more = new QListWidgetItem(i18n("Type more to narrow the list"));
                more->setFlags(Qt::NoItemFlags);
                more->setData(Qt::UserRole, -1);
                more->setForeground(QColor(ChatTheme::textMuted()));
                m_modelResultList->addItem(more);
            }
        }

        if (filtering && matches == 0 && models.isEmpty()) {
            auto *empty = new QListWidgetItem(i18n("No matching models"));
            empty->setFlags(Qt::NoItemFlags);
            empty->setData(Qt::UserRole, -1);
            empty->setForeground(QColor(ChatTheme::textMuted()));
            m_modelResultList->addItem(empty);
        }

        if (select) {
            m_modelResultList->setCurrentItem(select);
            m_modelMenuSelection = m_modelResultList->row(select);
        } else {
            m_modelMenuSelection = -1;
        }

        // Also clear the ACP agents list when in model view mode
        if (m_acpAgentResultList) {
            QSignalBlocker acpBlocker(m_acpAgentResultList);
            m_acpAgentResultList->clear();
        }
        return;
    }

    // Normal mode: show all providers and their models. The orchestration row
    // stays at the top: selecting it enables the configured planner/executor
    // pair; selecting any ordinary model below disables it.
    {
        const bool configured = m_settings.orchestration.planner.isValid()
            && m_settings.orchestration.executor.isValid();
        const QString planner = m_settings.orchestration.planner.model.trimmed();
        const QString executor = m_settings.orchestration.executor.model.trimmed();
        auto *item = new QListWidgetItem(configured
            ? i18n("Orchestrator · %1 → %2", planner, executor)
            : i18n("Orchestrator · configure planner and executor…"));
        item->setData(Qt::UserRole, -3);
        if (m_settings.orchestration.enabled) {
            item->setForeground(QColor(ChatTheme::accent()));
            QFont font = item->font();
            font.setBold(true);
            item->setFont(font);
        }
        m_modelResultList->addItem(item);
    }

    if (m_acpAgentResultList) {
        QSignalBlocker acpBlocker(m_acpAgentResultList);
        m_acpAgentResultList->clear();
        const QJsonArray installed = QJsonDocument::fromJson(m_settings.acpInstalledAgents.toUtf8()).array();
        QListWidgetItem *selectedAgent = nullptr;
        for (const QJsonValue &value : installed) {
            const QJsonObject agent = value.toObject();
            const QString name = agent.value(u"name"_s).toString();
            const QString description = agent.value(u"description"_s).toString();
            if (filtering && !name.contains(filter, Qt::CaseInsensitive)
                && !description.contains(filter, Qt::CaseInsensitive)) continue;
            auto *item = new QListWidgetItem(u"%1  ·  %2\n%3"_s.arg(name, agent.value(u"version"_s).toString(), description));
            item->setData(Qt::UserRole, static_cast<int>(Provider::Acp));
            item->setData(Qt::UserRole + 1, name);
            item->setData(Qt::UserRole + 2, agent.value(u"id"_s).toString());
            m_acpAgentResultList->addItem(item);
            if (agent.value(u"id"_s).toString() == m_settings.acpAgentId) selectedAgent = item;
        }
        if (m_acpAgentResultList->count() == 0) {
            auto *empty = new QListWidgetItem(i18n("No ACP agents installed. Find agents in Kate AI Configuration → ACP Registry."));
            empty->setFlags(Qt::NoItemFlags);
            empty->setData(Qt::UserRole, -1);
            m_acpAgentResultList->addItem(empty);
        } else if (selectedAgent) {
            m_acpAgentResultList->setCurrentItem(selectedAgent);
        }
    }

    const QList<Provider> providers = {
        Provider::Grok, Provider::OpenAI, Provider::OpenRouter, Provider::DeepSeek,
        Provider::OpenAICompatible, Provider::ClaudeCompatible, Provider::Kilo,
        Provider::Acp, Provider::OpenCode
    };

    int matches = 0;
    QListWidgetItem *select = nullptr;
    constexpr int kMaxVisibleMatches = 250;

    for (Provider p : providers) {
        Settings providerSettings = m_settings;
        providerSettings.provider = p;
        if (!providerIsSelectable(m_settings, p)) {
            continue;
        }

        QStringList models;
        if (p == Provider::Acp && usesAcpNative(m_settings)
            && m_acpModelCatalogAgentId == m_settings.acpAgentId
            && m_modelCatalog.contains(Provider::Acp)) {
            models = pickerModelsFor(m_settings, p, m_modelCatalog.value(p));
        } else if (p == Provider::Acp && usesAcpNative(m_settings)) {
            models = acpAgentAvailableModels(m_settings, m_settings.acpAgentId);
        } else {
            models = pickerModelsFor(m_settings, p, m_modelCatalog.value(p));
        }
        const bool listing = providerSupportsModelListing(p) || (p == Provider::Acp && usesAcpNative(m_settings));
        if (!filtering) {
            auto *header = new QListWidgetItem(providerLabel(p));
            header->setFlags(Qt::NoItemFlags);
            header->setData(Qt::UserRole, -1);
            QFont font = header->font();
            font.setBold(true);
            header->setFont(font);
            header->setForeground(QColor(ChatTheme::textMuted()));
            m_modelResultList->addItem(header);
            if (models.isEmpty() && !listing) {
                // ACP (and any other agent without a catalogue) is still a
                // real selection: the endpoint + key are the model.
                auto *item = new QListWidgetItem(p == Provider::Acp && m_settings.apiFormat == ApiFormat::AcpNative
                    ? acpAgentDisplayName(m_settings)
                    : i18n("Configured endpoint"));
                item->setData(Qt::UserRole, static_cast<int>(p));
                item->setData(Qt::UserRole + 1, modelFor(providerSettings).trimmed());
                if (m_settings.provider == p) {
                    select = item;
                }
                m_modelResultList->addItem(item);
                continue;
            }
            if (models.isEmpty()) {
                const bool acpSettled = p == Provider::Acp && usesAcpNative(m_settings)
                    && m_acpModelsLoading != m_settings.acpAgentId && m_modelCatalog.contains(Provider::Acp);
                const bool apiFailed = p != Provider::Acp
                    && !m_agent.isFetchingModels(p)
                    && !m_modelCatalog.contains(p);
                auto *pending = new QListWidgetItem(acpSettled
                    ? i18n("No models advertised by this agent")
                    : (apiFailed
                        ? i18n("Could not fetch models — check API key or endpoint")
                        : i18n("Fetching models...")));
                pending->setFlags(Qt::NoItemFlags);
                pending->setData(Qt::UserRole, -1);
                pending->setForeground(QColor(ChatTheme::textMuted()));
                m_modelResultList->addItem(pending);
                continue;
            }
            for (const QString &model : models) {
                auto *item = new QListWidgetItem(model);
                item->setData(Qt::UserRole, static_cast<int>(p));
                item->setData(Qt::UserRole + 1, model);
                if (m_settings.provider == p && (currentModel == model || (currentModel.isEmpty() && select == nullptr))) {
                    select = item;
                }
                m_modelResultList->addItem(item);
            }
            continue;
        }

        if (models.isEmpty() && !listing) {
            models.append(modelFor(providerSettings).trimmed());
        }
        for (const QString &model : models) {
            if (matches >= kMaxVisibleMatches) {
                break;
            }
            const QString display = model.isEmpty() ? i18n("Configured endpoint") : model;
            if (!display.contains(filter, Qt::CaseInsensitive)
                && !providerLabel(p).contains(filter, Qt::CaseInsensitive)) {
                continue;
            }
            auto *item = new QListWidgetItem(u"%1  ·  %2"_s.arg(providerLabel(p), display));
            item->setData(Qt::UserRole, static_cast<int>(p));
            item->setData(Qt::UserRole + 1, model);
            if (m_settings.provider == p && (currentModel == model || (currentModel.isEmpty() && select == nullptr))) {
                select = item;
            }
            m_modelResultList->addItem(item);
            ++matches;
        }
        if (matches >= kMaxVisibleMatches) {
            break;
        }
    }

    if (filtering && matches == 0) {
        auto *empty = new QListWidgetItem(i18n("No matching models"));
        empty->setFlags(Qt::NoItemFlags);
        empty->setData(Qt::UserRole, -1);
        empty->setForeground(QColor(ChatTheme::textMuted()));
        m_modelResultList->addItem(empty);
    } else if (filtering && matches >= kMaxVisibleMatches) {
        auto *more = new QListWidgetItem(i18n("Type more to narrow the list"));
        more->setFlags(Qt::NoItemFlags);
        more->setData(Qt::UserRole, -1);
        more->setForeground(QColor(ChatTheme::textMuted()));
        m_modelResultList->addItem(more);
    }

    if (select) {
        m_modelResultList->setCurrentItem(select);
        m_modelMenuSelection = m_modelResultList->row(select);
    } else {
        m_modelMenuSelection = -1;
    }
}

void ChatWidget::applyModelMenuFilter()
{
    // Keep the popup geometry still while typing: rebuilding the list into a
    // shrinking window would walk the filter box down toward the chip on every
    // keystroke.
    fillModelResultList();
}

void ChatWidget::moveModelMenuSelection(int delta)
{
    QListWidget *activeList = m_modelPickerTabs && m_modelPickerTabs->currentIndex() == 1
        ? m_acpAgentResultList.data() : m_modelResultList.data();
    if (!activeList || activeList->count() == 0) {
        return;
    }

    QList<int> candidates;
    for (int i = 0; i < activeList->count(); ++i) {
        QListWidgetItem *item = activeList->item(i);
        if (item && item->flags().testFlag(Qt::ItemIsEnabled) && item->data(Qt::UserRole).toInt() >= 0) {
            candidates.append(i);
        }
    }
    if (candidates.isEmpty()) {
        return;
    }

    int idx = 0;
    const int current = activeList->currentRow();
    const int pos = candidates.indexOf(current);
    if (pos < 0) {
        idx = delta > 0 ? 0 : candidates.size() - 1;
    } else {
        idx = (pos + delta + candidates.size()) % candidates.size();
    }
    m_modelMenuSelection = candidates.at(idx);
    activeList->setCurrentRow(m_modelMenuSelection);
    if (QListWidgetItem *item = activeList->item(m_modelMenuSelection)) {
        activeList->scrollToItem(item, QAbstractItemView::EnsureVisible);
    }
}

void ChatWidget::selectModel(Provider provider, const QString &model)
{
    // Choosing an ordinary model is the explicit way out of a two-model turn.
    m_settings.orchestration.enabled = false;
    m_settings.provider = provider;
    m_preferredProvider = provider;
    switch (provider) {
    case Provider::OpenAI:
        m_settings.openaiModel = model;
        break;
    case Provider::OpenRouter:
        m_settings.openrouterModel = model;
        break;
    case Provider::DeepSeek:
        m_settings.deepseekModel = model;
        break;
    case Provider::OpenAICompatible:
        m_settings.openaiCompatibleModel = model;
        break;
    case Provider::ClaudeCompatible:
        m_settings.claudeCompatibleModel = model;
        break;
    case Provider::OpenCode:
        m_settings.opencodeModel = model;
        break;
    case Provider::Kilo:
        m_settings.kiloModel = model;
        break;
    case Provider::Acp:
        {
        bool selectedInstalledAgent = false;
        if (m_settings.apiFormat == ApiFormat::AcpNative) {
            const QJsonArray installed = QJsonDocument::fromJson(m_settings.acpInstalledAgents.toUtf8()).array();
            for (const QJsonValue &value : installed) {
                const QJsonObject agent = value.toObject();
                if (agent.value(u"name"_s).toString() != model) continue;
                selectedInstalledAgent = true;
                // Registry agents speak native ACP over the child process's
                // stdio streams; selecting one must not retain an HTTP mode.
                m_settings.apiFormat = ApiFormat::AcpNative;
                m_settings.acpAgentId = agent.value(u"id"_s).toString();
                m_settings.acpCommand = agent.value(u"command"_s).toString();
                QStringList args;
                for (const QJsonValue &arg : agent.value(u"args"_s).toArray()) args.append(arg.toString());
                m_settings.acpArgs = args.join(u" "_s);
                break;
            }
        }
        if (!selectedInstalledAgent) m_settings.acpModel = model;
        break;
        }
    case Provider::Grok:
    default:
        m_settings.grokModel = model;
        break;
    }
    updateModelSelectorLabel();
    updateTokenDisplay();
    applyProviderToCombos();
    updateReasoningEffortButton();
    m_agent.setSettings(m_settings);
    if (provider != Provider::Acp && !model.trimmed().isEmpty()) {
        m_agent.fetchModelMetadata(provider, model);
    }
    Q_EMIT settingsChanged(m_settings);
    if (m_modelPopup) {
        m_modelPopup->close();
    }
}

Settings ChatWidget::settingsForAcpAgent(const QString &agentId) const
{
    Settings agentSettings = m_settings;
    agentSettings.provider = Provider::Acp;
    agentSettings.apiFormat = ApiFormat::AcpNative;
    agentSettings.acpAgentId = agentId;
    if (agentId != m_settings.acpAgentId) {
        // The configured model belongs to the agent the settings point at.
        // Carrying it over would make this other agent look like it already
        // advertises a catalogue, and its live models are never fetched.
        agentSettings.acpModel.clear();
    }
    const QJsonArray installed = QJsonDocument::fromJson(m_settings.acpInstalledAgents.toUtf8()).array();
    for (const QJsonValue &value : installed) {
        const QJsonObject agent = value.toObject();
        if (agent.value(u"id"_s).toString() != agentId) {
            continue;
        }
        agentSettings.acpCommand = agent.value(u"command"_s).toString();
        QStringList args;
        for (const QJsonValue &arg : agent.value(u"args"_s).toArray()) {
            args.append(arg.toString());
        }
        agentSettings.acpArgs = args.join(u" "_s);
        agentSettings.acpApiKeyEnv = agent.value(u"apiKeyEnv"_s).toString();
        return agentSettings;
    }
    const AcpAgentPreset preset = acpAgentPreset(agentId);
    if (preset.id != u"custom"_s && !preset.command.isEmpty()) {
        agentSettings.acpCommand = preset.command;
        agentSettings.acpArgs = preset.args;
        agentSettings.acpApiKeyEnv = preset.apiKeyEnv;
    }
    return agentSettings;
}

// Registry entries saved before binary downloads were implemented only record
// the relative command ("<./agy_acp_server.par>") and never unpacked the
// archive. Selecting such an agent would fail with "No such file or directory",
// so install it on demand before asking it for its model catalogue.
bool ChatWidget::ensureAcpBinaryInstalled(const QString &agentId)
{
    if (agentId.isEmpty()) {
        return false;
    }
    if (m_acpBinaryInstaller) {
        return m_acpInstallingAgentId == agentId;
    }

    const QJsonArray installed = QJsonDocument::fromJson(m_settings.acpInstalledAgents.toUtf8()).array();
    for (const QJsonValue &value : installed) {
        const QJsonObject agent = value.toObject();
        if (agent.value(u"id"_s).toString() != agentId) {
            continue;
        }
        const bool isBinary = agent.value(u"distributionType"_s).toString() == u"binary"_s
            || !agent.value(u"binaryArchiveUrl"_s).toString().isEmpty();
        if (!isBinary) {
            return false;
        }
        const Settings agentSettings = settingsForAcpAgent(agentId);
        // When Antigravity resolves to the native `agy` CLI instead of the
        // legacy `agy_acp_server.par` archive, no archive unpack or 4KB page
        // shim is needed.
        if (acpAgentIsLegacyAntigravityServer(agentSettings)) {
            const QString resolved = AcpClient::resolvedCommand(agentSettings);
            if (!resolved.isEmpty()
                && !QFileInfo(resolved).fileName().contains(u"agy_acp_server"_s, Qt::CaseInsensitive)) {
                return false;
            }
        }
        if (!acpInstalledBinaryCommand(agentSettings).isEmpty()) {
            if (acpAgentIsLegacyAntigravityServer(agentSettings) && acpNeedsPageShim()) {
                acpEnsurePageShim(acpBinaryInstallDir(agentId));
            }
            return false;
        }

        auto *installer = new AcpBinaryInstaller(agent, acpCurrentPlatformKey(),
                                                 nullptr, this);
        m_acpBinaryInstaller = installer;
        m_acpInstallingAgentId = agentId;
        const QString name = agent.value(u"name"_s).toString();
        showInfoMessage(i18n("Installing %1…", name), false);

        connect(installer, &AcpBinaryInstaller::finished, this,
                [this, installer, agentId, name](const QJsonObject &installedAgent) {
            QJsonArray agents = QJsonDocument::fromJson(m_settings.acpInstalledAgents.toUtf8()).array();
            for (qsizetype i = agents.size() - 1; i >= 0; --i) {
                if (agents.at(i).toObject().value(u"id"_s).toString() == agentId) {
                    agents.removeAt(i);
                }
            }
            agents.append(installedAgent);
            m_settings.acpInstalledAgents = QString::fromUtf8(QJsonDocument(agents).toJson(QJsonDocument::Compact));
            if (m_settings.acpAgentId == agentId) {
                const AcpAgentPreset launch = acpAgentLaunchLine(m_settings, agentId);
                if (!launch.command.isEmpty()) {
                    m_settings.acpCommand = launch.command;
                    m_settings.acpArgs = launch.args;
                    m_settings.acpApiKeyEnv = launch.apiKeyEnv;
                }
                m_agent.setSettings(m_settings);
            }
            Q_EMIT settingsChanged(m_settings);
            showInfoMessage(i18n("Installed %1.", name), false);

            if (m_acpBinaryInstaller == installer) {
                m_acpBinaryInstaller = nullptr;
                m_acpInstallingAgentId.clear();
            }
            installer->deleteLater();
            QTimer::singleShot(0, this, [this, agentId]() {
                requestAcpAgentModels(agentId);
            });
        });
        connect(installer, &AcpBinaryInstaller::failed, this,
                [this, installer, name](const QString &message) {
            showInfoMessage(i18n("Could not install %1: %2", name, message), true);
            if (m_acpBinaryInstaller == installer) {
                m_acpBinaryInstaller = nullptr;
                m_acpInstallingAgentId.clear();
            }
            installer->deleteLater();
        });
        installer->start();
        return true;
    }
    return false;
}

void ChatWidget::requestAcpAgentModels(const QString &agentId)
{
    if (agentId.isEmpty() || m_acpModelsLoading == agentId) {
        return;
    }
    if (ensureAcpBinaryInstalled(agentId)) {
        return;
    }
    if (agentId == m_settings.acpAgentId && m_agent.acpClient()) {
        AcpClient *live = m_agent.acpClient();
        const bool liveHasModels = !m_modelCatalog.value(Provider::Acp).isEmpty();
        if (live->isReady() && liveHasModels) {
            // The running session already reported its catalogue. Re-read it
            // instead of spawning a second copy of the agent.
            m_acpModelsLoading = agentId;
            m_agent.fetchAcpModels();
            return;
        }
        if (!live->isReady()) {
            // Stopped, failed, or still handshaking. start() (or the in-flight
            // session/new) is what delivers this agent's models.
            m_acpModelsLoading = agentId;
            m_agent.fetchAcpModels();
            return;
        }
        // Ready, but the session advertised nothing. Fall through and ask a
        // fresh process; re-emitting the empty list is what left the menu on
        // "No models" after the click.
    }

    if (!acpAgentAvailableModels(settingsForAcpAgent(agentId), agentId).isEmpty()) {
        return;
    }
    if (m_acpModelProbe) {
        m_acpModelProbe->disconnect(this);
        m_acpModelProbe->stop();
        m_acpModelProbe->deleteLater();
        m_acpModelProbe = nullptr;
    }
    auto *client = new AcpClient(this);
    m_acpModelProbe = client;
    m_acpModelsLoading = agentId;
    client->setSettings(settingsForAcpAgent(agentId));
    client->setWorkspace(m_agent.workspace());
    connect(client, &AcpClient::modelsReceived, this, [this, client, agentId, popupWeak = QPointer<QWidget>(m_modelPopup)](const QStringList &models) {
        if (m_acpModelsLoading == agentId) {
            m_acpModelsLoading.clear();
        }
        if (!models.isEmpty()) {
            QJsonDocument doc = QJsonDocument::fromJson(m_settings.acpAgentModels.toUtf8());
            QJsonObject agentModels = doc.isObject() ? doc.object() : QJsonObject();
            QJsonArray modelsArray;
            for (const QString &model : models) {
                modelsArray.append(model);
            }
            agentModels.insert(agentId, modelsArray);
            m_settings.acpAgentModels = QString::fromUtf8(QJsonDocument(agentModels).toJson(QJsonDocument::Compact));
            Q_EMIT settingsChanged(m_settings);
        }
        if (popupWeak) {
            fillModelResultList();
        }
        client->stop();
        client->deleteLater();
        if (m_acpModelProbe == client) {
            m_acpModelProbe = nullptr;
        }
    });
    connect(client, &AcpClient::failed, this, [this, client, agentId, popupWeak = QPointer<QWidget>(m_modelPopup)](const QString &error) {
        if (m_acpModelsLoading == agentId) {
            m_acpModelsLoading.clear();
        }
        showInfoMessage(i18n("Could not load models: %1", error), true);
        if (popupWeak) {
            fillModelResultList();
        }
        client->deleteLater();
        if (m_acpModelProbe == client) {
            m_acpModelProbe = nullptr;
        }
    });
    client->start();
}

void ChatWidget::selectAcpAgentAndModel(const QString &agentId, const QString &model)
{
    // First select the agent (sets up command, args, etc.)
    // Try installed agents first
    const QJsonArray installed = QJsonDocument::fromJson(m_settings.acpInstalledAgents.toUtf8()).array();
    bool foundInInstalled = false;
    for (const QJsonValue &value : installed) {
        const QJsonObject agent = value.toObject();
        if (agent.value(u"id"_s).toString() != agentId) continue;
        // Registry agents speak native ACP over the child process's
        // stdio streams; selecting one must not retain an HTTP mode.
        m_settings.apiFormat = ApiFormat::AcpNative;
        m_settings.acpAgentId = agent.value(u"id"_s).toString();
        m_settings.acpCommand = agent.value(u"command"_s).toString();
        QStringList args;
        for (const QJsonValue &arg : agent.value(u"args"_s).toArray()) args.append(arg.toString());
        m_settings.acpArgs = args.join(u" "_s);
        m_settings.acpApiKeyEnv = agent.value(u"apiKeyEnv"_s).toString();
        foundInInstalled = true;
        break;
    }

    // If not found in installed agents, try presets
    if (!foundInInstalled) {
        const AcpAgentPreset preset = acpAgentPreset(agentId);
        if (preset.id != u"custom"_s) {
            m_settings.apiFormat = ApiFormat::AcpNative;
            m_settings.acpAgentId = preset.id;
            m_settings.acpCommand = preset.command;
            m_settings.acpArgs = preset.args;
            m_settings.acpApiKeyEnv = preset.apiKeyEnv;
        } else {
            // Custom agent - use the provided agentId
            m_settings.apiFormat = ApiFormat::AcpNative;
            m_settings.acpAgentId = agentId;
            // Keep existing command and args from settings
        }
    }

    // Then set the model for this agent
    m_settings.acpModel = model;
    m_settings.provider = Provider::Acp;
    m_preferredProvider = Provider::Acp;

    // Clear the model view mode
    m_acpAgentModelViewAgentId.clear();
    m_acpAgentModelViewAgentName.clear();

    updateModelSelectorLabel();
    updateTokenDisplay();
    applyProviderToCombos();
    updateReasoningEffortButton();
    m_agent.setSettings(m_settings);
    Q_EMIT settingsChanged(m_settings);
    if (m_modelPopup) {
        m_modelPopup->close();
    }
}

void ChatWidget::showSettingsMenu()
{
    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    // Permission Mode
    auto *permMenu = menu.addMenu(i18n("Permission Mode"));
    permMenu->setStyleSheet(menu.styleSheet());
    auto *permGroup = new QActionGroup(&menu);
    for (int i = 0; i < m_permission->count(); ++i) {
        auto *action = permMenu->addAction(m_permission->itemText(i));
        action->setCheckable(true);
        action->setChecked(m_permission->currentIndex() == i);
        action->setData(i);
        permGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, i]() {
            m_permission->setCurrentIndex(i);
        });
    }

    // Sandbox Profile
    auto *sandboxMenu = menu.addMenu(i18n("Sandbox Profile"));
    sandboxMenu->setStyleSheet(menu.styleSheet());
    auto *sandboxGroup = new QActionGroup(&menu);
    for (int i = 0; i < m_sandbox->count(); ++i) {
        auto *action = sandboxMenu->addAction(m_sandbox->itemText(i));
        action->setCheckable(true);
        action->setChecked(m_sandbox->currentIndex() == i);
        action->setData(i);
        sandboxGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, i]() {
            m_sandbox->setCurrentIndex(i);
        });
    }

    // Plan Mode
    auto *planAction = menu.addAction(i18n("Plan Mode (Read-only)"));
    planAction->setCheckable(true);
    planAction->setChecked(m_settings.planMode);
    connect(planAction, &QAction::triggered, this, &ChatWidget::togglePlanMode);

    // Agent Mode
    auto *modeMenu = menu.addMenu(i18n("Mode"));
    modeMenu->setStyleSheet(menu.styleSheet());
    auto *modeGroup = new QActionGroup(&menu);
    for (int i = 0; i < m_mode->count(); ++i) {
        auto *action = modeMenu->addAction(m_mode->itemText(i));
        action->setCheckable(true);
        action->setChecked(m_mode->currentIndex() == i);
        modeGroup->addAction(action);
        connect(action, &QAction::triggered, this, [this, i]() {
            m_mode->setCurrentIndex(i);
        });
    }
    const QStringList customModes = m_agent.modeRegistry()->customModeIds();
    if (!customModes.isEmpty()) {
        modeMenu->addSeparator();
        for (const QString &id : customModes) {
            const int index = m_mode->findData(id);
            if (index < 0) {
                continue;
            }
            auto *action = modeMenu->addAction(m_mode->itemText(index));
            action->setCheckable(true);
            action->setChecked(m_mode->currentIndex() == index);
            modeGroup->addAction(action);
            connect(action, &QAction::triggered, this, [this, index]() {
                m_mode->setCurrentIndex(index);
            });
        }
    }

    // ACP Model Selection (top-level when using ACP provider)
    if (m_settings.provider == Provider::Acp || m_preferredProvider == Provider::Acp) {
        auto *acpModelMenu = menu.addMenu(i18n("ACP Model"));
        acpModelMenu->setStyleSheet(menu.styleSheet());

        QStringList availableModels = acpAgentAvailableModels(m_settings, QString());

        for (const QString &model : availableModels) {
            auto *modelAction = acpModelMenu->addAction(model);
            modelAction->setData(model);
            connect(modelAction, &QAction::triggered, this, [this, model, &menu]() {
                m_settings.provider = Provider::Acp;
                m_preferredProvider = Provider::Acp;
                m_settings.acpModel = model;
                updateModelSelectorLabel();
                updateTokenDisplay();
                m_agent.setSettings(m_settings);
                Q_EMIT settingsChanged(m_settings);
                menu.close();
            });
        }

        if (!availableModels.isEmpty()) {
            acpModelMenu->addSeparator();
        }

        // Refresh models from running ACP agent
        auto *refreshModelsAction = acpModelMenu->addAction(i18n("Refresh from Agent…"));
        connect(refreshModelsAction, &QAction::triggered, this, [this, &menu]() {
            m_agent.fetchAcpModels();
            showInfoMessage(i18n("Fetching models from ACP agent…"), false);
            menu.close();
        });

        auto *modelInputAction = new QWidgetAction(acpModelMenu);
        auto *modelInput = new QLineEdit(acpModelMenu);
        modelInput->setPlaceholderText(i18n("Custom model identifier..."));
        modelInput->setText(m_settings.acpModel);
        modelInput->setMinimumWidth(240);
        modelInputAction->setDefaultWidget(modelInput);
        acpModelMenu->addAction(modelInputAction);
        connect(modelInput, &QLineEdit::returnPressed, this, [this, modelInput, &menu]() {
            m_settings.provider = Provider::Acp;
            m_preferredProvider = Provider::Acp;
            m_settings.acpModel = modelInput->text().trimmed();
            updateModelSelectorLabel();
            updateTokenDisplay();
            m_agent.setSettings(m_settings);
            Q_EMIT settingsChanged(m_settings);
            menu.close();
        });
    }

    // ACP Agent configuration
    auto *acpMenu = menu.addMenu(i18n("ACP Agent"));
    acpMenu->setStyleSheet(menu.styleSheet());

    // Agent selection. Installed registry agents (OpenCode V2, Kilo, …) are not
    // presets, so take them from the same list the settings page offers; a menu
    // built only from presets left the running agent unlisted and unswitchable.
    const QList<AcpAgentPreset> acpAgents = acpAgentChoices(m_settings);

    for (const AcpAgentPreset &preset : acpAgents) {
        auto *action = acpMenu->addAction(preset.label);
        action->setData(preset.id);
        action->setCheckable(true);
        action->setChecked(m_settings.acpAgentId == preset.id);
        connect(action, &QAction::triggered, this, [this, id = preset.id, &menu]() {
            const bool agentChanged = m_settings.acpAgentId != id;
            m_settings.acpAgentId = id;
            // A model/effort id belongs to one agent's catalogue. Carrying the
            // previous agent's selection into a newly selected agent makes its
            // --model flag or set_config_option invalid.
            if (agentChanged) {
                m_settings.acpModel.clear();
                m_settings.acpEffort.clear();
            }
            m_settings.provider = Provider::Acp;
            m_preferredProvider = Provider::Acp;
            // Update command, args, and env from the registry entry or preset.
            // An empty command means the agent is unknown to both, so the typed
            // launch line is left alone.
            const AcpAgentPreset launch = acpAgentLaunchLine(m_settings, id);
            if (!launch.command.isEmpty()) {
                m_settings.acpCommand = launch.command;
                m_settings.acpArgs = launch.args;
                m_settings.acpApiKeyEnv = launch.apiKeyEnv;
            }
            m_agent.setSettings(m_settings);
            Q_EMIT settingsChanged(m_settings);
            menu.close();
        });
    }

    acpMenu->addSeparator();

    // Auto-approve tools that still prompt
    auto *autoApproveMenu = menu.addMenu(i18n("Auto-approve tools"));
    autoApproveMenu->setStyleSheet(menu.styleSheet());
    for (const QString &tool : allBuiltInToolNames()) {
        auto *action = autoApproveMenu->addAction(tool);
        action->setCheckable(true);
        action->setChecked(m_settings.autoApproveTools.contains(tool));
        connect(action, &QAction::triggered, this, [this, tool, action]() {
            applyAutoApproveTool(tool, action->isChecked());
        });
    }
    autoApproveMenu->addSeparator();
    if (m_agent.mcpManager()) {
        for (const McpTool &tool : m_agent.mcpManager()->tools()) {
            const QString qualified = tool.qualifiedName();
            auto *action = autoApproveMenu->addAction(qualified);
            action->setCheckable(true);
            action->setChecked(m_agent.mcpManager()->autoApprovedTools().contains(qualified));
            connect(action, &QAction::triggered, this, [this, action, tool] {
                setMcpToolAutoApproved(tool, action->isChecked());
            });
        }
    }

    // Thinking Mode
    auto *thinkingAction = menu.addAction(i18n("Thinking Mode"));
    thinkingAction->setCheckable(true);
    thinkingAction->setChecked(m_settings.thinkingMode);
    connect(thinkingAction, &QAction::triggered, this, [this](bool checked) {
        m_thinking->setChecked(checked);
    });

    menu.addSeparator();
    auto *fullSettingsAction = menu.addAction(i18n("Full Configuration…"));
    connect(fullSettingsAction, &QAction::triggered, this, &ChatWidget::configureRequested);

    menu.exec(m_configure->mapToGlobal(QPoint(0, m_configure->height() + 2)));
}

void ChatWidget::populateModes()
{
    const QString previous = m_mode->currentData().toString();
    m_updatingCombos = true;
    m_mode->clear();
    for (const ModeDefinition &mode : m_agent.modeRegistry()->modes()) {
        m_mode->addItem(mode.name, mode.id);
    }
    int index = previous.isEmpty() ? -1 : m_mode->findData(previous);
    if (index < 0) {
        index = m_mode->findData(m_settings.agentMode);
    }
    if (index < 0) {
        index = m_mode->findData(QStringLiteral("code"));
    }
    m_mode->setCurrentIndex(qMax(0, index));
    m_updatingCombos = false;
}

void ChatWidget::refreshModeButton()
{
    const ModeDefinition mode = m_agent.modeRegistry()->modeOrDefault(m_settings.agentMode);
    QString label = mode.name;
    if (m_settings.planMode) {
        label += i18n(" · Plan");
    }
    m_modeButton->setText(label);
    m_modeButton->setToolTip(mode.description.isEmpty() ? i18n("Agent mode") : mode.description);
}

void ChatWidget::refreshPermissionButton()
{
    if (!m_permissionButton) {
        return;
    }
    m_permissionButton->setText(permissionModeLabel(m_settings.permissionMode));
}

void ChatWidget::showPermissionMenu()
{
    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    auto *group = new QActionGroup(&menu);
    for (int i = 0; i < m_permission->count(); ++i) {
        QAction *action = menu.addAction(m_permission->itemText(i));
        action->setCheckable(true);
        action->setChecked(m_permission->currentIndex() == i);
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, i]() {
            m_permission->setCurrentIndex(i);
        });
    }
    menu.exec(m_permissionButton->mapToGlobal(QPoint(0, -m_permissionButton->height())));
}

void ChatWidget::applyMode(const QString &modeId)
{
    if (modeId.isEmpty() || modeId == m_settings.agentMode) {
        return;
    }
    m_settings.agentMode = modeId;
    m_agent.setMode(modeId);
    m_agent.setSettings(m_settings);
    refreshModeButton();
    Q_EMIT settingsChanged(m_settings);
    showInfoMessage(i18n("Mode: %1", m_agent.activeMode().name), false);
}

void ChatWidget::applyAutoApproveTool(const QString &toolName, bool enabled)
{
    if (enabled) {
        if (!m_settings.autoApproveTools.contains(toolName)) {
            m_settings.autoApproveTools.append(toolName);
        }
    } else {
        m_settings.autoApproveTools.removeAll(toolName);
    }
    m_agent.setSettings(m_settings);
    Q_EMIT settingsChanged(m_settings);
}

void ChatWidget::setMcpToolAutoApproved(const McpTool &tool, bool enabled)
{
    McpManager *manager = m_agent.mcpManager();
    if (!manager) {
        return;
    }
    QList<McpServerConfig> updated = manager->servers();
    for (McpServerConfig &config : updated) {
        if (config.name != tool.server) {
            continue;
        }
        if (enabled) {
            if (!config.alwaysAllow.contains(tool.name)) {
                config.alwaysAllow.append(tool.name);
            }
        } else {
            config.alwaysAllow.removeAll(tool.name);
        }
    }
    // Apply first, then persist the applied list. Saving before setServers()
    // serialized the old m_configs and the toggle reverted on reload.
    manager->setServers(updated);
    manager->saveToDisk();
}

void ChatWidget::showModeMenu()
{
    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    auto *group = new QActionGroup(&menu);
    const QList<ModeDefinition> modes = m_agent.modeRegistry()->modes();
    bool addedSeparator = false;
    for (const ModeDefinition &mode : modes) {
        if (!mode.builtIn && !addedSeparator) {
            menu.addSeparator();
            addedSeparator = true;
        }
        QAction *action = menu.addAction(mode.icon.isEmpty() ? mode.name : QStringLiteral("%1  %2").arg(mode.icon, mode.name));
        action->setCheckable(true);
        action->setChecked(mode.id == m_settings.agentMode);
        action->setToolTip(mode.description);
        group->addAction(action);
        connect(action, &QAction::triggered, this, [this, id = mode.id] {
            applyMode(id);
        });
    }

    menu.addSeparator();
    QAction *planAction = menu.addAction(i18n("Plan Mode (Read-only)"));
    planAction->setCheckable(true);
    planAction->setChecked(m_settings.planMode);
    connect(planAction, &QAction::triggered, this, &ChatWidget::togglePlanMode);

    const QStringList customModes = m_agent.modeRegistry()->customModeIds();
    if (!customModes.isEmpty()) {
        menu.addSeparator();
        QAction *manage = menu.addAction(i18n("Custom modes live in .kateai/modes/"));
        manage->setEnabled(false);
    }

    menu.exec(m_modeButton->mapToGlobal(QPoint(0, m_modeButton->height() + 2)));
}

void ChatWidget::updateTeamButton()
{
    const int running = m_agent.runningSubtaskCount();
    // The button is the panel's sub-agent indicator, so it says what the
    // sub-agents are doing, not merely that the team exists. Wide enough for
    // the longest plural form: the old 96px cap clipped the label in most
    // locales.
    m_teamButton->setText(running > 0 ? i18np("%1 sub-agent is working for you", "%1 sub-agents are working for you", running)
                                      : i18n("Agents"));
    m_teamButton->setAccessibleName(running > 0 ? i18np("Agent team, %1 sub-agent running", "Agent team, %1 sub-agents running", running)
                                                : i18n("Agent team"));
    m_teamButton->setToolTip(running > 0
                                 ? i18np("The orchestrator delegated work to %1 sub-agent. Sub-agents read, edit and run "
                                         "commands in your workspace, each under the same permission rules. Click to see "
                                         "the team.",
                                         "The orchestrator delegated work to %1 sub-agents. Sub-agents read, edit and run "
                                         "commands in your workspace, each under the same permission rules. Click to see "
                                         "the team.",
                                         running)
                                 : i18n("Agent team"));
    styleTeamButton();
    // The flash is the "something is delegated" signal: it only runs while
    // sub-agents are actually in flight, so a button that is always on stops
    // meaning anything.
    if (running > 0) {
        if (!m_teamFlashTimer->isActive()) {
            m_teamFlashTimer->start();
        }
    } else {
        m_teamFlashTimer->stop();
        m_teamFlashTick = 0;
    }
}

void ChatWidget::styleTeamButton()
{
    if (m_agent.runningSubtaskCount() <= 0) {
        m_teamButton->setStyleSheet(ChatTheme::headerIconButton());
        return;
    }
    // Cycle accent -> warning -> success so the delegation is impossible to
    // miss without an animation framework: the labels swap a stylesheet, the
    // same trick the transcript pills use.
    const QString colors[3] = {ChatTheme::accent(), ChatTheme::warning(), ChatTheme::success()};
    const QString color = colors[m_teamFlashTick % 3];
    m_teamButton->setStyleSheet(
        QStringLiteral(
            "QPushButton { background: transparent; border: 1px solid transparent; border-radius: 6px;"
            " color: %1; padding: 0 12px; font-size: 11px; font-weight: 600; }"
            "QPushButton:hover { background-color: %2; border-color: %3; }")
            .arg(color, ChatTheme::windowHover(), ChatTheme::windowBorder()));
}

void ChatWidget::addSuggestionCard(const QString &id, const Suggestion &suggestion, bool running)
{
    if (m_suggestionWidgets.contains(id)) {
        return;
    }
    auto *card = new SuggestionWidget(id, m_transcriptContainer);
    // The agent may anchor the suggestion to a workspace-relative path; resolve
    // it so Accept opens the right file even when the agent wrote "src/…".
    Suggestion anchored = suggestion;
    if (!anchored.path.isEmpty() && !QFileInfo(anchored.path).isAbsolute()) {
        const QString workspace = m_agent.workspace();
        if (!workspace.isEmpty()) {
            anchored.path = QDir(workspace).absoluteFilePath(anchored.path);
        }
    }
    card->setSuggestion(anchored.text, anchored.path, anchored.line);
    // Live while its tool is still running: the advice is on screen already,
    // but the call carrying it has not reported back yet.
    if (running) {
        card->setRunning();
    }
    connect(card, &SuggestionWidget::accepted, this, [this](const QString &, const QString &path, int line) {
        // Accept means "show me": jump to the anchored line when there is one.
        // The card itself records the decision, so there is nothing to do here
        // besides taking the user there.
        if (!path.isEmpty()) {
            Q_EMIT openFileAtLineRequested(path, line);
        }
    });
    connect(card, &SuggestionWidget::dismissed, this, [this](const QString &cardId) {
        removeSuggestionCard(cardId);
    });
    m_suggestionWidgets.insert(id, card);
    m_suggestionOrder.append(card);
    appendTranscriptWidget(card);
    // Suggestion cards are transcript widgets with their own browsers; keep
    // only the recent ones in a very long session.
    constexpr int kMaxSuggestionCards = 100;
    while (m_suggestionOrder.size() > kMaxSuggestionCards
           && !(m_transcriptVirtualizer && m_transcriptVirtualizer->isActive())) {
        SuggestionWidget *oldest = m_suggestionOrder.first();
        if (!oldest) {
            m_suggestionOrder.removeFirst();
            continue;
        }
        const QString oldestId = oldest->suggestionId();
        m_suggestionWidgets.remove(oldestId);
        m_suggestionOrder.removeFirst();
        if (m_transcriptLayout) {
            m_transcriptLayout->removeWidget(oldest);
        }
        oldest->hide();
        oldest->setParent(nullptr);
        oldest->deleteLater();
    }
    applyTranscriptCollapse();
    scrollToBottom();
}

void ChatWidget::addSuggestionErrorCard(const QString &id, const QString &message)
{
    if (m_suggestionWidgets.contains(id)) {
        return;
    }
    auto *card = new SuggestionWidget(id, m_transcriptContainer);
    card->setError(message);
    m_suggestionWidgets.insert(id, card);
    m_suggestionOrder.append(card);
    appendTranscriptWidget(card);
    // Suggestion cards are transcript widgets with their own browsers; keep
    // only the recent ones in a very long session.
    constexpr int kMaxSuggestionCards = 100;
    while (m_suggestionOrder.size() > kMaxSuggestionCards
           && !(m_transcriptVirtualizer && m_transcriptVirtualizer->isActive())) {
        SuggestionWidget *oldest = m_suggestionOrder.first();
        if (!oldest) {
            m_suggestionOrder.removeFirst();
            continue;
        }
        const QString oldestId = oldest->suggestionId();
        m_suggestionWidgets.remove(oldestId);
        m_suggestionOrder.removeFirst();
        if (m_transcriptLayout) {
            m_transcriptLayout->removeWidget(oldest);
        }
        oldest->hide();
        oldest->setParent(nullptr);
        oldest->deleteLater();
    }
    applyTranscriptCollapse();
    scrollToBottom();
}

void ChatWidget::removeSuggestionCard(const QString &id)
{
    auto *card = m_suggestionWidgets.take(id);
    if (!card) {
        return;
    }
    m_suggestionOrder.removeAll(card);
    if (m_transcriptLayout) {
        m_transcriptLayout->removeWidget(card);
    }
    card->deleteLater();
    applyTranscriptCollapse();
}

void ChatWidget::clearSuggestionCards()
{
    // The generic transcript teardown deletes the widgets, but the hashes would
    // keep pointing at freed cards unless they are emptied here.
    const QList<SuggestionWidget *> cards = m_suggestionWidgets.values();
    for (auto *card : cards) {
        m_suggestionOrder.removeAll(card);
        if (m_transcriptLayout) {
            m_transcriptLayout->removeWidget(card);
        }
        card->deleteLater();
    }
    m_suggestionWidgets.clear();
    m_suggestionOrder.clear();
}

void ChatWidget::showQuestionCard(const PermissionRequest &request)
{
    QJsonObject args;
    const QJsonDocument argsDoc = QJsonDocument::fromJson(request.details.toUtf8());
    if (argsDoc.isObject()) {
        args = argsDoc.object();
    }
    QString questionText = request.questionText.trimmed();
    if (questionText.isEmpty() && !args.isEmpty()) {
        questionText = questionTextFromToolArguments(args);
    }
    // ACP can carry the question as plain text rather than JSON. Never render
    // a card whose only content is the literal tool name.
    if (questionText.isEmpty() && !request.details.trimmed().isEmpty()
        && !request.details.trimmed().startsWith(u'{')) {
        questionText = request.details.trimmed();
    }
    if (questionText.isEmpty() && !request.summary.isEmpty()
        && request.summary != request.toolName && request.summary != request.originalToolName) {
        questionText = request.summary;
    }
    if (questionText.isEmpty()) {
        questionText = i18n("The agent is waiting for your answer.");
    }
    const bool hadExplicitOptions = !request.questionOptions.isEmpty();
    QStringList options = request.questionOptions;
    if (options.isEmpty() && !args.isEmpty()) {
        options = questionOptionsFromToolArguments(args);
    }
    bool allowFreeform = request.allowFreeform;
    if (options.isEmpty()) {
        // A card with neither chips nor a text box cannot be answered.
        allowFreeform = true;
    } else if (!hadExplicitOptions
               && (args.contains(u"allow_freeform"_s) || args.contains(u"allowFreeform"_s))) {
        allowFreeform = questionAllowFreeformFromToolArguments(args, request.allowFreeform);
    }

    if (auto *existing = m_questionWidgets.value(request.toolCallId)) {
        if (!existing->isAnswered()) {
            existing->setQuestion(questionText, options, allowFreeform);
            existing->show();
            updateIntentDockVisibility();
            m_turnStatus->setActivity(i18n("Waiting for your answer"));
            setWorkingIndicator(false);
            scrollToBottom();
            return;
        }
        m_questionWidgets.remove(request.toolCallId);
    }

    auto *card = new QuestionWidget(request.toolCallId, m_intentDock);
    card->setQuestion(questionText, options, allowFreeform);
    connect(card, &QuestionWidget::answered, this, [this, card](const QString &questionCallId, const QString &answer) {
        // The agent resumes from the answer: the tool result *is* the user's
        // words, so there is nothing else to hand back. A sub-agent's question
        // is routed to that child instead of the parent's parked turn.
        if (m_subtaskQuestionTaskIds.contains(questionCallId)) {
            const QString taskId = m_subtaskQuestionTaskIds.take(questionCallId);
            m_agent.answerSubtaskQuestion(taskId, answer);
        } else {
            m_agent.answerQuestion(answer);
        }
        // The card is becoming transcript history, not a live request. Drop it
        // from the routing map so turn-end cleanup cannot delete an answered
        // card and so the map cannot grow one entry per question.
        m_questionWidgets.remove(questionCallId);
        retireIntentWidget(card);
        updateSendButtonState();
        m_prompt->setFocus();
    });
    m_questionWidgets.insert(request.toolCallId, card);
    m_questionOrder.append(card);
    addIntentWidget(card);
    m_turnStatus->setActivity(i18n("Waiting for your answer"));
    setWorkingIndicator(false);
    scrollToBottom();
}

void ChatWidget::removeQuestionCard(const QString &toolCallId)
{
    auto *card = m_questionWidgets.take(toolCallId);
    if (!card) {
        return;
    }
    m_questionOrder.removeAll(card);
    if (m_intentDockLayout) {
        m_intentDockLayout->removeWidget(card);
    }
    card->hide();
    card->deleteLater();
    updateIntentDockVisibility();
}

void ChatWidget::clearQuestionCards(const QString &keepId)
{
    // Called when a turn ends: a question that was never answered must not sit
    // in the dock offering buttons that can no longer resume anything. The
    // exception is an agent-side ACP question tool: its turn may end before the
    // user answers, and the answer still becomes the next prompt.
    const QList<QuestionWidget *> cards = m_questionWidgets.values();
    for (auto *card : cards) {
        if (card->questionCallId() == keepId) {
            continue;
        }
        m_questionWidgets.remove(card->questionCallId());
        m_questionOrder.removeAll(card);
        if (m_intentDockLayout) {
            m_intentDockLayout->removeWidget(card);
        }
        // removeWidget() only unregisters the card: it stays a visible child
        // of the dock until deleteLater() runs, so a stale question would keep
        // painting over the composer in the meantime. Hide it as it goes.
        card->hide();
        card->deleteLater();
    }
    updateIntentDockVisibility();
}

void ChatWidget::enqueuePermissionRequest(const PermissionRequest &request)
{
    if (request.toolCallId.isEmpty()) {
        return;
    }
    if (m_activePermissionCallId == request.toolCallId) {
        return;
    }
    for (PermissionRequest &queued : m_queuedPermissionRequests) {
        if (queued.toolCallId == request.toolCallId) {
            queued = request;
            return;
        }
    }
    if (m_activePermissionCallId.isEmpty()) {
        presentPermissionRequest(request);
        return;
    }
    // Another child (or the parent) is already on screen. Keeping this request
    // here is what stops the new card from cancelling the old one and leaving
    // its owner parked with no way to resume.
    m_queuedPermissionRequests.append(request);
}

void ChatWidget::presentPermissionRequest(const PermissionRequest &request)
{
    m_activePermissionCallId = request.toolCallId;
    // Only one request is live. A card left over from a request that was
    // cancelled by a newer one must not keep an active Allow button.
    for (auto it = m_toolCallWidgets.constBegin(); it != m_toolCallWidgets.constEnd(); ++it) {
        if (it.key() != request.toolCallId && it.value()) {
            it.value()->cancelApproval();
        }
    }
    ToolCallWidget *widget = m_toolCallWidgets.value(request.toolCallId);
    if (!widget) {
        widget = new ToolCallWidget(request.toolCallId, m_transcriptContainer);
        widget->setToolInfo(request.toolName, request.summary, request.risk);
        widget->setDescribeDiff(request.describeDiff);
        widget->setFilePath(request.path);
        widget->setDurationVisible(true);
        connect(widget, &ToolCallWidget::expandedChanged, this, [this, widget](bool) {
            pinWidgetInViewport(widget);
            QTimer::singleShot(240, this, [thisWeak = QPointer<ChatWidget>(this)]() {
                if (thisWeak) {
                    thisWeak->m_pinnedViewportWidget = nullptr;
                }
            });
        });
        connect(widget, &ToolCallWidget::openFileRequested, this, [this](const QString &path, int line) {
            Q_EMIT openFileAtLineRequested(path, line);
        });
        m_toolCallWidgets.insert(request.toolCallId, widget);
        m_toolCallOrder.append(widget);
        appendTranscriptWidget(widget);
        applyTranscriptCollapse();
    } else {
        // The card came from the tool_call, which may not have carried the diff
        // or the path that the permission request now shows.
        if (!request.describeDiff.isEmpty()) {
            widget->setDescribeDiff(request.describeDiff);
        }
        if (!request.path.isEmpty()) {
            widget->setFilePath(request.path);
        }
    }
    widget->showApproval();
    // Name the target in the docked strip. The card (and its diff) can be far up
    // the transcript, so the buttons alone do not say what they are allowing.
    {
        const QString label = ChatTheme::toolLabel(request.toolName);
        const QString subject = request.path.isEmpty() ? label
                                                       : label + u"  ·  "_s + request.path;
        widget->setApprovalSubject(subject);
    }
    // Lift the Allow / Deny strip out of the card and into the dock, so the
    // decision is always on screen next to the input. The card stays expanded
    // underneath, so the diff being judged is still one scroll away.
    if (QWidget *approvalRow = widget->approvalRow()) {
        moveToIntentDock(approvalRow);
    }
    connect(widget, &ToolCallWidget::approvalChosen, this,
            [this, guard = QPointer<ToolCallWidget>(widget), callId = request.toolCallId](
                PermissionDecision decision) {
                if (guard) {
                    guard->setApprovalResolved(decision);
                }
                updateIntentDockVisibility();
                m_agent.resolvePermission(decision, callId);
                if (m_activePermissionCallId == callId) {
                    m_activePermissionCallId.clear();
                    QTimer::singleShot(0, this, &ChatWidget::showNextQueuedPermission);
                }
            },
            Qt::SingleShotConnection);
    m_turnStatus->setActivity(i18n("Waiting for approval"));
    m_prompt->setEnabled(false);
    updateSendButtonState();
    scrollToBottom();
}

void ChatWidget::showNextQueuedPermission()
{
    if (!m_activePermissionCallId.isEmpty()) {
        return;
    }
    while (!m_queuedPermissionRequests.isEmpty()) {
        const PermissionRequest next = m_queuedPermissionRequests.takeFirst();
        presentPermissionRequest(next);
        if (!m_activePermissionCallId.isEmpty()) {
            return;
        }
    }
    m_prompt->setEnabled(!m_approvalPending());
    updateSendButtonState();
    updateIntentDockVisibility();
}

void ChatWidget::retirePermissionRequest(const QString &toolCallId)
{
    if (toolCallId.isEmpty()) {
        return;
    }
    for (int i = m_queuedPermissionRequests.size() - 1; i >= 0; --i) {
        if (m_queuedPermissionRequests.at(i).toolCallId == toolCallId) {
            m_queuedPermissionRequests.removeAt(i);
        }
    }
    if (m_activePermissionCallId != toolCallId) {
        return;
    }
    m_activePermissionCallId.clear();
    if (ToolCallWidget *widget = m_toolCallWidgets.value(toolCallId)) {
        widget->cancelApproval();
    }
    updateIntentDockVisibility();
    QTimer::singleShot(0, this, &ChatWidget::showNextQueuedPermission);
}

void ChatWidget::wireSubtaskWorktreeActions(SubtaskWidget *subtaskWidget)
{
    if (!subtaskWidget) {
        return;
    }
    connect(subtaskWidget, &SubtaskWidget::applyWorktreeRequested, this,
            [this, subtaskWidget](const QString &taskId) {
                QString error;
                if (!m_agent.applySubagentWorktree(taskId, &error)) {
                    showInfoMessage(error.isEmpty()
                                        ? i18n("Could not apply the sub-agent patch.")
                                        : error, true);
                    return;
                }
                subtaskWidget->setWorktreeResolved(true);
                scheduleSessionSave();
                showInfoMessage(i18n("Applied the isolated sub-agent patch."), false);
            });
    connect(subtaskWidget, &SubtaskWidget::discardWorktreeRequested, this,
            [this, subtaskWidget](const QString &taskId) {
                QString error;
                if (!m_agent.discardSubagentWorktree(taskId, &error)) {
                    showInfoMessage(error.isEmpty()
                                        ? i18n("Could not discard the sub-agent worktree.")
                                        : error, true);
                    return;
                }
                subtaskWidget->setWorktreeResolved(false);
                scheduleSessionSave();
                showInfoMessage(i18n("Discarded the isolated sub-agent worktree."), false);
            });
}

void ChatWidget::restoreSubtaskWorktree(SubtaskWidget *subtaskWidget, const SubagentRecord &record)
{
    if (!subtaskWidget || record.taskId.isEmpty() || record.applied || record.discarded) {
        return;
    }
    if (record.patchPath.isEmpty() || !QFileInfo::exists(record.patchPath)) {
        return;
    }
    wireSubtaskWorktreeActions(subtaskWidget);
    subtaskWidget->setWorktreeReady(record.filesChanged);
}

void ChatWidget::markRunningSubtasksAbandoned()
{
    // A turn can end with sub-agents still in flight (abort, budget stop, the
    // cancel-all action). Their cards must not be left showing a running
    // spinner forever.
    //
    // The cards are the record, not the loop: abort() tears every sub-agent
    // down *before* it emits turnFinished, so asking the agent which ones are
    // still running always answers "none" -- which is how a stop used to leave
    // every docked card pinned above the composer, spinning, for the rest of
    // the session while the next prompt typed underneath it.
    bool changed = false;
    const QList<QPointer<SubtaskWidget>> cards = m_subtaskOrder;
    for (const QPointer<SubtaskWidget> &card : cards) {
        if (!card || !card->isRunning()) {
            continue;
        }
        card->markAbandoned(i18n("Stopped when the turn ended."));
        // Abandoned means over; the card belongs back in the transcript --
        // where the sub-agent started, so a stop does not shuffle the
        // transcript's time order.
        retireIntentWidget(card.data(), m_subtaskAnchors.take(card->taskId()));
        changed = true;
    }
    if (changed) {
        updateTeamButton();
    }
}

void ChatWidget::showTeamMenu()
{
    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    const int limit = qMax(1, m_settings.maxParallelSubtasks);
    QAction *header = menu.addAction(i18n("Sub-agents: %1 of %2 slots in use", m_agent.runningSubtaskCount(), limit));
    header->setEnabled(false);

    // A slot is free only when no card is currently marked running.
    int busyCards = 0;
    for (auto it = m_subtaskWidgets.constBegin(); it != m_subtaskWidgets.constEnd(); ++it) {
        if (it.value() && it.value()->isRunning()) {
            ++busyCards;
        }
    }
    if (busyCards > 0) {
        menu.addSeparator();
        QAction *cancelAll = menu.addAction(i18n("Cancel all running sub-agents"));
        connect(cancelAll, &QAction::triggered, this, [this] {
            m_agent.cancelSubtask();
            markRunningSubtasksAbandoned();
            updateTeamButton();
        });
    }

    menu.addSeparator();
    const AgentTeam *team = m_agent.agentTeam();
    QAction *rosterHeader = menu.addAction(i18n("Roster"));
    rosterHeader->setEnabled(false);
    for (const AgentProfile &profile : team->agents()) {
        QAction *action = menu.addAction(QStringLiteral("  %1 [%2]  ·  %3").arg(profile.name, profile.id, profile.modeId));
        action->setEnabled(false);
        action->setToolTip(profile.description);
    }

    if (!m_agent.activeToolAccess().allows(subtaskToolName())) {
        menu.addSeparator();
        QAction *enableDelegation = menu.addAction(i18n("Switch to Orchestrator mode to enable delegation"));
        connect(enableDelegation, &QAction::triggered, this, [this] {
            if (m_settings.planMode) {
                togglePlanMode();
            }
            applyMode(u"orchestrator"_s);
        });
    }

    menu.addSeparator();
    QAction *configure = menu.addAction(i18n("Configure team…"));
    connect(configure, &QAction::triggered, this, &ChatWidget::configureRequested);

    menu.exec(m_teamButton->mapToGlobal(QPoint(0, m_teamButton->height() + 2)));
}

void ChatWidget::showMcpMenu()
{
    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    McpManager *manager = m_agent.mcpManager();
    if (!manager) {
        menu.exec(m_mcpButton->mapToGlobal(QPoint(0, m_mcpButton->height() + 2)));
        return;
    }

    QAction *enableAction = menu.addAction(i18n("MCP enabled"));
    enableAction->setCheckable(true);
    enableAction->setChecked(manager->isEnabled());
    connect(enableAction, &QAction::triggered, this, [this, manager](bool checked) {
        m_settings.mcpEnabled = checked;
        manager->setEnabled(checked);
        m_agent.setSettings(m_settings);
        Q_EMIT settingsChanged(m_settings);
        updateMcpButton();
    });

    const QList<McpServerConfig> servers = manager->servers();
    if (servers.isEmpty()) {
        QAction *empty = menu.addAction(i18n("No MCP servers configured"));
        empty->setEnabled(false);
    } else {
        menu.addSeparator();
        for (const McpServerConfig &config : servers) {
            QAction *action = menu.addAction(QStringLiteral("%1  ·  %2").arg(config.name, config.transportId()));
            action->setCheckable(true);
            action->setChecked(config.enabled);
            action->setToolTip(config.command.isEmpty() ? config.url : config.command);
            connect(action, &QAction::triggered, this, [this, manager, name = config.name](bool checked) {
                QList<McpServerConfig> updated = manager->servers();
                for (McpServerConfig &entry : updated) {
                    if (entry.name == name) {
                        entry.enabled = checked;
                    }
                }
                manager->setServers(updated);
            });
        }
    }

    menu.addSeparator();
    QAction *reload = menu.addAction(i18n("Reconnect all servers"));
    connect(reload, &QAction::triggered, this, [manager] {
        manager->disconnectAll();
        manager->connectAll();
    });
    QAction *configure = menu.addAction(i18n("Configure servers…"));
    connect(configure, &QAction::triggered, this, &ChatWidget::configureRequested);

    menu.exec(m_mcpButton->mapToGlobal(QPoint(0, m_mcpButton->height() + 2)));
}

void ChatWidget::updateMcpButton()
{
    McpManager *manager = m_agent.mcpManager();
    if (!manager) {
        m_mcpButton->setText(QString());
        return;
    }
    const QString summary = manager->statusSummary();
    m_mcpButton->setText(manager->readyServers().isEmpty() ? QString() : QStringLiteral("●"));
    m_mcpButton->setToolTip(summary);
    // The MCP button sits on the header bar (window chrome): its idle text and
    // hover use the window-chrome colours, while the ready state keeps the
    // success colour.
    m_mcpButton->setStyleSheet(
        manager->readyServers().isEmpty()
            ? QStringLiteral(
                  u"QPushButton { background: transparent; border: 1px solid transparent; border-radius: 4px; color: %1; }"
                  u"QPushButton:hover { background-color: %2; border-color: %3; }")
                  .arg(ChatTheme::windowTextMuted(), ChatTheme::windowHover(), ChatTheme::windowBorder())
            : QStringLiteral(
                  u"QPushButton { background: transparent; border: 1px solid transparent; border-radius: 4px; color: %1; }"
                  u"QPushButton:hover { background-color: %2; border-color: %3; }")
                  .arg(ChatTheme::success(), ChatTheme::windowHover(), ChatTheme::windowBorder()));
}

void ChatWidget::showCheckpointMenu()
{
    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    if (!m_settings.checkpointsEnabled) {
        QAction *off = menu.addAction(i18n("Checkpoints are disabled"));
        off->setEnabled(false);
        QAction *enable = menu.addAction(i18n("Enable checkpoints"));
        connect(enable, &QAction::triggered, this, [this] {
            m_settings.checkpointsEnabled = true;
            m_agent.setSettings(m_settings);
            Q_EMIT settingsChanged(m_settings);
        });
        menu.exec(m_checkpointButton->mapToGlobal(QPoint(0, m_checkpointButton->height() + 2)));
        return;
    }

    QAction *create = menu.addAction(i18n("Create checkpoint now"));
    connect(create, &QAction::triggered, this, [this] {
        const QString label = i18n("Manual checkpoint");
        QString error;
        const QString id = m_agent.createCheckpoint(label, &error);
        if (id.isEmpty()) {
            showInfoMessage(i18n("Could not create a checkpoint: %1", error.isEmpty() ? i18n("git is unavailable") : error), true);
        } else {
            showInfoMessage(i18n("Checkpoint created."), false);
        }
    });

    const QList<CheckpointInfo> checkpoints = m_agent.checkpoints();
    if (checkpoints.isEmpty()) {
        QAction *empty = menu.addAction(i18n("No checkpoints yet"));
        empty->setEnabled(false);
    } else {
        menu.addSeparator();
        for (const CheckpointInfo &info : checkpoints) {
            const QString stamp = info.createdAt.isValid()
                ? info.createdAt.toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
                : info.shortId;
            QAction *action = menu.addAction(QStringLiteral("%1  ·  %2").arg(info.shortId, stamp));
            action->setToolTip(info.label);
            connect(action, &QAction::triggered, this, [this, info] {
                showCheckpointMenuFor(info);
            });
        }
    }

    menu.exec(m_checkpointButton->mapToGlobal(QPoint(0, m_checkpointButton->height() + 2)));
}

void ChatWidget::showCheckpointMenuFor(const CheckpointInfo &info)
{
    QMenu menu(this);
    menu.setStyleSheet(ChatTheme::menu());

    QAction *viewDiff = menu.addAction(i18n("Show changes since this checkpoint"));
    connect(viewDiff, &QAction::triggered, this, [this, info] {
        const QString diff = m_agent.diffAgainstCheckpoint(info.id);
        if (diff.trimmed().isEmpty()) {
            showInfoMessage(i18n("No changes since this checkpoint."), false);
        } else {
            addActivityMessage(diff);
            forceScrollToBottom();
        }
    });

    QAction *restore = menu.addAction(i18n("Restore files to this checkpoint…"));
    restore->setEnabled(!m_agent.isBusy());
    connect(restore, &QAction::triggered, this, [this, info] {
        QMessageBox::StandardButton answer = QMessageBox::question(this,
                                                                   i18n("Restore checkpoint"),
                                                                   i18n("Restore the workspace to checkpoint %1?\n\n"
                                                                       "Files changed since then will be overwritten and files "
                                                                       "added afterwards will be removed. A \"Before restoring\" "
                                                                       "checkpoint is saved first, so this step can be undone. "
                                                                       "Your own git history is not touched.")
                                                                       .arg(info.shortId),
                                                                   QMessageBox::Yes | QMessageBox::No,
                                                                   QMessageBox::No);
        if (answer != QMessageBox::Yes) {
            return;
        }
        QString error;
        if (m_agent.restoreCheckpoint(info.id, &error)) {
            showInfoMessage(i18n("Restored checkpoint %1.", info.shortId), false);
        } else {
            showInfoMessage(i18n("Restore failed: %1", error), true);
        }
    });

    menu.exec(QCursor::pos());
}


void ChatWidget::submit()
{
    QString text = m_prompt->toPlainText().trimmed();
    if (text.isEmpty() || m_agent.isBusy()) {
        return;
    }
    // Built-in slash commands that belong to the harness rather than to an ACP
    // agent. Unknown slash commands are still left for the agent.
    if (text.compare(u"/fork"_s, Qt::CaseInsensitive) == 0) {
        m_prompt->clear();
        forkConversation();
        return;
    }
    if (text.compare(u"/inspector"_s, Qt::CaseInsensitive) == 0) {
        m_prompt->clear();
        showInspector();
        return;
    }
    if (text.compare(u"/skills"_s, Qt::CaseInsensitive) == 0) {
        m_prompt->clear();
        showSkillsReport();
        return;
    }
    if (text.compare(u"/compact"_s, Qt::CaseInsensitive) == 0) {
        m_prompt->clear();
        if (!m_agent.compactContext()) {
            showInfoMessage(i18n("There is nothing to compact right now."), false);
        } else {
            showInfoMessage(i18n("Compacted the conversation context."), false);
        }
        return;
    }
    if (text.compare(u"/rewind"_s, Qt::CaseInsensitive) == 0) {
        m_prompt->clear();
        const QList<CheckpointInfo> checkpoints = m_agent.checkpoints();
        if (checkpoints.isEmpty()) {
            showInfoMessage(i18n("There is no checkpoint to rewind to."), false);
            return;
        }
        QString error;
        if (!m_agent.restoreCheckpoint(checkpoints.first().id, &error)) {
            showInfoMessage(error.isEmpty() ? i18n("Could not restore the checkpoint.") : error, true);
        } else {
            showInfoMessage(i18n("Restored the latest checkpoint's files."), false);
            Q_EMIT aboutToSubmit();
        }
        return;
    }
    // Native user invocation of a skill: `/skill <id>` or `/<id>` when the id
    // names a discovered skill. ACP agents advertise their own slash commands,
    // so an unknown command is left untouched for them.
    if (text.startsWith(u'/') && m_agent.harnessFlags().skills) {
        const QString command = text.section(u' ', 0, 0).mid(1).trimmed();
        const QString argument = text.section(u' ', 1).trimmed();
        QString skillId;
        if (command.compare(u"skill"_s, Qt::CaseInsensitive) == 0) {
            if (argument.isEmpty()) {
                showSkillsReport();
                m_prompt->clear();
                return;
            }
            skillId = argument;
        } else if (!command.isEmpty()) {
            QString probeError;
            if (!m_agent.skillInvocation(command, &probeError).isEmpty()) {
                skillId = command;
            }
        }
        if (!skillId.isEmpty()) {
            QString error;
            const QString prompt = m_agent.skillInvocation(skillId, &error);
            if (prompt.isEmpty()) {
                showInfoMessage(error.isEmpty() ? i18n("Skill not found.") : error, true);
                return;
            }
            text = prompt;
            m_prompt->clear();
        }
    }
    m_prompt->addHistory(text);
    Q_EMIT aboutToSubmit();
    m_prompt->clear();
    if (m_infoBar) {
        m_infoBar->hide();
    }
    if (m_workspaceBanner) {
        m_workspaceBanner->hide();
    }

    // Start the live counters for this turn.
    m_completedToolCount = 0;
    // A new turn means new cards; the previous turn's global override and
    // navigation position do not carry over.
    m_focusedToolCardIndex = -1;
    m_toolCardsOverride = ToolCardsOverride::Auto;
    m_turnStatus->reset();
    m_turnStatus->setBusy(true);
    forceScrollToBottom();
    updateSendButtonState();
    m_agent.start(text);
    updateSendButtonState();
}

bool ChatWidget::m_approvalPending() const
{
    for (auto *widget : m_toolCallWidgets) {
        if (widget && widget->isAwaitingApproval()) {
            return true;
        }
    }
    return false;
}

void ChatWidget::updateSendButtonState()
{
    const bool busy = m_agent.isBusy();
    const bool promptEmpty = m_prompt && m_prompt->toPlainText().trimmed().isEmpty();
    const bool canClick = busy || !promptEmpty;

    m_send->setEnabled(canClick);

    // One round button that morphs between send and stop, the way an inline
    // chat composer does: the position never moves, so the target is learned
    // once. Glyphs are drawn rather than emoji so they stay centred at any DPI.
    const QString glyph = busy ? QStringLiteral("■") : QStringLiteral("▲");
    const int glyphSize = busy ? 11 : 13;
    const QString radius = QStringLiteral("border-radius: 15px;");

    if (busy) {
        m_send->setText(glyph);
        m_send->setStyleSheet(
            QStringLiteral("QPushButton { color: %5; background-color: %1; font-size: %2px; border: none; %3 }"
                           "QPushButton:hover { background-color: %4; }")
                .arg(ChatTheme::danger(), QString::number(glyphSize), radius, ChatTheme::accentHover(),
                     ChatTheme::textOn(ChatTheme::danger())));
        m_send->setToolTip(i18n("Stop response"));
    } else {
        m_send->setText(glyph);
        if (canClick) {
            m_send->setStyleSheet(
                QStringLiteral("QPushButton { color: %5; background-color: %1; font-size: %2px; border: none; %3 }"
                               "QPushButton:hover { background-color: %4; }")
                    .arg(ChatTheme::accent(), QString::number(glyphSize), radius, ChatTheme::accentHover(),
                         ChatTheme::textOn(ChatTheme::accent())));
        } else {
            m_send->setStyleSheet(
                QStringLiteral("QPushButton { color: %5; background-color: %1; font-size: %2px;"
                               " border: 1px solid %3; %4 }")
                    .arg(ChatTheme::hoverBg(), QString::number(glyphSize), ChatTheme::border(), radius,
                         ChatTheme::mixColors(ChatTheme::textMuted(), ChatTheme::panelBg(), 50)));
        }
        m_send->setToolTip(i18n("Send message"));
    }
}

void ChatWidget::focusPrompt()
{
    m_prompt->setFocus();
}

void ChatWidget::ask(const QString &text)
{
    m_prompt->setPlainText(text);
    submit();
}

bool ChatWidget::isMicrophoneAvailable() const
{
    return m_voiceInput && m_voiceInput->isMicrophoneAvailable();
}

void ChatWidget::refreshMicrophoneAvailability()
{
    if (m_voiceInput) {
        m_voiceInput->refreshMicrophoneAvailability();
    }
}

void ChatWidget::toggleVoicePrompt()
{
    if (!m_voiceInput) {
        return;
    }
    if (m_voiceInput->isActive()) {
        m_voiceInput->toggle();
        return;
    }
    if (!m_voiceInput->isMicrophoneAvailable()) {
        const QString reason = m_voiceInput->microphoneStatus().reason.trimmed();
        showInfoMessage(reason.isEmpty() ? i18n("No microphone is available or usable.") : reason, false);
        m_voiceInput->refreshMicrophoneAvailability();
        return;
    }
    if (m_approvalPending()) {
        showInfoMessage(i18n("Resolve the pending approval before starting voice prompting."), false);
        return;
    }
    m_voiceInput->startRecording();
}

void ChatWidget::cancelVoicePrompt()
{
    if (m_voiceInput && m_voiceInput->isActive()) {
        m_voiceInput->cancel();
    }
}

void ChatWidget::updateVoicePromptUi()
{
    if (!m_prompt || !m_voiceInput) {
        return;
    }
    const VoiceInput::MicrophoneStatus mic = m_voiceInput->microphoneStatus();
    const QString detail = mic.available
        ? mic.deviceName
        : (mic.reason.isEmpty() ? i18n("No microphone is available or usable.") : mic.reason);
    m_prompt->setVoiceAvailability(mic.available, detail, u"Ctrl+Alt+V / Ctrl+Alt+M"_s);

    switch (m_voiceInput->state()) {
    case VoiceInput::State::Idle:
        m_prompt->setVoiceVisualState(
            mic.available ? PromptEdit::VoiceVisualState::Idle : PromptEdit::VoiceVisualState::Unavailable);
        break;
    case VoiceInput::State::Recording:
        m_prompt->setVoiceVisualState(
            PromptEdit::VoiceVisualState::Recording,
            i18n("Recording — click or press Ctrl+Alt+V to stop and send, Esc to cancel"));
        break;
    case VoiceInput::State::Denoising:
        m_prompt->setVoiceVisualState(
            PromptEdit::VoiceVisualState::Processing,
            i18n("Removing background noise… click or press Esc to cancel"));
        break;
    case VoiceInput::State::Transcribing:
        m_prompt->setVoiceVisualState(
            PromptEdit::VoiceVisualState::Processing,
            i18n("Transcribing voice prompt… click or press Esc to cancel"));
        break;
    }
}

QString ChatWidget::escape(const QString &text)
{
    return text.toHtmlEscaped();
}

QString ChatWidget::closedMarkdown(const QString &text)
{
    return closeMarkdown(text);
}

void ChatWidget::scheduleStreamHeightUpdate()
{
    if (!m_streamHeightTimer) {
        m_streamHeightTimer = new QTimer(this);
        m_streamHeightTimer->setSingleShot(true);
        m_streamHeightTimer->setInterval(50);
        connect(m_streamHeightTimer, &QTimer::timeout, this, [this]() {
            if (!m_activeAssistantBrowser) {
                return;
            }
            const int docH = std::max(30, static_cast<int>(m_activeAssistantBrowser->document()->size().height()) + 16);
            // Only resize when the height actually moved. An unconditional
            // setFixedHeight() re-pins the size constraint, which invalidates the
            // whole transcript layout and repaints it - up to 20 times a second
            // while streaming, which reads as a flicker.
            if (m_activeAssistantBrowser->height() != docH) {
                m_activeAssistantBrowser->setFixedHeight(docH);
            }
            scrollToBottom();
        });
    }
    if (!m_streamHeightTimer->isActive()) {
        m_streamHeightTimer->start();
    }
}

void ChatWidget::clearStreamingPointers()
{
    stopThinkingPacer();
    if (m_streamRenderTimer) {
        m_streamRenderTimer->stop();
    }
    m_activeAssistantWidget = nullptr;
    m_activeAssistantBrowser = nullptr;
    m_activeAssistantPulse = nullptr;
    m_thinkingBlock = nullptr;
    m_thinkingBrowser = nullptr;
    m_thinkingToggle = nullptr;
    m_thinkingBuffer.clear();
    m_thinkingPacedLength = 0;
    m_thinkingExpanded = true;
    m_answerStarted = false;
    m_streamText.clear();
    m_isStreaming = false;
}

void ChatWidget::resetThinkingState()
{
    m_thinkingBuffer.clear();
    m_thinkingPacedLength = 0;
    m_thinkingExpanded = true;
    m_answerStarted = false;
    stopThinkingPacer();
}

bool ChatWidget::isInternalUserMessage(const QString &text)
{
    return text.startsWith(u"[KateAI agent controller]"_s);
}

void ChatWidget::clearTranscriptContents()
{
    // A fresh transcript starts under the retention threshold again.
    m_nextTranscriptPrune = 512;
    // Navigation is per transcript, and the global override with it: a fresh
    // transcript starts on automatic behaviour.
    m_focusedToolCardIndex = -1;
    m_toolCardsOverride = ToolCardsOverride::Auto;
    if (m_streamHeightTimer) {
        m_streamHeightTimer->stop();
    }
    if (m_voiceInput && m_voiceInput->isActive()) {
        m_voiceInput->cancel();
    }
    if (m_progressTimer) {
        m_progressTimer->stop();
    }
    m_pendingProgress.clear();
    m_activityPills.clear();
    m_pinnedViewportWidget = nullptr;
    m_questionTexts.clear();
    if (m_streamRenderTimer) {
        m_streamRenderTimer->stop();
    }
    stopThinkingPacer();
    if (m_indicatorTimer) {
        m_indicatorTimer->stop();
    }

    // Detach docked approval rows first so their cards null the pointer;
    // deleting cards first would leave the dock delete with no owner to detach.
    clearQuestionCards();
    m_questionOrder.clear();
    m_queuedPermissionRequests.clear();
    m_activePermissionCallId.clear();
    clearIntentDock();
    if (m_transcriptVirtualizer) {
        m_transcriptVirtualizer->clear();
    }
    m_toolExpansionState.clear();
    m_thinkingShownEarlierInTurn.clear();
    for (auto *card : std::as_const(m_toolCallWidgets)) {
        if (card && m_transcriptLayout && m_transcriptLayout->indexOf(card) >= 0) {
            m_transcriptLayout->removeWidget(card);
        }
    }
    qDeleteAll(m_toolCallWidgets);
    m_toolCallWidgets.clear();
    m_toolCallOrder.clear();
    for (auto it = m_subtaskWidgets.begin(); it != m_subtaskWidgets.end(); ++it) {
        // Remove from the transcript first so the generic sweep below does not
        // delete the same QWidget a second time.
        if (m_transcriptLayout && m_transcriptLayout->indexOf(it.value()) >= 0) {
            m_transcriptLayout->removeWidget(it.value());
        }
        delete it.value();
    }
    m_subtaskWidgets.clear();
    m_subtaskOrder.clear();
    m_subtaskAnchors.clear();
    // Suggestion cards are transcript widgets too; without this the hashes
    // would dangle once the generic teardown below deletes them.
    clearSuggestionCards();
    m_pendingSuggestions.clear();
    // (Question cards and docked approvals already cleared above, before the
    // cards, so owners could detach.)
    // The plan dock lives above the composer, outside the transcript, so the
    // sweep above cannot reach it: without this the checklist of the
    // conversation being left would follow the user into the next one.
    // restoreCurrentTurn() re-shows it when the session being rebuilt still
    // carries a live plan.
    if (m_todoWidget) {
        m_todoWidget->setTodos(QJsonArray());
    }
    m_thinkingBlocks.clear();
    clearStreamingPointers();
    resetThinkingState();

    if (!m_transcriptLayout) {
        return;
    }

    // The indicator strip is an overlay on the scroll area, not a transcript
    // row, so nothing here has to be spared from the sweep.
    QList<QLayoutItem *> kept;
    while (m_transcriptLayout->count() > 0) {
        QLayoutItem *item = m_transcriptLayout->takeAt(0);
        if (!item) {
            break;
        }
        if (item->spacerItem()) {
            kept.append(item);
            continue;
        }
        QWidget *w = item->widget();
        if (w) {
            w->hide();
            w->setParent(nullptr);
            delete w;
        }
        delete item;
    }
    for (QLayoutItem *item : kept) {
        m_transcriptLayout->addItem(item);
    }
}

void ChatWidget::flushToolProgress()
{
    const QHash<QString, QString> pending = m_pendingProgress;
    m_pendingProgress.clear();
    if (pending.isEmpty()) {
        return;
    }
    for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
        if (auto *widget = m_toolCallWidgets.value(it.key())) {
            widget->setPartialOutput(it.value());
        }
        // Sub-agent cards are keyed by the same toolCallId (taskId == call.id):
        // a parent-level progress chunk for a new_task call is the child's
        // live output and belongs on the sub-agent card, not dropped.
        if (auto *subtask = m_subtaskWidgets.value(it.key())) {
            subtask->setPartialOutput(it.value());
        }
    }
    scrollToBottom();
}

void ChatWidget::fitUserMessageBody(QTextBrowser *browser, int availableWidth)
{
    if (!browser || !browser->document()) {
        return;
    }
    int width = availableWidth;
    if (width <= 40) {
        width = 240;
        if (m_scrollArea && m_scrollArea->viewport()) {
            width = std::max(160, m_scrollArea->viewport()->width() - 32);
        }
        if (browser->viewport() && browser->viewport()->width() > 40) {
            width = browser->viewport()->width();
        }
    }
    browser->document()->setTextWidth(width);
    // A few pixels under the document, not the assistant bubble's +16 / 30px
    // floor: a user card should hug its text.
    const int docH = std::max(1, qCeil(browser->document()->size().height()) + 4);
    if (browser->height() != docH) {
        browser->setFixedHeight(docH);
    }
}

void ChatWidget::reflowTranscriptMedia()
{
    if (!m_transcriptContainer) {
        return;
    }
    int contentWidth = 240;
    if (m_scrollArea && m_scrollArea->viewport()) {
        contentWidth = std::max(160, m_scrollArea->viewport()->width() - 32);
    }

    const auto userBodies = m_transcriptContainer->findChildren<QTextBrowser *>(u"userMessageBody"_s);
    for (QTextBrowser *browser : userBodies) {
        fitUserMessageBody(browser);
    }

    const auto browsers = m_transcriptContainer->findChildren<QTextBrowser *>(u"assistantBrowser"_s);
    for (QTextBrowser *browser : browsers) {
        if (!browser) {
            continue;
        }
        browser->document()->setTextWidth(contentWidth);
        const int docH = std::max(30, static_cast<int>(browser->document()->size().height()) + 16);
        // Only re-pin the size constraint when the height actually moved. An
        // unconditional setFixedHeight() invalidates the transcript layout and
        // repaints it, so every panel resize flickered the whole conversation.
        if (browser->height() != docH) {
            browser->setFixedHeight(docH);
        }
    }

    // Reasoning browsers also use a fixed height so their parent cards can
    // size to the text. Recalculate after the transcript width changes;
    // otherwise a height measured at the old width can leave a large blank
    // area below a short wrapped block.
    const auto reasoningBrowsers = m_transcriptContainer->findChildren<QTextBrowser *>(u"reasoningBrowser"_s);
    for (QTextBrowser *browser : reasoningBrowsers) {
        fitReasoningBrowser(browser);
    }

    for (const auto &widget : m_toolCallOrder) {
        if (widget) {
            widget->reflowNow();
        }
    }
}

void ChatWidget::restoreHistoricalTool(const QString &toolCallId, const QString &toolName,
                                       const QString &argumentsJson, const QString &output, bool hasResult)
{
    const QString canonicalName = KateAi::canonicalToolName(toolName);
    auto *toolWidget = new ToolCallWidget(toolCallId, m_transcriptContainer);

    ToolRisk risk = ToolRisk::Read;
    // ACP kinds are not in isFileMutatingTool on purpose: that list drives the
    // edit tracker, which already learns about ACP writes from mutatesFiles.
    // isEditToolName covers the OpenCode aliases (write, edit, patch) here so
    // restored history cards colour like live ones. Canonical names only: the
    // old `startsWith("fs/")` painted fs/read_text_file as a write, so a
    // restored read looked like an edit in the history.
    if (isFileMutatingTool(canonicalName) || ChatTheme::isEditToolName(canonicalName) || canonicalName == u"edit_file"_s
        || canonicalName == u"write_file"_s || canonicalName == u"multi_edit_file"_s
        || canonicalName == u"edit"_s || canonicalName == u"str_replace"_s || canonicalName == u"str_replace_editor"_s
        || canonicalName == u"write"_s || canonicalName == u"delete"_s || canonicalName == u"patch"_s
        || canonicalName == u"apply_patch"_s) {
        risk = ToolRisk::Write;
    } else if (canonicalName == u"bash"_s || canonicalName == u"execute"_s || canonicalName.startsWith(u"terminal"_s)
               || canonicalName.startsWith(u"shell"_s)) {
        risk = ToolRisk::Execute;
    }

    QJsonObject argsObj;
    const QString trimmedArgs = argumentsJson.trimmed();
    if (!trimmedArgs.isEmpty() && trimmedArgs != u"{}"_s) {
        const QJsonDocument argsDoc = QJsonDocument::fromJson(trimmedArgs.toUtf8());
        if (!argsDoc.isNull() && argsDoc.isObject()) {
            argsObj = argsDoc.object();
        }
    }
    QString summary = shellCommandFor(canonicalName, argsObj);
    if (summary.isEmpty()) {
        summary = shellCommandFor(toolName, argsObj);
    }
    // An unknown kind summarises as its own name ("edit"), and "{}" is not a
    // command. A path from the arguments or from the diff header is what the
    // card is about; failing that, the first line of the result.
    if (summary.isEmpty() || summary == canonicalName || summary == toolName || argsObj.isEmpty()) {
        QString path = argsObj.value(u"path"_s).toString();
        if (path.isEmpty()) {
            path = argsObj.value(u"file_path"_s).toString();
        }
        if (path.isEmpty()) {
            path = argsObj.value(u"filePath"_s).toString();
        }
        if (path.isEmpty()) {
            path = argsObj.value(u"file"_s).toString();
        }
        if (path.isEmpty()) {
            path = diffPathFromOutput(output);
        }
        if (!path.isEmpty()) {
            summary = path;
        } else {
            for (const QString &line : output.split(u'\n')) {
                const QString trimmed = line.trimmed();
                if (!trimmed.isEmpty()) {
                    summary = trimmed.left(120);
                    break;
                }
            }
        }
    }

    toolWidget->setToolInfo(canonicalName, summary, risk);
    // The live card learns the target path at toolStarted; the result box uses
    // its extension to pick a highlighting language, so the restored card needs
    // it too or the output comes back as uncoloured plain text.
    QString targetPath = argsObj.value(u"path"_s).toString();
    if (targetPath.isEmpty()) {
        targetPath = argsObj.value(u"file_path"_s).toString();
    }
    if (targetPath.isEmpty()) {
        targetPath = argsObj.value(u"filePath"_s).toString();
    }
    if (targetPath.isEmpty()) {
        targetPath = argsObj.value(u"file"_s).toString();
    }
    if (targetPath.isEmpty()) {
        targetPath = argsObj.value(u"TargetFile"_s).toString();
    }
    if (!targetPath.isEmpty()) {
        toolWidget->setFilePath(targetPath);
    }
    connect(toolWidget, &ToolCallWidget::expandedChanged, this, [this, toolWidget](bool) {
        pinWidgetInViewport(toolWidget);
        QTimer::singleShot(240, this, [thisWeak = QPointer<ChatWidget>(this)]() {
            if (thisWeak) {
                thisWeak->m_pinnedViewportWidget = nullptr;
            }
        });
    });

    if (canonicalName == u"apply_patch"_s) {
        // The patch itself is the diff; it may span several files. Do not run
        // it through the old_string/new_string branch, which has neither.
        const QString patch = argsObj.value(u"patch"_s).toString();
        const QList<PatchFile> files = parseUnifiedPatch(patch);
        QString path = argsObj.value(u"path"_s).toString();
        if (path.isEmpty() && !files.isEmpty()) {
            path = files.first().path;
        }
        if (!path.isEmpty()) {
            toolWidget->setFilePath(path);
        }
        toolWidget->setDescribeDiff(patch);
    } else if (canonicalName == u"edit_file"_s || toolName == u"edit"_s || toolName == u"str_replace"_s
        || toolName == u"str_replace_editor"_s) {
        QString path = argsObj.value(u"path"_s).toString();
        if (path.isEmpty()) path = argsObj.value(u"file_path"_s).toString();
        if (path.isEmpty()) path = argsObj.value(u"filePath"_s).toString();
        if (path.isEmpty()) path = argsObj.value(u"file"_s).toString();
        if (path.isEmpty()) path = argsObj.value(u"TargetFile"_s).toString();
        const QString oldText = argsObj.value(u"old_string"_s).toString().isEmpty()
            ? argsObj.value(u"oldText"_s).toString() : argsObj.value(u"old_string"_s).toString();
        const QString newText = argsObj.value(u"new_string"_s).toString().isEmpty()
            ? argsObj.value(u"newText"_s).toString() : argsObj.value(u"new_string"_s).toString();
        toolWidget->setDescribeDiff(unifiedDiff(path, oldText, newText));
    } else if (canonicalName == u"multi_edit_file"_s || toolName == u"multi_replace_file_content"_s) {
        QString path = argsObj.value(u"path"_s).toString();
        if (path.isEmpty()) {
            path = argsObj.value(u"TargetFile"_s).toString();
        }
        QJsonArray edits = argsObj.value(u"edits"_s).toArray();
        if (edits.isEmpty()) {
            edits = argsObj.value(u"chunks"_s).toArray();
        }
        if (edits.isEmpty()) {
            edits = argsObj.value(u"ReplacementChunks"_s).toArray();
        }
        QString oldCombined;
        QString newCombined;
        for (const QJsonValue &v : edits) {
            const QJsonObject c = v.toObject();
            const QString o = c.value(u"old_string"_s).toString().isEmpty() ? c.value(u"TargetContent"_s).toString() : c.value(u"old_string"_s).toString();
            const QString n = c.value(u"new_string"_s).toString().isEmpty() ? c.value(u"ReplacementContent"_s).toString() : c.value(u"new_string"_s).toString();
            if (!oldCombined.isEmpty()) {
                oldCombined += u"\n---\n"_s;
                newCombined += u"\n---\n"_s;
            }
            oldCombined += o;
            newCombined += n;
        }
        toolWidget->setDescribeDiff(unifiedDiff(path, oldCombined, newCombined));
    } else if (canonicalName == u"write_file"_s || toolName == u"write"_s) {
        QString path = argsObj.value(u"path"_s).toString();
        if (path.isEmpty()) path = argsObj.value(u"file_path"_s).toString();
        if (path.isEmpty()) path = argsObj.value(u"filePath"_s).toString();
        if (path.isEmpty()) path = argsObj.value(u"file"_s).toString();
        QString content = argsObj.value(u"content"_s).toString();
        if (content.isEmpty()) content = argsObj.value(u"contents"_s).toString();
        toolWidget->setDescribeDiff(unifiedDiff(path, QString(), content));
    } else if (ChatTheme::isEditToolName(toolName)) {
        // ACP agents spell the same work "Edit", "Write", "StrReplace",
        // "apply_patch". The arguments still carry the before/after text, and
        // without a diff here the restored card is a grey acknowledgement.
        QString path = argsObj.value(u"path"_s).toString();
        if (path.isEmpty()) {
            path = argsObj.value(u"file_path"_s).toString();
        }
        if (path.isEmpty()) {
            path = argsObj.value(u"filePath"_s).toString();
        }
        if (path.isEmpty()) {
            path = argsObj.value(u"file"_s).toString();
        }
        if (path.isEmpty()) {
            path = argsObj.value(u"TargetFile"_s).toString();
        }
        const QString key = toolName.trimmed().toLower();
        const bool writeOnly = key.contains(u"write"_s) && !key.contains(u"edit"_s)
            && !key.contains(u"replace"_s) && !key.contains(u"patch"_s);
        if (writeOnly) {
            QString content = argsObj.value(u"content"_s).toString();
            if (content.isEmpty()) {
                content = argsObj.value(u"contents"_s).toString();
            }
            if (!content.isEmpty()) {
                toolWidget->setDescribeDiff(unifiedDiff(path, QString(), content));
            }
        } else {
            const QString oldText = argsObj.value(u"old_string"_s).toString().isEmpty()
                ? argsObj.value(u"oldText"_s).toString()
                : argsObj.value(u"old_string"_s).toString();
            const QString newText = argsObj.value(u"new_string"_s).toString().isEmpty()
                ? argsObj.value(u"newText"_s).toString()
                : argsObj.value(u"new_string"_s).toString();
            if (!oldText.isEmpty() || !newText.isEmpty()) {
                toolWidget->setDescribeDiff(unifiedDiff(path, oldText, newText));
            }
        }
    }

    // No duration: the timer would have just started, so a restored card has
    // nothing meaningful to time. setFinished also colours a diff that lives
    // in the result text rather than in the arguments.
    ToolResult result;
    result.toolCallId = toolCallId;
    result.name = canonicalName;
    result.output = hasResult ? output : QString();
    result.cancelled = hasResult && restoredResultWasCancelled(result.output);
    result.ok = !result.cancelled && !result.output.contains(u"STATUS: failure"_s);
    // A question's payload is prose, not arguments: without this the restored
    // card shows only the answer and the question that prompted it is lost.
    // setFinished clears the running input, so the question is folded into the
    // finished body instead.
    if (canonicalName == u"question"_s || toolName == u"question"_s) {
        const QString asked = questionTextFromToolArguments(argsObj);
        if (!asked.isEmpty()) {
            if (result.output.trimmed().isEmpty()) {
                result.output = asked;
            } else if (!result.output.contains(asked.left(40))) {
                result.output = asked + u"\n\n— Answer: "_s + result.output;
            }
        }
    }
    toolWidget->setFinished(result);

    if (!m_toolCallWidgets.contains(toolCallId)) {
        m_toolCallWidgets.insert(toolCallId, toolWidget);
    }
    m_toolCallOrder.append(toolWidget);
    appendTranscriptWidget(toolWidget);
}

void ChatWidget::rebuildTranscript()
{
    // addUserMessage schedules a reflow per card. Hold that off for the whole
    // rebuild, including when a caller had already set the flag, and put the
    // previous value back on every return.
    const bool wasLoadingConversation = m_loadingConversation;
    m_loadingConversation = true;
    // Reading the history is safe, but the readout update that can compact an
    // over-full history is not: it replaces the very list being rendered.
    m_renderingTranscript = true;

    m_permissionBar->hideBar();
    clearTranscriptContents();
    m_thinkingExpanded = true;
    // The rebuild re-renders reasoning from the history; nothing a previous
    // live turn showed counts as on screen anymore.
    m_thinkingShownEarlierInTurn.clear();

    // Recreate the indicator overlay if it was ever destroyed. Nothing in the
    // normal path removes it -- it is an overlay child of the scroll area, not
    // a transcript row -- but this has to be correct on the one recovery path
    // that exists: the previous version assigned the new "Thinking" label to
    // m_workingIndicator and then dereferenced the still-null m_thinkingIndicator,
    // which is a null-pointer write.
    if (!m_thinkingIndicator || !m_workingIndicator) {
        delete m_indicatorsRow;
        m_indicatorsRow = createIndicatorsRow();
        syncIndicatorsOverlay();
    }

    // Read the display transcript, not the model history: compaction replaces
    // older model turns with a summary, and rebuilding from that list would
    // make a long thread reopen with only a summary and its newest turns.
    // Take a snapshot as well. Building the transcript must not be affected by
    // the history changing under it: updateTokenDisplay() can compact the
    // conversation while the cards are being created (a restored session that
    // is already at its context limit), and a reference into the agent's list
    // would then re-index the loop into the compacted history.
    const QList<ChatMessage> messages = m_agent.transcriptMessages();
    if (messages.isEmpty()) {
        m_transcriptLayout->insertWidget(transcriptInsertIndex(), createWelcomeWidget());
        if (m_threadTitle) {
            m_threadTitle->setText(i18n("New Thread"));
        }
        forceScrollToBottom();
        m_loadingConversation = wasLoadingConversation;
        m_renderingTranscript = false;
        return;
    }

    if (m_threadTitle && m_threadTitle->text() == i18n("New Thread")) {
        for (const ChatMessage &message : messages) {
            if (message.role != ChatMessage::Role::User || isInternalUserMessage(message.content)) {
                continue;
            }
            QString title = message.content.trimmed().split(u'\n').first();
            if (title.length() > 32) {
                title = title.left(30) + u"…"_s;
            }
            m_threadTitle->setText(title);
            break;
        }
    }

    // Specs live on assistant messages and results on Role::Tool messages, and
    // ACP writes the results first. Build one entry per *call occurrence*, not
    // per id: providers and sub-agents reuse ids ("call_0", a retried task), and
    // keying by id alone silently collapsed several cards into one. Results are
    // paired with occurrences in order, so duplicates still come back as
    // separate cards with their own output.
    struct HistoricalTool {
        QString id;
        QString specName;
        QString resultName;
        QString argumentsJson;
        QString output;
        bool hasResult = false;
        // Unique key for the widget maps. The first occurrence keeps the plain
        // id so live routing for a still-running call keeps working.
        QString widgetKey;
    };
    QList<HistoricalTool> calls;
    QHash<QString, QList<int>> callIndexesById;
    QList<QList<int>> callOccurrencesByMessage(messages.size());
    QSet<QString> usedWidgetKeys;
    auto makeWidgetKey = [&usedWidgetKeys](const QString &id) {
        QString key = id;
        int suffix = 2;
        while (usedWidgetKeys.contains(key)) {
            key = id + u"#"_s + QString::number(suffix++);
        }
        usedWidgetKeys.insert(key);
        return key;
    };

    for (int mi = 0; mi < messages.size(); ++mi) {
        const ChatMessage &msg = messages.at(mi);
        if (msg.role != ChatMessage::Role::Assistant) {
            continue;
        }
        QList<int> occurrences;
        for (const QJsonValue &toolCallVal : msg.toolCalls) {
            const QJsonObject toolCallObj = toolCallVal.toObject();
            const QString toolCallId = toolCallObj.value(u"id"_s).toString();
            if (toolCallId.isEmpty()) {
                occurrences.append(-1);
                continue;
            }
            HistoricalTool slot;
            slot.id = toolCallId;
            slot.widgetKey = makeWidgetKey(toolCallId);
            const QJsonObject functionObj = toolCallObj.value(u"function"_s).toObject();
            slot.specName = functionObj.value(u"name"_s).toString();
            const QString argumentsJson = functionObj.value(u"arguments"_s).toString().trimmed();
            if (!argumentsJson.isEmpty() && argumentsJson != u"{}"_s) {
                slot.argumentsJson = argumentsJson;
            }
            const int index = calls.size();
            calls.append(slot);
            callIndexesById[toolCallId].append(index);
            occurrences.append(index);
        }
        callOccurrencesByMessage[mi] = occurrences;
    }

    // Tool results are stored as separate messages, and their position relative
    // to the assistant message that declares the call depends on the driver:
    // the native loop appends the declaring message first and the results after
    // it, while an ACP agent reports each result as it finishes and the
    // declaring assistant message only lands when the whole prompt ends. Bind
    // every result to its call occurrence up front: reuse the next unmatched
    // occurrence for the id. A result with no declaration at all still gets a
    // card, so an interrupted history does not drop work the user can see.
    QHash<QString, int> nextCallForResult;
    QList<int> resultOccurrence(messages.size(), -1);
    for (int mi = 0; mi < messages.size(); ++mi) {
        const ChatMessage &msg = messages.at(mi);
        if (msg.role != ChatMessage::Role::Tool || msg.toolCallId.isEmpty()) {
            continue;
        }
        const QList<int> candidates = callIndexesById.value(msg.toolCallId);
        const int next = nextCallForResult.value(msg.toolCallId, 0);
        int occurrence = -1;
        if (next < candidates.size()) {
            occurrence = candidates.at(next);
        } else {
            HistoricalTool orphan;
            orphan.id = msg.toolCallId;
            orphan.widgetKey = makeWidgetKey(msg.toolCallId);
            occurrence = calls.size();
            calls.append(orphan);
            callIndexesById[msg.toolCallId].append(occurrence);
        }
        nextCallForResult[msg.toolCallId] = next + 1;

        HistoricalTool &slot = calls[occurrence];
        if (!msg.name.isEmpty()) {
            slot.resultName = msg.name;
        }
        slot.hasResult = true;
        if (!msg.content.isEmpty()) {
            slot.output = msg.content;
        }
        resultOccurrence[mi] = occurrence;
    }

    QList<QList<int>> ownedCallsByMessage(messages.size());
    QSet<int> placedCalls;
    for (int mi = 0; mi < messages.size(); ++mi) {
        const ChatMessage &msg = messages.at(mi);
        QList<int> candidates;
        if (msg.role == ChatMessage::Role::Assistant) {
            candidates = callOccurrencesByMessage.at(mi);
        } else if (msg.role == ChatMessage::Role::Tool && mi < resultOccurrence.size()) {
            candidates.append(resultOccurrence.at(mi));
        }
        for (int occurrence : candidates) {
            if (occurrence >= 0 && !placedCalls.contains(occurrence)) {
                placedCalls.insert(occurrence);
                ownedCallsByMessage[mi].append(occurrence);
            }
        }
    }
    auto callsStorage = std::make_shared<QList<HistoricalTool>>(std::move(calls));
    auto place = [this, callsStorage](int occurrenceIndex) {
        const QList<HistoricalTool> &calls = *callsStorage;
        if (occurrenceIndex < 0 || occurrenceIndex >= calls.size()) {
            return;
        }
        const HistoricalTool spec = calls.at(occurrenceIndex);
        const QString widgetKey = spec.widgetKey;
        const QString toolName = !spec.specName.isEmpty() ? spec.specName : spec.resultName;
        const QString canonicalToolName = KateAi::canonicalToolName(toolName);
        const QString argumentsJson = spec.argumentsJson;

        if (canonicalToolName == subtaskToolName()) {
            QJsonObject restoredArgs;
            const QJsonDocument restoredDoc = QJsonDocument::fromJson(argumentsJson.toUtf8());
            if (!restoredDoc.isNull() && restoredDoc.isObject()) {
                restoredArgs = restoredDoc.object();
            }
            auto *subtaskWidget = new SubtaskWidget(widgetKey, m_intentDock);
            const QString liveTaskId = spec.id;
            connect(subtaskWidget, &SubtaskWidget::cancelRequested, this, [this, liveTaskId](const QString &) {
                m_agent.cancelSubtask(liveTaskId);
            });
            const QString agentName = restoredArgs.value(u"agent"_s).toString();
            subtaskWidget->startAgent(agentName.isEmpty() ? i18n("Sub-agent") : agentName,
                                      restoredArgs.value(u"mode"_s).toString(),
                                      restoredArgs.value(u"description"_s).toString());
            if (!m_subtaskWidgets.contains(widgetKey)) {
                m_subtaskWidgets.insert(widgetKey, subtaskWidget);
            }
            m_subtaskOrder.append(subtaskWidget);
            // The live path caps sub-agent cards; a restored conversation must
            // obey the same budget or reopening a long orchestration session
            // materializes every historical card at once.
            constexpr int kMaxRestoredSubtaskCards = 40;
            while (m_subtaskOrder.size() > kMaxRestoredSubtaskCards
                   && !(m_transcriptVirtualizer && m_transcriptVirtualizer->isActive())) {
                int victimIndex = -1;
                for (int i = 0; i < m_subtaskOrder.size(); ++i) {
                    SubtaskWidget *candidate = m_subtaskOrder.at(i);
                    if (candidate && !candidate->isRunning()) {
                        victimIndex = i;
                        break;
                    }
                }
                if (victimIndex < 0) {
                    break;
                }
                SubtaskWidget *victim = m_subtaskOrder.takeAt(victimIndex);
                m_subtaskWidgets.remove(victim->taskId());
                m_subtaskAnchors.remove(victim->taskId());
                if (m_subtaskDock) {
                    m_subtaskDock->removeCard(victim);
                }
                if (m_transcriptLayout) {
                    m_transcriptLayout->removeWidget(victim);
                }
                victim->hide();
                victim->setParent(nullptr);
                victim->deleteLater();
            }
            const SubagentRecord restoredRecord = m_agent.subagent(spec.id);
            if (spec.hasResult) {
                ToolResult result;
                result.toolCallId = widgetKey;
                result.name = spec.resultName.isEmpty() ? toolName : spec.resultName;
                result.output = spec.output;
                result.cancelled = restoredResultWasCancelled(spec.output);
                result.ok = !result.cancelled && !spec.output.contains(u"STATUS: failure"_s);
                subtaskWidget->finishAgent(result);
                restoreSubtaskWorktree(subtaskWidget, restoredRecord);
                // A restored sub-agent that already reported back belongs to
                // the thread, exactly like a live one that retired on finish.
                // Docking it left every old sub-agent card pinned above the
                // composer -- and the dock on screen with nothing running.
                subtaskWidget->setHeightBudget(0);
                appendTranscriptWidget(subtaskWidget);
                subtaskWidget->show();
            } else if (m_agent.runningSubtaskIds().contains(spec.id)) {
                // Still running (a rebuild during the turn): the card below
                // whatever was placed just before it in the rebuild order,
                // which is the position it ran in.
                m_subtaskAnchors.insert(widgetKey, lastTranscriptContentWidget());
                addIntentWidget(subtaskWidget);
            } else if (!restoredRecord.taskId.isEmpty()
                       && restoredRecord.status != u"running"_s
                       && restoredRecord.status != u"interrupted"_s) {
                // The result message was compacted out of the display
                // transcript, but the structured record still has the
                // summary and any worktree patch. Render that instead of
                // declaring the run abandoned.
                ToolResult result;
                result.toolCallId = widgetKey;
                result.name = spec.resultName.isEmpty() ? toolName : spec.resultName;
                result.output = restoredRecord.summary;
                result.ok = restoredRecord.status == u"ok"_s;
                result.cancelled = restoredRecord.status == u"cancelled"_s;
                subtaskWidget->finishAgent(result);
                restoreSubtaskWorktree(subtaskWidget, restoredRecord);
                subtaskWidget->setHeightBudget(0);
                appendTranscriptWidget(subtaskWidget);
                subtaskWidget->show();
            } else {
                // No result was saved and no child loop is running this id: the
                // process closed mid-run, or the call survives only in a
                // compacted display transcript. Docking it would recreate a
                // "running" sub-agent with nothing behind it and leave the dock
                // open on every launch with cards nothing can finish. Settle the
                // card into the thread as stopped work instead.
                subtaskWidget->markAbandoned(i18n("No result was saved for this sub-agent."));
                subtaskWidget->setHeightBudget(0);
                appendTranscriptWidget(subtaskWidget);
                subtaskWidget->show();
            }
            return;
        }

        if (canonicalToolName == u"suggest"_s || toolName == u"suggest"_s) {
            QJsonObject restoredArgs;
            const QJsonDocument restoredDoc = QJsonDocument::fromJson(argumentsJson.toUtf8());
            if (!restoredDoc.isNull() && restoredDoc.isObject()) {
                restoredArgs = restoredDoc.object();
            }
            Suggestion suggestion;
            suggestion.text = suggestionTextFromToolArguments(restoredArgs);
            suggestion.path = firstStringToolArgument(
                restoredArgs, {u"path"_s, u"file_path"_s, u"filePath"_s, u"file"_s, u"target"_s, u"uri"_s});
            if (suggestion.path.startsWith(u"file://"_s)) {
                suggestion.path = QUrl(suggestion.path).toLocalFile();
            }
            const QJsonValue restoredLine = restoredArgs.contains(u"line"_s)
                ? restoredArgs.value(u"line"_s)
                : (restoredArgs.contains(u"start_line"_s) ? restoredArgs.value(u"start_line"_s)
                                                          : restoredArgs.value(u"startLine"_s));
            if (restoredLine.isDouble()) {
                suggestion.line = restoredLine.toInt();
            } else if (restoredLine.isString()) {
                suggestion.line = restoredLine.toString().trimmed().toInt();
            } else {
                suggestion.line = 0;
            }
            if (suggestion.text.isEmpty()) {
                return;
            }
            auto *card = new SuggestionWidget(widgetKey, m_transcriptContainer);
            card->setSuggestion(suggestion.text, suggestion.path, suggestion.line);
            card->markDecided();
            if (!m_suggestionWidgets.contains(widgetKey)) {
                m_suggestionWidgets.insert(widgetKey, card);
            }
            m_suggestionOrder.append(card);
            appendTranscriptWidget(card);
            constexpr int kMaxRestoredSuggestionCards = 100;
            while (m_suggestionOrder.size() > kMaxRestoredSuggestionCards
                   && !(m_transcriptVirtualizer && m_transcriptVirtualizer->isActive())) {
                SuggestionWidget *oldest = m_suggestionOrder.takeFirst();
                if (!oldest) {
                    continue;
                }
                m_suggestionWidgets.remove(oldest->suggestionId());
                if (m_transcriptLayout) {
                    m_transcriptLayout->removeWidget(oldest);
                }
                oldest->hide();
                oldest->setParent(nullptr);
                oldest->deleteLater();
            }
            return;
        }

        restoreHistoricalTool(widgetKey, toolName, argumentsJson, spec.output, spec.hasResult);
    };

    auto renderMessage = [this, messages, ownedCallsByMessage, place](int mi) {
        const ChatMessage &msg = messages.at(mi);
        switch (msg.role) {
            case ChatMessage::Role::User:
                if (!isInternalUserMessage(msg.content)) {
                    addUserMessage(msg.content);
                }
                break;
            case ChatMessage::Role::Assistant:
                // For assistant messages, recreate the widget with full content
                {
                    const bool hasVisibleText = !msg.content.trimmed().isEmpty();
                    const bool hasThinking = !msg.thinking.isEmpty();
                    if (!hasVisibleText && !hasThinking) {
                        // Tool-only turns have no Kate AI bubble; cards are rebuilt below.
                    } else {
                    auto *assistantWidget = new QWidget(m_transcriptContainer);
                    auto *layout = new QVBoxLayout(assistantWidget);
                    layout->setContentsMargins(4, 4, 4, 4);
                    layout->setSpacing(4);

                    auto *headerLayout = new QHBoxLayout;
                    headerLayout->setContentsMargins(0, 0, 0, 0);

                    auto *icon = new QLabel(u"⚡"_s, assistantWidget);
                    icon->setStyleSheet(QStringLiteral("color: %1; font-size: 12px;").arg(ChatTheme::accent()));
                    headerLayout->addWidget(icon);

                    auto *label = new QLabel(i18n("KATE AI"), assistantWidget);
                    label->setStyleSheet(
                        QStringLiteral("color: %1; font-size: 10px; font-weight: bold; letter-spacing: 0.5px;")
                            .arg(ChatTheme::accent()));
                    headerLayout->addWidget(label);
                    headerLayout->addStretch();

                    auto *copyBtn = createCopyButton(msg.content, assistantWidget);
                    headerLayout->addWidget(copyBtn);
                    layout->addLayout(headerLayout);

                    if (!msg.thinking.isEmpty()) {
                        QTextBrowser *thinkingBrowser = nullptr;
                        QPushButton *thinkingToggle = nullptr;
                        auto *thinkingBlock = createThinkingBlock(assistantWidget, thinkingBrowser, thinkingToggle, true);
                        if (thinkingBrowser) {
                            setMarkdownContent(thinkingBrowser, closedMarkdown(msg.thinking), ChatTheme::thinkingCss());
                        }
                        thinkingBlock->show();
                        layout->addWidget(thinkingBlock);
                        registerThinkingBlock(thinkingBlock, thinkingBrowser, thinkingToggle);
                    }

                    // The dock describes the current turn, not an old plan
                    // scrolled back into view.
                    if (!msg.plan.isEmpty()
                        && !(m_transcriptVirtualizer && m_transcriptVirtualizer->isMaterializing())) {
                        showTodoList(msg.plan);
                    }

                    auto *browser = new QTextBrowser(assistantWidget);
                    browser->setObjectName(u"assistantBrowser"_s);
                    browser->setOpenExternalLinks(false);
                    connect(browser, &QTextBrowser::anchorClicked, this,
                            [](const QUrl &url) { openSafeExternalUrl(url); });
                    browser->setFrameShape(QFrame::NoFrame);
                    browser->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
                    browser->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
                    browser->setStyleSheet(
                        QStringLiteral("background: transparent; color: %1; border: none; padding: 0px;")
                            .arg(ChatTheme::textPrimary()));
                    if (hasVisibleText) {
                        setMarkdownContent(browser, msg.content, ChatTheme::messageCss());
                    } else {
                        browser->hide();
                    }
                    layout->addWidget(browser);

                    assistantWidget->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
                    appendTranscriptWidget(assistantWidget);
                    }
                }

                // Cards for calls this assistant message owns, unless a Role::Tool
                // message earlier in the transcript already placed them (ACP
                // stores the result before this bubble). Native order still
                // lands the card here, already filled from the pre-scan.
                for (int occurrence : ownedCallsByMessage.at(mi)) {
                    place(occurrence);
                }
                break;
            case ChatMessage::Role::Tool:
                // Place here when the result precedes the assistant message.
                // A call already placed (native: card follows the bubble) is
                // skipped because its occurrence is already in placedCalls.
                for (int occurrence : ownedCallsByMessage.at(mi)) {
                    place(occurrence);
                }
                break;
            case ChatMessage::Role::System:
                // System messages are not shown in transcript, except the
                // marker that says the oldest turns were elided by the
                // transcript budget.
                if (msg.name == u"transcript_elision"_s) {
                    auto *marker = new QLabel(msg.content, m_transcriptContainer);
                    marker->setObjectName(u"transcriptElision"_s);
                    marker->setAlignment(Qt::AlignCenter);
                    marker->setStyleSheet(
                        QStringLiteral("color: %1; font-size: 11px; padding: 6px;")
                            .arg(ChatTheme::textMuted()));
                    appendTranscriptWidget(marker);
                }
                break;
        }
    };

    constexpr int kVirtualizeAfterMessages = 256;
    if (messages.size() <= kVirtualizeAfterMessages) {
        for (int mi = 0; mi < messages.size(); ++mi) {
            renderMessage(mi);
        }
    } else {
        QList<TranscriptVirtualizer::Entry> entries;
        entries.reserve(messages.size());
        for (int mi = 0; mi < messages.size(); ++mi) {
            const ChatMessage &msg = messages.at(mi);
            const QList<int> owned = ownedCallsByMessage.at(mi);
            bool visible = false;
            if (msg.role == ChatMessage::Role::User) {
                visible = !isInternalUserMessage(msg.content);
            } else if (msg.role == ChatMessage::Role::Assistant) {
                visible = !msg.content.trimmed().isEmpty() || !msg.thinking.isEmpty() || !owned.isEmpty();
            } else if (msg.role == ChatMessage::Role::Tool) {
                visible = !owned.isEmpty();
            } else if (msg.role == ChatMessage::Role::System) {
                visible = msg.name == u"transcript_elision"_s;
            }
            if (!visible) {
                continue;
            }
            TranscriptVirtualizer::Entry entry;
            entry.key = u"message:%1"_s.arg(mi);
            entry.estimatedHeight = 72;
            if (msg.role == ChatMessage::Role::User) {
                entry.estimatedHeight += static_cast<int>(qMin<qsizetype>(750, msg.content.size() / 80)) * 16;
            } else if (msg.role == ChatMessage::Role::Assistant) {
                entry.estimatedHeight += static_cast<int>(qMin<qsizetype>(1000, msg.content.size() / 80)) * 16;
                entry.estimatedHeight += static_cast<int>(qMin<qsizetype>(500, msg.thinking.size() / 80)) * 16;
            }
            for (int occurrence : owned) {
                const HistoricalTool &spec = callsStorage->at(occurrence);
                const QString toolName = !spec.specName.isEmpty() ? spec.specName : spec.resultName;
                const QString canonical = canonicalToolName(toolName);
                if (canonical != subtaskToolName() && canonical != u"suggest"_s) {
                    entry.toolKeys.append(spec.widgetKey);
                }
                entry.estimatedHeight += spec.output.size() > 0 || spec.hasResult ? 130 : 90;
                if (canonical == subtaskToolName() && m_agent.runningSubtaskIds().contains(spec.id)) {
                    entry.pinned = true;
                }
            }
            entry.materialize = [renderMessage, mi] { renderMessage(mi); };
            entries.append(entry);
        }
        if (entries.size() <= kVirtualizeAfterMessages) {
            for (int mi = 0; mi < messages.size(); ++mi) {
                renderMessage(mi);
            }
        } else {
            m_transcriptVirtualizer->setEntries(entries);
        }
    }

    // Clear streaming-turn pointers after the history loop. rebuildTranscript
    // reconstructs finished messages, not a live streaming turn. Leaving these
    // non-null would make setStreaming() skip creating a fresh widget for the
    // next turn, appending new text into a completed historical message instead.
    m_activeAssistantWidget = nullptr;
    m_activeAssistantBrowser = nullptr;

    // Restore current thinking/plan state if there's an active turn
    const auto sessionData = m_agent.sessionData();
    restoreCurrentTurn(sessionData);

    applyTranscriptCollapse();
    // Clear the rebuild marker before the single readout update: that update is
    // what folds a restored history that is already over its window, and it
    // must run only now that every message has a card (see updateTokenDisplay).
    m_renderingTranscript = false;
    updateTokenDisplay();
    updateModelSelectorLabel();
    QTimer::singleShot(0, this, [thisWeak = QPointer<ChatWidget>(this)]() {
        if (!thisWeak) {
            return;
        }
        thisWeak->reflowTranscriptMedia();
        thisWeak->forceScrollToBottom();
    });
    m_loadingConversation = wasLoadingConversation;
}

void ChatWidget::restoreCurrentTurn(const SessionStore::SessionData &sessionData)
{
    // Restore the current turn's thinking/plan state without using streaming infrastructure
    // This is for the active (unfinished) turn that was in progress when Kate was closed
    QString lastAssistantThinking;
    QString lastAssistantContent;
    const auto &messages = m_agent.messages();
    for (int i = messages.size() - 1; i >= 0; --i) {
        if (messages.at(i).role == ChatMessage::Role::Assistant) {
            lastAssistantThinking = messages.at(i).thinking;
            lastAssistantContent = messages.at(i).content;
            break;
        }
    }

    // A process can close while the assistant is still streaming. Its text is
    // persisted separately from completed messages, so restore it as a settled
    // transcript card instead of making the in-progress response disappear.
    //
    // The snapshot and the committed message can hold the same text. Rendering
    // both would show the final answer twice, so the card is only added when
    // the transcript does not already carry the text.
    const QString restoredText = sessionData.currentAssistant.trimmed();
    const bool alreadyInTranscript = !restoredText.isEmpty() && restoredText == lastAssistantContent.trimmed();
    if (!restoredText.isEmpty() && !alreadyInTranscript) {
        // setStreaming() builds the reply card together with the thinking and
        // the plan blocks inside it. Rendering the reasoning and the plan into
        // those blocks keeps them part of the reply instead of leaving them as
        // separate blocks after it.
        setStreaming(sessionData.currentAssistant);
        if (!sessionData.currentThinking.isEmpty() && sessionData.currentThinking != lastAssistantThinking) {
            m_thinkingBuffer = sessionData.currentThinking;
            m_thinkingPacedLength = m_thinkingBuffer.length();
            updateThinkingDisplay();
            if (m_thinkingBlock) {
                m_thinkingBlock->show();
            }
        }
        if (!sessionData.currentPlan.isEmpty() && sessionData.planShown) {
            // showTodoList() alone decides visibility: forcing show() here
            // would defeat the "show plan as checklist" setting on restore.
            showTodoList(sessionData.currentPlan);
        }
        freezeStreaming();
        // The reasoning text belongs to the restored snapshot only. Leaving it
        // in the live buffer would prepend it to the next turn's reasoning.
        m_thinkingBuffer.clear();
        m_thinkingPacedLength = 0;
        // This reply is a snapshot from the previous process, not a live
        // streaming turn. Keep its rendered card in the transcript, but detach
        // the streaming pointers so the next reply starts in a new card instead
        // of continuing inside this frozen one.
        m_activeAssistantWidget = nullptr;
        m_activeAssistantBrowser = nullptr;
        m_activeAssistantPulse = nullptr;
        m_streamText.clear();
        m_isStreaming = false;
        return;
    }

    if (!sessionData.currentThinking.isEmpty()
        && sessionData.currentThinking != lastAssistantThinking) {
        // Create a thinking block widget directly (not via addThinkingBlock which is for streaming)
        if (!m_thinkingBlock) {
            QTextBrowser *thinkingBrowser = nullptr;
            QPushButton *thinkingToggle = nullptr;
            m_thinkingBlock = createThinkingBlock(m_transcriptContainer, thinkingBrowser, thinkingToggle, true);
            m_thinkingBrowser = thinkingBrowser;
            m_thinkingToggle = thinkingToggle;
            appendTranscriptWidget(m_thinkingBlock);
        }
        m_thinkingBuffer = sessionData.currentThinking;
        m_thinkingPacedLength = m_thinkingBuffer.length();
        updateThinkingDisplay();
        m_thinkingBlock->show();
        registerThinkingBlock(m_thinkingBlock, m_thinkingBrowser, m_thinkingToggle);
        // applyThinkingState already called by createThinkingBlock with correct initial state
        // The snapshot must not leak into the next turn's reasoning.
        m_thinkingBuffer.clear();
        m_thinkingPacedLength = 0;
    }

    if (!sessionData.currentPlan.isEmpty() && sessionData.planShown) {
        // showTodoList() decides visibility, so the setting is honoured on
        // restore just as it is during a live turn.
        showTodoList(sessionData.currentPlan);
    }

}

void ChatWidget::updateHistoryButton()
{
    if (!m_historyButton) {
        return;
    }
    // The count is cached. It is read from the database, and the button is
    // updated after every save, so querying it every time would turn a
    // cheap repaint into a database round trip. The cache is dropped wherever
    // the number of conversations can change.
    if (m_historyCount < 0) {
        const int maxConversations = m_settings.maxSavedConversations;
        m_historyCount = SessionStore::listConversations(maxConversations).size();
    }
    const int count = m_historyCount;
    if (count > 0) {
        m_historyButton->setToolTip(i18n("Conversation History (%1)", count));
        // Show count as a small overlay text on the button when > 1
        m_historyButton->setText(count > 1 ? QString::number(count) : QString());
    } else {
        m_historyButton->setToolTip(i18n("Conversation History"));
        m_historyButton->setText(QString());
    }
}

void ChatWidget::showConversationHistory()
{
    // Always rebuild the menu so it reflects the current state.
    if (!m_historyMenu) {
        m_historyMenu = new QMenu(this);
    } else {
        m_historyMenu->clear();
    }

    const int maxConversations = m_settings.maxSavedConversations;
    const auto conversations = SessionStore::listConversations(maxConversations);
    // The list is the count the button shows, so the cache is filled from it
    // instead of querying a second time.
    m_historyCount = conversations.size();

    if (conversations.isEmpty()) {
        auto *emptyAction = m_historyMenu->addAction(i18n("No conversations yet"));
        emptyAction->setEnabled(false);

        m_historyMenu->addSeparator();
        auto *newConvAction = m_historyMenu->addAction(QIcon::fromTheme(u"list-add"_s), i18n("New Conversation"));
        connect(newConvAction, &QAction::triggered, this, &ChatWidget::newChat);
    } else {
        for (const auto &conv : conversations) {
            QString displayText = conv.title;
            if (conv.isActive || conv.id == m_currentConversationId) {
                displayText = u"\u2713 "_s + displayText;
            }
            auto *action = m_historyMenu->addAction(displayText);
            action->setData(conv.id);
            // Use a non-checkable action with a triggered() connection so the
            // switch always fires regardless of the checked-state parity.
            const QString convId = conv.id;
            connect(action, &QAction::triggered, this, [this, convId]() {
                switchToConversation(convId);
            });
        }

        m_historyMenu->addSeparator();

        auto *newConvAction = m_historyMenu->addAction(QIcon::fromTheme(u"list-add"_s), i18n("New Conversation"));
        connect(newConvAction, &QAction::triggered, this, &ChatWidget::newChat);

        auto *clearAllAction = m_historyMenu->addAction(QIcon::fromTheme(u"edit-clear"_s), i18n("Clear All History"));
        connect(clearAllAction, &QAction::triggered, this, [this]() {
            // This permanently deletes every transcript, so it needs an
            // explicit confirmation rather than one click in a popup menu.
            if (QMessageBox::question(this, i18n("Clear All History"),
                                      i18n("Delete every saved conversation? This cannot be undone."),
                                      QMessageBox::Yes | QMessageBox::No, QMessageBox::No)
                != QMessageBox::Yes) {
                return;
            }
            SessionStore::clearAllConversations();
            m_currentConversationId.clear();
            // Clear All means the current transcript must not be saved again
            // while starting the replacement conversation. Otherwise a quit
            // immediately after this action can repopulate the history that
            // was just deleted.
            resetForNewChat(false);
        });
    }

    // Show menu below the history button
    if (m_historyButton) {
        m_historyMenu->exec(m_historyButton->mapToGlobal(QPoint(0, m_historyButton->height())));
    }
}

void ChatWidget::switchToConversation(const QString &conversationId)
{
    // An empty id has no conversation behind it. Switching to it would drop
    // the current one without saving it.
    if (conversationId.isEmpty() || m_loadingConversation || conversationId == m_currentConversationId) {
        return;
    }

    if (m_sessionSaveTimer) {
        m_sessionSaveTimer->stop();
    }

    // The running turn belongs to the conversation that is being left. Without
    // this the agent keeps streaming, and a delta that arrives after the
    // switch would be rendered into the new transcript and saved under the
    // new id. The flag goes up first: abort() emits turnFinished synchronously,
    // and a re-entrant save/delta must see the loading state, not the old
    // transcript.
    m_loadingConversation = true;
    m_agent.abort();

    // Save current conversation before switching
    if (!m_agent.messages().isEmpty() && !m_currentConversationId.isEmpty()) {
        const auto sessionData = m_agent.sessionData();
        if (!sessionData.messages.isEmpty()) {
            SessionStore::saveConversation(m_currentConversationId, sessionData, QString(), m_settings.maxSavedConversations);
        }
    }

    // Load the new conversation
    const auto sessionData = SessionStore::loadConversation(conversationId);
    if (sessionData.loadFailed) {
        // The stored transcript could not be read. Showing it as an empty chat
        // and then autosaving would overwrite the very history that is still
        // on disk, so refuse the switch and keep the current conversation.
        m_loadingConversation = false;
        showInfoMessage(i18n("Could not load that conversation: its stored history is unreadable."), true);
        return;
    }
    m_agent.restoreSession(sessionData);
    if (!sessionData.workspace.isEmpty()) {
        Q_EMIT conversationWorkspaceRequested(sessionData.workspace);
    }
    // Pending edits belong to the turn that produced them. Carrying them into a
    // different conversation meant "Reject All" could revert files that thread
    // never touched, on the strength of a decision made about another one.
    m_pendingToolCalls.clear();
    // A suggestion posted mid-turn must not decide itself once the user has
    // switched away: the same reasoning as the tracker above. Cards from the
    // new conversation's history are rebuilt below.
    m_pendingSuggestions.clear();
    clearSuggestionCards();
    m_editTracker->clear();
    m_currentConversationId = conversationId;
    SessionStore::setActiveConversation(conversationId);
    m_agent.setConversationId(conversationId);

    // Rebuild transcript
    rebuildTranscript();

    // Update thread title
    const auto conversations = SessionStore::listConversations(0);
    for (const auto &conv : conversations) {
        if (conv.id == conversationId) {
            if (m_threadTitle) {
                m_threadTitle->setText(conv.title);
            }
            break;
        }
    }

    m_loadingConversation = false;
    updateHistoryButton();
    Q_EMIT conversationChanged(conversationId);
}

void ChatWidget::deleteConversation(const QString &conversationId)
{
    const bool wasActive = (conversationId == m_currentConversationId);
    SessionStore::deleteConversation(conversationId);
    // A conversation was removed, so the count of the history changed.
    m_historyCount = -1;

    if (wasActive) {
        // The agent still holds the messages of the conversation that was just
        // deleted. Switching or starting a new chat saves the current
        // conversation first, which would re-create the deleted row with all
        // of its content. The state is therefore cleared before the switch.
        m_agent.restoreSession(SessionStore::SessionData());
        m_currentConversationId.clear();
        // Switch to most recent conversation or create new
        const auto conversations = SessionStore::listConversations(1);
        if (!conversations.isEmpty()) {
            switchToConversation(conversations.first().id);
        } else {
            newChat();
        }
    }
}

void ChatWidget::setCurrentConversationId(const QString &conversationId)
{
    m_currentConversationId = conversationId;
    m_agent.setConversationId(conversationId);
    if (m_threadTitle) {
        // A single-row lookup: listing every conversation just to find one
        // title materialised the whole history table.
        const QString title = SessionStore::conversationTitle(conversationId);
        m_threadTitle->setText(title.isEmpty() ? i18n("New Thread") : title);
    }
}

void ChatWidget::renamePendingEdits(const QString &oldPath, const QString &newPath)
{
    // A Save-As has to carry the review queue along: the tracker, and any
    // in-flight edit of the same turn that has not finished yet.
    m_editTracker->renamePath(oldPath, newPath);
    for (auto it = m_pendingToolCalls.begin(); it != m_pendingToolCalls.end(); ++it) {
        if (it.value().path == oldPath) {
            it.value().path = newPath;
        }
    }
}

bool ChatWidget::rejectPendingEdits(const QString &path)
{
    // The in-editor banner's reject action lands here. A path without
    // pending edits (already settled from the panel) is a no-op.
    if (!m_editTracker->pendingPaths().contains(path)) {
        return false;
    }
    m_editTracker->rejectEdit(path);
    return true;
}

// Create a new blank conversation and reset the chat UI.
void ChatWidget::newChat()
{
    resetForNewChat(true);
}

bool ChatWidget::forkConversation()
{
    if (m_agent.isBusy()) {
        showInfoMessage(i18n("Stop the current turn before forking the conversation."), true);
        return false;
    }
    if (m_agent.messages().isEmpty()) {
        showInfoMessage(i18n("There is nothing to fork yet."), false);
        return false;
    }
    saveCurrentConversation();
    const QString sourceId = m_currentConversationId;
    const QString newId = SessionStore::forkConversation(sourceId);
    if (newId.isEmpty()) {
        showInfoMessage(i18n("Could not fork the conversation."), true);
        return false;
    }
    m_currentConversationId = newId;
    m_agent.setConversationId(newId);
    m_agent.setParentConversationId(sourceId);
    // The source thread still owns its agent-side session. Drop only the
    // fork's reference so its first turn starts a fresh session.
    if (usesAcpNative(m_settings) && m_agent.acpClient()) {
        m_agent.acpClient()->detachSession();
    }
    Q_EMIT conversationChanged(newId);
    m_historyCount = -1;
    updateHistoryButton();
    if (m_threadTitle) {
        m_threadTitle->setText(SessionStore::conversationTitle(newId));
    }
    // Pending worktree patches stay with the source thread; repaint so the
    // fork's cards do not offer buttons for records it no longer owns.
    m_agent.clearSubagentRecords();
    rebuildTranscript();
    showInfoMessage(i18n("Forked into a new conversation. The original is unchanged."), false);
    return true;
}

void ChatWidget::resetForNewChat(bool saveCurrentConversation)
{
    if (m_sessionSaveTimer) {
        m_sessionSaveTimer->stop();
    }

    m_agent.abort();

    // Save the current conversation before clearing so it remains in history.
    if (saveCurrentConversation && !m_agent.messages().isEmpty()) {
        const auto sessionData = m_agent.sessionData();
        if (!sessionData.messages.isEmpty()) {
            // Allocate an ID if we somehow still don't have one.
            if (m_currentConversationId.isEmpty()) {
                m_currentConversationId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            }
            SessionStore::saveConversation(m_currentConversationId, sessionData, QString(),
                                          m_settings.maxSavedConversations);
        }
    }

    m_agent.resetConversation();
    m_agent.clearSession();
    m_permissionBar->hideBar();
    // Drop half-recorded edits from the aborted turn: their tool calls will
    // never report a result, so leaving them queued would strand a row in the
    // tracker that no button could act on.
    m_pendingToolCalls.clear();
    // Same for suggestions stashed at toolStarted that never finished.
    m_pendingSuggestions.clear();
    clearSuggestionCards();
    // The question being asked belongs to the turn just aborted, so its card
    // cannot resume anything and must go.
    clearQuestionCards();
    m_editTracker->clear();
    if (m_infoBar) {
        m_infoBar->hide();
    }
    if (m_workspaceBanner) {
        m_workspaceBanner->hide();
    }

    // Allocate a fresh conversation ID.  The new conversation will only be
    // registered in the history list once saveConversation() is called with
    // real messages, so no empty ghost entry appears immediately.
    m_currentConversationId = SessionStore::createNewConversation();
    m_agent.setConversationId(m_currentConversationId);
    Q_EMIT conversationChanged(m_currentConversationId);

    // Update history button to reflect any newly saved previous conversation.
    m_historyCount = -1;
    updateHistoryButton();

    // Rebuild transcript from scratch to ensure it matches the cleared agent state
    rebuildTranscript();

    if (m_threadTitle) {
        m_threadTitle->setText(i18n("New Thread"));
    }
    m_prompt->clear();
    m_prompt->setEnabled(true);
    updateSendButtonState();
    updateTokenDisplay();
    updateModelSelectorLabel();
    forceScrollToBottom();
    m_prompt->setFocus();
}

} // namespace KateAi
