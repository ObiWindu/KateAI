/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "projectgraph.h"

#include <QFile>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QSaveFile>
#include <QTextStream>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QStack>
#include <QQueue>
#include <QVector>
#include <QCryptographicHash>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>
#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{

namespace
{

// Bumped when dependency/edge semantics change (version 2 resolves imports to
// file-node ids instead of storing raw import lines). An older cache must be
// rebuilt rather than trusted with an incompatible graph.
constexpr int kGraphSchemaVersion = 2;

// How much of a file is read for the analysis. A file is read whole so its
// line count, its definitions and its imports are the file's own and not the
// first page of it; the cap keeps one oversized file from taking the memory
// down with it.
constexpr qint64 kMaxAnalysedBytes = 1024 * 1024;

// What the graph keeps of each file once the analysis has run. The content is
// analysis input, not graph data: holding every file in memory would make the
// graph grow with the workspace.
constexpr int kContentPreviewChars = 4 * 1024;

// Node ids hash the path as it was scanned. On macOS a temporary directory is
// commonly /var/... while QFileInfo resolves the same file to /private/var/...;
// tools resolve paths before querying, so lookups need a canonical fallback.
QString canonicalLookupPath(const QString &path, const QString &workspace)
{
    QString absolute = path;
    if (absolute.isEmpty()) {
        return {};
    }
    if (QDir::isRelativePath(absolute)) {
        absolute = workspace.isEmpty() ? QDir::current().absoluteFilePath(absolute)
                                       : QDir(workspace).absoluteFilePath(absolute);
    }
    const QString canonical = QFileInfo(absolute).canonicalFilePath();
    return QDir::cleanPath(canonical.isEmpty() ? absolute : canonical);
}

constexpr const char *kMetadataTable = "kateai_graph_metadata";
constexpr const char *kNodesTable = "kateai_graph_nodes";
constexpr const char *kEdgesTable = "kateai_graph_edges";

QString graphConnectionName()
{
    return u"kateai-project-graph-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
}

bool execGraphSql(QSqlDatabase &database, const QString &sql, QString *error)
{
    QSqlQuery query(database);
    if (!query.exec(sql)) {
        if (error) {
            *error = query.lastError().text();
        }
        return false;
    }
    return true;
}

// Resolves a path to the spelling that containment checks must compare.
//
// QFileInfo::canonicalFilePath() follows every symlink and answers empty for a
// path that does not exist. Graph nodes routinely name files that are not on
// disk (a deleted file, a generated path, a node from an older scan), so they
// keep whatever spelling was serialised. On a system whose temp or workspace
// root is itself a symlink -- macOS reaches /var through /private/var, so CI
// workspaces live under /private/var/folders/... -- the root then canonicalises
// to a different spelling than the nodes, and containment fails even though
// every node is inside the workspace.
//
// Canonicalising the nearest existing ancestor and re-appending the remainder
// keeps the two spellings consistent whether or not the leaf exists.
QString resolveGraphPath(const QString &path)
{
    const QString clean = QDir::cleanPath(path);
    if (clean.isEmpty()) {
        return clean;
    }
    QString prefix = clean;
    QStringList remainder;
    while (true) {
        const QString canonical = QFileInfo(prefix).canonicalFilePath();
        if (!canonical.isEmpty()) {
            QString resolved = canonical;
            for (auto it = remainder.crbegin(); it != remainder.crend(); ++it) {
                resolved = QDir(resolved).filePath(*it);
            }
            return QDir::cleanPath(resolved);
        }
        const QString parent = QFileInfo(prefix).absolutePath();
        if (parent.isEmpty() || parent == prefix) {
            return clean;
        }
        remainder.append(QFileInfo(prefix).fileName());
        prefix = parent;
    }
}

ProjectGraph::SqliteLoadError classifyGraphSqlError(const QString &message)
{
    const QString lowered = message.toLower();
    if (lowered.contains(u"locked"_s) || lowered.contains(u"busy"_s)
        || lowered.contains(u"unable to open"_s) || lowered.contains(u"cannot open"_s)
        || lowered.contains(u"permission denied"_s) || lowered.contains(u"readonly"_s)
        || lowered.contains(u"read-only"_s)) {
        return ProjectGraph::SqliteLoadError::Io;
    }
    if (lowered.contains(u"file is not a database"_s) || lowered.contains(u"malformed"_s)
        || lowered.contains(u"disk i/o"_s) || lowered.contains(u"corrupt"_s)) {
        return ProjectGraph::SqliteLoadError::Corrupt;
    }
    return ProjectGraph::SqliteLoadError::InvalidSchema;
}

bool prepareGraphSchema(QSqlDatabase &database, bool create, QString *error,
                        ProjectGraph::SqliteLoadError *errorKind = nullptr)
{
    if (errorKind) {
        *errorKind = ProjectGraph::SqliteLoadError::None;
    }
    const auto fail = [error, errorKind](const QString &message,
                                         ProjectGraph::SqliteLoadError kind) {
        if (error) {
            *error = message;
        }
        if (errorKind) {
            *errorKind = kind;
        }
        return false;
    };
    QSet<QString> tables;
    QSqlQuery tableQuery(database);
    if (!tableQuery.exec(u"SELECT name FROM sqlite_master WHERE type = 'table'"_s)) {
        const QString message = tableQuery.lastError().text();
        return fail(message, classifyGraphSqlError(message));
    }
    while (tableQuery.next()) {
        tables.insert(tableQuery.value(0).toString());
    }

    const bool anyGraphTable = tables.contains(QLatin1String(kMetadataTable))
        || tables.contains(QLatin1String(kNodesTable))
        || tables.contains(QLatin1String(kEdgesTable));
    if (!anyGraphTable) {
        if (!create) {
            return fail(u"database has no KateAI graph schema"_s,
                        ProjectGraph::SqliteLoadError::InvalidSchema);
        }
        const QStringList statements = {
            u"CREATE TABLE %1 (key TEXT PRIMARY KEY, value TEXT NOT NULL)"_s.arg(QLatin1String(kMetadataTable)),
            u"CREATE TABLE %1 ("
             u"id TEXT PRIMARY KEY, name TEXT NOT NULL, type TEXT NOT NULL, path TEXT NOT NULL,"
             u"complexity INTEGER NOT NULL, lines_of_code INTEGER NOT NULL, is_read_only INTEGER NOT NULL,"
             u"last_modified INTEGER NOT NULL, metadata_json TEXT NOT NULL,"
             u"dependencies_json TEXT NOT NULL, dependents_json TEXT NOT NULL)"_s.arg(QLatin1String(kNodesTable)),
            u"CREATE TABLE %1 ("
             u"source_id TEXT NOT NULL REFERENCES %2(id) ON DELETE CASCADE,"
             u"target_id TEXT NOT NULL REFERENCES %2(id) ON DELETE CASCADE,"
             u"relationship TEXT NOT NULL, details TEXT NOT NULL, is_safe INTEGER NOT NULL,"
             u"PRIMARY KEY (source_id, target_id, relationship))"_s.arg(QLatin1String(kEdgesTable), QLatin1String(kNodesTable)),
            u"CREATE INDEX kateai_graph_nodes_path_idx ON %1(path)"_s.arg(QLatin1String(kNodesTable)),
            u"CREATE INDEX kateai_graph_edges_source_idx ON %1(source_id)"_s.arg(QLatin1String(kEdgesTable)),
            u"CREATE INDEX kateai_graph_edges_target_idx ON %1(target_id)"_s.arg(QLatin1String(kEdgesTable)),
        };
        for (const QString &statement : statements) {
            QString statementError;
            if (!execGraphSql(database, statement, &statementError)) {
                return fail(statementError, classifyGraphSqlError(statementError));
            }
        }
        return true;
    }

    if (!tables.contains(QLatin1String(kMetadataTable))
        || !tables.contains(QLatin1String(kNodesTable))
        || !tables.contains(QLatin1String(kEdgesTable))) {
        return fail(u"database has an incomplete KateAI graph schema"_s,
                    ProjectGraph::SqliteLoadError::InvalidSchema);
    }
    QSqlQuery metadataQuery(database);
    if (!metadataQuery.exec(u"SELECT value FROM %1 WHERE key = 'schemaVersion'"_s.arg(QLatin1String(kMetadataTable)))) {
        const QString message = metadataQuery.lastError().text();
        return fail(message, classifyGraphSqlError(message));
    }
    if (!metadataQuery.next() || metadataQuery.value(0).toInt() != kGraphSchemaVersion) {
        return fail(u"database has an incompatible KateAI graph schema version"_s,
                    ProjectGraph::SqliteLoadError::InvalidSchema);
    }
    QSqlQuery versionQuery(database);
    if (!versionQuery.exec(u"PRAGMA user_version"_s)) {
        const QString message = versionQuery.lastError().text();
        return fail(message, classifyGraphSqlError(message));
    }
    if (!versionQuery.next() || versionQuery.value(0).toInt() != kGraphSchemaVersion) {
        return fail(u"database has an incompatible KateAI graph schema version"_s,
                    ProjectGraph::SqliteLoadError::InvalidSchema);
    }
    return true;
}

QByteArray sortedStringSetJson(const QSet<QString> &values)
{
    QStringList sorted = values.values();
    sorted.sort();
    QJsonArray array;
    for (const QString &value : sorted) {
        array.append(value);
    }
    return QJsonDocument(array).toJson(QJsonDocument::Compact);
}

} // namespace

ProjectGraph::ProjectGraph()
    : m_lastUpdateTime(0)
    , m_isDirty(false)
{
}

ProjectGraph::~ProjectGraph()
{
    qDeleteAll(m_nodes);
    qDeleteAll(m_edges);
}

void ProjectGraph::generateGraph(const QString &workspacePath)
{
    setWorkspacePath(workspacePath);
    clear();
    // A fresh walk: a directory visited by an earlier scan no longer counts.
    m_visitedDirs.clear();

    // An empty path is not the process working directory. Treating it as one
    // indexed whatever directory Kate was launched from and wrote its cache
    // next to the filesystem root; an empty graph is the only correct answer.
    if (workspacePath.isEmpty()) {
        m_lastUpdateTime = QDateTime::currentSecsSinceEpoch();
        m_isDirty = false;
        return;
    }

    // Add workspace root node
    GraphNode rootNode;
    rootNode.id = generateNodeId(workspacePath, u"directory"_s);
    rootNode.name = QDir(workspacePath).dirName();
    rootNode.type = u"directory"_s;
    rootNode.path = workspacePath;
    rootNode.isReadOnly = false;
    rootNode.lastModified = QFileInfo(workspacePath).lastModified().toSecsSinceEpoch();

    addNode(rootNode);

    // Recursively scan and add all files and directories
    scanDirectory(workspacePath, rootNode.id);

    // Analyze dependencies and relationships. Per-file metrics and symbols
    // were already computed by the scan while each file's text was in hand, so
    // a second analysis pass must not run here: it would recompute them from
    // the now released text and zero every complexity count.
    analyzeFileDependencies();
    updateSecurityStatus();
    trimContentPreviews();
    m_visitedDirs.clear();

    m_lastUpdateTime = QDateTime::currentSecsSinceEpoch();
    m_isDirty = false;
}

void ProjectGraph::trimContentPreviews()
{
    // The graph holds a bounded preview of each file rather than its text.
    // The analysis has already run over the full text by now, so the rest is
    // only kept to make a later incremental update cheap.
    for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
        GraphNode *node = it.value();
        if (node && node->content.size() > kContentPreviewChars) {
            node->content = node->content.left(kContentPreviewChars);
        }
    }
}

