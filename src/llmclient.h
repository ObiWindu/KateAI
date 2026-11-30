/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include "types.h"

#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QList>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QTimer>

namespace KateAi
{

enum class RetryErrorCategory {
    None,
    RateLimitExceeded,
    ServerOverloaded,
    NetworkError,
    Timeout,
    ProviderOverloaded,
    QuotaExceeded,
    UnknownTransient,
    NonRetryable,
    // Same payload would fail again; AgentLoop compacts history and resends.
    ContextOverflow
};

struct RetryContext {
    int attempt = 0;              // 0 = initial attempt, 1 = first retry, etc.
    int maxAttempts = 4;
    int baseDelaySeconds = 5;
    int maxDelaySeconds = 300;
    QString strategy = u"exponential"_s; // "exponential" or "fixed"
    QString providerName;
    RetryErrorCategory lastErrorCategory = RetryErrorCategory::None;
    QString lastErrorMessage;
    QDateTime retryAfter;         // Provider-suggested retry time (if available)
    bool hasProviderRetryAfter = false;
};

class LlmClient : public QObject
{
    Q_OBJECT

    // Allow test class to access private members
    friend class TestableLlmClient;

public:
    explicit LlmClient(QObject *parent = nullptr);
    ~LlmClient() override;

    void setNetworkManager(QNetworkAccessManager *network)
    {
        m_sharedNam = network;
    }

    void setSettings(Settings settings);

    // Restricts which built-in tools are advertised. An unrestricted access
    // advertises every tool; the AgentLoop narrows it per mode and plan mode.
    void setToolAccess(const ToolAccess &access)
    {
        m_toolAccess = access;
    }
    // Tool definitions contributed at runtime, currently MCP server tools.
    void setExtraToolDefinitions(const QJsonArray &tools)
    {
        m_extraTools = tools;
    }
    // Complete replacement for the advertised tool list. The tool registry
    // uses this so deferred specs and the search bridge are exactly what the
    // model sees; empty restores the legacy built-in + extras path.
    void setToolDefinitionsOverride(const QJsonArray &tools)
    {
        m_toolDefinitionsOverride = tools;
    }
    // Stable conversation id. OpenCode uses x-opencode-session to route a
    // conversation and reuse its prompt cache; Go requires it. The loop sets
    // this when the conversation changes.
    void setSessionId(const QString &sessionId)
    {
        m_sessionId = sessionId.trimmed();
        // OpenCode documents the `ses_` prefix; keep a bare UUID compatible
        // instead of inventing a second id when the loop supplies one.
        if (!m_sessionId.isEmpty() && !m_sessionId.startsWith(u"ses_"_s)) {
            m_sessionId.prepend(u"ses_"_s);
        }
    }
    // Built-in tools filtered by the active access, plus the runtime tools.
    QJsonArray advertisedTools() const;

    bool isBusy() const
    {
        return m_reply != nullptr || m_retryTimer.isActive();
    }

    void complete(const QList<ChatMessage> &messages);
    void fetchModels(Provider provider);
    bool isFetchingModels(Provider provider) const
    {
        return !m_catalogReplies.value(provider).isNull();
    }
    // Probes provider-specific metadata endpoints (e.g. Ollama /api/show,
    // LM Studio /api/v0/models, xAI /language-models, or a missing catalogue)
    // to learn the model's live context window and thinking effort capabilities.
    void fetchModelMetadata(Provider provider, const QString &model);
    void abort();
    void reset();
    static QJsonArray messagesToJson(const QList<ChatMessage> &messages);
    // Applies the authentication headers for an API format. The Messages API
    // authenticates with its own headers rather than a bearer token, and a
    // "Authorization: x-api-key: …" value is invisible to it. Shared by the
    // completion request and the model catalogue fetch.
    static void applyAuthHeaders(QNetworkRequest &request, ApiFormat format, const QString &key);
    static CompletionChunk parseSseLine(const QByteArray &line, QHash<int, ToolCall> *acc, bool *parsed = nullptr);
    // A Gemini model reached through Google's Generative Language API gets the
    // native transport, because the OpenAI-compatible facade does not expose
    // explicit cached-content resources.
    static bool usesGeminiNativeTransport(const Settings &settings);
    static QString geminiNativeBaseUrl(const Settings &settings);
    static bool isLocalLoopbackUrl(const QString &url);
    // Parses a model catalogue JSON body across OpenAI, OpenRouter, Kilo,
    // OpenCode, Anthropic, Gemini native, xAI, vLLM, LM Studio, and Ollama
    // shapes, registering any rich metadata in ModelProfiles.
    static bool ingestModelListPayload(Provider provider, const QByteArray &body,
                                       QStringList *modelsOut,
                                       bool *metadataRegisteredOut = nullptr,
                                       QString *errorOut = nullptr);

