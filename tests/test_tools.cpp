/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "documentbridge.h"
#include "sandbox.h"
#include "harness/toolresults.h"
#include "tools.h"
#include "types.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <utility>

using namespace Qt::Literals::StringLiterals;
using namespace KateAi;

namespace
{

// Wraps the real bridge and fails one chosen write, so apply_patch's rollback
// path can be exercised without making a file actually unwritable.
class FailingWriteBridge : public DocumentBridge
{
public:
    explicit FailingWriteBridge(int failOnCall)
        : m_failOnCall(failOnCall)
    {
    }

    bool readDocument(const QString &path, QString *contents) const override
    {
        return m_disk.readDocument(path, contents);
    }
    bool writeDocument(const QString &path, const QString &contents, QString *error) override
    {
        ++m_writes;
        if (m_writes == m_failOnCall) {
            if (error) {
                *error = u"simulated write failure"_s;
            }
            return false;
        }
        return m_disk.writeDocument(path, contents, error);
    }
    bool removeDocument(const QString &path, QString *error) override
    {
        return m_disk.removeDocument(path, error);
    }

private:
    DiskDocumentBridge m_disk;
    int m_failOnCall = 0;
    int m_writes = 0;
};

// Reports one path as missing during planning even though it exists on disk,
// reproducing a file created between the patch planner's read and its write.
class CreateRaceBridge : public DocumentBridge
{
public:
    explicit CreateRaceBridge(QString missingPath)
        : m_missingPath(std::move(missingPath))
    {
    }

    bool readDocument(const QString &path, QString *contents) const override
    {
        if (path == m_missingPath) {
            if (contents) {
                contents->clear();
            }
            return false;
        }
        return m_disk.readDocument(path, contents);
    }
    bool writeDocument(const QString &path, const QString &contents, QString *error) override
    {
        return m_disk.writeDocument(path, contents, error);
    }
    bool writeDocumentIfMissing(const QString &path, const QString &contents, QString *error) override
    {
        // The file appears after planning finished, exactly when the write is
        // about to create it.
        QFile competitor(path);
        if (competitor.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            competitor.write("created by someone else\n");
            competitor.close();
        }
        return m_disk.writeDocumentIfMissing(path, contents, error);
    }
    bool removeDocument(const QString &path, QString *error) override
    {
        return m_disk.removeDocument(path, error);
    }

private:
    DiskDocumentBridge m_disk;
    QString m_missingPath;
};

} // namespace

