/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#pragma once

#include "types.h"
#include "mcp.h"
#include "agentteam.h"

#include <QHash>
#include <QList>
#include <QJsonArray>
#include <QPointer>
#include <QStringList>
#include <QWidget>
#include "llmclient.h"

#include <KTextEditor/ConfigPage>

class QComboBox;
class QCheckBox;
class QLineEdit;
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QDoubleSpinBox;
class QTableWidget;
class QTreeWidget;
class QListWidget;
class QNetworkAccessManager;
class QProcess;
class QTabWidget;

namespace KateAi
{

class KateAiPlugin;
class AcpClient;

class KateAiConfigPage : public KTextEditor::ConfigPage
{
    Q_OBJECT

public:
    KateAiConfigPage(QWidget *parent, KateAiPlugin *plugin);

    ~KateAiConfigPage() override;

    QString name() const override;
    QString fullName() const override;
    QIcon icon() const override;

    void apply() override;
    void reset() override;
    void defaults() override;

    // The MCP server list lives in the workspace, so the view tells the page
    // which workspace is open before the dialog is shown.
    void setWorkspace(const QString &workspace);

private:
    KateAiPlugin *m_plugin = nullptr;

    // --- Lazy tabs -----------------------------------------------------------
    // Opening Settings used to build twelve pages, their tables and their model
    // combos before the user saw the first one. A tab is listed from the start,
    // but its widgets are created the first time it is shown, so the settings
    // dialog costs one tab instead of twelve. A tab that is never opened is
    // never built, and `apply()` then keeps the stored value for its fields.
    enum class Tab {
        Providers = 0,
        AcpRegistry,
        Security,
        Agent,
        Modes,
        Mcp,
        Web,
        Completion,
        Checkpoints,
        AgentTeam,
        Themes,
        Voice,
        Count,
    };

    QTabWidget *m_tabs = nullptr;
    QList<QWidget *> m_tabPages;
    QList<bool> m_tabBuilt;

    static QStringList configTabLabels();
    bool isTabBuilt(Tab tab) const;
    void buildTab(Tab tab);
    void showTab(int index);
    void markChanged();
    QLineEdit *createKeyField();

    QWidget *buildProvidersTab();
    QWidget *buildAcpRegistryTab();
    QWidget *buildSecurityTab();
    QWidget *buildAgentTab();
    QWidget *buildModesTab();
    QWidget *buildMcpTab();
    QWidget *buildWebTab();
    QWidget *buildCompletionTab();
    QWidget *buildCheckpointsTab();
    QWidget *buildAgentTeamTab();
    QWidget *buildThemesTab();
    QWidget *buildVoiceTab();

    void resetProvidersTab();
    Settings currentProviderSettings(Provider provider) const;
    static bool canFetchProviderModels(const Settings &settings, Provider provider);
    void resetSecurityTab();
    void resetAgentTab();
    void resetModesTab();
    void resetMcpTab();
    void resetWebTab();
    void resetCompletionTab();
    void resetCheckpointsTab();
    void resetAgentTeamTab();
    void resetThemesTab();
    void resetVoiceTab();

    // Providers
    QComboBox *m_provider = nullptr;
    QLineEdit *m_grokKey = nullptr;
    QLineEdit *m_openaiKey = nullptr;
    QLineEdit *m_openrouterKey = nullptr;
    QLineEdit *m_deepseekKey = nullptr;
    QLineEdit *m_openaiCompatibleKey = nullptr;
    QLineEdit *m_claudeCompatibleKey = nullptr;
    QLineEdit *m_kiloKey = nullptr;
    QLineEdit *m_opencodeKey = nullptr;
    QLineEdit *m_lumoKey = nullptr;
    QLineEdit *m_acpKey = nullptr;
    QComboBox *m_grokModel = nullptr;
    QComboBox *m_openaiModel = nullptr;
    QComboBox *m_openrouterModel = nullptr;
    QComboBox *m_deepseekModel = nullptr;
    QComboBox *m_openaiCompatibleModel = nullptr;
    QComboBox *m_claudeCompatibleModel = nullptr;
    QComboBox *m_kiloModel = nullptr;
    QComboBox *m_opencodeModel = nullptr;
    QComboBox *m_opencodePlan = nullptr;
    QComboBox *m_lumoModel = nullptr;
    QComboBox *m_acpModel = nullptr;
    QComboBox *m_acpEffort = nullptr;
    QLineEdit *m_deepseekUrl = nullptr;
    QLineEdit *m_openaiCompatibleUrl = nullptr;
    QLineEdit *m_claudeCompatibleUrl = nullptr;
    QLineEdit *m_opencodeUrl = nullptr;
    QLineEdit *m_lumoUrl = nullptr;
    QLineEdit *m_acpUrl = nullptr;
    QComboBox *m_acpAgent = nullptr;
    QLineEdit *m_acpCommand = nullptr;
    QLineEdit *m_acpArgs = nullptr;
    QLineEdit *m_acpApiKeyEnv = nullptr;
    QLineEdit *m_acpRegistrySearch = nullptr;
    QLabel *m_acpModelStatus = nullptr;
    QPushButton *m_acpFetchButton = nullptr;
    QListWidget *m_acpRegistryResults = nullptr;
    QLabel *m_acpRegistryStatus = nullptr;
    QNetworkAccessManager *m_acpRegistryNetwork = nullptr;
    QJsonArray m_acpRegistryAgents;
    // The registry is remote and only useful when its tab is opened. Defer the
    // request until then instead of fetching on every Settings open.
    bool m_acpRegistryFetchStarted = false;
    QComboBox *m_apiFormat = nullptr;