void ProjectGraph::scanDirectory(const QString &dirPath, const QString &parentNodeId)
{
    // A graph of the first few hundred files is enough for orientation; the
    // tool can inspect the rest on demand. Raise the ceiling for normal
    // projects while keeping a first index bounded and responsive.
    constexpr int kMaxGraphNodes = 1000;
    if (m_nodes.size() >= kMaxGraphNodes) {
        return;
    }

    // A symlinked directory that points back into (or above) the workspace would
    // otherwise be re-scanned once per link level, adding a fresh duplicate node
    // id for every file on every pass and reading each file again and again.
    // Follow nothing, and never scan a directory that resolves outside the
    // workspace root.
    const QString resolvedDir = QFileInfo(dirPath).canonicalFilePath();
    const QString resolvedWorkspace = m_workspacePath.isEmpty()
        ? QString()
        : QFileInfo(m_workspacePath).canonicalFilePath();
    if (!resolvedWorkspace.isEmpty() && resolvedWorkspace != resolvedDir
        && !resolvedDir.startsWith(resolvedWorkspace + u'/')) {
        return;
    }
    if (m_visitedDirs.contains(resolvedDir)) {
        return;
    }
    m_visitedDirs.insert(resolvedDir);

    // NoSymLinks keeps a link from being treated as a directory to descend
    // into. Iterate instead of entryInfoList(): a directory with a very large
    // number of files would otherwise allocate one QFileInfo per entry before
    // the graph node budget is applied.
    QDirIterator entries(dirPath,
                         QDir::AllEntries | QDir::NoDotAndDotDot | QDir::NoSymLinks);
    while (entries.hasNext()) {
        if (m_nodes.size() >= kMaxGraphNodes) {
            break;
        }
        entries.next();
        const QFileInfo entry = entries.fileInfo();

        const QString fileName = entry.fileName();

        if (entry.isDir()) {
            // Ignore hidden and heavy build/dependency directories
            if (fileName.startsWith(u'.') ||
                fileName == u"build"_s ||
                fileName == u"node_modules"_s ||
                fileName == u"dist"_s ||
                fileName == u"target"_s ||
                fileName == u"venv"_s ||
                fileName == u"__pycache__"_s) {
                continue;
            }

            GraphNode node;
            node.id = generateNodeId(entry.absoluteFilePath(), u"directory"_s);
            node.name = fileName;
            node.type = u"directory"_s;
            node.path = entry.absoluteFilePath();
            node.isReadOnly = false;
            node.lastModified = entry.lastModified().toSecsSinceEpoch();
            addNode(node);

            GraphEdge edge;
            edge.sourceId = parentNodeId;
            edge.targetId = node.id;
            edge.relationship = u"contains"_s;
            edge.isSafe = true;
            addEdge(edge);

            // Recursively scan subdirectories
            scanDirectory(entry.absoluteFilePath(), node.id);
        } else {
            // Skip binaries. The extension list used to be open-coded here and
            // missed text-named files with binary content; isBinaryFile() checks
            // the same extensions first and then sniffs the head of the file.
            if (isBinaryFile(entry.absoluteFilePath())) {
                continue;
            }

            GraphNode node;
            node.id = generateNodeId(entry.absoluteFilePath(), u"file"_s);
            node.name = fileName;
            // File nodes must report "file": the analysers, the directory listing
            // and the graph tool all filter on it, and this used to hold the
            // language, which hid every file from them. The language is kept in
            // metadata instead.
            node.type = u"file"_s;
            node.metadata.insert(u"language"_s, getNodeTypeFromPath(entry.absoluteFilePath()));
            node.path = entry.absoluteFilePath();
            node.isReadOnly = false;
            node.lastModified = entry.lastModified().toSecsSinceEpoch();

            // Read the file for the analysis
            QFile file(entry.absoluteFilePath());
            if (file.open(QIODevice::ReadOnly | QIODevice::Text)) {
                // The whole file is read, not a prefix of it. A file too large
                // to analyse used to be missing from the graph altogether, and
                // a file analysed from a prefix alone is indexed with the wrong
                // line count and with most of its definitions missing. The read
                // is capped so one huge file cannot blow the memory up, and
                // what the graph keeps afterwards is trimmed back to a preview.
                //
                // Both metrics used to be left indeterminate here and
                // serialised as garbage; they are derived from what was
                // actually read, with the same helpers the incremental update
                // path uses.
                node.content = QString::fromUtf8(file.read(kMaxAnalysedBytes));
                node.linesOfCode = lineCount(node.content);
                node.complexity = definitionCount(*this, node.content);
                indexFileSymbols(&node);
                // The import targets cannot be resolved until every node
                // exists, but keeping the text of every scanned file until
                // then makes the peak grow with the workspace. Keep the
                // compact specifiers for the dependency pass and cut the text
                // back to the same bounded preview the incremental path keeps.
                m_pendingImports.insert(node.id, extractImportSpecs(node.content));
                node.content = node.content.left(kContentPreviewChars);
            }
            addNode(node);

            // Create edge from parent to child
            GraphEdge edge;
            edge.sourceId = parentNodeId;
            edge.targetId = node.id;
            edge.relationship = u"contains"_s;
            edge.isSafe = true;
            addEdge(edge);
        }
    }
}

void ProjectGraph::updateGraph(const QString &filePath, const QString &content)
{
    // The editor path passes the whole document. Analysis is capped like the
    // initial scan, because the node keeps only a 4 KiB preview anyway; a
    // multi-megabyte log would otherwise be copied and regex-scanned on every
    // typing pause.
    const QString analysed = content.size() > kMaxAnalysedBytes
        ? content.left(static_cast<qsizetype>(kMaxAnalysedBytes))
        : content;
    QString nodeId = generateNodeId(filePath);
    GraphNode *node = getNode(nodeId);
    if (!node) {
        const QString wanted = canonicalLookupPath(filePath, m_workspacePath);
        for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
            GraphNode *candidate = it.value();
            if (candidate && candidate->type == u"file"_s && !candidate->path.isEmpty()
                && canonicalLookupPath(candidate->path, m_workspacePath) == wanted) {
                node = candidate;
                nodeId = it.key();
                break;
            }
        }
    }

    if (node) {
        // Update node content and metrics
        node->content = analysed;
        updateNodeMetrics(node);
        indexFileSymbols(node);
        node->lastModified = QFileInfo(node->path).lastModified().toSecsSinceEpoch();

        // Update dependencies based on new content
        reindexFileDependencies(node);
        // The content was needed whole for the metrics, the symbols and the
        // imports; what stays on the node is a preview.
        if (node->content.size() > kContentPreviewChars) {
            node->content = node->content.left(kContentPreviewChars);
        }
    } else {
        // Create new node for file. Use an absolute path so it matches the
        // ids the scanner creates for existing files.
        const QString absolutePath = QFileInfo(filePath).absoluteFilePath();
        GraphNode newNode;
        newNode.id = generateNodeId(absolutePath);
        newNode.name = QFileInfo(absolutePath).fileName();
        // Same convention as scanDirectory(): the node type is "file" and the
        // language lives in metadata. A language here would hide the node from
        // every analyser and query that filters on type == "file".
        newNode.type = u"file"_s;
        newNode.metadata.insert(u"language"_s, getNodeTypeFromPath(absolutePath));
        newNode.path = absolutePath;
        newNode.content = analysed;
        newNode.isReadOnly = false;
        newNode.lastModified = QDateTime::currentSecsSinceEpoch();
        updateNodeMetrics(&newNode);
        indexFileSymbols(&newNode);

        // Find parent directory
        QString parentDirId = generateNodeId(QFileInfo(absolutePath).absolutePath(), u"directory"_s);
        GraphNode *parentNode = getNode(parentDirId);
        if (parentNode) {
            addNode(newNode);
            GraphEdge edge;
            edge.sourceId = parentDirId;
            edge.targetId = newNode.id;
            edge.relationship = u"contains"_s;
            edge.isSafe = true;
            addEdge(edge);
            // A newly created file gets import edges immediately, instead of
            // waiting for a full regeneration of the project graph. Resolve them
            // before the content is cut down: an import past the preview would
            // otherwise be invisible to the incremental path even though a full
            // scan extracts it from the whole file.
            if (GraphNode *added = getNode(newNode.id)) {
                reindexFileDependencies(added);
                // The content was needed whole for the metrics, the symbols and
                // the imports; what stays on the node is a preview.
                if (added->content.size() > kContentPreviewChars) {
                    added->content = added->content.left(kContentPreviewChars);
                }
            }
        }
    }

    m_lastUpdateTime = QDateTime::currentSecsSinceEpoch();
    m_isDirty = true;
}

void ProjectGraph::unindexEdge(GraphEdge *edge)
{
    if (!edge) {
        return;
    }
    auto outIt = m_outgoingEdges.find(edge->sourceId);
    if (outIt != m_outgoingEdges.end()) {
        outIt.value().removeOne(edge);
        if (outIt.value().isEmpty()) {
            m_outgoingEdges.erase(outIt);
        }
    }
    auto inIt = m_incomingEdges.find(edge->targetId);
    if (inIt != m_incomingEdges.end()) {
        inIt.value().removeOne(edge);
        if (inIt.value().isEmpty()) {
            m_incomingEdges.erase(inIt);
        }
    }
}

void ProjectGraph::removeNode(const QString &nodeId)
{
    auto nodeIt = m_nodes.find(nodeId);
    if (nodeIt == m_nodes.end()) {
        return;
    }

    // Remove all edges connected to this node in O(deg) via the edge indexes.
    QSet<GraphEdge *> incidentEdges;
    const QList<GraphEdge *> outgoing = m_outgoingEdges.value(nodeId);
    for (GraphEdge *edge : outgoing) {
        incidentEdges.insert(edge);
    }
    const QList<GraphEdge *> incoming = m_incomingEdges.value(nodeId);
    for (GraphEdge *edge : incoming) {
        incidentEdges.insert(edge);
    }

    QSet<QString> connectedNodes;
    for (GraphEdge *edge : std::as_const(incidentEdges)) {
        connectedNodes.insert(edge->sourceId);
        connectedNodes.insert(edge->targetId);
        const QString edgeKey = edge->sourceId + u"->"_s + edge->targetId + u"->"_s + edge->relationship;
        unindexEdge(edge);
        delete m_edges.take(edgeKey);
    }

    m_adjacencyValid = false;

    // Also include any neighbor ids recorded on the node itself.
    std::unique_ptr<GraphNode> removed(nodeIt.value());
    m_nodes.erase(nodeIt);
    for (const QString &dep : std::as_const(removed->dependencies)) {
        connectedNodes.insert(dep);
    }
    for (const QString &dep : std::as_const(removed->dependents)) {
        connectedNodes.insert(dep);
    }
    connectedNodes.remove(nodeId);

    for (const QString &neighborId : std::as_const(connectedNodes)) {
        if (GraphNode *neighbor = m_nodes.value(neighborId, nullptr)) {
            neighbor->dependencies.remove(nodeId);
            neighbor->dependents.remove(nodeId);
        }
    }
}

void ProjectGraph::clear()
{
    m_outgoingEdges.clear();
    m_incomingEdges.clear();
    qDeleteAll(m_nodes);
    m_nodes.clear();
    qDeleteAll(m_edges);
    m_edges.clear();
    // The adjacency cache is derived from m_edges, so it is only dropped here;
    // it is rebuilt on the next traversal that needs it.
    m_adjacencyList.clear();
    m_adjacencyValid = false;
    m_pendingImports.clear();
    m_visitedDirs.clear();
    m_isDirty = true;
}

void ProjectGraph::takeStateFrom(ProjectGraph &other)
{
    clear();
    m_nodes = std::move(other.m_nodes);
    m_edges = std::move(other.m_edges);
    m_outgoingEdges = std::move(other.m_outgoingEdges);
    m_incomingEdges = std::move(other.m_incomingEdges);
    m_adjacencyList.clear();
    m_adjacencyValid = false;
    m_pendingImports = std::move(other.m_pendingImports);
    m_visitedDirs = std::move(other.m_visitedDirs);
    m_workspacePath = std::move(other.m_workspacePath);
    m_lastUpdateTime = other.m_lastUpdateTime;
    m_isDirty = other.m_isDirty;
    other.m_nodes.clear();
    other.m_edges.clear();
    other.m_outgoingEdges.clear();
    other.m_incomingEdges.clear();
    other.m_adjacencyList.clear();
    other.m_adjacencyValid = false;
    other.m_pendingImports.clear();
    other.m_visitedDirs.clear();
    other.m_workspacePath.clear();
}