class TestTools : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void testMultiEditFileBasic()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString filePath = tempDir.path() + u"/sample.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("Line 1: alpha\nLine 2: beta\nLine 3: gamma\nLine 4: delta\n");
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        QJsonObject chunk1{
            {u"old_string"_s, u"alpha"_s},
            {u"new_string"_s, u"ALPHA"_s}
        };
        QJsonObject chunk2{
            {u"old_string"_s, u"delta"_s},
            {u"new_string"_s, u"DELTA"_s}
        };
        QJsonArray edits{chunk1, chunk2};

        ToolCall call;
        call.id = u"call-1"_s;
        call.name = u"multi_edit_file"_s;
        call.arguments = QJsonObject{
            {u"path"_s, u"sample.txt"_s},
            {u"edits"_s, edits}
        };

        ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));
        QVERIFY(res.output.contains(u"2 edit chunks applied"_s));

        QString updatedContent;
        QVERIFY(bridge.readDocument(filePath, &updatedContent));
        QCOMPARE(updatedContent, u"Line 1: ALPHA\nLine 2: beta\nLine 3: gamma\nLine 4: DELTA\n"_s);
    }

    void testMultiEditFileAntigravityAlias()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString filePath = tempDir.path() + u"/code.py"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("def foo():\n    return 1\n\ndef bar():\n    return 2\n");
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        QJsonObject chunk1{
            {u"TargetContent"_s, u"return 1"_s},
            {u"ReplacementContent"_s, u"return 100"_s}
        };
        QJsonObject chunk2{
            {u"TargetContent"_s, u"return 2"_s},
            {u"ReplacementContent"_s, u"return 200"_s}
        };
        QJsonArray chunks{chunk1, chunk2};

        ToolCall call;
        call.id = u"call-2"_s;
        call.name = u"multi_replace_file_content"_s;
        call.arguments = QJsonObject{
            {u"TargetFile"_s, u"code.py"_s},
            {u"ReplacementChunks"_s, chunks}
        };

        ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));

        QString updatedContent;
        QVERIFY(bridge.readDocument(filePath, &updatedContent));
        QCOMPARE(updatedContent, u"def foo():\n    return 100\n\ndef bar():\n    return 200\n"_s);
    }

    void testMultiEditFileAtomicFailure()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString original = u"Line 1: first\nLine 2: second\nLine 3: third\n"_s;
        const QString filePath = tempDir.path() + u"/atomic.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write(original.toUtf8());
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        QJsonObject chunk1{
            {u"old_string"_s, u"first"_s},
            {u"new_string"_s, u"FIRST"_s}
        };
        QJsonObject chunk2{
            {u"old_string"_s, u"non_existent_string"_s},
            {u"new_string"_s, u"SOMETHING"_s}
        };
        QJsonArray edits{chunk1, chunk2};

        ToolCall call;
        call.id = u"call-3"_s;
        call.name = u"multi_edit_file"_s;
        call.arguments = QJsonObject{
            {u"path"_s, u"atomic.txt"_s},
            {u"edits"_s, edits}
        };

        ToolResult res = runner.run(call);
        QVERIFY(!res.ok);
        QVERIFY(res.output.contains(u"Chunk 2 of 2"_s));
        QVERIFY(res.output.contains(u"No edits were applied"_s));

        // Verify file remains unmodified
        QString currentContent;
        QVERIFY(bridge.readDocument(filePath, &currentContent));
        QCOMPARE(currentContent, original);
    }

    void testMultiEditFileReplaceAll()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString filePath = tempDir.path() + u"/replace_all.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("int count = 0;\ncount++;\ncount++;\n");
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        // Without replace_all it should fail on multiple occurrences
        QJsonObject chunkFail{
            {u"old_string"_s, u"count"_s},
            {u"new_string"_s, u"counter"_s},
            {u"replace_all"_s, false}
        };
        ToolCall callFail;
        callFail.id = u"call-4"_s;
        callFail.name = u"multi_edit_file"_s;
        callFail.arguments = QJsonObject{
            {u"path"_s, u"replace_all.txt"_s},
            {u"edits"_s, QJsonArray{chunkFail}}
        };
        ToolResult resFail = runner.run(callFail);
        QVERIFY(!resFail.ok);
        QVERIFY(resFail.output.contains(u"matched 3 times"_s));

        // With replace_all it should succeed
        QJsonObject chunkSuccess{
            {u"old_string"_s, u"count"_s},
            {u"new_string"_s, u"counter"_s},
            {u"replace_all"_s, true}
        };
        ToolCall callSuccess;
        callSuccess.id = u"call-5"_s;
        callSuccess.name = u"multi_edit_file"_s;
        callSuccess.arguments = QJsonObject{
            {u"path"_s, u"replace_all.txt"_s},
            {u"edits"_s, QJsonArray{chunkSuccess}}
        };
        ToolResult resSuccess = runner.run(callSuccess);
        QVERIFY2(resSuccess.ok, qPrintable(resSuccess.output));

        QString updatedContent;
        QVERIFY(bridge.readDocument(filePath, &updatedContent));
        QCOMPARE(updatedContent, u"int counter = 0;\ncounter++;\ncounter++;\n"_s);
    }

    void testDescribeDiffMultiEdit()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString filePath = tempDir.path() + u"/diff_test.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("Line 1: old\nLine 2: keep\nLine 3: old\n");
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        QJsonObject chunk1{
            {u"old_string"_s, u"Line 1: old"_s},
            {u"new_string"_s, u"Line 1: new"_s}
        };
        QJsonObject chunk2{
            {u"old_string"_s, u"Line 3: old"_s},
            {u"new_string"_s, u"Line 3: new"_s}
        };
        ToolCall call;
        call.id = u"call-6"_s;
        call.name = u"multi_edit_file"_s;
        call.arguments = QJsonObject{
            {u"path"_s, u"diff_test.txt"_s},
            {u"edits"_s, QJsonArray{chunk1, chunk2}}
        };

        PermissionRequest req = runner.describe(call);
        QCOMPARE(req.risk, ToolRisk::Write);
        QVERIFY(req.describeDiff.contains(u"-Line 1: old"_s));
        QVERIFY(req.describeDiff.contains(u"+Line 1: new"_s));
        QVERIFY(req.describeDiff.contains(u"-Line 3: old"_s));
        QVERIFY(req.describeDiff.contains(u"+Line 3: new"_s));
    }

    void bashLargeOutputIsCaptured()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        // "Off" keeps the command out of bubblewrap so the test needs no helper.
        Sandbox sandbox(tempDir.path(), SandboxProfile::Off);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);
        runner.setTimeoutMs(20000);

        ToolCall call;
        call.id = u"bash-large"_s;
        call.name = u"bash"_s;
        // 1 MiB of output is far more than a pipe buffer holds. If the runner
        // does not drain the child while it runs, the command blocks on write
        // and is reported as a timeout instead of completing.
        call.arguments = QJsonObject{{u"command"_s, u"(echo HEAD_MARKER; head -c 1048576 /dev/zero | tr '\\0' 'x'; echo TAIL_MARKER)"_s}};

        ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));
        // clip() keeps the first and second halves of the 80000-character
        // budget and reports what it dropped, so the markers at both ends of
        // the stream prove the whole output arrived.
        QVERIFY2(res.output.contains(u"truncated"_s), qPrintable(res.output.left(200)));
        QVERIFY2(res.output.contains(u"HEAD_MARKER"_s), qPrintable(res.output.left(200)));
        QVERIFY2(res.output.contains(u"TAIL_MARKER"_s), qPrintable(res.output.right(200)));
    }

    void testMultiEditFileOverlapRejected()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString filePath = tempDir.path() + u"/overlap.txt"_s;
        const QString original = QStringLiteral("one two\n");
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write(original.toUtf8());
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        // Both old_strings exist in the original file, so the pre-pass accepts
        // them. But the first edit produces the text the second one matches,
        // so the second edit would land inside text the first one just wrote.
        QJsonObject chunk1{
            {u"old_string"_s, u"two"_s},
            {u"new_string"_s, u"one two"_s}
        };
        QJsonObject chunk2{
            {u"old_string"_s, u"one two"_s},
            {u"new_string"_s, u"X"_s}
        };

        ToolCall call;
        call.id = u"call-overlap"_s;
        call.name = u"multi_edit_file"_s;
        call.arguments = QJsonObject{
            {u"path"_s, u"overlap.txt"_s},
            {u"edits"_s, QJsonArray{chunk1, chunk2}}
        };

        ToolResult res = runner.run(call);
        QVERIFY2(!res.ok, qPrintable(res.output));
        QVERIFY2(res.output.contains(u"overlaps text an earlier edit"_s), qPrintable(res.output));

        // Nothing was written: the batch is all-or-nothing.
        QString currentContent;
        QVERIFY(bridge.readDocument(filePath, &currentContent));
        QCOMPARE(currentContent, original);
    }

    void testMultiEditFileOverlapAcrossDeletion()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString filePath = tempDir.path() + u"/overlap_del.txt"_s;
        const QString original = QStringLiteral("j;k\njk\n");
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write(original.toUtf8());
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        // The first edit deletes the separator, so the second edit's
        // old_string would span the join the deletion created.
        QJsonObject chunk1{
            {u"old_string"_s, u";"_s},
            {u"new_string"_s, QString()}
        };
        QJsonObject chunk2{
            {u"old_string"_s, u"jk"_s},
            {u"new_string"_s, u"joined"_s},
            {u"replace_all"_s, true}
        };

        ToolCall call;
        call.id = u"call-overlap-del"_s;
        call.name = u"multi_edit_file"_s;
        call.arguments = QJsonObject{
            {u"path"_s, u"overlap_del.txt"_s},
            {u"edits"_s, QJsonArray{chunk1, chunk2}}
        };

        ToolResult res = runner.run(call);
        QVERIFY2(!res.ok, qPrintable(res.output));

        QString currentContent;
        QVERIFY(bridge.readDocument(filePath, &currentContent));
        QCOMPARE(currentContent, original);
    }

    void testMultiEditFileDisjointEditsStillApply()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString filePath = tempDir.path() + u"/disjoint.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("keep one two remove three\n");
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        // Edits that change length in both directions and never touch each
        // other must still apply; the overlap check must not over-reject.
        QJsonObject chunk1{
            {u"old_string"_s, u"one"_s},
            {u"new_string"_s, u"1"_s}
        };
        QJsonObject chunk2{
            {u"old_string"_s, u" two "_s},
            {u"new_string"_s, QString()}
        };
        QJsonObject chunk3{
            {u"old_string"_s, u"three"_s},
            {u"new_string"_s, u"3 -> done"_s}
        };

        ToolCall call;
        call.id = u"call-disjoint"_s;
        call.name = u"multi_edit_file"_s;
        call.arguments = QJsonObject{
            {u"path"_s, u"disjoint.txt"_s},
            {u"edits"_s, QJsonArray{chunk1, chunk2, chunk3}}
        };

        ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));
        QVERIFY(res.output.contains(u"3 edit chunks applied"_s));

        QString updated;
        QVERIFY(bridge.readDocument(filePath, &updated));
        QCOMPARE(updated, u"keep 1remove 3 -> done\n"_s);
    }

    void bashReportsFailingExitCode()
    {
        QTemporaryDir tempDir;
        Sandbox sandbox(tempDir.path(), SandboxProfile::Off);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);
        runner.setTimeoutMs(10000);

        ToolCall call;
        call.id = u"bash-fail"_s;
        call.name = u"bash"_s;
        call.arguments = QJsonObject{{u"command"_s, u"echo boom >&2; exit 3"_s}};

        ToolResult res = runner.run(call);
        QVERIFY(!res.ok);
        QVERIFY(res.output.contains(u"boom"_s));
        QVERIFY(res.output.contains(u"exit code 3"_s));
    }

    void writePlanFileWritesTempFileTheUserCanFollow()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        // Read-only on purpose: the plan file is Kate's own temp file, so even
        // a sandbox that blocks every workspace write must not stop the agent
        // from writing its plan down.
        Sandbox sandbox(tempDir.path(), SandboxProfile::ReadOnly);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"plan-1"_s;
        call.name = u"write_plan_file"_s;
        call.arguments = QJsonObject{{u"content"_s, u"# Plan\n\n1. Read the code\n2. Change it\n"_s}};

        const ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));

        const QString planPath = planFilePath(tempDir.path());
        QVERIFY2(planPath.startsWith(QDir::tempPath()), qPrintable(planPath));
        QString written;
        QVERIFY(bridge.readDocument(planPath, &written));
        QCOMPARE(written, u"# Plan\n\n1. Read the code\n2. Change it\n"_s);

        // The plan is the agent's notes, not a project file: nothing may land
        // inside the workspace.
        QCOMPARE(QDir(tempDir.path()).entryList(QDir::Files), QStringList());

        // A second call updates the same file the user already has open.
        call.arguments = QJsonObject{{u"content"_s, u"# Plan\n\n1. Read the code (done)\n"_s}};
        const ToolResult second = runner.run(call);
        QVERIFY2(second.ok, qPrintable(second.output));
        QVERIFY(bridge.readDocument(planPath, &written));
        QCOMPARE(written, u"# Plan\n\n1. Read the code (done)\n"_s);
    }

    void writePlanFileRejectsEmptyContentAndStaysReadRisk()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"plan-empty"_s;
        call.name = u"write_plan_file"_s;
        call.arguments = QJsonObject{{u"content"_s, u"   "_s}};

        const ToolResult res = runner.run(call);
        QVERIFY(!res.ok);

        // Read risk: it never prompts, and it must not be mistaken for a
        // workspace write the edit tracker should queue.
        call.arguments = QJsonObject{{u"content"_s, u"notes"_s}};
        const PermissionRequest req = runner.describe(call);
        QCOMPARE(req.risk, ToolRisk::Read);
        QVERIFY(!req.mutatesFiles);
    }

    void suggestPostsAdviceWithoutTouchingTheWorkspace()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"suggest-1"_s;
        call.name = u"suggest"_s;
        call.arguments = QJsonObject{
            {u"suggestion"_s, u"Use string_view here instead of a const reference"_s},
            {u"path"_s, u"main.cpp"_s},
            {u"line"_s, 12},
        };

        const ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));

        // Advice is not a change: nothing is written anywhere, and the anchored
        // file is not created -- a suggestion may point at a file the work has
        // not made yet.
        QCOMPARE(QDir(tempDir.path()).entryList(QDir::Files), QStringList());
        QCOMPARE(QDir(tempDir.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot), QStringList());
    }

    void suggestRejectsEmptyTextAndBadLines()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"suggest-empty"_s;
        call.name = u"suggest"_s;
        call.arguments = QJsonObject{{u"suggestion"_s, u"   "_s}};
        QVERIFY(!runner.run(call).ok);

        call.arguments = QJsonObject{{u"suggestion"_s, u"Do the thing"_s}, {u"line"_s, 0}};
        const ToolResult badLine = runner.run(call);
        QVERIFY2(!badLine.ok, qPrintable(badLine.output));
        QVERIFY2(badLine.output.contains(u"1-based"_s), qPrintable(badLine.output));
    }