    // Two-model orchestration (planner = strong/read-only, executor = cheap).
    QCheckBox *m_orchestrationEnabled = nullptr;
    QComboBox *m_orchestrationPlannerProvider = nullptr;
    QComboBox *m_orchestrationPlannerModel = nullptr;
    QComboBox *m_orchestrationPlannerEffort = nullptr;
    QComboBox *m_orchestrationExecutorProvider = nullptr;
    QComboBox *m_orchestrationExecutorModel = nullptr;
    QComboBox *m_orchestrationExecutorEffort = nullptr;
    QSpinBox *m_orchestrationMaxReplans = nullptr;
    QComboBox *m_orchestrationReviewMode = nullptr;
    void refreshOrchestrationModels();
    void applySelectedAcpPreset();
    // Rebuilds the ACP Agent list from the presets plus the currently installed
    // registry agents, keeping the selection. Called after an install or an
    // uninstall so the combo does not go stale until Kate restarts.
    void refreshAcpAgentCombo();
    void updateAcpNativeEnabled();
    void updateAcpModelCombo();
    void fetchAcpModels();
    void autoFetchAcpModels();
    void invalidateAcpModelCache();

    // Model fetching
    LlmClient *m_modelFetcher = nullptr;
    QPointer<AcpClient> m_acpFetchClient;
    QHash<Provider, QStringList> m_modelCatalog;
    bool m_acpAutoFetchEnabled = true;
    QString m_lastAcpFetchSignature;

    void updateModelCombo(Provider provider);

    // Security
    QComboBox *m_permission = nullptr;
    QCheckBox *m_acceptAllAcpTools = nullptr;
    QComboBox *m_sandbox = nullptr;
    QComboBox *m_tlsPostQuantum = nullptr;
    QSpinBox *m_timeout = nullptr;
    QSpinBox *m_maxExpandedToolCards = nullptr;
    QPlainTextEdit *m_deny = nullptr;
    QCheckBox *m_allowOutsideReads = nullptr;
    QCheckBox *m_editInBuffer = nullptr;
    QCheckBox *m_editBanners = nullptr;

    // --- AI completions at the cursor (the "Completion" tab) -------------
    QCheckBox *m_completionEnabled = nullptr;
    QComboBox *m_completionTrigger = nullptr;
    QComboBox *m_completionRenderMode = nullptr;
    QLineEdit *m_completionModel = nullptr;
    QSpinBox *m_completionRequestsPerMinute = nullptr;
    QSpinBox *m_completionPrefixChars = nullptr;
    QSpinBox *m_completionSuffixChars = nullptr;
    QSpinBox *m_completionAutoDelay = nullptr;

    // Agent
    QSpinBox *m_maxIter = nullptr;
    QSpinBox *m_maxModelRequests = nullptr;
    QSpinBox *m_requestsPerMinute = nullptr;
    QSpinBox *m_maxSavedConversations = nullptr;
    QCheckBox *m_planMode = nullptr;
    QCheckBox *m_projectInstructions = nullptr;
    QPlainTextEdit *m_system = nullptr;
    QComboBox *m_speed = nullptr;
    QCheckBox *m_thinkingMode = nullptr;

    // Compression
    QSpinBox *m_compressionLevel = nullptr;
    QSpinBox *m_maxGraphNodes = nullptr;
    QSpinBox *m_maxGraphEdges = nullptr;
    QCheckBox *m_compressGraph = nullptr;
    QCheckBox *m_compressEditorContext = nullptr;
    QSpinBox *m_maxEditorContextLength = nullptr;
    QCheckBox *m_compressProjectInstructions = nullptr;
    QSpinBox *m_maxProjectInstructionsLength = nullptr;
    QCheckBox *m_compressSystemPrompt = nullptr;
    QSpinBox *m_maxSystemPromptLength = nullptr;