void ProjectGraph::addNode(const GraphNode &node)
{
    if (m_nodes.contains(node.id)) {
        return;
    }

    auto newNode = std::make_unique<GraphNode>(node);
    m_nodes.insert(node.id, newNode.get());
    newNode.release();

    m_adjacencyValid = false;
}

GraphNode* ProjectGraph::getNode(const QString &nodeId)
{
    return m_nodes.value(nodeId, nullptr);
}

const GraphNode* ProjectGraph::getNode(const QString &nodeId) const
{
    return m_nodes.value(nodeId, nullptr);
}

QList<GraphNode*> ProjectGraph::getAllNodes() const
{
    return m_nodes.values();
}

QList<GraphNode*> ProjectGraph::getNodesByType(const QString &type) const
{
    QList<GraphNode*> result;
    for (GraphNode *node : m_nodes) {
        if (node->type == type) {
            result.append(node);
        }
    }
    return result;
}

QList<GraphNode*> ProjectGraph::getFilesInDirectory(const QString &dirPath) const
{
    QList<GraphNode*> result;
    QString dirNodeId = generateNodeId(dirPath, u"directory"_s);
    const GraphNode *dirNode = getNode(dirNodeId);

    if (dirNode) {
        const QList<GraphEdge *> outgoing = m_outgoingEdges.value(dirNodeId);
        for (const GraphEdge *edge : outgoing) {
            if (edge->relationship == u"contains"_s) {
                const GraphNode *childNode = getNode(edge->targetId);
                if (childNode && childNode->type == u"file"_s) {
                    result.append(const_cast<GraphNode*>(childNode));
                }
            }
        }
    }
    return result;
}

void ProjectGraph::addEdge(const GraphEdge &edge)
{
    // Check if edge already exists
    QString edgeKey = edge.sourceId + u"->"_s + edge.targetId + u"->"_s + edge.relationship;
    if (m_edges.contains(edgeKey)) {
        return;
    }

    auto newEdge = std::make_unique<GraphEdge>(edge);
    GraphEdge *rawEdge = newEdge.get();
    m_edges.insert(edgeKey, rawEdge);
    m_outgoingEdges[rawEdge->sourceId].append(rawEdge);
    m_incomingEdges[rawEdge->targetId].append(rawEdge);
    newEdge.release();

    m_adjacencyValid = false;

    // Update node dependencies
    GraphNode *sourceNode = getNode(edge.sourceId);
    GraphNode *targetNode = getNode(edge.targetId);
    if (sourceNode && targetNode) {
        sourceNode->dependencies.insert(edge.targetId);
        targetNode->dependents.insert(edge.sourceId);
    }
}

void ProjectGraph::removeEdge(const QString &sourceId, const QString &targetId)
{
    GraphEdge *match = nullptr;
    const QList<GraphEdge *> outgoing = m_outgoingEdges.value(sourceId);
    for (GraphEdge *edge : outgoing) {
        if (edge->targetId == targetId) {
            match = edge;
            break;
        }
    }
    if (!match) {
        return;
    }
    const QString edgeKey = match->sourceId + u"->"_s + match->targetId + u"->"_s + match->relationship;
    unindexEdge(match);
    delete m_edges.take(edgeKey);

    // Another relationship between the same pair may still exist. Only drop
    // the adjacency entry and the node back-links when this was the last one.
    const QList<GraphEdge *> remaining = m_outgoingEdges.value(sourceId);
    for (const GraphEdge *edge : remaining) {
        if (edge->targetId == targetId) {
            return;
        }
    }
    m_adjacencyValid = false;
    GraphNode *sourceNode = getNode(sourceId);
    GraphNode *targetNode = getNode(targetId);
    if (sourceNode) {
        sourceNode->dependencies.remove(targetId);
    }
    if (targetNode) {
        targetNode->dependents.remove(sourceId);
    }
}

QList<GraphEdge*> ProjectGraph::getEdgesFrom(const QString &sourceId) const
{
    return m_outgoingEdges.value(sourceId);
}

QList<GraphEdge*> ProjectGraph::getEdgesTo(const QString &targetId) const
{
    return m_incomingEdges.value(targetId);
}

QList<GraphEdge*> ProjectGraph::getEdgesByRelationship(const QString &relationship) const
{
    QList<GraphEdge*> result;
    for (auto it = m_edges.begin(); it != m_edges.end(); ++it) {
        if (it.key().endsWith(u"->"_s + relationship)) {
            result.append(it.value());
        }
    }
    return result;
}

QList<GraphNode*> ProjectGraph::findRelatedNodes(const QString &nodeId, int maxDepth) const
{
    QList<GraphNode*> result;
    QSet<QString> visited;
    QQueue<QPair<QString, int>> queue;

    queue.enqueue({nodeId, 0});
    visited.insert(nodeId);

    while (!queue.isEmpty()) {
        QPair<QString, int> current = queue.dequeue();
        QString currentId = current.first;
        int depth = current.second;

        const GraphNode *node = getNode(currentId);
        if (node) {
            result.append(const_cast<GraphNode*>(node));
        }

        if (depth < maxDepth) {
            const QHash<QString, QStringList> &adjacency = adjacencyList();
            if (auto neighbors = adjacency.constFind(currentId); neighbors != adjacency.cend()) {
                for (const QString &neighborId : *neighbors) {
                    if (!visited.contains(neighborId)) {
                        visited.insert(neighborId);
                        queue.enqueue({neighborId, depth + 1});
                    }
                }
            }
        }
    }

    return result;
}

QList<QString> ProjectGraph::findImportPaths(const QString &sourceNodeId, const QString &targetNodeId) const
{
    // The return value is the node-id sequence of one path, because the
    // callers resolve each element with getNode(). It used to return
    // "a -> b -> c" strings, which getNode() could never resolve.
    QSet<QString> visited;
    QStack<QPair<QString, QStringList>> stack;
    stack.push({sourceNodeId, {sourceNodeId}});
    visited.insert(sourceNodeId);

    while (!stack.isEmpty()) {
        const QPair<QString, QStringList> current = stack.pop();
        if (current.first == targetNodeId) {
            return current.second;
        }
        const GraphNode *currentNode = getNode(current.first);
        if (!currentNode) {
            continue;
        }
        for (const QString &dependencyId : currentNode->dependencies) {
            if (visited.contains(dependencyId)) {
                continue;
            }
            visited.insert(dependencyId);
            QStringList newPath = current.second;
            newPath.append(dependencyId);
            stack.push({dependencyId, newPath});
        }
    }
    return {};
}

QSet<QString> ProjectGraph::getTransitiveDependencies(const QString &nodeId) const
{
    QSet<QString> result;
    QSet<QString> visited;
    QQueue<QString> queue;

    queue.enqueue(nodeId);
    visited.insert(nodeId);

    while (!queue.isEmpty()) {
        QString currentId = queue.dequeue();
        const GraphNode *currentNode = getNode(currentId);
        if (currentNode) {
            for (const QString &dependencyId : currentNode->dependencies) {
                if (!visited.contains(dependencyId)) {
                    visited.insert(dependencyId);
                    result.insert(dependencyId);
                    queue.enqueue(dependencyId);
                }
            }
        }
    }

    return result;
}

QSet<QString> ProjectGraph::getTransitiveDependents(const QString &nodeId) const
{
    QSet<QString> result;
    QSet<QString> visited;
    QQueue<QString> queue;

    queue.enqueue(nodeId);
    visited.insert(nodeId);

    while (!queue.isEmpty()) {
        const QString currentId = queue.dequeue();
        // The adjacency cache holds source's dependencies (the forward
        // direction). Dependents are the reverse edges, kept on the node.
        const GraphNode *current = getNode(currentId);
        if (!current) {
            continue;
        }
        for (const QString &dependentId : current->dependents) {
            if (!visited.contains(dependentId)) {
                visited.insert(dependentId);
                result.insert(dependentId);
                queue.enqueue(dependentId);
            }
        }
    }

    return result;
}

QList<GraphNode*> ProjectGraph::getDependencyChain(const QString &startNodeId, const QString &endNodeId) const
{
    QSet<QString> visited;
    QStack<QPair<QString, QStringList>> stack;
    QList<GraphNode*> result;

    stack.push({startNodeId, {}});
    visited.insert(startNodeId);

    while (!stack.isEmpty()) {
        QPair<QString, QStringList> current = stack.pop();
        QString currentNodeId = current.first;
        QStringList path = current.second;

        if (currentNodeId == endNodeId) {
            for (const QString &nodeId : path) {
                const GraphNode *node = getNode(nodeId);
                if (node) {
                    result.append(const_cast<GraphNode*>(node));
                }
            }
            const GraphNode *endNode = getNode(endNodeId);
            if (endNode) {
                result.append(const_cast<GraphNode*>(endNode));
            }
            continue;
        }

        const GraphNode *currentNode = getNode(currentNodeId);
        if (currentNode) {
            for (const QString &dependencyId : currentNode->dependencies) {
                if (!visited.contains(dependencyId)) {
                    visited.insert(dependencyId);
                    QStringList newPath = path;
                    newPath.append(dependencyId);
                    stack.push({dependencyId, newPath});
                }
            }
        }
    }

    return result;
}

const GraphNode *ProjectGraph::findNodeByName(const QString &name) const
{
    if (name.isEmpty()) {
        return nullptr;
    }
    const GraphNode *match = nullptr;
    for (auto it = m_nodes.constBegin(); it != m_nodes.constEnd(); ++it) {
        const GraphNode *node = it.value();
        if (!node || node->type != u"file"_s || node->path.isEmpty()) {
            continue;
        }
        if (node->name == name || QFileInfo(node->path).fileName() == name
            || displayPath(node->path) == name) {
            if (match) {
                return nullptr; // ambiguous basename
            }
            match = node;
        }
    }
    return match;
}

QStringList ProjectGraph::extractImportSpecs(const QString &content)
{
    // Encoded so the scan can keep the specifiers without the file text that
    // produced them: "i" + include path, "p" + leading dots + '|' + module,
    // "j" + JavaScript import. The kind prefix is what resolveImportSpecs()
    // switches on; it is never shown to a user.
    QStringList specs;
    if (content.isEmpty()) {
        return specs;
    }

    // C/C++: #include "x" and #include <x>
    static const QRegularExpression cppInclude(uR"(#\s*include\s*[<"]([^>"]+)[>"])"_s);
    QRegularExpressionMatchIterator includes = cppInclude.globalMatch(content);
    while (includes.hasNext()) {
        const QString include = includes.next().captured(1).trimmed();
        if (!include.isEmpty()) {
            specs.append(u'i' + include);
        }
    }

    // Python: import a.b / from a.b import c. Relative forms keep their dot
    // count so resolution can pick the right root.
    static const QRegularExpression pythonImport(uR"(^\s*(?:from\s+([.\w]+)\s+import|import\s+([.\w]+)))"_s,
                                                QRegularExpression::MultilineOption);
    QRegularExpressionMatchIterator pyImports = pythonImport.globalMatch(content);
    while (pyImports.hasNext()) {
        const QRegularExpressionMatch match = pyImports.next();
        QString module = match.captured(1).isEmpty() ? match.captured(2) : match.captured(1);
        if (module.isEmpty()) {
            continue;
        }
        int leadingDots = 0;
        while (leadingDots < module.size() && module.at(leadingDots) == u'.') {
            ++leadingDots;
        }
        module = module.mid(leadingDots);
        if (!module.isEmpty()) {
            specs.append(u'p' + QString::number(leadingDots) + u'|' + module);
        }
    }

    // JavaScript/TypeScript imports and require(), but only relative paths:
    // a bare package name names node_modules, not a workspace file.
    static const QRegularExpression jsImport(
        uR"((?:from\s*|require\s*\(\s*)["']([^"']+)["'])"_s);
    QRegularExpressionMatchIterator jsImports = jsImport.globalMatch(content);
    while (jsImports.hasNext()) {
        const QString import = jsImports.next().captured(1).trimmed();
        if (import.startsWith(u'.') || import.startsWith(u'/')) {
            specs.append(u'j' + import);
        }
    }

    return specs;
}