    // Retry control
    void retryLastRequest();  // Manual retry from UI

Q_SIGNALS:
    void textDelta(const QString &delta);
    // Emitted when a retry replaces the answer that was streamed so far. The
    // text already delivered belongs to the failed attempt and must not stay
    // in front of the retried answer.
    void textReset();
    void thinkingDelta(const QString &delta);
    void thinkingSignatureDelta(const QString &delta);
    void finished(const QString &fullText, const QList<ToolCall> &toolCalls);
    void failed(const QString &error);
    void modelsReceived(Provider provider, const QStringList &models);
    void modelsFailed(Provider provider, const QString &error);
    // Emitted whenever live model metadata (context window, output limits,
    // pricing, or reasoning efforts) has been learned for a provider.
    void modelMetadataUpdated(Provider provider);
    // Token usage the provider reported for the request that just streamed.
    // Emitted at most once per request when the transport exposes it.
    void usageReceived(int inputTokens, int outputTokens, int cachedInputTokens,
                       int cacheWriteTokens);
    // OpenCode Console's billed/list cost and Go allowance for the request.
    // `costUsd` is -1 when the provider did not report it.
    void usageCostReceived(double costUsd, double listCostUsd, double allowanceUsd,
                           const QString &billingSource);
    // Retry status signals for UI
    void retryStatus(const QString &message, int attempt, int maxAttempts, int delaySeconds);
    void retryScheduled(int attempt, int maxAttempts, int delaySeconds);

private:
    void handleReadyRead();
    // Feeds one line of the SSE stream into the parser. The data lines of one
    // event are joined, as the SSE specification requires. Returns false when
    // the stream must stop (a provider error was recorded).
    bool feedSseLine(const QByteArray &line);
    // Applies one parsed event to the client state. Returns false when the
    // stream must stop.
    bool applySseChunk(const CompletionChunk &chunk);
    void handleFinished();
    void handleModelsFinished(QNetworkReply *reply, Provider provider);
    void fetchGrokLanguageModels(const Settings &providerSettings, const QString &key);
    void fetchLocalServerMetadata(const Settings &providerSettings, const QString &model);
    // Detaches the watchdog timer owned by `reply`. Must run before the reply is
    // deleted, because the timer lambda holds a pointer to it.
    void stopTimerFor(QNetworkReply *reply);
    // Appends to the bounded response-body tail used for error reporting.
    void appendResponseBody(const QByteArray &chunk);
    void resetCompletionState();
    void emitCompletedOnce();
    QList<ToolCall> completedToolsFromAccumulator();
    static QList<ToolCall> drainToolAccumulator(QHash<int, ToolCall> *acc);
    
    // API format handling
    QJsonArray messagesToOpenAIJson(const QList<ChatMessage> &messages, const QString &model) const;
    QJsonObject buildOpenAIRequest(const QList<ChatMessage> &messages, const QString &model);
    QJsonObject buildAnthropicRequest(const QList<ChatMessage> &messages, const QString &model);
    QJsonObject buildAcpNativeRequest(const QList<ChatMessage> &messages, const QString &model);
    QJsonObject buildGeminiRequest(const QList<ChatMessage> &messages, const QString &model,
                                   const QString &cachedContent);
    QJsonArray messagesToGeminiJson(const QList<ChatMessage> &messages,
                                    QString *systemInstruction) const;
    QJsonArray messagesToAnthropicJson(const QList<ChatMessage> &messages);

    // Explicit Gemini cache resources. The cache holds the system instruction,
    // tool declarations, and the first user turn; requests then carry only the
    // suffix after that prefix.
    struct GeminiCachePlan {
        QString key;
        QString systemText;
        QJsonArray prefixContents;
        QString cachedContent;
        QList<ChatMessage> requestMessages;
    };
    GeminiCachePlan geminiCachePlan(const QList<ChatMessage> &messages,
                                    const QString &model) const;
    QJsonObject buildGeminiCacheRequest(const GeminiCachePlan &plan,
                                        const QString &model) const;
    void startGeminiCache(const QList<ChatMessage> &messages,
                          const QString &model,
                          const GeminiCachePlan &plan);
    void deleteGeminiCacheResource(const QString &baseUrl, const QString &name);
    void clearGeminiCache();
    static QString geminiModelName(const QString &model);
    