#ifdef Q_OS_UNIX
    void bashTimeoutStopsBackgroundChildren()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        Sandbox sandbox(tempDir.path(), SandboxProfile::Off);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);
        runner.setTimeoutMs(1500);

        ToolCall call;
        call.id = u"bash-timeout"_s;
        call.name = u"bash"_s;
        // The shell backgrounds a writer and then blocks. Killing the shell on
        // timeout must not leave the writer behind to touch the workspace.
        call.arguments = QJsonObject{
            {u"command"_s, u"sh -c 'sleep 2; echo survived > marker.txt' & sleep 30"_s}
        };

        const ToolResult res = runner.run(call);
        QVERIFY(!res.ok);
        QVERIFY(res.output.contains(u"timed out"_s));

        const QString marker = tempDir.path() + u"/marker.txt"_s;
        QTest::qWait(3500);
        QVERIFY2(!QFile::exists(marker), "a background child survived the timeout and kept writing");
    }
#endif

    void questionIsReadRiskAndCarriesItsPrompt()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::ReadOnly);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"question-1"_s;
        call.name = u"question"_s;
        call.arguments = QJsonObject{
            {u"question"_s, u"Rewrite the file, or patch it in place?"_s},
            {u"options"_s, QJsonArray{u"Rewrite"_s, u"Patch in place"_s}},
        };

        const PermissionRequest req = runner.describe(call);
        // Asking the user something touches the workspace in no way at all, so
        // it must never prompt and never look like a mutation.
        QCOMPARE(req.risk, ToolRisk::Read);
        QVERIFY(!req.mutatesFiles);
        QCOMPARE(req.questionText, u"Rewrite the file, or patch it in place?"_s);
        QCOMPARE(req.questionOptions, QStringList({u"Rewrite"_s, u"Patch in place"_s}));
        QVERIFY(req.allowFreeform);
        QVERIFY(req.summary.contains(u"Rewrite the file"_s));

        // The runner itself can never answer a question: only the user can, so
        // reaching it means the loop failed to intercept, which must say so
        // rather than fabricate an answer.
        const ToolResult res = runner.run(call);
        QVERIFY2(!res.ok, qPrintable(res.output));
        QVERIFY2(res.output.contains(u"user"_s), qPrintable(res.output));
    }

    void questionRequiresAnInteractiveUser()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"question-2"_s;
        call.name = u"question"_s;
        call.arguments = QJsonObject{{u"question"_s, u"Which approach?"_s}, {u"allow_freeform"_s, false}};
        const PermissionRequest req = runner.describe(call);
        QVERIFY(!req.allowFreeform);
    }

    void questionAcceptsNestedAndAliasShapes()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::ReadOnly);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"question-nested"_s;
        call.name = u"question"_s;
        // Claude/OpenCode shape: the question and options live inside a
        // questions[] entry, and options are objects rather than strings.
        call.arguments = QJsonObject{
            {u"questions"_s, QJsonArray{QJsonObject{
                 {u"prompt"_s, u"Which strategy should I use?"_s},
                 {u"choices"_s, QJsonArray{QJsonObject{{u"label"_s, u"Fast"_s}},
                                            QJsonObject{{u"label"_s, u"Correct"_s}}}},
                 {u"allowFreeform"_s, u"false"_s},
             }}},
        };

        const PermissionRequest req = runner.describe(call);
        QCOMPARE(req.questionText, u"Which strategy should I use?"_s);
        QCOMPARE(req.questionOptions, QStringList({u"Fast"_s, u"Correct"_s}));
        QVERIFY(!req.allowFreeform);
        QVERIFY(req.summary.contains(u"Which strategy"_s));
    }

    void suggestionAcceptsAliasFields()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::ReadOnly);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"suggest-alias"_s;
        call.name = u"suggest"_s;
        call.arguments = QJsonObject{
            {u"message"_s, u"Use std::string_view here instead of const std::string &"_s},
            {u"file_path"_s, u"src/main.cpp"_s},
            {u"start_line"_s, u"42"_s},
        };

        const PermissionRequest req = runner.describe(call);
        QCOMPARE(req.risk, ToolRisk::Read);
        QVERIFY(req.summary.contains(u"string_view"_s));

        // The tool must not reject the same aliases the card understands.
        const ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));
    }

    void readingAnEmptyFileIsNotAFailure()
    {
        // The agent reads back files it just created, and a zero-byte file is a
        // legitimate read. Reporting "offset is past the end" made a valid read
        // look like a failed tool call.
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString filePath = tempDir.path() + u"/empty.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"read-empty"_s;
        call.name = u"read_file"_s;
        call.arguments = QJsonObject{{u"path"_s, u"empty.txt"_s}};
        const ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));
        QVERIFY(!res.output.isEmpty());
    }

    void unifiedDiffNumbersAZeroLengthRange()
    {
        // A hunk with no old lines is an insertion, and the unified format
        // writes its range as "<line before>,0". An omitted count means one
        // line, which no zero-length range can claim, and the line before an
        // insertion at the very top of a file is 0.
        const QString created = unifiedDiff(u"a.txt"_s, QString(), u"X\nY\n"_s);
        QVERIFY2(created.contains(u"@@ -0,0 +1,2 @@"_s), qPrintable(created));

        const QString emptied = unifiedDiff(u"a.txt"_s, u"a\nb\n"_s, QString());
        QVERIFY2(emptied.contains(u"@@ -1,2 +0,0 @@"_s), qPrintable(emptied));

        // Context around the insertion keeps both ranges non-empty, so the
        // ordinary "start" form still applies inside an existing file.
        const QString inserted = unifiedDiff(u"a.txt"_s, u"a\nb\n"_s, u"X\na\nb\n"_s);
        QVERIFY2(inserted.contains(u"@@ -1,2 +1,3 @@"_s), qPrintable(inserted));
    }