QSet<QString> ProjectGraph::resolveImportSpecs(const QStringList &specs, const QString &sourcePath) const
{
    QSet<QString> targets;
    if (specs.isEmpty() || m_nodes.isEmpty()) {
        return targets;
    }
    const QFileInfo sourceInfo(sourcePath);
    const QString sourceDir = sourceInfo.absolutePath();
    const QString workspace = m_workspacePath;

    auto remember = [&targets](const GraphNode *node) {
        if (node && node->type == u"file"_s) {
            targets.insert(node->id);
        }
    };
    auto lookupPath = [this, &remember](const QString &candidate) {
        if (candidate.isEmpty()) {
            return;
        }
        const QString clean = QDir::cleanPath(candidate);
        if (const GraphNode *direct = getNode(generateNodeId(clean, u"file"_s))) {
            remember(direct);
        }
    };
    auto lookupBasename = [this, &remember](const QString &candidate) {
        if (candidate.isEmpty()) {
            return;
        }
        remember(findNodeByName(QFileInfo(candidate).fileName()));
    };
    static const QStringList extensions = {
        u".h"_s, u".hpp"_s, u".hh"_s, u".hxx"_s, u".c"_s, u".cc"_s, u".cpp"_s,
        u".cxx"_s, u".m"_s, u".mm"_s, u".py"_s, u".pyi"_s, u".js"_s, u".jsx"_s,
        u".ts"_s, u".tsx"_s, u".mjs"_s, u".cjs"_s, u".rs"_s, u".go"_s,
        u".java"_s, u".kt"_s, u".kts"_s, u".swift"_s, u".cs"_s, u".rb"_s,
        u".php"_s, u".vue"_s, u".svelte"_s,
    };
    auto tryCandidates = [&lookupPath](const QString &base, bool addExtensions) {
        lookupPath(base);
        if (!addExtensions) {
            return;
        }
        for (const QString &extension : extensions) {
            lookupPath(base + extension);
        }
        for (const QString &extension : extensions) {
            lookupPath(base + u"/index"_s + extension);
        }
        lookupPath(base + u"/__init__.py"_s);
    };

    for (const QString &spec : specs) {
        if (spec.isEmpty()) {
            continue;
        }
        const QChar kind = spec.at(0);
        if (kind == u'i') {
            const QString include = spec.mid(1);
            const QStringList bases = {
                QDir(sourceDir).filePath(include),
                QDir(workspace).filePath(include),
                QDir(workspace + u"/include"_s).filePath(include),
                QDir(workspace + u"/src"_s).filePath(include),
            };
            const int before = targets.size();
            for (const QString &base : bases) {
                tryCandidates(base, true);
            }
            if (targets.size() == before && !QFileInfo(include).suffix().isEmpty()) {
                // A header may be named without the directory prefix.
                for (const QString &base : bases) {
                    lookupBasename(base);
                }
            }
        } else if (kind == u'p') {
            const int separator = spec.indexOf(u'|', 1);
            if (separator < 0) {
                continue;
            }
            bool ok = false;
            const int leadingDots = spec.mid(1, separator - 1).toInt(&ok);
            if (!ok) {
                continue;
            }
            QString relative = spec.mid(separator + 1);
            relative.replace(u'.', u'/');
            const QString root = leadingDots > 0 ? sourceDir : workspace;
            const int before = targets.size();
            tryCandidates(QDir(root).filePath(relative), false);
            const QStringList parts = relative.split(u'/');
            if (!parts.isEmpty()) {
                tryCandidates(QDir(root).filePath(parts.join(u'/')), true);
            }
            if (targets.size() == before) {
                lookupBasename(QDir(root).filePath(parts.isEmpty() ? relative : parts.last()));
            }
        } else if (kind == u'j') {
            const QString import = spec.mid(1);
            const QString base = QDir(sourceDir).filePath(import);
            const int before = targets.size();
            tryCandidates(base, true);
            if (targets.size() == before) {
                lookupBasename(base);
            }
        }
    }

    return targets;
}

QSet<QString> ProjectGraph::resolveImportTargets(const QString &content, const QString &sourcePath) const
{
    return resolveImportSpecs(extractImportSpecs(content), sourcePath);
}

void ProjectGraph::reindexFileDependencies(GraphNode *node)
{
    if (!node || node->type != u"file"_s || node->path.isEmpty()) {
        return;
    }
    // Replace this file's import edges. removeEdge also fixes the reciprocal
    // dependents sets, so a changed include cannot leave a stale edge behind.
    const QSet<QString> oldTargets = node->dependencies;
    for (const QString &target : oldTargets) {
        removeEdge(node->id, target);
    }
    node->dependencies.clear();

    const QSet<QString> targets = resolveImportTargets(node->content, node->path);
    for (const QString &target : targets) {
        GraphEdge edge;
        edge.sourceId = node->id;
        edge.targetId = target;
        edge.relationship = u"imports"_s;
        edge.isSafe = true;
        addEdge(edge);
    }
}

void ProjectGraph::analyzeFileDependencies()
{
    // Start from a clean dependency state: generateGraph() may have created
    // containment edges only, and a re-analysis after an update must not keep
    // a previous import that no longer exists.
    for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
        GraphNode *node = it.value();
        if (node && node->type == u"file"_s) {
            const QSet<QString> oldTargets = node->dependencies;
            for (const QString &target : oldTargets) {
                removeEdge(node->id, target);
            }
            node->dependencies.clear();
        }
    }
    for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
        GraphNode *node = it.value();
        if (!node || node->type != u"file"_s) {
            continue;
        }
        // The scan extracted the import specifiers from each full file before
        // cutting the text to a preview; those specifiers are what this pass
        // must use. A node without a pending entry (an incremental update, a
        // caller-built graph) still resolves from its own text.
        const auto pending = m_pendingImports.constFind(node->id);
        const QSet<QString> targets = pending != m_pendingImports.constEnd()
            ? resolveImportSpecs(pending.value(), node->path)
            : resolveImportTargets(node->content, node->path);
        for (const QString &target : targets) {
            GraphEdge edge;
            edge.sourceId = node->id;
            edge.targetId = target;
            edge.relationship = u"imports"_s;
            edge.isSafe = true;
            addEdge(edge);
        }
    }
    // The specifiers were only needed for this pass.
    m_pendingImports.clear();
}

void ProjectGraph::updateSecurityStatus()
{
    for (auto it = m_edges.begin(); it != m_edges.end(); ++it) {
        GraphEdge *edge = it.value();
        GraphNode *sourceNode = getNode(edge->sourceId);
        GraphNode *targetNode = getNode(edge->targetId);

        if (sourceNode && targetNode) {
            edge->isSafe = isSafeRelationship(sourceNode, targetNode, edge->relationship);
        }
    }
}

void ProjectGraph::generateSummaryReport() const
{
    QMap<QString, int> typeCount;
    for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
        const GraphNode *node = it.value();
        typeCount[node->type]++;
    }

    QMap<QString, int> relationshipCount;
    for (auto it = m_edges.begin(); it != m_edges.end(); ++it) {
        const GraphEdge *edge = it.value();
        relationshipCount[edge->relationship]++;
    }

    int totalComplexity = 0;
    int totalLinesOfCode = 0;
    for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
        const GraphNode *node = it.value();
        totalComplexity += node->complexity;
        totalLinesOfCode += node->linesOfCode;
    }

    qDebug() << "Project Graph Summary:";
    qDebug() << "  Nodes:" << m_nodes.size();
    qDebug() << "  Edges:" << m_edges.size();
    qDebug() << "  Total Complexity:" << totalComplexity;
    qDebug() << "  Total Lines of Code:" << totalLinesOfCode;
    qDebug() << "  Node Types:";
    for (auto it = typeCount.begin(); it != typeCount.end(); ++it) {
        qDebug() << "    " << it.key() << ":" << it.value();
    }
    qDebug() << "  Relationship Types:";
    for (auto it = relationshipCount.begin(); it != relationshipCount.end(); ++it) {
        qDebug() << "    " << it.key() << ":" << it.value();
    }
}

QList<GraphSymbol> ProjectGraph::extractSymbols(const QString &content, const QString &filePath) const
{
    QList<GraphSymbol> symbols;
    if (content.isEmpty()) {
        return symbols;
    }
    const QString language = getNodeTypeFromPath(filePath);
    const bool isPython = language == u"python"_s;
    const bool isJs = language == u"javascript"_s || language == u"typescript"_s
        || language == u"jsx"_s || language == u"tsx"_s;

    // The line index and the split lines are computed once per file. They used
    // to be recomputed for every symbol: lineOf() copied the whole prefix of
    // the file to count its newlines, and indentEndLine() split the file into
    // lines again - so indexing one file cost symbols x file size.
    QVector<int> lineStarts;
    lineStarts.reserve(64);
    lineStarts.append(0);
    for (int i = 0; i < content.size(); ++i) {
        if (content.at(i) == u'\n') {
            lineStarts.append(i + 1);
        }
    }
    // Only the Python path needs the file split into lines (indentation-based
    // end detection). Splitting every C++/JavaScript file here allocated a
    // QString per line only for that QStringList to be discarded.
    QStringList contentLines;

    auto lineOf = [&lineStarts](int offset) -> int {
        if (offset <= 0) {
            return 1;
        }
        // The last line start that is not past the offset.
        const auto it = std::upper_bound(lineStarts.constBegin(), lineStarts.constEnd(), offset);
        return int(it - lineStarts.constBegin());
    };
    auto columnOf = [&content](int offset) -> int {
        const int nl = content.lastIndexOf(u'\n', qMax(0, offset - 1));
        return offset - nl; // 1-based column
    };
    // Brace-matched end line for C-like languages, starting at the match.
    auto braceEndLine = [&content, &lineOf](int from) -> int {
        int depth = 0;
        bool opened = false;
        const int cap = qMin(content.size(), from + 200 * 1024);
        for (int i = from; i < cap; ++i) {
            const QChar c = content.at(i);
            if (c == u'{') {
                ++depth;
                opened = true;
            } else if (c == u'}') {
                --depth;
                if (opened && depth <= 0) {
                    return lineOf(i);
                }
            }
        }
        return 0;
    };
    // Indentation-based end line for Python: the block ends at the first
    // non-blank line whose indent is not deeper than the definition's.
    auto indentEndLine = [&contentLines, &lineOf](int from, int baseIndent) -> int {
        const int startLine = lineOf(from);
        int endLine = startLine;
        for (int i = startLine; i < contentLines.size(); ++i) {
            const QString &line = contentLines.at(i);
            if (line.trimmed().isEmpty()) {
                continue;
            }
            int indent = 0;
            while (indent < line.size() && (line.at(indent) == u' ' || line.at(indent) == u'\t')) {
                ++indent;
            }
            if (indent <= baseIndent) {
                break;
            }
            endLine = i + 1;
        }
        return endLine;
    };
    auto add = [&](const QString &name, const QString &kind, int offset, int baseIndent, bool braceLang) {
        if (name.isEmpty() || symbols.size() >= 500) {
            return;
        }
        GraphSymbol sym;
        sym.name = name;
        sym.kind = kind;
        sym.line = lineOf(offset);
        sym.column = columnOf(offset);
        sym.endLine = braceLang ? braceEndLine(offset) : indentEndLine(offset, baseIndent);
        symbols.append(sym);
    };

    if (isPython) {
        contentLines = content.split(u'\n');
        static const QRegularExpression defRe(u"^([ \\t]*)(?:async[ \\t]+)?def[ \\t]+(\\w+)"_s,
                                              QRegularExpression::MultilineOption);
        static const QRegularExpression classRe(u"^([ \\t]*)class[ \\t]+(\\w+)"_s,
                                                QRegularExpression::MultilineOption);
        QRegularExpressionMatchIterator it = defRe.globalMatch(content);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            add(m.captured(2), u"function"_s, m.capturedStart(2), m.captured(1).size(), false);
        }
        it = classRe.globalMatch(content);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            add(m.captured(2), u"class"_s, m.capturedStart(2), m.captured(1).size(), false);
        }
        return symbols;
    }

    if (isJs) {
        static const QRegularExpression funcRe(u"\\bfunction[ \\t]+(\\w+)"_s);
        static const QRegularExpression arrowRe(
            u"\\b(?:const|let|var)[ \\t]+(\\w+)[ \\t]*=[ \\t]*(?:async[ \\t]*)?(?:\\([^)]*\\)|\\w+)[ \\t]*=>"_s);
        static const QRegularExpression classRe(u"\\bclass[ \\t]+(\\w+)"_s);
        QRegularExpressionMatchIterator it = funcRe.globalMatch(content);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            add(m.captured(1), u"function"_s, m.capturedStart(1), 0, true);
        }
        it = arrowRe.globalMatch(content);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            add(m.captured(1), u"function"_s, m.capturedStart(1), 0, true);
        }
        it = classRe.globalMatch(content);
        while (it.hasNext()) {
            const QRegularExpressionMatch m = it.next();
            add(m.captured(1), u"class"_s, m.capturedStart(1), 0, true);
        }
        return symbols;
    }

    // C-like and every other brace language: classes, and functions whose
    // parameter list is followed by an opening brace (that requirement is
    // what keeps if/for/while/switch out).
    static const QSet<QString> keywords{
        u"if"_s, u"for"_s, u"while"_s, u"switch"_s, u"catch"_s, u"return"_s, u"sizeof"_s, u"do"_s, u"else"_s};
    static const QRegularExpression classRe(u"\\bclass[ \\t]+(\\w+)"_s);
    static const QRegularExpression funcRe(u"\\b(\\w+)[ \\t]*\\([^;{}]*\\)[ \\t]*(?:const[ \\t]*)?\\{"_s);
    QRegularExpressionMatchIterator it = classRe.globalMatch(content);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        add(m.captured(1), u"class"_s, m.capturedStart(1), 0, true);
    }
    it = funcRe.globalMatch(content);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const QString name = m.captured(1);
        if (keywords.contains(name)) {
            continue;
        }
        add(name, u"function"_s, m.capturedStart(1), 0, true);
    }
    return symbols;
}