    // Retry logic
    void scheduleRetry(const RetryContext &ctx);
    void executeRetry();
    void doComplete(const QList<ChatMessage> &messages);
    RetryErrorCategory classifyError(int httpStatus, const QString &errorMessage, const QByteArray &responseBody, QNetworkReply::NetworkError networkError);
    // Classifies a provider error from its message and/or response body.
    // Returns None when nothing matches, so the caller can keep looking.
    static RetryErrorCategory classifyByMessage(const QString &lowerError, const QString &lowerBody);
    std::optional<int> parseRetryAfterHeader(const QNetworkReply *reply) const;
    std::optional<int> parseRetryAfterFromBody(const QByteArray &body) const;
    // Narrows a provider-supplied delay in seconds to the configured cap. Takes
    // qint64 because secsTo() on a distant date overflows an int.
    std::optional<int> clampProviderDelay(qint64 seconds) const;
    // Seconds from now until an HTTP-date (IMF-fixdate) value, or nothing if
    // it is unparseable or already in the past. Static so it is testable
    // without a live QNetworkReply.
    static std::optional<qint64> secondsUntilHttpDate(const QByteArray &header);
    int calculateDelay(const RetryContext &ctx, std::optional<int> providerDelaySeconds) const;
    QString formatRetryMessage(const RetryContext &ctx, int delaySeconds) const;
    QString formatRetryExhaustedMessage(RetryErrorCategory category, const QString &providerName) const;
    bool shouldRetry(const RetryContext &ctx) const;
    void storeRequestForRetry(const QList<ChatMessage> &messages);
    void clearStoredRequest();
    // Stops the live stream with a clear error. Used for bounded accumulators
    // where silently truncating would leave an invalid partial tool call.
    void failStream(const QString &error);

protected:
    // Protected accessors for testing
    Settings &testSettings() { return m_settings; }
    QList<ChatMessage> &testStoredMessages() { return m_storedMessages; }
    RetryContext &testRetryContext() { return m_retryContext; }

private:
    void abortModelFetches();

    Settings m_settings;
    ToolAccess m_toolAccess = ToolAccess::unrestricted();
    QJsonArray m_extraTools;
    QJsonArray m_toolDefinitionsOverride;
    QString m_sessionId;
    bool m_usageEmitted = false;
    bool m_usageCostEmitted = false;
    int m_usageInput = 0;
    int m_usageOutput = 0;
    int m_usageCached = 0;
    int m_usageCacheWrite = 0;
    double m_usageCostUsd = -1.0;
    double m_usageListCostUsd = -1.0;
    double m_usageAllowanceUsd = 0.0;
    QString m_usageBillingSource;

    // The cache resource currently suitable for this conversation. There is
    // at most one: a changed system prompt, tool set, model, or first user
    // message invalidates it.
    QString m_geminiCacheKey;
    QString m_geminiCacheName;
    QString m_geminiCacheBaseUrl;
    QDateTime m_geminiCacheExpires;
    QPointer<QNetworkReply> m_geminiCacheReply;
    QString m_geminiCachePendingKey;
    QString m_geminiCacheFailedKey;
    bool m_geminiRequestUsedCache = false;

    QNetworkAccessManager *ensureNam();

    QPointer<QNetworkAccessManager> m_sharedNam;
    QNetworkAccessManager *m_ownedNam = nullptr;
    QNetworkReply *m_reply = nullptr;
    QList<QPointer<QNetworkReply>> m_modelReplies;
    QHash<Provider, QPointer<QNetworkReply>> m_catalogReplies;
    QSet<Provider> m_catalogFetched;
    QByteArray m_buffer;
    // The data lines of the SSE event that is currently being assembled.
    QByteArray m_pendingEventData;
    // Every byte received for the in-flight request. Error classification and
    // the provider backoff hint both need the whole body, not just the trailing
    // unterminated SSE line.
    QByteArray m_responseBody;
    // Idle watchdog for the in-flight request, keyed by reply. A streaming
    // completion has no natural deadline, but a half-open connection must not
    // keep the client busy forever.
    QHash<QNetworkReply *, QPointer<QTimer>> m_requestTimers;
    QString m_text;
    QHash<int, ToolCall> m_toolAcc;
    QList<ToolCall> m_completedTools;
    QString m_completionError;
    bool m_sawThinking = false;
    bool m_sawDone = false;
    bool m_finishEmitted = false;
    bool m_abortRequested = false;
    
    // Retry state
    QTimer m_retryTimer;
    QList<ChatMessage> m_storedMessages;  // Messages for retry
    RetryContext m_retryContext;
    bool m_retryScheduled = false;
};

} // namespace KateAi
