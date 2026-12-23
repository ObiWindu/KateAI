/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "settings.h"
#include "credentialstore.h"
#include "websearch.h"

#include <KConfigGroup>
#include <QDebug>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <KSharedConfig>

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{

static KConfigGroup group()
{
    return KConfigGroup(KSharedConfig::openConfig(), u"KateAI"_s);
}

static QJsonObject routeToJson(const ModelRoute &route)
{
    return QJsonObject{{u"provider"_s, providerId(route.provider)},
                       {u"model"_s, route.model},
                       {u"effort"_s, route.effort}};
}

static ModelRoute routeFromJson(const QJsonObject &object, Provider fallback)
{
    ModelRoute route;
    const QString id = object.value(u"provider"_s).toString().trimmed();
    route.provider = id.isEmpty() ? fallback : providerFromId(id);
    route.model = object.value(u"model"_s).toString();
    route.effort = object.value(u"effort"_s).toString();
    return route;
}

static QJsonObject orchestrationToJson(const OrchestrationSettings &settings)
{
    QJsonObject object;
    object.insert(u"enabled"_s, settings.enabled);
    object.insert(u"planner"_s, routeToJson(settings.planner));
    object.insert(u"executor"_s, routeToJson(settings.executor));
    object.insert(u"maxReplans"_s, settings.maxReplans);
    object.insert(u"maxPlannerSteps"_s, settings.maxPlannerSteps);
    object.insert(u"maxReviewRounds"_s, settings.maxReviewRounds);
    object.insert(u"reviewMode"_s, settings.reviewMode);
    object.insert(u"showPlannerActivity"_s, settings.showPlannerActivity);
    return object;
}

static OrchestrationSettings orchestrationFromJson(const QJsonObject &object)
{
    OrchestrationSettings settings;
    if (object.isEmpty()) {
        return settings;
    }
    settings.enabled = object.value(u"enabled"_s).toBool(false);
    settings.planner = routeFromJson(object.value(u"planner"_s).toObject(), Provider::OpenAI);
    settings.executor = routeFromJson(object.value(u"executor"_s).toObject(), Provider::DeepSeek);
    settings.maxReplans = qBound(0, object.value(u"maxReplans"_s).toInt(3), 20);
    settings.maxPlannerSteps = qBound(1, object.value(u"maxPlannerSteps"_s).toInt(12), 100);
    settings.maxReviewRounds = qBound(0, object.value(u"maxReviewRounds"_s).toInt(2), 10);
    settings.reviewMode = object.value(u"reviewMode"_s).toString(QStringLiteral("auto")).toLower();
    if (settings.reviewMode != u"auto"_s && settings.reviewMode != u"always"_s
        && settings.reviewMode != u"off"_s) {
        settings.reviewMode = u"auto"_s;
    }
    settings.showPlannerActivity = object.value(u"showPlannerActivity"_s).toBool(true);
    return settings;
}

Settings SettingsStore::load()
{
    // Move any pre-0.4.0 plaintext keys into the secure store before reading.
    CredentialStore::migrateLegacyKateConfig();
    const KConfigGroup g = group();

    // Versioned configuration migration. v0 -> v1 relocated API keys from this
    // plaintext file into CredentialStore (the call above); no setting changes
    // shape. A config written by a newer KateAI is read on a best-effort basis
    // and the unknown keys are ignored rather than rewritten.
    const int storedVersion = g.readEntry(u"ConfigVersion"_s, 0);
    if (storedVersion > configVersion()) {
        qWarning() << "KateAI: the configuration was written by a newer release"
                   << storedVersion << ">" << configVersion();
    }
    // v1 -> v2 (0.9): no key moved. The sub-agent and skill settings are
    // additive and default safely, so a v1 config is read as-is and rewritten
    // with version 2 on the next save. v2 -> v3 (0.10) adds the Orchestration
    // JSON block, also additive; a v2 config stays single-model until the user
    // enables the pair. v3 -> v4 (1.0) adds the telemetry/cost block, again
    // additive and off by default.
    if (storedVersion > 0 && storedVersion < 4) {
        qInfo() << "KateAI: upgrading configuration" << storedVersion << "->" << configVersion();
    }
    Settings s;
    s.provider = providerFromId(g.readEntry(u"Provider"_s, providerId(Provider::Grok)));
    // Credentials live in the secure store (KWallet or owner-only fallback).
    // Fall back to the legacy plaintext entry so a not-yet-migrated install
    // keeps working; migration clears the legacy copy on the next save.
    auto cred = [](const QString &id, const QString &legacyKey, const KConfigGroup &grp) {
        bool ok = false;
        const QString v = CredentialStore::load(id, &ok);
        if (ok && !v.isEmpty()) {
            return v;
        }
        return grp.readEntry(legacyKey, QString());
    };
    s.grokApiKey = cred(u"grok-api-key"_s, u"GrokApiKey"_s, g);
    s.openaiApiKey = cred(u"openai-api-key"_s, u"OpenAIApiKey"_s, g);
    s.openrouterApiKey = cred(u"openrouter-api-key"_s, u"OpenRouterApiKey"_s, g);
    s.deepseekApiKey = cred(u"deepseek-api-key"_s, u"DeepSeekApiKey"_s, g);
    s.openaiCompatibleApiKey = cred(u"openai-compatible-api-key"_s, u"OpenAICompatibleApiKey"_s, g);
    s.claudeCompatibleApiKey = cred(u"claude-compatible-api-key"_s, u"ClaudeCompatibleApiKey"_s, g);
    s.kiloApiKey = cred(u"kilo-api-key"_s, u"KiloApiKey"_s, g);
    s.acpApiKey = cred(u"acp-api-key"_s, u"AcpApiKey"_s, g);
    s.acpInstalledAgents = g.readEntry(u"AcpInstalledAgents"_s, QString());
    s.acpAgentModels = g.readEntry(u"AcpAgentModels"_s, QString());
    s.acpAgentCommands = g.readEntry(u"AcpAgentCommands"_s, QString());
    // Models are read from the provider, not hard-coded here; an empty entry
    // simply means "not chosen yet" and the fetched catalogue fills it in.
    s.grokModel = g.readEntry(u"GrokModel"_s, QString());
    s.openaiModel = g.readEntry(u"OpenAIModel"_s, QString());
    s.openrouterModel = g.readEntry(u"OpenRouterModel"_s, QString());
    s.deepseekModel = g.readEntry(u"DeepSeekModel"_s, QString());
    s.openaiCompatibleModel = g.readEntry(u"OpenAICompatibleModel"_s, QString());
    s.claudeCompatibleModel = g.readEntry(u"ClaudeCompatibleModel"_s, QString());
    s.kiloModel = g.readEntry(u"KiloModel"_s, QString());
    s.acpModel = g.readEntry(u"AcpModel"_s, QString());
    s.acpEffort = g.readEntry(u"AcpEffort"_s, QString());
    s.opencodeApiKey = cred(u"opencode-api-key"_s, u"OpenCodeApiKey"_s, g);
    s.lumoApiKey = cred(u"lumo-api-key"_s, u"LumoApiKey"_s, g);
    s.lumoModel = g.readEntry(u"LumoModel"_s, QString());
    s.lumoUrl = g.readEntry(u"LumoUrl"_s, QString());
    s.opencodeModel = g.readEntry(u"OpenCodeModel"_s, QString());
    s.opencodePlan = openCodePlanFromId(
        g.readEntry(u"OpenCodePlan"_s, openCodePlanId(OpenCodePlan::PayAsYouGo)));
    // The old Zen endpoint and the explicit pay-as-you-go base are now selected
    // by the plan, so they are kept out of the custom-URL slot. A user who
    // intentionally typed either value still gets the same endpoint.
    s.opencodeUrl = g.readEntry(u"OpenCodeUrl"_s, QString());
    const QString openCodeUrl = s.opencodeUrl.trimmed();
    if (openCodeUrl == u"https://opencode.ai/zen/v1"_s
        || openCodeUrl == u"https://opencode.ai/inference/v1"_s) {
        s.opencodeUrl.clear();
    }
    s.deepseekUrl = g.readEntry(u"DeepSeekUrl"_s, u"https://api.deepseek.com"_s);
    s.openaiCompatibleUrl = g.readEntry(u"OpenAICompatibleUrl"_s, u"http://localhost:11434/v1"_s);
    s.claudeCompatibleUrl = g.readEntry(u"ClaudeCompatibleUrl"_s, u"https://api.anthropic.com/v1"_s);
    s.acpUrl = g.readEntry(u"AcpUrl"_s, u"http://localhost:8080"_s);
    s.acpCommand = g.readEntry(u"AcpCommand"_s, u"grok"_s);
    s.acpArgs = g.readEntry(u"AcpArgs"_s, u"agent stdio"_s);
    s.acpAgentId = g.readEntry(u"AcpAgentId"_s, QString());
    if (s.acpAgentId.trimmed().isEmpty()) {
        s.acpAgentId = acpAgentIdMatching(s.acpCommand, s.acpArgs);
    }
    s.acpApiKeyEnv = g.readEntry(u"AcpApiKeyEnv"_s, QString());
    if (s.acpApiKeyEnv.trimmed().isEmpty()) {
        // acpInstalledAgents is read above, so an installed agent's own
        // apiKeyEnv is available here.
        s.acpApiKeyEnv = acpAgentLaunchLine(s, s.acpAgentId).apiKeyEnv;
    }
    s.apiFormat = apiFormatFromId(g.readEntry(u"ApiFormat"_s, apiFormatId(ApiFormat::AcpNative)));
    s.permissionMode = permissionModeFromId(g.readEntry(u"PermissionMode"_s, permissionModeId(PermissionMode::Ask)));
    s.acceptAllAcpTools = g.readEntry(u"AcceptAllAcpTools"_s, true);
    s.tlsPostQuantum = g.readEntry(u"TlsPostQuantum"_s, u"prefer"_s);
    s.sandbox = sandboxProfileFromId(g.readEntry(u"Sandbox"_s, sandboxProfileId(SandboxProfile::Workspace)));

    // Read new fields first, then fall back to legacy MaxIterations for maxToolCalls
    s.maxModelRequests = g.readEntry(u"MaxModelRequests"_s, 0);
    s.maxToolCalls = g.readEntry(u"MaxToolCalls"_s, 0);
    const int legacyMaxIterations = g.readEntry(u"MaxIterations"_s, 0);
    if (s.maxToolCalls == 0 && legacyMaxIterations > 0) {
        s.maxToolCalls = legacyMaxIterations;
    }
    s.requestsPerMinute = g.readEntry(u"RequestsPerMinute"_s, 15);
    // Keep legacy field in sync for older callers.
    s.maxIterations = s.maxToolCalls;
    s.bashTimeoutMs = g.readEntry(u"BashTimeoutMs"_s, 60000);
    s.planMode = g.readEntry(u"PlanMode"_s, false);
        s.agentMode = g.readEntry(u"AgentMode"_s, QStringLiteral("code"));
        s.autoApproveTools = g.readEntry(u"AutoApproveTools"_s, QStringList());
        s.loadAgentRules = g.readEntry(u"LoadAgentRules"_s, true);
        s.globalRules = g.readEntry(u"GlobalRules"_s, QString());
    s.loadProjectInstructions = g.readEntry(u"LoadProjectInstructions"_s, true);
    s.thinkingMode = g.readEntry(u"ThinkingMode"_s, true);
    s.extraSystemPrompt = g.readEntry(u"ExtraSystemPrompt"_s, QString());
    s.extraDenyGlobs = g.readEntry(u"ExtraDenyGlobs"_s, QStringList());
    s.allowReadsOutsideWorkspace = g.readEntry(u"AllowReadsOutsideWorkspace"_s, false);
    s.editInBuffer = g.readEntry(u"EditInBuffer"_s, false);
    s.editBannersEnabled = g.readEntry(u"EditBannersEnabled"_s, true);
    // AI completions at the cursor. Opt-in; the trigger and render mode are
    // ids, so an unknown value falls back to the default rather than
    // silently disabling half the feature.
    s.completionEnabled = g.readEntry(u"CompletionEnabled"_s, false);
    s.completionTrigger = g.readEntry(u"CompletionTrigger"_s, QStringLiteral("manual"));
    if (s.completionTrigger != u"auto"_s) {
        s.completionTrigger = u"manual"_s;
    }
    s.completionRenderMode = g.readEntry(u"CompletionRenderMode"_s, QStringLiteral("inline"));
    if (s.completionRenderMode != u"popup"_s) {
        s.completionRenderMode = u"inline"_s;
    }
    s.completionModel = g.readEntry(u"CompletionModel"_s, QString());
    s.completionRequestsPerMinute = g.readEntry(u"CompletionRequestsPerMinute"_s, 20);
    s.completionContextPrefixChars = g.readEntry(u"CompletionContextPrefixChars"_s, 4000);
    s.completionContextSuffixChars = g.readEntry(u"CompletionContextSuffixChars"_s, 1500);
    s.completionAutoTriggerDelayMs = g.readEntry(u"CompletionAutoTriggerDelayMs"_s, 800);
    s.contextCompressionLevel = g.readEntry(u"ContextCompressionLevel"_s, 1);
    s.maxGraphNodes = g.readEntry(u"MaxGraphNodes"_s, 80);
    s.maxGraphEdges = g.readEntry(u"MaxGraphEdges"_s, 160);
    s.compressProjectGraph = g.readEntry(u"CompressProjectGraph"_s, true);
    s.compressEditorContext = g.readEntry(u"CompressEditorContext"_s, true);
    s.maxEditorContextLength = g.readEntry(u"MaxEditorContextLength"_s, 8000);
    s.compressProjectInstructions = g.readEntry(u"CompressProjectInstructions"_s, true);
    s.maxProjectInstructionsLength = g.readEntry(u"MaxProjectInstructionsLength"_s, 8192);
    s.compressSystemPrompt = g.readEntry(u"CompressSystemPrompt"_s, true);
    s.maxSystemPromptLength = g.readEntry(u"MaxSystemPromptLength"_s, 4096);
    // Optimal Intelligence Parameters
    s.temperature = g.readEntry(u"Temperature"_s, 0.2);
    s.topP = g.readEntry(u"TopP"_s, 0.95);
    s.maxTokens = g.readEntry(u"MaxTokens"_s, 0);
    s.reasoningEffort = g.readEntry(u"ReasoningEffort"_s, QString());
    s.selfCritique = g.readEntry(u"SelfCritique"_s, true);
    s.parallelToolCalls = g.readEntry(u"ParallelToolCalls"_s, true);
    s.verbosity = g.readEntry(u"Verbosity"_s, 1);
    s.autoCollapseThinking = g.readEntry(u"AutoCollapseThinking"_s, false);
    s.maxSavedConversations = g.readEntry(u"MaxSavedConversations"_s, 50);
    s.maxExpandedToolCards = g.readEntry(u"MaxExpandedToolCards"_s, 10);
    // MCP
    s.mcpEnabled = g.readEntry(u"McpEnabled"_s, true);
    s.mcpAutoConnect = g.readEntry(u"McpAutoConnect"_s, true);
    s.mcpTimeoutMs = g.readEntry(u"McpTimeoutMs"_s, 60000);
    // Web search
    s.webSearchProvider = g.readEntry(u"WebSearchProvider"_s, QStringLiteral("duckduckgo"));
    // An unknown value would silently disable the web search, because the
    // provider falls back to "disabled" for it.
    if (WebSearch::providerFromId(s.webSearchProvider) == WebSearch::Provider::Disabled) {
        s.webSearchProvider = QStringLiteral("duckduckgo");
    }
    s.webSearchApiKey = cred(u"web-search-api-key"_s, u"WebSearchApiKey"_s, g);
    s.webSearchEndpoint = g.readEntry(u"WebSearchEndpoint"_s);
    s.webSearchMaxResults = g.readEntry(u"WebSearchMaxResults"_s, 5);
    s.webSearchTimeoutMs = g.readEntry(u"WebSearchTimeoutMs"_s, 20000);
    // Checkpoints
    s.checkpointsEnabled = g.readEntry(u"CheckpointsEnabled"_s, true);
    s.checkpointRetention = g.readEntry(u"CheckpointRetention"_s, 20);
    // Subtasks
    s.maxSubtaskDepth = g.readEntry(u"MaxSubtaskDepth"_s, 2);
    s.maxParallelSubtasks = g.readEntry(u"MaxParallelSubtasks"_s, 3);
    s.agentRoster = g.readEntry(u"AgentRoster"_s, QString());
    s.subtaskTimeoutMs = g.readEntry(u"SubtaskTimeoutMs"_s, 300000);
    // Two-model orchestration. Stored as one JSON entry so the pair is copied
    // and migrated as a unit; a malformed entry degrades to the defaults
    // instead of rejecting the rest of the configuration.
    const QString orchestrationJson = g.readEntry(u"Orchestration"_s, QString());
    if (!orchestrationJson.trimmed().isEmpty()) {
        const QJsonDocument document = QJsonDocument::fromJson(orchestrationJson.toUtf8());
        if (document.isObject()) {
            s.orchestration = orchestrationFromJson(document.object());
        } else {
            qWarning() << "KateAI: ignoring malformed Orchestration configuration";
        }
    }
    // Appearance
    s.themeSource = g.readEntry(u"ThemeSource"_s, QStringLiteral("preset"));
    if (s.themeSource != u"editor"_s) {
        s.themeSource = u"preset"_s;
    }
    s.themePreset = g.readEntry(u"ThemePreset"_s, QStringLiteral("kateai-dark"));
    s.themeOverrides = g.readEntry(u"ThemeOverrides"_s, QString());
    // Voice prompting
    s.voiceProvider = g.readEntry(u"VoiceProvider"_s, QStringLiteral("auto"));
    if (s.voiceProvider != u"auto"_s && s.voiceProvider != u"openai"_s
        && s.voiceProvider != u"openai_compatible"_s && s.voiceProvider != u"local_cli"_s) {
        s.voiceProvider = QStringLiteral("auto");
    }
    s.voiceApiKey = cred(u"voice-api-key"_s, u"VoiceApiKey"_s, g);
    s.voiceEndpoint = g.readEntry(u"VoiceEndpoint"_s, QString());
    s.voiceModel = g.readEntry(u"VoiceModel"_s, QStringLiteral("whisper-1"));
    s.voiceLanguage = g.readEntry(u"VoiceLanguage"_s, QString());
    s.voiceLocalCommand = g.readEntry(u"VoiceLocalCommand"_s, QString());
    s.voiceInputDevice = g.readEntry(u"VoiceInputDevice"_s, QString());
    s.voiceNoiseRemoval = g.readEntry(u"VoiceNoiseRemoval"_s, true);
    s.voiceAutoSend = g.readEntry(u"VoiceAutoSend"_s, true);
    // Behavioural toggles and budgets. These used to be dropped by save(), so
    // any value the UI wrote reverted to the struct default on the next start.
    s.toolCallTimeoutMs = g.readEntry(u"ToolCallTimeoutMs"_s, 120000);
    s.structuredThinking = g.readEntry(u"StructuredThinking"_s, true);
    s.structuredPlanning = g.readEntry(u"StructuredPlanning"_s, true);
    s.showPlanAsChecklist = g.readEntry(u"ShowPlanAsChecklist"_s, true);
    s.maxThinkingTokens = g.readEntry(u"MaxThinkingTokens"_s, 4096);
    s.maxPlanSteps = g.readEntry(u"MaxPlanSteps"_s, 15);
    s.frequencyPenalty = g.readEntry(u"FrequencyPenalty"_s, 0.0);
    s.presencePenalty = g.readEntry(u"PresencePenalty"_s, 0.0);
    s.requireVerification = g.readEntry(u"RequireVerification"_s, true);
    s.maxVerificationAttempts = g.readEntry(u"MaxVerificationAttempts"_s, 2);
    s.telemetryEnabled = g.readEntry(u"TelemetryEnabled"_s, false);
    s.telemetryEndpoint = g.readEntry(u"TelemetryEndpoint"_s, QString());
    s.telemetryContentCapture = g.readEntry(u"TelemetryContentCapture"_s, false);
    s.costBudgetUsd = g.readEntry(u"CostBudgetUsd"_s, 0.0);
    s.enableAutoRetry = g.readEntry(u"EnableAutoRetry"_s, true);
    s.maxRetryAttempts = g.readEntry(u"MaxRetryAttempts"_s, 4);
    s.baseRetryDelaySeconds = g.readEntry(u"BaseRetryDelaySeconds"_s, 5);
    s.maxRetryDelaySeconds = g.readEntry(u"MaxRetryDelaySeconds"_s, 300);
    s.retryStrategy = g.readEntry(u"RetryStrategy"_s, u"exponential"_s);
    // Validate contextCompressionLevel (0=full, 1=summary, 2=minimal, 3=ultra-minimal)
    s.contextCompressionLevel = qBound(0, s.contextCompressionLevel, 3);
    if (s.maxModelRequests < 0) {
        s.maxModelRequests = 0;
    }
    if (s.maxToolCalls < 0) {
        s.maxToolCalls = 0;
    }
    if (s.requestsPerMinute < 1) {
        s.requestsPerMinute = 1;
    }
    if (s.requestsPerMinute > 60) {
        s.requestsPerMinute = 60;
    }
    // Keep the legacy field coherent for older callers.
    s.maxIterations = s.maxToolCalls;
    if (s.bashTimeoutMs < 1000) {
        s.bashTimeoutMs = 1000;
    }
    s.checkpointRetention = qBound(2, s.checkpointRetention, 500);
    s.maxSubtaskDepth = qBound(0, s.maxSubtaskDepth, 5);
    s.maxParallelSubtasks = qBound(1, s.maxParallelSubtasks, 12);
    s.subtaskTimeoutMs = qBound(10000, s.subtaskTimeoutMs, 30 * 60 * 1000);
    s.mcpTimeoutMs = qBound(1000, s.mcpTimeoutMs, 30 * 60 * 1000);
    s.webSearchMaxResults = qBound(1, s.webSearchMaxResults, 20);
    s.webSearchTimeoutMs = qBound(1000, s.webSearchTimeoutMs, 120000);
    // Completion budgets: the per-minute ceiling protects a metered key from
    // an auto-trigger loop, and a zero context budget would make every
    // completion request carry an empty prompt.
    s.completionRequestsPerMinute = qBound(1, s.completionRequestsPerMinute, 120);
    s.completionContextPrefixChars = qBound(1, s.completionContextPrefixChars, 100000);
    s.completionContextSuffixChars = qBound(1, s.completionContextSuffixChars, 100000);
    s.completionAutoTriggerDelayMs = qBound(100, s.completionAutoTriggerDelayMs, 10000);
    // The fields above are bounded, and the behavioural ones must be too: a
    // hand-edited or migrated config must not be able to store a zero budget, a
    // plan with no steps, or a temperature no provider accepts.
    s.toolCallTimeoutMs = qBound(1000, s.toolCallTimeoutMs, 30 * 60 * 1000);
    s.maxThinkingTokens = qBound(0, s.maxThinkingTokens, 200000);
    s.maxPlanSteps = qBound(1, s.maxPlanSteps, 50);
    s.maxVerificationAttempts = qBound(0, s.maxVerificationAttempts, 10);
    s.costBudgetUsd = qMax(0.0, s.costBudgetUsd);
    s.telemetryEndpoint = s.telemetryEndpoint.trimmed();
    s.frequencyPenalty = qBound(-2.0, s.frequencyPenalty, 2.0);
    s.presencePenalty = qBound(-2.0, s.presencePenalty, 2.0);
    // Generation temperature, not the adaptive pair below.
    if (s.temperature < 0.0) {
        s.temperature = 0.0;
    }
    s.maxRetryAttempts = qBound(1, s.maxRetryAttempts, 10);
    s.baseRetryDelaySeconds = qBound(1, s.baseRetryDelaySeconds, 60);
    // The length budgets need a lower bound: a negative value would empty the
    // system prompt or the editor context without saying so.
    s.maxEditorContextLength = qBound(1, s.maxEditorContextLength, 1000000);
    s.maxProjectInstructionsLength = qBound(1, s.maxProjectInstructionsLength, 1000000);
    s.maxSystemPromptLength = qBound(1, s.maxSystemPromptLength, 1000000);
    // maxThinkingTokens and maxPlanSteps are already bounded earlier; a
    // second pass used to override those bounds (a deliberate 0 became 1,
    // and the 200k thinking cap became 1M), so each field is bounded once.
    // 0 means "no limit" for the two budgets, so only the positive values
    // are bounded.
    if (s.maxToolCalls > 0) {
        s.maxToolCalls = qBound(1, s.maxToolCalls, 1000);
    }
    if (s.maxModelRequests > 0) {
        s.maxModelRequests = qBound(1, s.maxModelRequests, 1000);
    }
    // The sampling parameters have an upper bound: a temperature above 2 is
    // not a temperature.
    s.temperature = qBound(0.0, s.temperature, 2.0);
    s.topP = qBound(0.0, s.topP, 1.0);
    // 0 is the documented "no cap" value the retry maths keys off, so only the
    // positive entries are bounded.
    if (s.maxRetryDelaySeconds != 0) {
        s.maxRetryDelaySeconds = qBound(1, s.maxRetryDelaySeconds, 3600);
    }
    // Unbounded ints from hand-edited configs must not become negative budgets
    // or unlimited retention. 0 keeps its documented "default/unlimited"
    // meaning where the code already handles it (llmclient checks >0,
    // pruneOldConversations treats <=0 as unlimited, so clamp lower bound 1
    // for the retention/count fields).
    if (s.maxTokens < 0) {
        s.maxTokens = 0;
    }
    if (s.maxTokens > 200000) {
        s.maxTokens = 200000;
    }
    s.verbosity = qBound(0, s.verbosity, 3);
    s.maxSavedConversations = qBound(0, s.maxSavedConversations, 1000);
    s.maxExpandedToolCards = qBound(0, s.maxExpandedToolCards, 100);
    s.maxGraphNodes = qBound(1, s.maxGraphNodes, 10000);
    s.maxGraphEdges = qBound(1, s.maxGraphEdges, 50000);
    s.contextWindow = g.readEntry(u"ContextWindow"_s, 0);
    s.keepRecentTokens = g.readEntry(u"KeepRecentTokens"_s, 0);
    s.contextWindowReserve = g.readEntry(u"ContextWindowReserve"_s, 8192);
    s.compressOldMessages = g.readEntry(u"CompressOldMessages"_s, true);
    if (s.contextWindow < 0) {
        s.contextWindow = 0;
    }
    if (s.keepRecentTokens < 0) {
        s.keepRecentTokens = 0;
    }
    if (s.contextWindowReserve < 0) {
        s.contextWindowReserve = 0;
    }
    if (s.contextWindowReserve > 1000000) {
        s.contextWindowReserve = 1000000;
    }
    return s;
}

void SettingsStore::save(const Settings &settings)
{
    KConfigGroup g = group();
    g.writeEntry(u"Provider"_s, providerId(settings.provider));
    // Credentials are persisted through the secure store, never in the main
    // config file. Clear any legacy plaintext copy at the same time. A failed
    // store is reported: silently dropping a key would look like the user's
    // provider stopped authenticating for no reason.
    const auto storeCredential = [](const QString &id, const QString &secret) {
        QString error;
        if (!CredentialStore::store(id, secret, &error)) {
            qWarning() << "KateAI: could not store credential" << id << ":" << error;
        }
    };
    storeCredential(u"grok-api-key"_s, settings.grokApiKey);
    storeCredential(u"openai-api-key"_s, settings.openaiApiKey);
    storeCredential(u"openrouter-api-key"_s, settings.openrouterApiKey);
    storeCredential(u"deepseek-api-key"_s, settings.deepseekApiKey);
    storeCredential(u"openai-compatible-api-key"_s, settings.openaiCompatibleApiKey);
    storeCredential(u"claude-compatible-api-key"_s, settings.claudeCompatibleApiKey);
    storeCredential(u"kilo-api-key"_s, settings.kiloApiKey);
    storeCredential(u"acp-api-key"_s, settings.acpApiKey);
    g.deleteEntry(u"GrokApiKey"_s);
    g.deleteEntry(u"OpenAIApiKey"_s);
    g.deleteEntry(u"OpenRouterApiKey"_s);
    g.deleteEntry(u"DeepSeekApiKey"_s);
    g.deleteEntry(u"OpenAICompatibleApiKey"_s);
    g.deleteEntry(u"ClaudeCompatibleApiKey"_s);
    g.deleteEntry(u"KiloApiKey"_s);
    g.deleteEntry(u"AcpApiKey"_s);
    g.writeEntry(u"AcpInstalledAgents"_s, settings.acpInstalledAgents);
    g.writeEntry(u"AcpAgentModels"_s, settings.acpAgentModels);
    g.writeEntry(u"AcpAgentCommands"_s, settings.acpAgentCommands);
    storeCredential(u"opencode-api-key"_s, settings.opencodeApiKey);
    g.deleteEntry(u"OpenCodeApiKey"_s);
    storeCredential(u"lumo-api-key"_s, settings.lumoApiKey);
    g.deleteEntry(u"LumoApiKey"_s);
    g.writeEntry(u"LumoModel"_s, settings.lumoModel);
    g.writeEntry(u"LumoUrl"_s, settings.lumoUrl);
    g.writeEntry(u"OpenCodeModel"_s, settings.opencodeModel);
    g.writeEntry(u"OpenCodePlan"_s, openCodePlanId(settings.opencodePlan));
    g.writeEntry(u"OpenCodeUrl"_s, settings.opencodeUrl);
    g.writeEntry(u"GrokModel"_s, settings.grokModel);
    g.writeEntry(u"OpenAIModel"_s, settings.openaiModel);
    g.writeEntry(u"OpenRouterModel"_s, settings.openrouterModel);
    g.writeEntry(u"DeepSeekModel"_s, settings.deepseekModel);
    g.writeEntry(u"OpenAICompatibleModel"_s, settings.openaiCompatibleModel);
    g.writeEntry(u"ClaudeCompatibleModel"_s, settings.claudeCompatibleModel);
    g.writeEntry(u"KiloModel"_s, settings.kiloModel);
    g.writeEntry(u"AcpModel"_s, settings.acpModel);
    g.writeEntry(u"AcpEffort"_s, settings.acpEffort);
    g.writeEntry(u"DeepSeekUrl"_s, settings.deepseekUrl);
    g.writeEntry(u"OpenAICompatibleUrl"_s, settings.openaiCompatibleUrl);
    g.writeEntry(u"ClaudeCompatibleUrl"_s, settings.claudeCompatibleUrl);
    g.writeEntry(u"AcpUrl"_s, settings.acpUrl);
    g.writeEntry(u"AcpCommand"_s, settings.acpCommand);
    g.writeEntry(u"AcpArgs"_s, settings.acpArgs);
    g.writeEntry(u"AcpAgentId"_s, settings.acpAgentId);
    g.writeEntry(u"AcpApiKeyEnv"_s, settings.acpApiKeyEnv);
    g.writeEntry(u"ApiFormat"_s, apiFormatId(settings.apiFormat));
    g.writeEntry(u"PermissionMode"_s, permissionModeId(settings.permissionMode));
    g.writeEntry(u"AcceptAllAcpTools"_s, settings.acceptAllAcpTools);
    g.writeEntry(u"TlsPostQuantum"_s, settings.tlsPostQuantum);
    g.writeEntry(u"Sandbox"_s, sandboxProfileId(settings.sandbox));
    g.writeEntry(u"MaxModelRequests"_s, settings.maxModelRequests);
    g.writeEntry(u"MaxToolCalls"_s, settings.maxToolCalls);
    g.writeEntry(u"RequestsPerMinute"_s, settings.requestsPerMinute);
    // Preserve the old key for downgraded clients: only overwrite when the new
    // value is set, so a first save with maxToolCalls==0 does not erase a
    // legacy budget another version relies on.
    if (settings.maxToolCalls > 0) {
        g.writeEntry(u"MaxIterations"_s, settings.maxToolCalls);
    }
    g.writeEntry(u"BashTimeoutMs"_s, settings.bashTimeoutMs);
    g.writeEntry(u"PlanMode"_s, settings.planMode);
        g.writeEntry(u"AgentMode"_s, settings.agentMode);
        g.writeEntry(u"AutoApproveTools"_s, settings.autoApproveTools);
        g.writeEntry(u"LoadAgentRules"_s, settings.loadAgentRules);
        g.writeEntry(u"GlobalRules"_s, settings.globalRules);
    g.writeEntry(u"LoadProjectInstructions"_s, settings.loadProjectInstructions);
    g.writeEntry(u"ThinkingMode"_s, settings.thinkingMode);
    g.writeEntry(u"ExtraSystemPrompt"_s, settings.extraSystemPrompt);
    g.writeEntry(u"ExtraDenyGlobs"_s, settings.extraDenyGlobs);
    g.writeEntry(u"AllowReadsOutsideWorkspace"_s, settings.allowReadsOutsideWorkspace);
    g.writeEntry(u"EditInBuffer"_s, settings.editInBuffer);
    g.writeEntry(u"EditBannersEnabled"_s, settings.editBannersEnabled);
    g.writeEntry(u"CompletionEnabled"_s, settings.completionEnabled);
    g.writeEntry(u"CompletionTrigger"_s, settings.completionTrigger);
    g.writeEntry(u"CompletionRenderMode"_s, settings.completionRenderMode);
    g.writeEntry(u"CompletionModel"_s, settings.completionModel);
    g.writeEntry(u"CompletionRequestsPerMinute"_s, settings.completionRequestsPerMinute);
    g.writeEntry(u"CompletionContextPrefixChars"_s, settings.completionContextPrefixChars);
    g.writeEntry(u"CompletionContextSuffixChars"_s, settings.completionContextSuffixChars);
    g.writeEntry(u"CompletionAutoTriggerDelayMs"_s, settings.completionAutoTriggerDelayMs);
    
    // Save context compression settings
    g.writeEntry(u"ContextCompressionLevel"_s, settings.contextCompressionLevel);
    g.writeEntry(u"MaxGraphNodes"_s, settings.maxGraphNodes);
    g.writeEntry(u"MaxGraphEdges"_s, settings.maxGraphEdges);
    g.writeEntry(u"CompressProjectGraph"_s, settings.compressProjectGraph);
    g.writeEntry(u"CompressEditorContext"_s, settings.compressEditorContext);
    g.writeEntry(u"MaxEditorContextLength"_s, settings.maxEditorContextLength);
    g.writeEntry(u"CompressProjectInstructions"_s, settings.compressProjectInstructions);
    g.writeEntry(u"MaxProjectInstructionsLength"_s, settings.maxProjectInstructionsLength);
    g.writeEntry(u"CompressSystemPrompt"_s, settings.compressSystemPrompt);
    g.writeEntry(u"MaxSystemPromptLength"_s, settings.maxSystemPromptLength);
    // Save optimal intelligence parameters
    g.writeEntry(u"Temperature"_s, settings.temperature);
    g.writeEntry(u"TopP"_s, settings.topP);
    g.writeEntry(u"MaxTokens"_s, settings.maxTokens);
    g.writeEntry(u"ReasoningEffort"_s, settings.reasoningEffort);
    g.writeEntry(u"SelfCritique"_s, settings.selfCritique);
    g.writeEntry(u"ParallelToolCalls"_s, settings.parallelToolCalls);
    g.writeEntry(u"Verbosity"_s, settings.verbosity);
    g.writeEntry(u"AutoCollapseThinking"_s, settings.autoCollapseThinking);
    g.writeEntry(u"MaxSavedConversations"_s, settings.maxSavedConversations);
    g.writeEntry(u"MaxExpandedToolCards"_s, settings.maxExpandedToolCards);
    // MCP
    g.writeEntry(u"McpEnabled"_s, settings.mcpEnabled);
    g.writeEntry(u"McpAutoConnect"_s, settings.mcpAutoConnect);
    g.writeEntry(u"McpTimeoutMs"_s, settings.mcpTimeoutMs);
    g.writeEntry(u"WebSearchProvider"_s, settings.webSearchProvider);
    storeCredential(u"web-search-api-key"_s, settings.webSearchApiKey);
    g.deleteEntry(u"WebSearchApiKey"_s);
    g.writeEntry(u"WebSearchEndpoint"_s, settings.webSearchEndpoint);
    g.writeEntry(u"WebSearchMaxResults"_s, settings.webSearchMaxResults);
    g.writeEntry(u"WebSearchTimeoutMs"_s, settings.webSearchTimeoutMs);
    // Checkpoints
    g.writeEntry(u"CheckpointsEnabled"_s, settings.checkpointsEnabled);
    g.writeEntry(u"CheckpointRetention"_s, settings.checkpointRetention);
    // Subtasks
    g.writeEntry(u"MaxSubtaskDepth"_s, settings.maxSubtaskDepth);
    g.writeEntry(u"MaxParallelSubtasks"_s, settings.maxParallelSubtasks);
    g.writeEntry(u"AgentRoster"_s, settings.agentRoster);
    g.writeEntry(u"SubtaskTimeoutMs"_s, settings.subtaskTimeoutMs);
    g.writeEntry(u"Orchestration"_s,
                 QString::fromUtf8(QJsonDocument(orchestrationToJson(settings.orchestration))
                                       .toJson(QJsonDocument::Compact)));
    // Appearance
    g.writeEntry(u"ThemeSource"_s, settings.themeSource);
    g.writeEntry(u"ThemePreset"_s, settings.themePreset);
    g.writeEntry(u"ThemeOverrides"_s, settings.themeOverrides);
    // Voice prompting
    g.writeEntry(u"VoiceProvider"_s, settings.voiceProvider);
    storeCredential(u"voice-api-key"_s, settings.voiceApiKey);
    g.deleteEntry(u"VoiceApiKey"_s);
    g.writeEntry(u"VoiceEndpoint"_s, settings.voiceEndpoint);
    g.writeEntry(u"VoiceModel"_s, settings.voiceModel);
    g.writeEntry(u"VoiceLanguage"_s, settings.voiceLanguage);
    g.writeEntry(u"VoiceLocalCommand"_s, settings.voiceLocalCommand);
    g.writeEntry(u"VoiceInputDevice"_s, settings.voiceInputDevice);
    g.writeEntry(u"VoiceNoiseRemoval"_s, settings.voiceNoiseRemoval);
    g.writeEntry(u"VoiceAutoSend"_s, settings.voiceAutoSend);
    // Keep every field the UI can write, so a restart restores the same
    // configuration instead of silently falling back to struct defaults.
    g.writeEntry(u"ToolCallTimeoutMs"_s, settings.toolCallTimeoutMs);
    g.writeEntry(u"StructuredThinking"_s, settings.structuredThinking);
    g.writeEntry(u"StructuredPlanning"_s, settings.structuredPlanning);
    g.writeEntry(u"ShowPlanAsChecklist"_s, settings.showPlanAsChecklist);
    g.writeEntry(u"MaxThinkingTokens"_s, settings.maxThinkingTokens);
    g.writeEntry(u"MaxPlanSteps"_s, settings.maxPlanSteps);
    g.writeEntry(u"FrequencyPenalty"_s, settings.frequencyPenalty);
    g.writeEntry(u"PresencePenalty"_s, settings.presencePenalty);
    g.writeEntry(u"RequireVerification"_s, settings.requireVerification);
    g.writeEntry(u"MaxVerificationAttempts"_s, settings.maxVerificationAttempts);
    g.writeEntry(u"TelemetryEnabled"_s, settings.telemetryEnabled);
    g.writeEntry(u"TelemetryEndpoint"_s, settings.telemetryEndpoint);
    g.writeEntry(u"TelemetryContentCapture"_s, settings.telemetryContentCapture);
    g.writeEntry(u"CostBudgetUsd"_s, settings.costBudgetUsd);
    g.writeEntry(u"EnableAutoRetry"_s, settings.enableAutoRetry);
    g.writeEntry(u"MaxRetryAttempts"_s, settings.maxRetryAttempts);
    g.writeEntry(u"BaseRetryDelaySeconds"_s, settings.baseRetryDelaySeconds);
    g.writeEntry(u"MaxRetryDelaySeconds"_s, settings.maxRetryDelaySeconds);
    g.writeEntry(u"RetryStrategy"_s, settings.retryStrategy);
    g.writeEntry(u"ContextWindow"_s, settings.contextWindow);
    g.writeEntry(u"KeepRecentTokens"_s, settings.keepRecentTokens);
    g.writeEntry(u"ContextWindowReserve"_s, settings.contextWindowReserve);
    g.writeEntry(u"CompressOldMessages"_s, settings.compressOldMessages);
    // Drop settings that no longer have a consumer, so an upgraded config does
    // not keep advertising knobs that do nothing.
    for (const QString &removed : {u"MaxContextMessages"_s, u"IncludeFileContents"_s,
                                   u"MaxFileContentLength"_s, u"SmartContextTruncation"_s,
                                   u"CompressionThreshold"_s}) {
        g.deleteEntry(removed);
    }
    g.writeEntry(u"ConfigVersion"_s, configVersion());

    g.sync();

    // The API keys live in this file in plain text. The file is created with
    // the permissions of the user's umask, which usually leaves it readable
    // by every account on the machine. It is tightened to the owner only.
    const QString configFile = g.config()->name();
    if (!configFile.isEmpty()) {
        QFile file(configFile);
        if (file.exists()) {
            const QFileDevice::Permissions wanted =
                QFileDevice::ReadOwner | QFileDevice::WriteOwner;
            const auto perms = file.permissions();
            // Tighten on any group/other/exec bit, not just read bits; ignore
            // setPermissions failure but warn (backup files *.kateairc~ keep
            // umask perms — KConfig limitation, keys in memory only briefly).
            if ((perms & (QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup
                          | QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther
                          | QFileDevice::ExeOwner))) {
                if (!file.setPermissions(wanted)) {
                    qWarning() << "KateAI: could not tighten permissions on" << configFile;
                }
            }
        }
    }
}

} // namespace KateAi