void ProjectGraph::indexFileSymbols(GraphNode *fileNode)
{
    if (!fileNode || fileNode->type != u"file"_s) {
        return;
    }
    const QList<GraphSymbol> symbols = extractSymbols(fileNode->content, fileNode->path);
    QJsonArray arr;
    for (const GraphSymbol &sym : symbols) {
        QJsonObject obj;
        obj.insert(u"name"_s, sym.name);
        obj.insert(u"kind"_s, sym.kind);
        obj.insert(u"line"_s, sym.line);
        obj.insert(u"column"_s, sym.column);
        obj.insert(u"endLine"_s, sym.endLine);
        arr.append(obj);
    }
    fileNode->metadata.insert(u"symbols"_s, arr);
}

const GraphNode *ProjectGraph::findFileNode(const QString &filePath) const
{
    if (const GraphNode *node = getNode(generateNodeId(filePath))) {
        return node;
    }
    // The graph may have indexed a path spelling that differs only by a
    // symlinked prefix (macOS /var -> /private/var). Match canonically before
    // giving up.
    const QString wanted = canonicalLookupPath(filePath, m_workspacePath);
    for (auto it = m_nodes.cbegin(); it != m_nodes.cend(); ++it) {
        const GraphNode *candidate = it.value();
        if (candidate && candidate->type == u"file"_s && !candidate->path.isEmpty()
            && canonicalLookupPath(candidate->path, m_workspacePath) == wanted) {
            return candidate;
        }
    }
    return nullptr;
}

QList<GraphSymbol> ProjectGraph::symbolsInFile(const QString &filePath) const
{
    const GraphNode *node = findFileNode(filePath);
    if (!node) {
        return {};
    }
    QList<GraphSymbol> out;
    const QJsonArray arr = node->metadata.value(u"symbols"_s).toArray();
    for (const QJsonValue &value : arr) {
        const QJsonObject obj = value.toObject();
        GraphSymbol sym;
        sym.name = obj.value(u"name"_s).toString();
        sym.kind = obj.value(u"kind"_s).toString();
        sym.line = obj.value(u"line"_s).toInt();
        sym.column = obj.value(u"column"_s).toInt();
        sym.endLine = obj.value(u"endLine"_s).toInt();
        if (!sym.name.isEmpty()) {
            out.append(sym);
        }
    }
    return out;
}

GraphSymbol ProjectGraph::enclosingSymbol(const QString &filePath, int line) const
{
    const GraphNode *node = findFileNode(filePath);
    if (!node) {
        return {};
    }
    // Walk the stored array directly. This runs on every debounced cursor
    // move, and materialising every symbol as a GraphSymbol first allocated a
    // list and five strings per symbol only to pick one.
    const QJsonArray arr = node->metadata.value(u"symbols"_s).toArray();
    const auto toSymbol = [](const QJsonObject &obj) {
        GraphSymbol sym;
        sym.name = obj.value(u"name"_s).toString();
        sym.kind = obj.value(u"kind"_s).toString();
        sym.line = obj.value(u"line"_s).toInt();
        sym.column = obj.value(u"column"_s).toInt();
        sym.endLine = obj.value(u"endLine"_s).toInt();
        return sym;
    };
    GraphSymbol covering;
    GraphSymbol nearest;
    for (const QJsonValue &value : arr) {
        const QJsonObject obj = value.toObject();
        const int symbolLine = obj.value(u"line"_s).toInt();
        if (symbolLine > line) {
            continue;
        }
        if (nearest.name.isEmpty() || symbolLine >= nearest.line) {
            nearest = toSymbol(obj);
        }
        // A symbol whose range is known and still covers the line wins over
        // everything that merely starts before it.
        const int endLine = obj.value(u"endLine"_s).toInt();
        if (endLine > 0 && endLine >= line
            && (covering.name.isEmpty() || symbolLine >= covering.line)) {
            covering = toSymbol(obj);
        }
    }
    return covering.name.isEmpty() ? nearest : covering;
}

int ProjectGraph::staleFileCount() const
{
    return staleCount(staleProbes(), m_workspacePath);
}

QList<ProjectGraph::StaleProbe> ProjectGraph::staleProbes() const
{
    QList<StaleProbe> probes;
    probes.reserve(m_nodes.size());
    for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
        const GraphNode *node = it.value();
        if (!node || (node->type != u"file"_s && node->type != u"directory"_s)) {
            continue;
        }
        probes.append({node->path, node->type, node->lastModified});
    }
    return probes;
}

int ProjectGraph::staleCount(const QList<StaleProbe> &probes, const QString &workspacePath)
{
    int stale = 0;
    for (const StaleProbe &probe : probes) {
        // An empty path used to be skipped entirely, so a crafted cache whose
        // nodes all had path "" was never considered stale and its injected
        // names/symbols stayed in the model context forever.
        if (probe.path.isEmpty()) {
            ++stale;
            continue;
        }
        // A cache node naming a path outside this workspace is untrusted
        // content, not a file of this project.
        if (!workspacePath.isEmpty()) {
            const QString root = QDir::cleanPath(workspacePath);
            const QString path = QDir::cleanPath(probe.path);
            if (path != root && !path.startsWith(root + u'/')) {
                ++stale;
                continue;
            }
        }
        const QFileInfo info(probe.path);
        if (!info.exists() || info.lastModified().toSecsSinceEpoch() != probe.lastModified) {
            ++stale;
        }
    }
    return stale;
}

QString ProjectGraph::displayPath(const QString &path) const
{
    if (path.isEmpty()) {
        return {};
    }
    if (m_workspacePath.isEmpty()) {
        return QDir::cleanPath(path);
    }
    const QString relative = QDir(m_workspacePath).relativeFilePath(path);
    if (relative == u"."_s) {
        return QDir(m_workspacePath).dirName();
    }
    return relative;
}

QString ProjectGraph::nodeLabel(const GraphNode *node) const
{
    if (!node) {
        return {};
    }
    if (!node->path.isEmpty()) {
        return displayPath(node->path);
    }
    if (!node->name.isEmpty()) {
        return node->name;
    }
    return node->id.left(12);
}

QString ProjectGraph::nodeSymbols(const GraphNode *node) const
{
    if (!node) {
        return {};
    }
    const QJsonArray symbols = node->metadata.value(u"symbols"_s).toArray();
    QStringList names;
    for (const QJsonValue &value : symbols) {
        const QString name = value.toObject().value(u"name"_s).toString().trimmed();
        if (!name.isEmpty() && !names.contains(name)) {
            names.append(name);
            if (names.size() >= 8) {
                break;
            }
        }
    }
    return names.join(u", "_s);
}

GraphNode *ProjectGraph::findNodeByPath(const QString &path)
{
    if (path.isEmpty()) {
        return nullptr;
    }
    QString absolute = path;
    if (QDir::isRelativePath(absolute) && !m_workspacePath.isEmpty()) {
        absolute = QDir(m_workspacePath).absoluteFilePath(absolute);
    }
    absolute = QDir::cleanPath(absolute);
    // Fast path: the caller usually names a file exactly as it appears in the
    // workspace, and node ids are a hash of that path. Scanning every node and
    // canonicalising each one is too expensive for compaction summaries.
    if (GraphNode *direct = getNode(generateNodeId(absolute, u"file"_s))) {
        return direct;
    }
    if (GraphNode *direct = getNode(generateNodeId(absolute, u"directory"_s))) {
        return direct;
    }
    const QString wanted = canonicalLookupPath(path, m_workspacePath);
    for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
        GraphNode *node = it.value();
        if (!node || node->path.isEmpty()) {
            continue;
        }
        if (canonicalLookupPath(node->path, m_workspacePath) == wanted) {
            return node;
        }
        if (displayPath(node->path) == path || node->name == path) {
            return node;
        }
    }
    return nullptr;
}

const GraphNode *ProjectGraph::findNodeByPath(const QString &path) const
{
    return const_cast<ProjectGraph *>(this)->findNodeByPath(path);
}