#ifdef Q_OS_UNIX
    void bashStreamsItsOutputAsItRuns()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        Sandbox sandbox(tempDir.path(), SandboxProfile::Off);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"bash-stream"_s;
        call.name = u"bash"_s;
        call.arguments = QJsonObject{{u"command"_s, u"echo one; sleep 0.4; echo two; sleep 0.4; echo three"_s}};

        QStringList progress;
        bool finished = false;
        ToolResult finalResult;
        connect(&runner, &ToolRunner::bashProgress, this, [&](const QString &id, const QString &partial) {
            if (id == call.id) {
                progress << partial;
            }
        });
        connect(&runner, &ToolRunner::bashFinished, this, [&](const ToolResult &result) {
            finished = true;
            finalResult = result;
        });

        runner.runBashAsync(call);
        // The first chunk has to arrive well before the command finishes: that
        // is the whole point of streaming it.
        QTRY_VERIFY(!progress.isEmpty() && !finished);
        QTRY_VERIFY(finished);
        QVERIFY2(finalResult.ok, qPrintable(finalResult.output));
        QVERIFY(finalResult.output.contains(u"one"_s));
        QVERIFY(finalResult.output.contains(u"three"_s));
        // Every emission is the output so far, never a bare delta.
        QVERIFY(!progress.isEmpty());
        int previousSize = 0;
        for (const QString &partial : progress) {
            QVERIFY2(partial.size() >= previousSize, "a later chunk lost output");
            previousSize = partial.size();
        }
        QVERIFY(progress.last().trimmed() == finalResult.output.trimmed());
    }

    void bashAsyncKeepsHeadAndTailOfLongOutput()
    {
        // The async buffer used to keep only the head of the stream, so the
        // tail - where the failure summary lives - was silently dropped.
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        Sandbox sandbox(tempDir.path(), SandboxProfile::Off);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"bash-long"_s;
        call.name = u"bash"_s;
        // Well over the 80000-character capture ceiling.
        call.arguments = QJsonObject{{u"command"_s,
                                      u"for i in $(seq 1 30000); do echo \"line $i\"; done; echo FINAL-MARKER"_s}};

        bool finished = false;
        ToolResult finalResult;
        connect(&runner, &ToolRunner::bashFinished, this, [&](const ToolResult &result) {
            finished = true;
            finalResult = result;
        });

        runner.runBashAsync(call);
        QTRY_VERIFY(finished);
        QVERIFY2(finalResult.ok, qPrintable(finalResult.output));
        QVERIFY(finalResult.output.contains(u"line 1\n"_s));
        QVERIFY(finalResult.output.contains(u"FINAL-MARKER"_s));
        QVERIFY(finalResult.output.contains(u"dropped"_s));
    }
    void readFilePaginationNoteMatchesWhatWasShown()
    {
        // The "N more line(s)" note is the model's only cue that it has to read
        // on. It used to be computed from the slice the code *intended* to show
        // while the body itself was clipped at 80000 characters, so a long file
        // reported nothing left while most of it had never been displayed.
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const int totalLines = 5000;
        QString body;
        for (int i = 0; i < totalLines; ++i) {
            body += u"%1 %2\n"_s.arg(i + 1).arg(QString(60, u'x'));
        }
        const QString filePath = tempDir.path() + u"/big.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write(body.toUtf8());
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"read-1"_s;
        call.name = u"read_file"_s;
        call.arguments = QJsonObject{{u"path"_s, u"big.txt"_s}};

        const ToolResult res = runner.run(call);
        QVERIFY2(res.ok, qPrintable(res.output));

        // Everything before the note is file content, so it must stay inside
        // the observation budget and end on a line boundary.
        const int noteAt = res.output.indexOf(u"\n["_s);
        QVERIFY2(noteAt > 0, qPrintable(res.output.right(200)));
        const QString bodyShown = res.output.left(noteAt);
        QVERIFY2(bodyShown.size() <= 80000, qPrintable(QString::number(bodyShown.size())));

        // Highest line number actually displayed.
        int lastShown = 0;
        for (const QString &line : bodyShown.split(u'\n')) {
            const int pipe = line.indexOf(u'|');
            if (pipe > 0) {
                bool ok = false;
                const int number = line.left(pipe).trimmed().toInt(&ok);
                if (ok && number > lastShown) {
                    lastShown = number;
                }
            }
        }
        QVERIFY(lastShown > 0 && lastShown < totalLines);

        const QString note = res.output.mid(noteAt);
        QVERIFY2(note.contains(u"more line(s) not shown"_s), qPrintable(note));
        QVERIFY2(note.contains(u"%1 more line(s)"_s.arg(totalLines - lastShown)), qPrintable(note));
        QVERIFY2(note.contains(u"offset=%1"_s.arg(lastShown + 1)), qPrintable(note));
    }