    // Optimal Intelligence Parameters
    QDoubleSpinBox *m_temperature = nullptr;
    QDoubleSpinBox *m_topP = nullptr;
    QSpinBox *m_maxTokens = nullptr;
    QComboBox *m_reasoningEffort = nullptr;
    QCheckBox *m_selfCritique = nullptr;
    QCheckBox *m_parallelToolCalls = nullptr;
    QComboBox *m_verbosity = nullptr;

    // Enhanced Intelligence Parameters
    QCheckBox *m_structuredThinking = nullptr;
    QCheckBox *m_structuredPlanning = nullptr;
    QCheckBox *m_autoCollapseThinking = nullptr;
    QCheckBox *m_showPlanAsChecklist = nullptr;
    QSpinBox *m_maxThinkingTokens = nullptr;
    QSpinBox *m_maxPlanSteps = nullptr;
    QCheckBox *m_requireVerification = nullptr;
    QSpinBox *m_maxVerificationAttempts = nullptr;

    // Telemetry and cost
    QCheckBox *m_telemetryEnabled = nullptr;
    QLineEdit *m_telemetryEndpoint = nullptr;
    QCheckBox *m_telemetryContentCapture = nullptr;
    QDoubleSpinBox *m_costBudget = nullptr;

    // Context Management
    QSpinBox *m_contextWindow = nullptr;
    QSpinBox *m_keepRecentTokens = nullptr;
    QSpinBox *m_contextWindowReserve = nullptr;
    QCheckBox *m_compressOldMessages = nullptr;

    // Modes & Tools
    QComboBox *m_agentMode = nullptr;
    QWidget *m_autoApproveTools = nullptr;
    QHash<QString, QCheckBox *> m_autoApproveBoxes;
    QCheckBox *m_loadAgentRules = nullptr;
    QPlainTextEdit *m_globalRules = nullptr;

    // MCP Servers
    QCheckBox *m_mcpEnabled = nullptr;
    QCheckBox *m_mcpAutoConnect = nullptr;
    QSpinBox *m_mcpTimeout = nullptr;
    QTableWidget *m_mcpServers = nullptr;
    QList<McpServerConfig> m_mcpServerConfigs;

    // Web search
    QComboBox *m_webProvider = nullptr;
    QLineEdit *m_webApiKey = nullptr;
    QLineEdit *m_webEndpoint = nullptr;
    QSpinBox *m_webMaxResults = nullptr;
    QSpinBox *m_webTimeout = nullptr;
    QString m_workspace;

    // Checkpoints & Subtasks
    QCheckBox *m_checkpointsEnabled = nullptr;
    QSpinBox *m_checkpointRetention = nullptr;
    QSpinBox *m_maxSubtaskDepth = nullptr;
    QSpinBox *m_maxParallelSubtasks = nullptr;
    QSpinBox *m_subtaskTimeout = nullptr;

    // Agent Team
    QTreeWidget *m_builtinRoster = nullptr;
    QTableWidget *m_customAgents = nullptr;
    QList<AgentProfile> m_customAgentList;
    void refreshCustomAgentTable();
    void addCustomAgent();
    void editCustomAgent();
    void removeCustomAgent();

    void editMcpServer();
    void addMcpServer();
    void removeMcpServer();
    void refreshMcpServerTable();

    // Appearance / Themes
    QComboBox *m_themeSource = nullptr;
    QComboBox *m_themePreset = nullptr;
    QTableWidget *m_themeColors = nullptr;
    QHash<QString, QString> m_themeOverrideValues;
    void refreshThemeColorTable();
    void pickThemeColor(const QString &key);
    void resetThemeColor(const QString &key);
    void updateThemePresetEnabled();

    // Voice prompting
    QComboBox *m_voiceProvider = nullptr;
    QLineEdit *m_voiceApiKey = nullptr;
    QLineEdit *m_voiceEndpoint = nullptr;
    QLineEdit *m_voiceModel = nullptr;
    QLineEdit *m_voiceLanguage = nullptr;
    QLineEdit *m_voiceLocalCommand = nullptr;
    QLineEdit *m_voiceInputDevice = nullptr;
    QCheckBox *m_voiceNoiseRemoval = nullptr;
    QCheckBox *m_voiceAutoSend = nullptr;
    QLabel *m_voiceMicStatus = nullptr;
    QLabel *m_voiceToolsStatus = nullptr;
    void updateVoiceMicStatus();
    void updateVoiceFieldStates();

    QString getBinaryPlatformKey() const;
};

} // namespace KateAi