QString ProjectGraph::contextSummary(int maxNodes, int maxEdges, int level) const
{
    if (m_nodes.isEmpty()) {
        return {};
    }
    const int nodeCap = qBound(1, maxNodes, 5000);
    const int edgeCap = qBound(0, maxEdges, 20000);
    const int detail = qBound(0, level, 3);

    int directories = 0;
    int files = 0;
    QSet<QString> languages;
    QList<const GraphNode *> fileNodes;
    QList<const GraphNode *> topDirectories;
    for (auto it = m_nodes.constBegin(); it != m_nodes.constEnd(); ++it) {
        const GraphNode *node = it.value();
        if (!node) {
            continue;
        }
        if (node->type == u"directory"_s) {
            ++directories;
            const QString relative = displayPath(node->path);
            if (!relative.contains(u'/') && relative != displayPath(m_workspacePath)) {
                topDirectories.append(node);
            }
        } else if (node->type == u"file"_s) {
            ++files;
            fileNodes.append(node);
            const QString language = node->metadata.value(u"language"_s).toString();
            if (!language.isEmpty()) {
                languages.insert(language);
            }
        }
    }

    std::sort(fileNodes.begin(), fileNodes.end(), [this](const GraphNode *a, const GraphNode *b) {
        if (a->linesOfCode != b->linesOfCode) {
            return a->linesOfCode > b->linesOfCode;
        }
        return displayPath(a->path) < displayPath(b->path);
    });
    std::sort(topDirectories.begin(), topDirectories.end(), [this](const GraphNode *a, const GraphNode *b) {
        return displayPath(a->path) < displayPath(b->path);
    });

    QStringList lines;
    lines << u"Workspace: %1"_s.arg(displayPath(m_workspacePath));
    QStringList languageList = languages.values();
    languageList.sort();
    const QString languageText = languageList.join(u", "_s);
    lines << u"Indexed: %1 files, %2 directories, %3 edges%4"_s
                 .arg(files)
                 .arg(directories)
                 .arg(m_edges.size())
                 .arg(languageText.isEmpty() ? QString() : u"; languages: "_s + languageText);
    if (detail >= 3) {
        lines << u"Use query_project_graph for a file's symbols, imports, dependents, or a dependency path."_s;
        return lines.join(u'\n');
    }

    if (!topDirectories.isEmpty()) {
        QStringList names;
        for (const GraphNode *node : topDirectories) {
            if (names.size() >= 16) {
                names << u"…"_s;
                break;
            }
            names << displayPath(node->path) + u'/';
        }
        lines << u"Top-level directories: %1"_s.arg(names.join(u", "_s));
    }

    int shownFiles = 0;
    QStringList fileLines;
    for (const GraphNode *node : fileNodes) {
        if (shownFiles >= nodeCap) {
            fileLines << u"… (%1 more files)"_s.arg(fileNodes.size() - shownFiles);
            break;
        }
        QString line = u"- %1"_s.arg(displayPath(node->path));
        const QString language = node->metadata.value(u"language"_s).toString();
        if (!language.isEmpty()) {
            line += u" [%1]"_s.arg(language);
        }
        if (node->linesOfCode > 0) {
            line += u" %1 loc"_s.arg(node->linesOfCode);
        }
        if (detail <= 1) {
            const QString symbols = nodeSymbols(node);
            if (!symbols.isEmpty()) {
                line += u"; symbols: "_s + symbols;
            }
        }
        fileLines << line;
        ++shownFiles;
    }
    if (!fileLines.isEmpty()) {
        lines << u"Files:"_s;
        lines.append(fileLines);
    }

    if (detail <= 1 && edgeCap > 0) {
        QStringList edgeLines;
        int shownEdges = 0;
        for (auto it = m_edges.constBegin(); it != m_edges.constEnd(); ++it) {
            const GraphEdge *edge = it.value();
            if (!edge) {
                continue;
            }
            // "contains" is useful for the tree but not for understanding a
            // dependency; the file list already carries the tree.
            if (edge->relationship == u"contains"_s) {
                continue;
            }
            const GraphNode *source = getNode(edge->sourceId);
            const GraphNode *target = getNode(edge->targetId);
            if (!source || !target) {
                continue;
            }
            edgeLines << u"- %1 -> %2 (%3)"_s.arg(nodeLabel(source), nodeLabel(target), edge->relationship);
            if (++shownEdges >= edgeCap) {
                break;
            }
        }
        if (!edgeLines.isEmpty()) {
            lines << u"Dependencies:"_s;
            lines.append(edgeLines);
        }
    }
    return lines.join(u'\n');
}

bool ProjectGraph::saveToFile(const QString &filePath) const
{
    if (filePath.endsWith(u".sqlite"_s, Qt::CaseInsensitive)
        || filePath.endsWith(u".sqlite3"_s, Qt::CaseInsensitive)
        || filePath.endsWith(u".db"_s, Qt::CaseInsensitive)) {
        return saveToSqlite(filePath);
    }
    const QString directory = QFileInfo(filePath).absolutePath();
    if (!directory.isEmpty() && !QDir().mkpath(directory)) {
        return false;
    }
    // A graph cache is disposable, but a half-written one is not harmless: the
    // next start would read a truncated JSON object. QSaveFile commits the
    // whole document or leaves the previous one intact.
    QSaveFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        return false;
    }

    QJsonObject json = toJson();
    QJsonDocument doc(json);
    if (file.write(doc.toJson()) < 0) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

bool ProjectGraph::saveToSqlite(const QString &filePath) const
{
    if (filePath.isEmpty()) {
        return false;
    }
    const QString directory = QFileInfo(filePath).absolutePath();
    if (directory.isEmpty() || !QDir().mkpath(directory)) {
        return false;
    }
    const QFileInfo destination(filePath);
    if (destination.isSymLink() || (destination.exists() && !destination.isFile())) {
        return false;
    }
    const QString connectionName = graphConnectionName();
    QString error;
    bool saved = false;
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(u"QSQLITE"_s, connectionName);
        database.setDatabaseName(filePath);
        database.setConnectOptions(u"QSQLITE_BUSY_TIMEOUT=5000"_s);
        if (database.open()) {
            database.setNumericalPrecisionPolicy(QSql::HighPrecision);
            if (!execGraphSql(database, u"PRAGMA foreign_keys = ON"_s, &error)
                || !execGraphSql(database, u"PRAGMA synchronous = FULL"_s, &error)
                || !execGraphSql(database, u"BEGIN IMMEDIATE"_s, &error)
                || !prepareGraphSchema(database, true, &error)
                || !execGraphSql(database, u"PRAGMA user_version = %1"_s.arg(kGraphSchemaVersion), &error)
                || !execGraphSql(database, u"DELETE FROM %1"_s.arg(QLatin1String(kEdgesTable)), &error)
                || !execGraphSql(database, u"DELETE FROM %1"_s.arg(QLatin1String(kNodesTable)), &error)
                || !execGraphSql(database, u"DELETE FROM %1"_s.arg(QLatin1String(kMetadataTable)), &error)) {
                database.rollback();
            } else {
                QSqlQuery metadata(database);
                metadata.prepare(u"INSERT INTO %1 (key, value) VALUES (?, COALESCE(?, ''))"_s.arg(QLatin1String(kMetadataTable)));
                const auto insertMetadata = [&](const QString &key, const QString &value) {
                    metadata.bindValue(0, key);
                    metadata.bindValue(1, value);
                    return metadata.exec();
                };
                QSqlQuery nodes(database);
                nodes.prepare(u"INSERT INTO %1 (id, name, type, path, complexity, lines_of_code,"
                              u"is_read_only, last_modified, metadata_json, dependencies_json, dependents_json)"
                              u" VALUES (COALESCE(?, ''), COALESCE(?, ''), COALESCE(?, ''), COALESCE(?, ''),"
                              u" ?, ?, ?, ?, ?, ?, ?)"_s.arg(QLatin1String(kNodesTable)));
                QSqlQuery edges(database);
                edges.prepare(u"INSERT INTO %1 (source_id, target_id, relationship, details, is_safe)"
                              u" VALUES (?, ?, ?, COALESCE(?, ''), ?)"_s.arg(QLatin1String(kEdgesTable)));

                saved = insertMetadata(u"schemaVersion"_s, QString::number(kGraphSchemaVersion))
                    && insertMetadata(u"workspacePath"_s, m_workspacePath)
                    && insertMetadata(u"savedAt"_s, QString::number(QDateTime::currentSecsSinceEpoch()));
                for (auto it = m_nodes.constBegin(); saved && it != m_nodes.constEnd(); ++it) {
                    const GraphNode *node = it.value();
                    if (!node) {
                        continue;
                    }
                    nodes.bindValue(0, node->id);
                    nodes.bindValue(1, node->name);
                    nodes.bindValue(2, node->type);
                    nodes.bindValue(3, node->path);
                    nodes.bindValue(4, node->complexity);
                    nodes.bindValue(5, node->linesOfCode);
                    nodes.bindValue(6, node->isReadOnly ? 1 : 0);
                    nodes.bindValue(7, node->lastModified);
                    nodes.bindValue(8, QJsonDocument(node->metadata).toJson(QJsonDocument::Compact));
                    nodes.bindValue(9, sortedStringSetJson(node->dependencies));
                    nodes.bindValue(10, sortedStringSetJson(node->dependents));
                    saved = nodes.exec();
                    if (!saved) {
                        error = nodes.lastError().text();
                    }
                }
                for (auto it = m_edges.constBegin(); saved && it != m_edges.constEnd(); ++it) {
                    const GraphEdge *edge = it.value();
                    if (!edge) {
                        continue;
                    }
                    edges.bindValue(0, edge->sourceId);
                    edges.bindValue(1, edge->targetId);
                    edges.bindValue(2, edge->relationship);
                    edges.bindValue(3, edge->details);
                    edges.bindValue(4, edge->isSafe ? 1 : 0);
                    saved = edges.exec();
                    if (!saved) {
                        error = edges.lastError().text();
                    }
                }
                if (saved) {
                    saved = database.commit();
                    if (!saved) {
                        error = database.lastError().text();
                        database.rollback();
                    }
                } else {
                    database.rollback();
                }
            }
            database.close();
        } else {
            error = database.lastError().text();
        }
    }
    QSqlDatabase::removeDatabase(connectionName);
    if (!saved) {
        // Never unlink here: another process may have committed a valid cache
        // while this connection failed. AgentLoop quarantines only recognized
        // corruption before its next regeneration attempt.
        qWarning() << "KateAI: could not save SQLite project graph" << filePath << error;
    }
    return saved;
}

