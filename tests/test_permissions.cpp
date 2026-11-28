#include "permissions.h"
#include "sandbox.h"

#include <QDir>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

using namespace Qt::Literals::StringLiterals;
using namespace KateAi;

class TestPermissions : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void readToolsAutoAllow()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        QCOMPARE(policy.evaluate(u"read_file"_s, QJsonObject{{u"path"_s, u"a.cpp"_s}}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"list_dir"_s, {}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"grep"_s, QJsonObject{{u"pattern"_s, u"foo"_s}}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"query_project_graph"_s, QJsonObject{{u"query_type"_s, u"summary"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Allow);
    }

    void questionNeverPromptsOrMutates()
    {
        PermissionPolicy ask(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        // Asking the user something is not an action on the workspace, so it
        // must not be held up for a permission decision in any mode.
        QCOMPARE(ask.evaluate(u"question"_s, QJsonObject{{u"question"_s, u"Which one?"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Allow);
        QVERIFY(ask.isReadTool(u"question"_s));
        QCOMPARE(ask.riskFor(u"question"_s), ToolRisk::Read);
        QCOMPARE(PermissionPolicy(PermissionMode::AlwaysApprove).riskFor(u"question"_s), ToolRisk::Read);
    }

    void uiStateToolsAreReadOnly()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        // The checklist, the reasoning note and the plan-mode switch change no
        // file. They are in the read group and must not prompt or take a
        // checkpoint, even in Ask mode.
        for (const QString &tool : {u"todo_write"_s, u"todo_read"_s, u"think"_s, u"exit_plan_mode"_s}) {
            QVERIFY2(policy.isReadTool(tool), qPrintable(tool));
            QCOMPARE(policy.riskFor(tool), ToolRisk::Read);
            QCOMPARE(policy.evaluate(tool, QJsonObject{}, box, &reason), PermissionPolicy::Verdict::Allow);
        }
    }

    void dangerousShellCommandsAreNeverAutoApproved()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        Sandbox box(workspace.path(), SandboxProfile::Workspace);
        QString reason;
        auto verdict = [&](const QString &command) {
            return policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, command}}, box, &reason);
        };
        // These used to be classified as read-only and auto-approved.
        QCOMPARE(verdict(u"sudo cat /etc/shadow"_s), PermissionPolicy::Verdict::Ask);
        QCOMPARE(verdict(u"ls\npython3 -c 'print(1)'"_s), PermissionPolicy::Verdict::Ask);
        QCOMPARE(verdict(u"sort --output=out.txt f"_s), PermissionPolicy::Verdict::Ask);
        QCOMPARE(verdict(u"git branch -D main"_s), PermissionPolicy::Verdict::Ask);
        // Reading outside the workspace needs the same consent as read_file.
        QCOMPARE(verdict(u"cat /etc/passwd"_s), PermissionPolicy::Verdict::Ask);
        // A plain workspace read stays silent.
        QCOMPARE(verdict(u"ls -la"_s), PermissionPolicy::Verdict::Allow);
        // The canonical name check applies the hard deny to aliases too.
        QCOMPARE(policy.evaluate(u"BASH"_s, QJsonObject{{u"command"_s, u"rm -rf /"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Deny);
    }

    void writesAskByDefault()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        QCOMPARE(policy.evaluate(u"write_file"_s, QJsonObject{{u"path"_s, u"a.cpp"_s}}, box, &reason), PermissionPolicy::Verdict::Ask);
        QCOMPARE(policy.evaluate(u"edit_file"_s, QJsonObject{{u"path"_s, u"a.cpp"_s}}, box, &reason), PermissionPolicy::Verdict::Ask);
        QCOMPARE(policy.evaluate(u"multi_edit_file"_s, QJsonObject{{u"path"_s, u"a.cpp"_s}}, box, &reason), PermissionPolicy::Verdict::Ask);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"make"_s}}, box, &reason), PermissionPolicy::Verdict::Ask);
    }

    void acceptEditsAllowsWritesButAsksShell()
    {
        PermissionPolicy policy(PermissionMode::AcceptEdits);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        QCOMPARE(policy.evaluate(u"write_file"_s, QJsonObject{{u"path"_s, u"a.cpp"_s}}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"edit_file"_s, QJsonObject{{u"path"_s, u"a.cpp"_s}}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"multi_edit_file"_s, QJsonObject{{u"path"_s, u"a.cpp"_s}}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"make"_s}}, box, &reason), PermissionPolicy::Verdict::Ask);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"ls"_s}}, box, &reason), PermissionPolicy::Verdict::Allow);
    }

    void alwaysApprove()
    {
        PermissionPolicy policy(PermissionMode::AlwaysApprove);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        QCOMPARE(policy.evaluate(u"write_file"_s, {}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"make"_s}}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"rm -rf /"_s}}, box, &reason), PermissionPolicy::Verdict::Deny);
    }

    void sessionGrant()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        policy.grantSession(u"write_file"_s);
        QString reason;
        QCOMPARE(policy.evaluate(u"write_file"_s, {}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"make"_s}}, box, &reason), PermissionPolicy::Verdict::Ask);
    }

    void autoApproveListSkipsThePrompt()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        policy.setAutoApproveTools({u"grep"_s, u"write_file"_s});
        QString reason;
        QCOMPARE(policy.evaluate(u"write_file"_s, {}, box, &reason), PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"edit_file"_s, {}, box, &reason), PermissionPolicy::Verdict::Ask);
    }

    void autoApproveCannotOverrideTheDenyList()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        policy.setAutoApproveTools({u"bash"_s});
        QString reason;
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"rm -rf /"_s}}, box, &reason), PermissionPolicy::Verdict::Deny);
    }

    void mcpToolsAreExecuteRiskAndAsk()
    {
        PermissionPolicy policy(PermissionMode::AcceptEdits);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        // An MCP tool can do anything its server offers, so Accept edits mode
        // must not wave it through the way it waves through write_file.
        QCOMPARE(policy.riskFor(u"mcp__files__read"_s), ToolRisk::Execute);
        QCOMPARE(policy.evaluate(u"mcp__files__write"_s, {}, box, &reason), PermissionPolicy::Verdict::Ask);
    }

    void mcpReadOnlyHintPromptsInAskMode()
    {
        // A server's readOnlyHint is a self-declaration: it must not skip the
        // prompt in Ask mode, but it is honoured in AcceptEdits, whose contract
        // is that only execute-risk calls stop to ask, and the risk of any
        // MCP tool stays Execute whatever the server says.
        PermissionPolicy ask(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        ask.setReadOnlyTools({u"mcp__git__status"_s});
        QString reason;
        QVERIFY(ask.isReadTool(u"mcp__git__status"_s));
        QCOMPARE(ask.riskFor(u"mcp__git__status"_s), ToolRisk::Execute);
        QCOMPARE(ask.evaluate(u"mcp__git__status"_s, {}, box, &reason), PermissionPolicy::Verdict::Ask);

        PermissionPolicy acceptEdits(PermissionMode::AcceptEdits);
        acceptEdits.setReadOnlyTools({u"mcp__git__status"_s});
        QCOMPARE(acceptEdits.evaluate(u"mcp__git__status"_s, {}, box, &reason), PermissionPolicy::Verdict::Allow);
        // A tool without the hint still asks, even in AcceptEdits.
        QCOMPARE(acceptEdits.evaluate(u"mcp__git__commit"_s, {}, box, &reason), PermissionPolicy::Verdict::Ask);
    }

    void subtasksAreExecuteRisk()
    {
        PermissionPolicy policy(PermissionMode::AcceptEdits);
        QCOMPARE(policy.riskFor(u"new_task"_s), ToolRisk::Execute);
    }

    void readOnlyShellCommandsCannotReachDeniedPaths()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        // "cat" is read-only, so these would otherwise be auto-allowed with no
        // prompt at all — the deny globs have to win over that shortcut.
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"cat .env"_s}}, box, &reason), PermissionPolicy::Verdict::Deny);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"cat ~/.ssh/id_rsa"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Deny);
        // Ordinary read-only shell work is still silent.
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"ls -la"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Allow);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"git status"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Allow);
    }

    void redirectionTurnsAReadOnlyCommandIntoAPrompt()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        // Read-only executable + redirect is a write, so it must ask.
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"cat notes.txt > out.txt"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Ask);
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"git status > report.md"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Ask);
        // Duplicating a descriptor is not a write.
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"ls 2>&1"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Allow);
    }

    void deniedPathsAreBlockedEvenWhenEverythingElseIsApproved()
    {
        PermissionPolicy policy(PermissionMode::AlwaysApprove);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        policy.setAutoApproveTools({u"bash"_s});
        policy.grantSession(u"bash"_s);
        QString reason;
        // Auto-approval, session grants and Always approve all sit below the
        // hard-deny rules, so none of them may unlock a secret.
        QCOMPARE(policy.evaluate(u"bash"_s, QJsonObject{{u"command"_s, u"cat .env"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Deny);
    }

    void readOnlyDebugAndBuildToolsDoNotPrompt()
    {
        PermissionPolicy policy(PermissionMode::Ask);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        for (const QString &tool : {u"debug_status"_s, u"debug_stack"_s, u"debug_locals"_s,
                                    u"debug_breakpoints"_s, u"debug_select_frame"_s,
                                    u"debug_select_thread"_s, u"debug_snapshot"_s, u"build_targets"_s}) {
            QVERIFY2(policy.isReadTool(tool), qPrintable(tool));
            QCOMPARE(policy.riskFor(tool), ToolRisk::Read);
            QCOMPARE(policy.evaluate(tool, {}, box, &reason), PermissionPolicy::Verdict::Allow);
        }
    }

    void executeDebugAndEcosystemToolsRequireApproval()
    {
        PermissionPolicy policy(PermissionMode::AcceptEdits);
        Sandbox box(QDir::tempPath(), SandboxProfile::Workspace);
        QString reason;
        for (const QString &tool : {u"debug_step"_s, u"debug_eval"_s, u"debug_session"_s,
                                    u"debug_console"_s, u"build_run"_s, u"terminal_run"_s}) {
            QCOMPARE(policy.riskFor(tool), ToolRisk::Execute);
            QCOMPARE(policy.evaluate(tool, {}, box, &reason), PermissionPolicy::Verdict::Ask);
        }
        // terminal_run must enforce the same hard-deny rules as bash.
        QCOMPARE(policy.evaluate(u"terminal_run"_s, QJsonObject{{u"command"_s, u"rm -rf /"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Deny);
        QCOMPARE(policy.evaluate(u"terminal_run"_s, QJsonObject{{u"command"_s, u"cat .env"_s}}, box, &reason),
                 PermissionPolicy::Verdict::Deny);
    }
};

QTEST_GUILESS_MAIN(TestPermissions)
#include "test_permissions.moc"