#endif

    void testWriteFileRejectsChangeAfterRead()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString path = tempDir.filePath(u"a.txt"_s);
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write("one\n");
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall read;
        read.id = u"r1"_s;
        read.name = u"read_file"_s;
        read.arguments = QJsonObject{{u"path"_s, u"a.txt"_s}};
        QVERIFY(runner.run(read).ok);

        // Someone changes the file after the read, before the write.
        {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
            file.write("two\n");
        }

        ToolCall write;
        write.id = u"w1"_s;
        write.name = u"write_file"_s;
        write.arguments = QJsonObject{{u"path"_s, u"a.txt"_s}, {u"content"_s, u"three\n"_s}};
        const ToolResult conflict = runner.run(write);
        QVERIFY2(!conflict.ok, qPrintable(conflict.output));
        QVERIFY(conflict.output.contains(u"changed"_s));

        // Re-reading the current content makes the write valid again.
        QVERIFY(runner.run(read).ok);
        const ToolResult ok = runner.run(write);
        QVERIFY2(ok.ok, qPrintable(ok.output));

        // A file that was never read keeps the create/overwrite behaviour.
        ToolCall create;
        create.id = u"w2"_s;
        create.name = u"write_file"_s;
        create.arguments = QJsonObject{{u"path"_s, u"new.txt"_s}, {u"content"_s, u"created\n"_s}};
        QVERIFY(runner.run(create).ok);
    }

    void testReadToolResultPagesStoredOutput()
    {
        QTemporaryDir storeDir;
        QVERIFY(storeDir.isValid());
        ToolResults::setDirectoryForTests(storeDir.path());

        QString text;
        for (int i = 0; i < 3000; ++i) {
            text += u"row %1: abcdefghijklmnopqrstuvwxyz\n"_s.arg(i);
        }
        const StoredToolResult stored = ToolResults::store(text, 200, 100);
        QVERIFY(!stored.id.isEmpty());

        QTemporaryDir workspace;
        QVERIFY(workspace.isValid());
        Sandbox sandbox(workspace.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"r"_s;
        call.name = u"read_tool_result"_s;
        call.arguments = QJsonObject{{u"id"_s, stored.id}, {u"offset"_s, 0}, {u"limit"_s, 150}};
        const ToolResult first = runner.run(call);
        QVERIFY2(first.ok, qPrintable(first.output));
        QVERIFY(first.output.startsWith(text.left(150)));
        QVERIFY(first.output.contains(u"continue with offset=150"_s));

        call.arguments = QJsonObject{{u"id"_s, stored.id}, {u"offset"_s, 150}, {u"limit"_s, 100}};
        const ToolResult second = runner.run(call);
        QVERIFY2(second.ok, qPrintable(second.output));
        QVERIFY(second.output.startsWith(text.mid(150, 100)));

        ToolCall missing;
        missing.id = u"m"_s;
        missing.name = u"read_tool_result"_s;
        missing.arguments = QJsonObject{{u"id"_s, u"not-a-real-id"_s}};
        QVERIFY(!runner.run(missing).ok);

        ToolResults::setDirectoryForTests(QString());
    }

    void testPatchContentLineThatLooksLikeAHeader()
    {
        // A removed line whose content starts with "-- " is encoded as
        // "--- ..." in the diff. It must stay inside the hunk instead of
        // opening a bogus file section.
        const QString patch = u"--- a/a.txt\n+++ b/a.txt\n@@ -1,2 +1,2 @@\n--- old\n+new\n context\n"_s;
        const QList<PatchFile> files = parseUnifiedPatch(patch);
        QCOMPARE(files.size(), 1);
        QCOMPARE(files.first().path, u"a.txt"_s);
        QCOMPARE(files.first().hunks.size(), 1);
        QString error;
        const QString out = applyPatchToContent(u"-- old\ncontext\n"_s, files.first().hunks, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(out, u"new\ncontext\n"_s);
    }

    void testPatchWithTruncatedHunkDoesNotApply()
    {
        // The header promises three lines, the body carries one. A truncated
        // stream must fail instead of applying a partial edit.
        const QString patch = u"--- a/a.txt\n+++ b/a.txt\n@@ -1,3 +1,3 @@\n-old\n+new\n"_s;
        const QList<PatchFile> files = parseUnifiedPatch(patch);
        QCOMPARE(files.size(), 1);
        QString error;
        const QString out = applyPatchToContent(u"old\nsecond\nthird\n"_s, files.first().hunks, &error);
        QVERIFY(!error.isEmpty());
        QVERIFY(out.isEmpty());
    }

    void testApplyPatchMultiFileAtomic()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString fileA = tempDir.path() + u"/a.txt"_s;
        const QString fileB = tempDir.path() + u"/b.txt"_s;
        {
            QFile f(fileA);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("alpha\nbeta\ngamma\n");
        }
        {
            QFile f(fileB);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("one\ntwo\n");
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        const QString patch = u"--- a/a.txt\n+++ b/a.txt\n@@ -1,3 +1,3 @@\n alpha\n-beta\n+BETA\n gamma\n"
                              u"--- a/b.txt\n+++ b/b.txt\n@@ -1,2 +1,2 @@\n one\n-two\n+TWO\n"_s;
        ToolCall call;
        call.id = u"p1"_s;
        call.name = u"apply_patch"_s;
        call.arguments = QJsonObject{{u"patch"_s, patch}};
        const ToolResult result = runner.run(call);
        QVERIFY2(result.ok, qPrintable(result.output));

        QString content;
        QVERIFY(bridge.readDocument(fileA, &content));
        QCOMPARE(content, u"alpha\nBETA\ngamma\n"_s);
        QVERIFY(bridge.readDocument(fileB, &content));
        QCOMPARE(content, u"one\nTWO\n"_s);
    }

    void testApplyPatchFailingHunkChangesNothing()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString fileA = tempDir.path() + u"/a.txt"_s;
        {
            QFile f(fileA);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("alpha\nbeta\n");
        }
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        // The second file's hunk does not match: the whole patch must be
        // rejected and a.txt must keep its original content.
        const QString patch = u"--- a/a.txt\n+++ b/a.txt\n@@ -1,2 +1,2 @@\n alpha\n-beta\n+BETA\n"
                              u"--- a/missing.txt\n+++ b/missing.txt\n@@ -1,1 +1,1 @@\n nope\n+YES\n"_s;
        ToolCall call;
        call.id = u"p2"_s;
        call.name = u"apply_patch"_s;
        call.arguments = QJsonObject{{u"patch"_s, patch}};
        const ToolResult result = runner.run(call);
        QVERIFY(!result.ok);

        QString content;
        QVERIFY(bridge.readDocument(fileA, &content));
        QCOMPARE(content, u"alpha\nbeta\n"_s);
    }

    void testApplyPatchDescribeShowsPerFileDiffs()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        const QString patch = u"--- a/a.txt\n+++ b/a.txt\n@@ -1,1 +1,1 @@\n-old\n+new\n"
                              u"--- a/b.txt\n+++ b/b.txt\n@@ -1,1 +1,1 @@\n-x\n+y\n"_s;
        ToolCall call;
        call.id = u"p3"_s;
        call.name = u"apply_patch"_s;
        call.arguments = QJsonObject{{u"patch"_s, patch}};
        const PermissionRequest request = runner.describe(call);
        QCOMPARE(request.risk, ToolRisk::Write);
        QVERIFY(request.mutatesFiles);
        QCOMPARE(request.path, u"a.txt"_s);
        QCOMPARE(request.additionalPaths, QStringList{u"b.txt"_s});
        QCOMPARE(request.additionalDiffs.size(), 1);
        QVERIFY(request.describeDiff.contains(u"+++ b/a.txt"_s));
    }

    void applyPatchCreatesNewFile()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        // Standard git/unified-diff new-file header. The old range is
        // "@@ -0,0", which must be treated as an insertion at the top.
        const QString patch = u"--- /dev/null\n+++ b/new.txt\n@@ -0,0 +1,2 @@\n+hello\n+world\n"_s;
        ToolCall call;
        call.id = u"new-file"_s;
        call.name = u"apply_patch"_s;
        call.arguments = QJsonObject{{u"patch"_s, patch}};
        const ToolResult result = runner.run(call);
        QVERIFY2(result.ok, qPrintable(result.output));

        QString content;
        QVERIFY(bridge.readDocument(tempDir.path() + u"/new.txt"_s, &content));
        QCOMPARE(content, u"hello\nworld\n"_s);
    }

    void applyPatchNewFileWithoutFinalNewline()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        const QString patch = u"--- /dev/null\n+++ b/new.txt\n@@ -0,0 +1,1 @@\n+no newline\n\\ No newline at end of file\n"_s;
        ToolCall call;
        call.id = u"new-file-no-newline"_s;
        call.name = u"apply_patch"_s;
        call.arguments = QJsonObject{{u"patch"_s, patch}};
        const ToolResult result = runner.run(call);
        QVERIFY2(result.ok, qPrintable(result.output));

        QString content;
        QVERIFY(bridge.readDocument(tempDir.path() + u"/new.txt"_s, &content));
        QCOMPARE(content, u"no newline"_s);
    }

    void applyPatchDoesNotOverwriteFileCreatedBeforeWrite()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString path = tempDir.path() + u"/new.txt"_s;
        QVERIFY(!QFileInfo::exists(path));

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        CreateRaceBridge bridge(path);
        ToolRunner runner(sandbox, &bridge);

        const QString patch = u"--- /dev/null\n+++ b/new.txt\n@@ -0,0 +1,1 @@\n+from the patch\n"_s;
        ToolCall call;
        call.id = u"create-race"_s;
        call.name = u"apply_patch"_s;
        call.arguments = QJsonObject{{u"patch"_s, patch}};
        const ToolResult result = runner.run(call);

        QVERIFY2(!result.ok, "a new-file hunk overwrote a file that appeared after planning");
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        QCOMPARE(QString::fromUtf8(file.readAll()), u"created by someone else\n"_s);
    }

    void applyPatchRollsBackWhenALaterWriteFails()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString fileA = tempDir.path() + u"/a.txt"_s;
        const QString fileB = tempDir.path() + u"/b.txt"_s;
        for (const QString &path : {fileA, fileB}) {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("old\n");
        }

        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        FailingWriteBridge bridge(2); // first write succeeds, second fails
        ToolRunner runner(sandbox, &bridge);

        const QString patch = u"--- a/a.txt\n+++ b/a.txt\n@@ -1,1 +1,1 @@\n-old\n+new A\n"
                              u"--- a/b.txt\n+++ b/b.txt\n@@ -1,1 +1,1 @@\n-old\n+new B\n"_s;
        ToolCall call;
        call.id = u"rollback"_s;
        call.name = u"apply_patch"_s;
        call.arguments = QJsonObject{{u"patch"_s, patch}};
        const ToolResult result = runner.run(call);
        QVERIFY(!result.ok);
        QVERIFY(result.output.contains(u"Rolled back"_s));

        QString content;
        QVERIFY(bridge.readDocument(fileA, &content));
        QCOMPARE(content, u"old\n"_s);
        QVERIFY(bridge.readDocument(fileB, &content));
        QCOMPARE(content, u"old\n"_s);
    }

    void applyPatchEmptyResultTruncatesInsteadOfDeleting()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString filePath = tempDir.path() + u"/a.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("alpha\nbeta\n");
        }
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        // Removing every line is a successful patch that leaves an empty file,
        // not a deletion. The old code used a null result as the deletion
        // marker and removed the file.
        const QString patch = u"--- a/a.txt\n+++ b/a.txt\n@@ -1,2 +0,0 @@\n-alpha\n-beta\n"_s;
        ToolCall call;
        call.id = u"empty"_s;
        call.name = u"apply_patch"_s;
        call.arguments = QJsonObject{{u"patch"_s, patch}};
        const ToolResult result = runner.run(call);
        QVERIFY2(result.ok, qPrintable(result.output));
        QVERIFY2(QFileInfo::exists(filePath), "the file must still exist");

        QString content;
        QVERIFY(bridge.readDocument(filePath, &content));
        QCOMPARE(content, QString());
    }

    void readFileStaysSynchronousButSearchesAreAsync()
    {
        // read_file must see the editor's unsaved buffer, so it cannot run on
        // the worker thread. The disk-only searches can.
        QVERIFY(!ToolRunner::isAsyncReadTool(u"read_file"_s));
        QVERIFY(ToolRunner::isAsyncReadTool(u"list_dir"_s));
        QVERIFY(ToolRunner::isAsyncReadTool(u"grep"_s));
        QVERIFY(ToolRunner::isAsyncReadTool(u"glob"_s));
        QVERIFY(!ToolRunner::isAsyncReadTool(u"query_project_graph"_s));
    }

    void writeFileRequiresContent()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString filePath = tempDir.path() + u"/keep.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("original\n");
        }
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"missing-content"_s;
        call.name = u"write_file"_s;
        call.arguments = QJsonObject{{u"path"_s, u"keep.txt"_s}};
        const ToolResult result = runner.run(call);
        QVERIFY(!result.ok);

        QString content;
        QVERIFY(bridge.readDocument(filePath, &content));
        QCOMPARE(content, u"original\n"_s);
    }

    void testTodoWriteReadRoundTrip()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall writeCall;
        writeCall.id = u"t1"_s;
        writeCall.name = u"todo_write"_s;
        writeCall.arguments = QJsonObject{{u"todos"_s, QJsonArray{
            QJsonObject{{u"content"_s, u"step one"_s}, {u"status"_s, u"completed"_s}},
            QJsonObject{{u"content"_s, u"step two"_s}, {u"status"_s, u"in_progress"_s}},
            QJsonObject{{u"content"_s, u"step three"_s}},
        }}};
        const ToolResult written = runner.run(writeCall);
        QVERIFY(written.ok);
        QCOMPARE(runner.todos().size(), 3);

        ToolCall readCall;
        readCall.id = u"t2"_s;
        readCall.name = u"todo_read"_s;
        const ToolResult read = runner.run(readCall);
        QVERIFY(read.ok);
        QVERIFY(read.output.contains(u"[completed] step one"_s));
        QVERIFY(read.output.contains(u"[in_progress] step two"_s));
        QVERIFY(read.output.contains(u"[pending] step three"_s));

        // Agent-owned lists may also contain states outside the native write schema.
        runner.setTodos({QJsonObject{{u"description"_s, u"Waiting"_s}, {u"blocked"_s, true}},
                         QJsonObject{{u"description"_s, u"Skipped"_s}, {u"cancelled"_s, true}}});
        const ToolResult readAgentTodos = runner.run(readCall);
        QVERIFY(readAgentTodos.output.contains(u"[blocked] Waiting"_s));
        QVERIFY(readAgentTodos.output.contains(u"[cancelled] Skipped"_s));
        runner.run(writeCall);

        // An invalid status is rejected and leaves the list untouched.
        ToolCall badCall;
        badCall.id = u"t3"_s;
        badCall.name = u"todo_write"_s;
        badCall.arguments = QJsonObject{{u"todos"_s, QJsonArray{
            QJsonObject{{u"content"_s, u"x"_s}, {u"status"_s, u"done"_s}},
        }}};
        const ToolResult bad = runner.run(badCall);
        QVERIFY(!bad.ok);
        QCOMPARE(runner.todos().size(), 3);
    }

    void testThinkAndExitPlanMode()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall thinkCall;
        thinkCall.id = u"th1"_s;
        thinkCall.name = u"think"_s;
        thinkCall.arguments = QJsonObject{{u"thought"_s, u"considering options"_s}};
        const ToolResult thought = runner.run(thinkCall);
        QVERIFY(thought.ok);
        QCOMPARE(thought.rawOutput, u"considering options"_s);
        // describe() keeps think read-risk so it never prompts.
        QCOMPARE(runner.describe(thinkCall).risk, ToolRisk::Read);

        ToolCall exitCall;
        exitCall.id = u"e1"_s;
        exitCall.name = u"exit_plan_mode"_s;
        const ToolResult exited = runner.run(exitCall);
        QVERIFY(exited.ok);
        QCOMPARE(runner.describe(exitCall).risk, ToolRisk::Read);
    }

    void testReadFileAcceptsLineAlias()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString filePath = tempDir.path() + u"/lines.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("one\ntwo\nthree\nfour\n");
        }
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        // ACP's fs/read_text_file calls the offset "line"; the native tool
        // must accept the same argument.
        ToolCall call;
        call.id = u"r1"_s;
        call.name = u"read_file"_s;
        call.arguments = QJsonObject{{u"path"_s, filePath}, {u"line"_s, 2}, {u"limit"_s, 2}};
        const ToolResult result = runner.run(call);
        QVERIFY2(result.ok, qPrintable(result.output));
        QVERIFY(result.output.contains(u"2|two"_s));
        QVERIFY(result.output.contains(u"3|three"_s));
        QVERIFY(!result.output.contains(u"1|one"_s));
    }

    void testParseUnifiedPatch()
    {
        const QString patch = u"diff --git a/x.cpp b/x.cpp\nindex 123..456 100644\n--- a/x.cpp\n+++ b/x.cpp\n@@ -1,3 +1,4 @@\n int main() {\n-    return 0;\n+    int x = 1;\n+    return x;\n }\n"_s;
        const QList<PatchFile> files = parseUnifiedPatch(patch);
        QCOMPARE(files.size(), 1);
        QCOMPARE(files.first().path, u"x.cpp"_s);
        QCOMPARE(files.first().hunks.size(), 1);
        QCOMPARE(files.first().hunks.first().oldStart, 1);
        // One context line, one removed, two added, one context.
        QCOMPARE(files.first().hunks.first().lines.size(), 5);

        // Applying to the original content reproduces the new content.
        QString error;
        const QString out = applyPatchToContent(u"int main() {\n    return 0;\n}\n"_s, files.first().hunks, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(out, u"int main() {\n    int x = 1;\n    return x;\n}\n"_s);

        // A mismatched context fails and changes nothing.
        const QString bad = applyPatchToContent(u"int main() {\n    return 1;\n}\n"_s, files.first().hunks, &error);
        QVERIFY(bad.isNull());
        QVERIFY(!error.isEmpty());
    }

    void testMemoryWriteUsesAFixedDirectory()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"mem1"_s;
        call.name = u"memory_write"_s;
        call.arguments = QJsonObject{
            {u"topic"_s, u"build-quirks"_s},
            {u"content"_s, u"The build needs -DBUILD_TESTING=ON."_s},
            {u"scope"_s, u"project"_s},
        };
        const ToolResult result = runner.run(call);
        QVERIFY2(result.ok, qPrintable(result.output));

        const QString path = tempDir.path() + u"/.kateai/memory/build-quirks.md"_s;
        QVERIFY(QFileInfo::exists(path));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString written = QString::fromUtf8(file.readAll());
        QVERIFY(written.contains(u"BUILD_TESTING"_s));
        QVERIFY(written.startsWith(u"---\n"_s));

        // The permission card shows the real file and its diff.
        const PermissionRequest request = runner.describe(call);
        QCOMPARE(request.risk, ToolRisk::Write);
        QVERIFY(request.mutatesFiles);
        QCOMPARE(request.path, u".kateai/memory/build-quirks.md"_s);

        // Traversal is rejected before a path is built.
        call.arguments = QJsonObject{
            {u"topic"_s, u"../../etc/passwd"_s},
            {u"content"_s, u"nope"_s},
        };
        const ToolResult rejected = runner.run(call);
        QVERIFY(!rejected.ok);
        QVERIFY(rejected.output.contains(u"topic"_s));
    }

    void testMemoryWriteHonoursReadOnlySandbox()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        Sandbox sandbox(tempDir.path(), SandboxProfile::ReadOnly);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"mem-ro"_s;
        call.name = u"memory_write"_s;
        call.arguments = QJsonObject{
            {u"topic"_s, u"readonly-check"_s},
            {u"content"_s, u"should not be written"_s},
            {u"scope"_s, u"user"_s},
        };
        const ToolResult result = runner.run(call);
        QVERIFY(!result.ok);
        QVERIFY(result.output.contains(u"read-only"_s));
    }

    void testEditFileCanonicalFallback()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString filePath = tempDir.path() + u"/canonical.txt"_s;
        {
            QFile f(filePath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            // Smart quotes, CRLF, and trailing spaces: the exact text differs
            // on every axis the fallback canonicalises.
            f.write("Don't \xE2\x80\x9Cquote\xE2\x80\x9D me   \r\nkeep me\r\n");
        }
        Sandbox sandbox(tempDir.path(), SandboxProfile::Workspace);
        DiskDocumentBridge bridge;
        ToolRunner runner(sandbox, &bridge);

        ToolCall call;
        call.id = u"c1"_s;
        call.name = u"edit_file"_s;
        call.arguments = QJsonObject{
            {u"path"_s, u"canonical.txt"_s},
            {u"old_string"_s, u"Don't \"quote\" me"_s},
            {u"new_string"_s, u"changed"_s},
        };
        const ToolResult result = runner.run(call);
        QVERIFY2(result.ok, qPrintable(result.output));
        QVERIFY(result.output.contains(u"canonical match"_s));

        QString updated;
        QVERIFY(bridge.readDocument(filePath, &updated));
        QVERIFY(updated.startsWith(u"changed"_s));
        QVERIFY(updated.contains(u"keep me"_s));
        QVERIFY(!updated.contains(u"quote"_s));

        // Ambiguity still fails; canonicalisation never picks a location.
        call.arguments = QJsonObject{
            {u"path"_s, u"canonical.txt"_s},
            {u"old_string"_s, u"e"_s},
            {u"new_string"_s, u"E"_s},
        };
        const ToolResult ambiguous = runner.run(call);
        QVERIFY(!ambiguous.ok);
        QVERIFY(ambiguous.output.contains(u"matched"_s));
    }

};

QTEST_MAIN(TestTools)
#include "test_tools.moc"