bool ProjectGraph::loadFromSqlite(const QString &filePath, SqliteLoadError *errorKind)
{
    if (errorKind) {
        *errorKind = SqliteLoadError::None;
    }
    const QFileInfo source(filePath);
    constexpr qint64 kMaxGraphBytes = 64 * 1024 * 1024;
    if (filePath.isEmpty() || !source.exists() || !source.isFile() || source.isSymLink()
        || source.size() > kMaxGraphBytes) {
        if (errorKind) {
            *errorKind = SqliteLoadError::Io;
        }
        return false;
    }

    const QString connectionName = graphConnectionName();
    QString error;
    SqliteLoadError validationError = SqliteLoadError::None;
    ProjectGraph staged;
    {
        QSqlDatabase database = QSqlDatabase::addDatabase(u"QSQLITE"_s, connectionName);
        database.setDatabaseName(filePath);
        database.setConnectOptions(u"QSQLITE_BUSY_TIMEOUT=5000"_s);
        if (database.open()) {
            if (!execGraphSql(database, u"PRAGMA query_only = ON"_s, &error)
                || !database.transaction()) {
                if (error.isEmpty()) {
                    error = database.lastError().text();
                }
                if (errorKind) {
                    *errorKind = classifyGraphSqlError(error);
                }
            } else if (prepareGraphSchema(database, false, &error, errorKind)) {
                QHash<QString, QString> metadata;
                QSqlQuery metadataQuery(database);
                if (metadataQuery.exec(u"SELECT key, value FROM %1"_s.arg(QLatin1String(kMetadataTable)))) {
                    while (metadataQuery.next()) {
                        metadata.insert(metadataQuery.value(0).toString(), metadataQuery.value(1).toString());
                    }
                } else {
                    error = metadataQuery.lastError().text();
                    if (errorKind) {
                        *errorKind = classifyGraphSqlError(error);
                    }
                }

                QString effectiveWorkspace;
                QString absoluteRoot;
                QString canonicalRoot;
                if (error.isEmpty()) {
                    const int schemaVersion = metadata.value(u"schemaVersion"_s).toInt();
                    const QString serializedWorkspace = metadata.value(u"workspacePath"_s);
                    if (schemaVersion != kGraphSchemaVersion || serializedWorkspace.isEmpty()) {
                        validationError = SqliteLoadError::InvalidSchema;
                    } else {
                        effectiveWorkspace = m_workspacePath.isEmpty() ? serializedWorkspace : m_workspacePath;
                        absoluteRoot = QFileInfo(effectiveWorkspace).absoluteFilePath();
                        canonicalRoot = resolveGraphPath(absoluteRoot);
                        if (!m_workspacePath.isEmpty()) {
                            const QString expectedCanonical = resolveGraphPath(m_workspacePath);
                            const QString actualCanonical = resolveGraphPath(serializedWorkspace);
                            if (!pathWithinRoot(expectedCanonical, actualCanonical)
                                || !pathWithinRoot(actualCanonical, expectedCanonical)) {
                                validationError = SqliteLoadError::InvalidSchema;
                            }
                        }
                        staged.m_workspacePath = effectiveWorkspace;
                    }
                }

                // Hydrate directly into the staging graph instead of building an
                // intermediate full-graph QJsonObject.
                QSqlQuery nodesQuery(database);
                if (error.isEmpty() && validationError == SqliteLoadError::None
                    && nodesQuery.exec(u"SELECT id, name, type, path, complexity, lines_of_code, is_read_only,"
                                       u"last_modified, metadata_json, dependencies_json, dependents_json"
                                       u" FROM %1 ORDER BY id"_s.arg(QLatin1String(kNodesTable)))) {
                    while (nodesQuery.next()) {
                        const QJsonDocument metadataDocument = QJsonDocument::fromJson(nodesQuery.value(8).toByteArray());
                        const QJsonDocument dependenciesDocument = QJsonDocument::fromJson(nodesQuery.value(9).toByteArray());
                        const QJsonDocument dependentsDocument = QJsonDocument::fromJson(nodesQuery.value(10).toByteArray());
                        if (!metadataDocument.isObject() || !dependenciesDocument.isArray()
                            || !dependentsDocument.isArray()) {
                            error = u"a graph node contains invalid JSON"_s;
                            if (errorKind) {
                                *errorKind = SqliteLoadError::Corrupt;
                            }
                            break;
                        }
                        GraphNode node;
                        node.id = nodesQuery.value(0).toString();
                        node.name = nodesQuery.value(1).toString();
                        node.type = nodesQuery.value(2).toString();
                        node.path = nodesQuery.value(3).toString();
                        node.complexity = nodesQuery.value(4).toInt();
                        node.linesOfCode = nodesQuery.value(5).toInt();
                        node.isReadOnly = nodesQuery.value(6).toBool();
                        node.lastModified = nodesQuery.value(7).toLongLong();
                        node.metadata = metadataDocument.object();
                        if (node.id.isEmpty()) {
                            validationError = SqliteLoadError::Corrupt;
                            break;
                        }
                        if (staged.m_nodes.contains(node.id) || node.path.isEmpty()) {
                            validationError = SqliteLoadError::InvalidSchema;
                            break;
                        }
                        QString absoluteNode = QDir::isAbsolutePath(node.path)
                            ? QDir::cleanPath(node.path) : QDir(absoluteRoot).absoluteFilePath(node.path);
                        if (QDir::cleanPath(node.path) == QDir::cleanPath(effectiveWorkspace)) {
                            absoluteNode = absoluteRoot;
                        }
                        const QString canonicalNode = resolveGraphPath(absoluteNode);
                        if (!pathWithinRoot(canonicalNode, canonicalRoot)) {
                            validationError = SqliteLoadError::InvalidSchema;
                            break;
                        }
                        for (const QJsonValue &depValue : dependenciesDocument.array()) {
                            node.dependencies.insert(depValue.toString());
                        }
                        for (const QJsonValue &depValue : dependentsDocument.array()) {
                            node.dependents.insert(depValue.toString());
                        }
                        staged.addNode(node);
                    }
                } else if (error.isEmpty() && validationError == SqliteLoadError::None) {
                    error = nodesQuery.lastError().text();
                    if (errorKind) {
                        *errorKind = classifyGraphSqlError(error);
                    }
                }

                QSqlQuery edgesQuery(database);
                if (error.isEmpty() && validationError == SqliteLoadError::None
                    && edgesQuery.exec(u"SELECT source_id, target_id, relationship, details, is_safe"
                                       u" FROM %1 ORDER BY source_id, target_id, relationship"_s.arg(QLatin1String(kEdgesTable)))) {
                    while (edgesQuery.next()) {
                        GraphEdge edge;
                        edge.sourceId = edgesQuery.value(0).toString();
                        edge.targetId = edgesQuery.value(1).toString();
                        edge.relationship = edgesQuery.value(2).toString();
                        edge.details = edgesQuery.value(3).toString();
                        edge.isSafe = edgesQuery.value(4).toBool();
                        if (!staged.m_nodes.contains(edge.sourceId)
                            || !staged.m_nodes.contains(edge.targetId)
                            || edge.relationship.isEmpty()) {
                            validationError = SqliteLoadError::Corrupt;
                            break;
                        }
                        staged.addEdge(edge);
                    }
                } else if (error.isEmpty() && validationError == SqliteLoadError::None) {
                    error = edgesQuery.lastError().text();
                    if (errorKind) {
                        *errorKind = classifyGraphSqlError(error);
                    }
                }
            }
            database.rollback();
            database.close();
        } else {
            error = database.lastError().text();
            if (errorKind) {
                *errorKind = SqliteLoadError::Io;
            }
        }
    }
    QSqlDatabase::removeDatabase(connectionName);

    if (!error.isEmpty()) {
        if (errorKind && *errorKind == SqliteLoadError::None) {
            *errorKind = classifyGraphSqlError(error);
        }
        qWarning() << "KateAI: could not load SQLite project graph" << filePath << error;
        return false;
    }
    if (validationError != SqliteLoadError::None) {
        if (errorKind) {
            *errorKind = validationError;
        }
        return false;
    }
    takeStateFrom(staged);
    m_lastUpdateTime = QDateTime::currentSecsSinceEpoch();
    m_isDirty = false;
    return true;
}

bool ProjectGraph::loadFromFile(const QString &filePath)
{
    if (filePath.endsWith(u".sqlite"_s, Qt::CaseInsensitive)
        || filePath.endsWith(u".sqlite3"_s, Qt::CaseInsensitive)
        || filePath.endsWith(u".db"_s, Qt::CaseInsensitive)) {
        return loadFromSqlite(filePath);
    }
    // A project-controlled path can be a FIFO, a device or a symlink to
    // /dev/zero; opening/readAll() would block or exhaust memory at workspace
    // open. Only a regular, non-symlink file of bounded size is read.
    const QFileInfo source(filePath);
    constexpr qint64 kMaxGraphBytes = 64 * 1024 * 1024;
    if (!source.exists() || !source.isFile() || source.isSymLink()) {
        return false;
    }
    if (source.size() > kMaxGraphBytes) {
        qWarning() << "KateAI: project graph file too large, not loaded:" << filePath << source.size();
        return false;
    }
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }
    QByteArray data = file.read(kMaxGraphBytes + 1);
    if (data.size() > kMaxGraphBytes) {
        return false;
    }
    QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) {
        return false;
    }

    bool result = fromJson(doc.object());
    if (result) {
        m_lastUpdateTime = QDateTime::currentSecsSinceEpoch();
        m_isDirty = false;
    }

    return result;
}

QJsonObject ProjectGraph::toJson() const
{
    QJsonObject json;
    json.insert(u"schemaVersion"_s, kGraphSchemaVersion);
    json.insert(u"workspacePath"_s, m_workspacePath);

    // Add nodes
    QJsonArray nodesArray;
    for (auto it = m_nodes.begin(); it != m_nodes.end(); ++it) {
        const GraphNode *node = it.value();
        QJsonObject nodeJson;

        nodeJson.insert(u"id"_s, node->id);
        nodeJson.insert(u"name"_s, node->name);
        nodeJson.insert(u"type"_s, node->type);
        nodeJson.insert(u"path"_s, node->path);
        // The full file preview is in-memory analysis input, not graph data:
        // serialising it made the cache many megabytes and copied source text
        // into a second on-disk location. Symbols and metrics are enough for
        // every query the graph tool serves.
        nodeJson.insert(u"content"_s, QString());

        // Add dependencies. The sets are unordered and the hash seed is
        // different in every process, so the lists are sorted: the cache is
        // written to the project and compared and committed, and the same
        // graph has to serialise to the same bytes every time.
        QStringList dependencies = node->dependencies.values();
        dependencies.sort();
        QJsonArray dependenciesArray;
        for (const QString &dep : dependencies) {
            dependenciesArray.append(dep);
        }
        nodeJson.insert(u"dependencies"_s, dependenciesArray);

        // Add dependents
        QStringList dependents = node->dependents.values();
        dependents.sort();
        QJsonArray dependentsArray;
        for (const QString &dep : dependents) {
            dependentsArray.append(dep);
        }
        nodeJson.insert(u"dependents"_s, dependentsArray);

        nodeJson.insert(u"complexity"_s, node->complexity);
        nodeJson.insert(u"linesOfCode"_s, node->linesOfCode);
        nodeJson.insert(u"isReadOnly"_s, node->isReadOnly);
        nodeJson.insert(u"lastModified"_s, node->lastModified);
        // metadata carries the language every file node is keyed on; dropping
        // it made a reloaded graph lose the one field the graph tool filters
        // and formats by, so a restored session came back with unknown files.
        QJsonObject metadataJson;
        for (auto it = node->metadata.begin(); it != node->metadata.end(); ++it) {
            metadataJson.insert(it.key(), it.value());
        }
        nodeJson.insert(u"metadata"_s, metadataJson);

        nodesArray.append(nodeJson);
    }
    json.insert(u"nodes"_s, nodesArray);

    // Add edges
    QJsonArray edgesArray;
    for (auto it = m_edges.begin(); it != m_edges.end(); ++it) {
        const GraphEdge *edge = it.value();
        QJsonObject edgeJson;

        edgeJson.insert(u"sourceId"_s, edge->sourceId);
        edgeJson.insert(u"targetId"_s, edge->targetId);
        edgeJson.insert(u"relationship"_s, edge->relationship);
        edgeJson.insert(u"details"_s, edge->details);
        edgeJson.insert(u"isSafe"_s, edge->isSafe);

        edgesArray.append(edgeJson);
    }
    json.insert(u"edges"_s, edgesArray);

    return json;
}

bool ProjectGraph::fromJson(const QJsonObject &json)
{
    if (json.value(u"schemaVersion"_s).toInt() != kGraphSchemaVersion) {
        return false;
    }
    const QString serializedWorkspace = json.value(u"workspacePath"_s).toString();
    if (serializedWorkspace.isEmpty()) {
        return false;
    }
    const QString effectiveWorkspace = m_workspacePath.isEmpty() ? serializedWorkspace : m_workspacePath;
    const QString absoluteRoot = QFileInfo(effectiveWorkspace).absoluteFilePath();
    const QString canonicalRoot = resolveGraphPath(absoluteRoot);
    if (!m_workspacePath.isEmpty()) {
        const QString expectedCanonical = resolveGraphPath(m_workspacePath);
        const QString actualCanonical = resolveGraphPath(serializedWorkspace);
        if (!pathWithinRoot(expectedCanonical, actualCanonical)
            || !pathWithinRoot(actualCanonical, expectedCanonical)) {
            return false;
        }
    }

    const QJsonArray nodesArray = json.value(u"nodes"_s).toArray();
    QSet<QString> nodeIds;
    for (const QJsonValue &nodeValue : nodesArray) {
        const QJsonObject nodeJson = nodeValue.toObject();
        const QString id = nodeJson.value(u"id"_s).toString();
        const QString nodePath = nodeJson.value(u"path"_s).toString();
        if (id.isEmpty() || nodeIds.contains(id) || nodePath.isEmpty()) {
            return false;
        }
        QString absoluteNode = QDir::isAbsolutePath(nodePath)
            ? QDir::cleanPath(nodePath) : QDir(absoluteRoot).absoluteFilePath(nodePath);
        // A graph generated from a relative workspace stores that same spelling
        // on its root node.
        if (QDir::cleanPath(nodePath) == QDir::cleanPath(effectiveWorkspace)) {
            absoluteNode = absoluteRoot;
        }
        const QString canonicalNode = resolveGraphPath(absoluteNode);
        if (!pathWithinRoot(canonicalNode, canonicalRoot)) {
            return false;
        }
        nodeIds.insert(id);
    }

    const QJsonArray edgesArray = json.value(u"edges"_s).toArray();
    for (const QJsonValue &edgeValue : edgesArray) {
        const QJsonObject edgeJson = edgeValue.toObject();
        if (!nodeIds.contains(edgeJson.value(u"sourceId"_s).toString())
            || !nodeIds.contains(edgeJson.value(u"targetId"_s).toString())
            || edgeJson.value(u"relationship"_s).toString().isEmpty()) {
            return false;
        }
    }

    // Build into a staging graph. A rejected cache must not clear or partially
    // replace the live graph, and loading cannot fail after validation.
    ProjectGraph staged;
    staged.m_workspacePath = effectiveWorkspace;
    for (const QJsonValue &nodeValue : nodesArray) {
        const QJsonObject nodeJson = nodeValue.toObject();
        GraphNode node;
        node.id = nodeJson.value(u"id"_s).toString();
        node.name = nodeJson.value(u"name"_s).toString();
        node.type = nodeJson.value(u"type"_s).toString();
        node.path = nodeJson.value(u"path"_s).toString();
        node.content = nodeJson.value(u"content"_s).toString();
        node.isReadOnly = nodeJson.value(u"isReadOnly"_s).toBool();
        node.lastModified = nodeJson.value(u"lastModified"_s).toInteger();
        for (const QJsonValue &depValue : nodeJson.value(u"dependencies"_s).toArray()) {
            node.dependencies.insert(depValue.toString());
        }
        for (const QJsonValue &depValue : nodeJson.value(u"dependents"_s).toArray()) {
            node.dependents.insert(depValue.toString());
        }
        node.complexity = nodeJson.value(u"complexity"_s).toInteger();
        node.linesOfCode = nodeJson.value(u"linesOfCode"_s).toInteger();
        node.metadata = nodeJson.value(u"metadata"_s).toObject();
        staged.addNode(node);
    }
    for (const QJsonValue &edgeValue : edgesArray) {
        const QJsonObject edgeJson = edgeValue.toObject();
        GraphEdge edge;
        edge.sourceId = edgeJson.value(u"sourceId"_s).toString();
        edge.targetId = edgeJson.value(u"targetId"_s).toString();
        edge.relationship = edgeJson.value(u"relationship"_s).toString();
        edge.details = edgeJson.value(u"details"_s).toString();
        edge.isSafe = edgeJson.value(u"isSafe"_s).toBool();
        staged.addEdge(edge);
    }
    takeStateFrom(staged);
    return true;
}

const QHash<QString, QStringList> &ProjectGraph::adjacencyList() const
{
    if (m_adjacencyValid) {
        return m_adjacencyList;
    }
    m_adjacencyList.clear();
    m_adjacencyList.reserve(m_edges.size());
    for (auto it = m_edges.cbegin(); it != m_edges.cend(); ++it) {
        const GraphEdge *edge = it.value();
        m_adjacencyList[edge->sourceId].append(edge->targetId);
    }
    m_adjacencyValid = true;
    return m_adjacencyList;
}

void ProjectGraph::cleanupDeletedNodes()
{
    for (auto it = m_edges.begin(); it != m_edges.end(); ) {
        GraphEdge *edge = it.value();
        if (!edge || !m_nodes.contains(edge->sourceId) || !m_nodes.contains(edge->targetId)) {
            unindexEdge(edge);
            delete edge;
            it = m_edges.erase(it);
            continue;
        }
        ++it;
    }

    // Nodes were removed above, so the derived adjacency cache is stale.
    m_adjacencyList.clear();
    m_adjacencyValid = false;
}

int ProjectGraph::lineCount(const QString &content)
{
    if (content.isEmpty()) {
        return 0;
    }
    // count('\n') undercounts a last line without trailing newline (single-line
    // file without '\n' reported 0 LOC while UI shows 1).
    return content.count(u'\n') + (content.endsWith(u'\n') ? 0 : 1);
}

int ProjectGraph::definitionCount(ProjectGraph &analyser, const QString &content)
{
    // Count the matches without materialising a QString for each one: this
    // runs for every file in the workspace and the strings were only ever
    // discarded after being counted.
    static const QRegularExpression classRegex(u"class\\s+\\w+\\s*:\\s*public\\s+\\w+"_s);
    static const QRegularExpression functionRegex(u"\\w+\\s+\\w+\\s*\\([^)]*\\)\\s*\\{?"_s);
    Q_UNUSED(analyser);
    auto count = [&content](const QRegularExpression &expression) {
        int matches = 0;
        QRegularExpressionMatchIterator it = expression.globalMatch(content);
        while (it.hasNext()) {
            it.next();
            ++matches;
        }
        return matches;
    };
    return count(classRegex) + count(functionRegex);
}

void ProjectGraph::updateNodeMetrics(GraphNode *node)
{
    if (!node) {
        return;
    }

    node->linesOfCode = lineCount(node->content);
    node->complexity = definitionCount(*this, node->content);
}

bool ProjectGraph::isSafeRelationship(const GraphNode *source, const GraphNode *target, const QString &relationship) const
{
    if (!source || !target) {
        return false;
    }

    // Check if the relationship is safe based on node types and permissions
    if (relationship == u"imports"_s || relationship == u"calls"_s || relationship == u"references"_s) {
        // Allow most relationships between code files
        return true;
    } else if (relationship == u"contains"_s) {
        // Directory containment is always safe
        return true;
    } else if (relationship == u"extends"_s) {
        // Inheritance relationships are safe for object-oriented languages
        return true;
    }

    return false;
}

}

namespace KateAi
{

QString ProjectGraph::generateNodeId(const QString &path, const QString &type)
{
    // Generate a unique ID for a node based on its path and type
    // Use a hash of the full path to avoid collisions (e.g., src/foo.cpp vs src_foo.cpp)
    // Use full SHA256 hash (64 hex chars) to eliminate collision risk
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(path.toUtf8());
    QString id = QString::fromLatin1(hash.result().toHex());
    if (!type.isEmpty()) {
        id += u"_"_s + type;
    }
    return id;
}

bool ProjectGraph::pathWithinRoot(const QString &path, const QString &root)
{
    const QString cleanPath = QDir::cleanPath(path);
    const QString cleanRoot = QDir::cleanPath(root);
    if (cleanRoot == u"/"_s) {
        return cleanPath.startsWith(u'/');
    }
    return cleanPath == cleanRoot || cleanPath.startsWith(cleanRoot + u'/');
}

bool ProjectGraph::isBinaryFile(const QString &path)
{
    // Extension first: a known binary extension answers without reading, and
    // reading a 4 GiB database or a video to sniff its first bytes is waste.
    static const QSet<QString> binaryExtensions = {
        u"o"_s, u"so"_s, u"a"_s, u"dll"_s, u"exe"_s, u"bin"_s, u"obj"_s, u"lib"_s,
        u"png"_s, u"jpg"_s, u"jpeg"_s, u"gif"_s, u"ico"_s, u"bmp"_s, u"webp"_s,
        u"pdf"_s, u"zip"_s, u"tar"_s, u"gz"_s, u"xz"_s, u"bz2"_s, u"7z"_s,
        u"class"_s, u"jar"_s, u"pyc"_s, u"wasm"_s, u"db"_s, u"sqlite"_s,
        u"mp3"_s, u"mp4"_s, u"avi"_s, u"mov"_s, u"wav"_s, u"woff"_s, u"woff2"_s, u"ttf"_s};
    if (binaryExtensions.contains(QFileInfo(path).suffix().toLower())) {
        return true;
    }
    // Then content: a NUL byte anywhere in the head is the practical test,
    // because every text format we analyse stays printable there.
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return false;
    }
    const QByteArray head = file.read(1024);
    return head.contains('\0');
}

QString ProjectGraph::extractContentPreview(const QString &content, int maxLength)
{
    const int budget = qMax(0, maxLength);
    // Headers and blank lines say nothing a preview needs, and the project
    // graph is quoted back into the system prompt where space is scarce.
    const QString flattened = content.simplified();
    if (budget <= 0) {
        return QString();
    }
    if (flattened.size() <= budget) {
        return flattened;
    }
    return flattened.left(budget) + u"\u2026"_s;
}

QString ProjectGraph::getNodeTypeFromPath(const QString &path)
{
    // Determine node type based on file extension
    QFileInfo info(path);
    QString ext = info.suffix().toLower();

    if (ext == QStringLiteral("cpp") || ext == QStringLiteral("cxx") || ext == QStringLiteral("cc") || ext == QStringLiteral("c")) {
        return u"cpp"_s;
    } else if (ext == QStringLiteral("h") || ext == QStringLiteral("hpp") || ext == QStringLiteral("hxx")) {
        return u"header"_s;
    } else if (ext == QStringLiteral("py")) {
        return u"python"_s;
    } else if (ext == QStringLiteral("js")) {
        return u"javascript"_s;
    } else if (ext == QStringLiteral("json")) {
        return u"json"_s;
    } else if (ext == QStringLiteral("md")) {
        return u"markdown"_s;
    } else if (ext == QStringLiteral("txt")) {
        return u"text"_s;
    } else if (ext == QStringLiteral("java")) {
        return u"java"_s;
    } else if (ext == QStringLiteral("php")) {
        return u"php"_s;
    } else if (ext == QStringLiteral("rb")) {
        return u"ruby"_s;
    } else if (ext == QStringLiteral("go")) {
        return u"go"_s;
    } else if (ext == QStringLiteral("rs")) {
        return u"rust"_s;
    } else if (ext == QStringLiteral("html") || ext == QStringLiteral("htm")) {
        return u"html"_s;
    } else if (ext == QStringLiteral("css")) {
        return u"css"_s;
    } else if (ext == QStringLiteral("xml")) {
        return u"xml"_s;
    } else if (ext == QStringLiteral("sql")) {
        return u"sql"_s;
    } else if (ext == QStringLiteral("sh")) {
        return u"shell"_s;
    } else if (ext == QStringLiteral("yml") || ext == QStringLiteral("yaml")) {
        return u"yaml"_s;
    } else if (ext == QStringLiteral("toml")) {
        return u"toml"_s;
    } else if (ext == QStringLiteral("ini")) {
        return u"ini"_s;
    } else if (ext == QStringLiteral("cfg") || ext == QStringLiteral("conf")) {
        return u"config"_s;
    } else if (ext == QStringLiteral("bat") || ext == QStringLiteral("cmd")) {
        return u"batch"_s;
    } else if (ext == QStringLiteral("pl")) {
        return u"perl"_s;
    } else if (ext == QStringLiteral("r")) {
        return u"r"_s;
    } else if (ext == QStringLiteral("m")) {
        return u"matlab"_s;
    } else if (ext == QStringLiteral("scala")) {
        return u"scala"_s;
    } else if (ext == QStringLiteral("kt")) {
        return u"kotlin"_s;
    } else if (ext == QStringLiteral("swift")) {
        return u"swift"_s;
    } else if (ext == QStringLiteral("ts")) {
        return u"typescript"_s;
    } else if (ext == QStringLiteral("tsx")) {
        return u"tsx"_s;
    } else if (ext == QStringLiteral("jsx")) {
        return u"jsx"_s;
    } else if (ext == QStringLiteral("vue")) {
        return u"vue"_s;
    } else if (ext == QStringLiteral("svelte")) {
        return u"svelte"_s;
    } else if (ext == QStringLiteral("astro")) {
        return u"astro"_s;
    } else if (ext == QStringLiteral("solid")) {
        return u"solid"_s;
    } else if (ext == QStringLiteral("qml")) {
        return u"qml"_s;
    } else {
        return u"unknown"_s;
    }
}

}


