/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "configpage.h"
#include "boundedfile.h"
#include "orchestration.h"
#include "acpinstall.h"
#include "plugin.h"
#include "settings.h"
#include "llmclient.h"
#include "tlspolicy.h"
#include "mcp.h"
#include "modes.h"
#include "agentteam.h"
#include "acpclient.h"
#include "chattheme.h"
#include "voiceinput.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QListWidget>
#include <QTreeWidget>

#include <KLocalizedString>

#include <QColor>
#include <QColorDialog>
#include <QComboBox>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <QDebug>
#include <QSysInfo>

#include <algorithm>
#include <memory>

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{
QString KateAiConfigPage::getBinaryPlatformKey() const
{
    return acpCurrentPlatformKey();
}

QStringList KateAiConfigPage::configTabLabels()
{
    const QStringList labels = {
        i18n("AI Providers"),
        i18n("ACP Registry"),
        i18n("Security & Permissions"),
        i18n("Agent & Context"),
        i18n("Modes & Tools"),
        i18n("MCP Servers"),
        i18n("Web Search"),
        i18n("Completion"),
        i18n("Checkpoints & Subtasks"),
        i18n("Agent Team"),
        i18n("Themes"),
        i18n("Voice"),
    };
    // The labels and the Tab ids are two lists that must not drift apart: a
    // label without an id would be a tab that cannot be built.
    Q_ASSERT(labels.size() == int(Tab::Count));
    return labels;
}

QLineEdit *KateAiConfigPage::createKeyField()
{
    auto *edit = new QLineEdit(this);
    edit->setEchoMode(QLineEdit::Password);
    edit->setClearButtonEnabled(true);
    return edit;
}

void KateAiConfigPage::markChanged()
{
    Q_EMIT changed();
}

bool KateAiConfigPage::isTabBuilt(Tab tab) const
{
    const int id = int(tab);
    return id >= 0 && id < m_tabBuilt.size() && m_tabBuilt.at(id);
}

void KateAiConfigPage::buildTab(Tab tab)
{
    const int id = int(tab);
    if (id < 0 || id >= m_tabPages.size() || m_tabBuilt.at(id)) {
        return;
    }
    // Mark the tab first: building can reorder the tab bar and re-emit
    // currentChanged, which must not re-enter this tab.
    m_tabBuilt[id] = true;

    QWidget *page = nullptr;
    switch (tab) {
    case Tab::Providers:
        page = buildProvidersTab();
        break;
    case Tab::AcpRegistry:
        page = buildAcpRegistryTab();
        break;
    case Tab::Security:
        page = buildSecurityTab();
        break;
    case Tab::Agent:
        page = buildAgentTab();
        break;
    case Tab::Modes:
        page = buildModesTab();
        break;
    case Tab::Mcp:
        page = buildMcpTab();
        break;
    case Tab::Web:
        page = buildWebTab();
        break;
    case Tab::Completion:
        page = buildCompletionTab();
        break;
    case Tab::Checkpoints:
        page = buildCheckpointsTab();
        break;
    case Tab::AgentTeam:
        page = buildAgentTeamTab();
        break;
    case Tab::Themes:
        page = buildThemesTab();
        break;
    case Tab::Voice:
        page = buildVoiceTab();
        break;
    case Tab::Count:
        break;
    }
    if (!page) {
        return;
    }
    page->setProperty("kateaiConfigTab", id);

    // Swap the built page in where its placeholder was, keeping the tab's
    // position (the user may have reordered it) and its current state.
    QWidget *placeholder = m_tabPages.at(id);
    const int index = m_tabs->indexOf(placeholder);
    if (index < 0) {
        return;
    }
    m_tabPages[id] = page;
    const QString label = m_tabs->tabText(index);
    const bool wasCurrent = m_tabs->currentIndex() == index;
    {
        // Replacing the page is not the user switching tabs.
        const QSignalBlocker block(m_tabs);
        m_tabs->removeTab(index);
        m_tabs->insertTab(index, page, label);
        if (wasCurrent) {
            m_tabs->setCurrentIndex(index);
        }
    }
    placeholder->deleteLater();
}

void KateAiConfigPage::showTab(int index)
{
    QWidget *page = m_tabs->widget(index);
    if (!page) {
        return;
    }
    const QVariant id = page->property("kateaiConfigTab");
    if (!id.isValid()) {
        return;
    }
    buildTab(static_cast<Tab>(id.toInt()));
}

QWidget *KateAiConfigPage::buildProvidersTab()
{
    // ==========================================
    // TAB 1: AI Providers & Models
    // ==========================================
    auto *providersScroll = new QScrollArea(m_tabs);
    providersScroll->setWidgetResizable(true);
    providersScroll->setFrameShape(QFrame::NoFrame);
    auto *providersWidget = new QWidget(providersScroll);
    auto *providersLayout = new QVBoxLayout(providersWidget);
    providersLayout->setContentsMargins(8, 8, 8, 8);
    providersLayout->setSpacing(10);

    // Default provider dropdown
    auto *defaultProviderForm = new QFormLayout;
    m_provider = new QComboBox(providersWidget);
    m_provider->addItem(providerLabel(Provider::Grok), providerId(Provider::Grok));
    m_provider->addItem(providerLabel(Provider::OpenAI), providerId(Provider::OpenAI));
    m_provider->addItem(providerLabel(Provider::OpenRouter), providerId(Provider::OpenRouter));
    m_provider->addItem(providerLabel(Provider::DeepSeek), providerId(Provider::DeepSeek));
    m_provider->addItem(providerLabel(Provider::OpenAICompatible), providerId(Provider::OpenAICompatible));
    m_provider->addItem(providerLabel(Provider::ClaudeCompatible), providerId(Provider::ClaudeCompatible));
        m_provider->addItem(providerLabel(Provider::OpenCode), providerId(Provider::OpenCode));
    m_provider->addItem(providerLabel(Provider::Lumo), providerId(Provider::Lumo));
    m_provider->addItem(providerLabel(Provider::Acp), providerId(Provider::Acp));
    defaultProviderForm->addRow(i18n("Default Provider:"), m_provider);
    providersLayout->addLayout(defaultProviderForm);

    auto addProviderGroup = [&](const QString &title, QLineEdit *key, QComboBox *model,
                                QLineEdit *url = nullptr, QComboBox *plan = nullptr) {
        auto *group = new QGroupBox(title, providersWidget);
        auto *gForm = new QFormLayout(group);
        gForm->addRow(i18n("API Key:"), key);
        if (plan) {
            gForm->addRow(i18n("Plan:"), plan);
        }
        gForm->addRow(i18n("Default Model:"), model);
        if (url) {
            gForm->addRow(i18n("Endpoint URL:"), url);
        }
        providersLayout->addWidget(group);
    };

    auto makeModelCombo = [this, providersWidget]() {
        auto *combo = new QComboBox(providersWidget);
        combo->setEditable(true);
        combo->setInsertPolicy(QComboBox::NoInsert);
        return combo;
    };

    m_grokKey = createKeyField();
    m_grokModel = makeModelCombo();
    addProviderGroup(i18n("xAI (Grok)"), m_grokKey, m_grokModel);

    m_openaiKey = createKeyField();
    m_openaiModel = makeModelCombo();
    addProviderGroup(i18n("OpenAI"), m_openaiKey, m_openaiModel);

    m_openrouterKey = createKeyField();
    m_openrouterModel = makeModelCombo();
    addProviderGroup(i18n("OpenRouter"), m_openrouterKey, m_openrouterModel);

    m_deepseekKey = createKeyField();
    m_deepseekModel = makeModelCombo();
    m_deepseekUrl = new QLineEdit(this);
    m_deepseekUrl->setPlaceholderText(u"https://api.deepseek.com"_s);
    addProviderGroup(i18n("DeepSeek"), m_deepseekKey, m_deepseekModel, m_deepseekUrl);

    m_openaiCompatibleKey = createKeyField();
    m_openaiCompatibleModel = makeModelCombo();
    m_openaiCompatibleUrl = new QLineEdit(this);
    m_openaiCompatibleUrl->setPlaceholderText(u"http://localhost:11434/v1"_s);
    addProviderGroup(i18n("OpenAI Compatible (Ollama, LocalAI, vLLM)"), m_openaiCompatibleKey, m_openaiCompatibleModel, m_openaiCompatibleUrl);

    m_claudeCompatibleKey = createKeyField();
    m_claudeCompatibleModel = makeModelCombo();
    m_claudeCompatibleUrl = new QLineEdit(this);
    m_claudeCompatibleUrl->setPlaceholderText(u"https://api.anthropic.com/v1"_s);
    addProviderGroup(i18n("Claude Compatible (Anthropic, Bedrock)"), m_claudeCompatibleKey, m_claudeCompatibleModel, m_claudeCompatibleUrl);

        m_opencodeKey = createKeyField();
        m_opencodeModel = makeModelCombo();
        m_opencodePlan = new QComboBox(this);
        m_opencodePlan->addItem(openCodePlanLabel(OpenCodePlan::PayAsYouGo),
                                openCodePlanId(OpenCodePlan::PayAsYouGo));
        m_opencodePlan->addItem(openCodePlanLabel(OpenCodePlan::Go),
                                openCodePlanId(OpenCodePlan::Go));
        m_opencodePlan->setToolTip(i18n("Choose the OpenCode Console pay-as-you-go gateway, or the Go endpoint shared by Go, Go Plus and Go Teams."));
        m_opencodeUrl = new QLineEdit(this);
        m_opencodeUrl->setPlaceholderText(i18n("Automatic from the selected plan (e.g. %1)", u"https://opencode.ai/inference/v1"_s));
        m_opencodeUrl->setToolTip(i18n("Optional. Leave empty to use the plan's base URL, or enter a custom Console-compatible endpoint."));
        addProviderGroup(i18n("OpenCode (Console models and Go subscription)"),
                         m_opencodeKey, m_opencodeModel, m_opencodeUrl, m_opencodePlan);

    m_lumoKey = createKeyField();
    m_lumoModel = makeModelCombo();
    m_lumoUrl = new QLineEdit(this);
    m_lumoUrl->setPlaceholderText(u"https://lumo-api.proton.me/v1"_s);
    m_lumoUrl->setToolTip(i18n("Optional. Leave empty for the default Proton Lumo endpoint."));
    addProviderGroup(i18n("Proton Lumo (lumo-lite, lumo-max, Apertus)"),
                     m_lumoKey, m_lumoModel, m_lumoUrl);

    m_acpKey = createKeyField();
    m_acpKey->setPlaceholderText(i18n("Optional — most agents use their own CLI login"));
    m_acpModel = makeModelCombo();
    m_acpModel->setPlaceholderText(i18n("Model name (e.g., mistral-large, mistral-small)"));
    m_acpUrl = new QLineEdit(this);
    m_acpUrl->setPlaceholderText(u"http://localhost:8080"_s);
    m_acpAgent = new QComboBox(this);
    for (const AcpAgentPreset &preset : acpAgentChoices(m_plugin->settings())) {
        m_acpAgent->addItem(preset.label, preset.id);
    }
    m_acpCommand = new QLineEdit(this);
    m_acpCommand->setPlaceholderText(u"grok"_s);
    m_acpArgs = new QLineEdit(this);
    m_acpArgs->setPlaceholderText(u"agent stdio"_s);
    m_acpApiKeyEnv = new QLineEdit(this);
    m_acpApiKeyEnv->setPlaceholderText(u"XAI_API_KEY"_s);
    m_acpFetchButton = new QPushButton(i18n("Fetch Models"), this);
    m_acpFetchButton->setToolTip(i18n("Query available models and reasoning levels from the agent"));
    connect(m_acpFetchButton, &QPushButton::clicked, this, &KateAiConfigPage::fetchAcpModels);
    m_acpModelStatus = new QLabel(this);
    m_acpModelStatus->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_acpModelStatus->setStyleSheet(QStringLiteral(u"color: %1; font-size: 11px;").arg(ChatTheme::textMuted()));
    auto *modelRow = new QWidget(this);
    auto *modelLayout = new QHBoxLayout(modelRow);
    modelLayout->setContentsMargins(0, 0, 0, 0);
    modelLayout->addWidget(m_acpModel, 1);
    modelLayout->addWidget(m_acpFetchButton);
    modelLayout->addWidget(m_acpModelStatus);
    // Effort/thought level forced onto the live agent session. The agent's
    // own option ids are the real values (minimal/low/medium/high for some,
    // think_hard/ultrathink-style ids for others), so the combo stays editable
    // and Auto (empty) leaves the agent's default in place.
    m_acpEffort = new QComboBox(this);
    m_acpEffort->setEditable(true);
    m_acpEffort->addItem(i18n("Auto (agent default)"), QString());
    m_acpEffort->addItem(u"minimal"_s, u"minimal"_s);
    m_acpEffort->addItem(u"low"_s, u"low"_s);
    m_acpEffort->addItem(u"medium"_s, u"medium"_s);
    m_acpEffort->addItem(u"high"_s, u"high"_s);
    m_acpEffort->addItem(u"xhigh"_s, u"xhigh"_s);
    m_acpEffort->addItem(u"max"_s, u"max"_s);
    m_acpEffort->setToolTip(i18n("Effort / thinking level pushed to the agent session. "
                                 "Only agents that advertise an effort option honor it; "
                                 "any option id the agent supports can be typed here."));
    m_apiFormat = new QComboBox(providersWidget);
    m_apiFormat->addItem(apiFormatLabel(ApiFormat::AcpNative), apiFormatId(ApiFormat::AcpNative));
    m_apiFormat->addItem(apiFormatLabel(ApiFormat::OpenAICompatible), apiFormatId(ApiFormat::OpenAICompatible));
    m_apiFormat->addItem(apiFormatLabel(ApiFormat::AnthropicCompatible), apiFormatId(ApiFormat::AnthropicCompatible));
    auto *acpGroup = new QGroupBox(i18n("ACP Agent"), providersWidget);
    auto *acpForm = new QFormLayout(acpGroup);
    acpForm->addRow(i18n("API Format:"), m_apiFormat);
    acpForm->addRow(i18n("Agent:"), m_acpAgent);
    acpForm->addRow(i18n("Command:"), m_acpCommand);
    acpForm->addRow(i18n("Arguments:"), m_acpArgs);
    acpForm->addRow(i18n("API Key env:"), m_acpApiKeyEnv);
    acpForm->addRow(i18n("API Key:"), m_acpKey);
    acpForm->addRow(i18n("Default Model:"), modelRow);
    acpForm->addRow(i18n("Effort Level:"), m_acpEffort);
    acpForm->addRow(i18n("Endpoint URL:"), m_acpUrl);
    providersLayout->addWidget(acpGroup);

    // --- Two-model orchestration -------------------------------------------
    auto *orchestrationGroup = new QGroupBox(i18n("Model Orchestration (API providers only)"), providersWidget);
    auto *orchestrationLayout = new QVBoxLayout(orchestrationGroup);
    m_orchestrationEnabled = new QCheckBox(i18n("Use a planner model and an executor model in one turn"), orchestrationGroup);
    orchestrationLayout->addWidget(m_orchestrationEnabled);

    auto *orchestrationForm = new QFormLayout();
    auto *plannerRow = new QWidget(orchestrationGroup);
    auto *plannerLayout = new QHBoxLayout(plannerRow);
    plannerLayout->setContentsMargins(0, 0, 0, 0);
    m_orchestrationPlannerProvider = new QComboBox(plannerRow);
    m_orchestrationPlannerModel = new QComboBox(plannerRow);
    m_orchestrationPlannerModel->setEditable(true);
    m_orchestrationPlannerModel->setInsertPolicy(QComboBox::NoInsert);
    m_orchestrationPlannerEffort = new QComboBox(plannerRow);
    m_orchestrationPlannerEffort->addItem(i18n("Auto"), QString());
    m_orchestrationPlannerEffort->addItem(i18n("Low"), u"low"_s);
    m_orchestrationPlannerEffort->addItem(i18n("Medium"), u"medium"_s);
    m_orchestrationPlannerEffort->addItem(i18n("High"), u"high"_s);
    plannerLayout->addWidget(m_orchestrationPlannerProvider, 1);
    plannerLayout->addWidget(m_orchestrationPlannerModel, 2);
    plannerLayout->addWidget(m_orchestrationPlannerEffort);
    orchestrationForm->addRow(i18n("Planner (read-only):"), plannerRow);

    auto *executorRow = new QWidget(orchestrationGroup);
    auto *executorLayout = new QHBoxLayout(executorRow);
    executorLayout->setContentsMargins(0, 0, 0, 0);
    m_orchestrationExecutorProvider = new QComboBox(executorRow);
    m_orchestrationExecutorModel = new QComboBox(executorRow);
    m_orchestrationExecutorModel->setEditable(true);
    m_orchestrationExecutorModel->setInsertPolicy(QComboBox::NoInsert);
    m_orchestrationExecutorEffort = new QComboBox(executorRow);
    m_orchestrationExecutorEffort->addItem(i18n("Auto"), QString());
    m_orchestrationExecutorEffort->addItem(i18n("Low"), u"low"_s);
    m_orchestrationExecutorEffort->addItem(i18n("Medium"), u"medium"_s);
    m_orchestrationExecutorEffort->addItem(i18n("High"), u"high"_s);
    executorLayout->addWidget(m_orchestrationExecutorProvider, 1);
    executorLayout->addWidget(m_orchestrationExecutorModel, 2);
    executorLayout->addWidget(m_orchestrationExecutorEffort);
    orchestrationForm->addRow(i18n("Executor:"), executorRow);

    m_orchestrationReviewMode = new QComboBox(orchestrationGroup);
    m_orchestrationReviewMode->addItem(i18n("Auto (changes or 3+ steps)"), u"auto"_s);
    m_orchestrationReviewMode->addItem(i18n("Always"), u"always"_s);
    m_orchestrationReviewMode->addItem(i18n("Off"), u"off"_s);
    orchestrationForm->addRow(i18n("Planner review:"), m_orchestrationReviewMode);
    m_orchestrationMaxReplans = new QSpinBox(orchestrationGroup);
    m_orchestrationMaxReplans->setRange(0, 20);
    orchestrationForm->addRow(i18n("Max replans per turn:"), m_orchestrationMaxReplans);
    orchestrationLayout->addLayout(orchestrationForm);

    const QList<Provider> orchestrationProviderList = orchestrationProviders(m_plugin->settings());
    for (QComboBox *combo : {m_orchestrationPlannerProvider, m_orchestrationExecutorProvider}) {
        for (Provider provider : orchestrationProviderList) {
            combo->addItem(providerLabel(provider), providerId(provider));
        }
    }
    auto providerFromCombo = [](QComboBox *combo) {
        return providerFromId(combo->currentData().toString());
    };
    auto repopulateModels = [this, providerFromCombo]() {
        const Provider plannerProvider = providerFromCombo(m_orchestrationPlannerProvider);
        const QString plannerCurrent = m_orchestrationPlannerModel->currentText().trimmed();
        m_orchestrationPlannerModel->clear();
        m_orchestrationPlannerModel->addItems(m_modelCatalog.value(plannerProvider));
        m_orchestrationPlannerModel->setCurrentText(plannerCurrent);

        const Provider executorProvider = providerFromCombo(m_orchestrationExecutorProvider);
        const QString executorCurrent = m_orchestrationExecutorModel->currentText().trimmed();
        m_orchestrationExecutorModel->clear();
        m_orchestrationExecutorModel->addItems(m_modelCatalog.value(executorProvider));
        m_orchestrationExecutorModel->setCurrentText(executorCurrent);
    };
    connect(m_orchestrationPlannerProvider, &QComboBox::currentIndexChanged, this, [repopulateModels]() {
        repopulateModels();
    });
    connect(m_orchestrationExecutorProvider, &QComboBox::currentIndexChanged, this, [repopulateModels]() {
        repopulateModels();
    });
    connect(m_orchestrationEnabled, &QCheckBox::toggled, this, [this](bool enabled) {
        for (QWidget *widget : {static_cast<QWidget *>(m_orchestrationPlannerProvider),
                                static_cast<QWidget *>(m_orchestrationPlannerModel),
                                static_cast<QWidget *>(m_orchestrationPlannerEffort),
                                static_cast<QWidget *>(m_orchestrationExecutorProvider),
                                static_cast<QWidget *>(m_orchestrationExecutorModel),
                                static_cast<QWidget *>(m_orchestrationExecutorEffort),
                                static_cast<QWidget *>(m_orchestrationReviewMode),
                                static_cast<QWidget *>(m_orchestrationMaxReplans)}) {
            widget->setEnabled(enabled);
        }
    });
    providersLayout->addWidget(orchestrationGroup);

    providersLayout->addStretch();
    providersScroll->setWidget(providersWidget);

    connect(m_provider, &QComboBox::currentIndexChanged, this, [this]() {
        markChanged();
        // Refresh models for the newly selected provider using live form inputs
        // (unsaved API keys, custom URLs, and OpenCode plan) so selecting a
        // provider fetches its catalogue immediately.
        const Provider provider = providerFromId(m_provider->currentData().toString());
        if (m_modelFetcher && providerSupportsModelListing(provider)) {
            const Settings s = currentProviderSettings(provider);
            if (canFetchProviderModels(s, provider)) {
                m_modelFetcher->setSettings(s);
                m_modelFetcher->fetchModels(provider);
            }
        }
    });
    connect(m_grokKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_openaiKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_openrouterKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_deepseekKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_openaiCompatibleKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_claudeCompatibleKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_opencodeKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_lumoKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_lumoUrl, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_lumoUrl, &QLineEdit::editingFinished, this, [this]() {
        const Settings s = currentProviderSettings(Provider::Lumo);
        if (m_modelFetcher && canFetchProviderModels(s, Provider::Lumo)) {
            m_modelCatalog.remove(Provider::Lumo);
            updateModelCombo(Provider::Lumo);
            m_modelFetcher->setSettings(s);
            m_modelFetcher->fetchModels(Provider::Lumo);
        }
    });
    connect(m_lumoModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_opencodeUrl, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_opencodePlan, &QComboBox::currentIndexChanged, this, [this]() {
        // The base URL changes with the plan; refresh the catalogue from
        // the selected gateway, not from whichever plan was used before.
        const Settings s = currentProviderSettings(Provider::OpenCode);
        if (m_modelFetcher && canFetchProviderModels(s, Provider::OpenCode)) {
            m_modelFetcher->setSettings(s);
            m_modelCatalog.remove(Provider::OpenCode);
            updateModelCombo(Provider::OpenCode);
            m_modelFetcher->fetchModels(Provider::OpenCode);
        }
        Q_EMIT changed();
    });
    connect(m_opencodeUrl, &QLineEdit::editingFinished, this, [this]() {
        const Settings s = currentProviderSettings(Provider::OpenCode);
        if (m_modelFetcher && canFetchProviderModels(s, Provider::OpenCode)) {
            m_modelFetcher->setSettings(s);
            m_modelCatalog.remove(Provider::OpenCode);
            updateModelCombo(Provider::OpenCode);
            m_modelFetcher->fetchModels(Provider::OpenCode);
        }
    });
    connect(m_opencodeModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_grokModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_openaiModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_openrouterModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_deepseekModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_openaiCompatibleModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_claudeCompatibleModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_acpModel, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &KateAiConfigPage::markChanged);
    connect(m_acpEffort, &QComboBox::currentTextChanged, this, &KateAiConfigPage::markChanged);
    connect(m_deepseekUrl, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_openaiCompatibleUrl, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_claudeCompatibleUrl, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_openaiCompatibleUrl, &QLineEdit::editingFinished, this, [this]() {
        const Settings s = currentProviderSettings(Provider::OpenAICompatible);
        if (m_modelFetcher && canFetchProviderModels(s, Provider::OpenAICompatible)) {
            m_modelCatalog.remove(Provider::OpenAICompatible);
            m_modelFetcher->setSettings(s);
            m_modelFetcher->fetchModels(Provider::OpenAICompatible);
        }
    });
    connect(m_claudeCompatibleUrl, &QLineEdit::editingFinished, this, [this]() {
        const Settings s = currentProviderSettings(Provider::ClaudeCompatible);
        if (m_modelFetcher && canFetchProviderModels(s, Provider::ClaudeCompatible)) {
            m_modelCatalog.remove(Provider::ClaudeCompatible);
            m_modelFetcher->setSettings(s);
            m_modelFetcher->fetchModels(Provider::ClaudeCompatible);
        }
    });
    connect(m_deepseekUrl, &QLineEdit::editingFinished, this, [this]() {
        const Settings s = currentProviderSettings(Provider::DeepSeek);
        if (m_modelFetcher && canFetchProviderModels(s, Provider::DeepSeek)) {
            m_modelCatalog.remove(Provider::DeepSeek);
            m_modelFetcher->setSettings(s);
            m_modelFetcher->fetchModels(Provider::DeepSeek);
        }
    });
    connect(m_acpUrl, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_acpCommand, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_acpArgs, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_acpApiKeyEnv, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_acpAgent, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        applySelectedAcpPreset();
        updateAcpModelCombo();
        Q_EMIT changed();
    });
    connect(m_apiFormat, &QComboBox::currentIndexChanged, this, [this]() {
        updateAcpNativeEnabled();
        Q_EMIT changed();
    });
    // Auto-fetch ACP models when the agent command/args/env change (Zed-style)
    connect(m_acpCommand, &QLineEdit::textChanged, this, &KateAiConfigPage::autoFetchAcpModels);
    connect(m_acpArgs, &QLineEdit::textChanged, this, &KateAiConfigPage::autoFetchAcpModels);
    connect(m_acpApiKeyEnv, &QLineEdit::textChanged, this, &KateAiConfigPage::autoFetchAcpModels);
    // Connect API key changes to fetch models
    auto fetchModelsForProvider = [this](Provider provider, QLineEdit *keyEdit, QComboBox *modelCombo) {
        connect(keyEdit, &QLineEdit::textChanged, this, [this, provider, modelCombo]() {
            const Settings s = currentProviderSettings(provider);
            if (m_modelFetcher && canFetchProviderModels(s, provider)) {
                m_modelFetcher->setSettings(s);
                m_modelFetcher->fetchModels(provider);
            } else {
                const QSignalBlocker blockCombo(modelCombo);
                modelCombo->clear();
                m_modelCatalog.remove(provider);
            }
        });
    };
    fetchModelsForProvider(Provider::Grok, m_grokKey, m_grokModel);
    fetchModelsForProvider(Provider::OpenAI, m_openaiKey, m_openaiModel);
    fetchModelsForProvider(Provider::OpenRouter, m_openrouterKey, m_openrouterModel);
    fetchModelsForProvider(Provider::DeepSeek, m_deepseekKey, m_deepseekModel);
    fetchModelsForProvider(Provider::OpenAICompatible, m_openaiCompatibleKey, m_openaiCompatibleModel);
    fetchModelsForProvider(Provider::ClaudeCompatible, m_claudeCompatibleKey, m_claudeCompatibleModel);
        fetchModelsForProvider(Provider::OpenCode, m_opencodeKey, m_opencodeModel);
    fetchModelsForProvider(Provider::Lumo, m_lumoKey, m_lumoModel);
    resetProvidersTab();
    return providersScroll;
}

QWidget *KateAiConfigPage::buildAcpRegistryTab()
{
    // ==========================================
    // ACP Registry
    // ==========================================
    auto *registryWidget = new QWidget(m_tabs);
    auto *registryLayout = new QVBoxLayout(registryWidget);
    auto *registryIntro = new QLabel(i18n("Find ACP agents in the official registry and install package based agents."), registryWidget);
    registryIntro->setWordWrap(true);
    registryLayout->addWidget(registryIntro);
    auto *registrySearchRow = new QHBoxLayout;
    m_acpRegistrySearch = new QLineEdit(registryWidget);
    m_acpRegistrySearch->setPlaceholderText(i18n("Search agents..."));
    auto *registryRefresh = new QPushButton(i18n("Refresh"), registryWidget);
    registrySearchRow->addWidget(m_acpRegistrySearch, 1);
    registrySearchRow->addWidget(registryRefresh);
    registryLayout->addLayout(registrySearchRow);
    m_acpRegistryResults = new QListWidget(registryWidget);
    registryLayout->addWidget(m_acpRegistryResults, 1);
    m_acpRegistryStatus = new QLabel(registryWidget);
    registryLayout->addWidget(m_acpRegistryStatus);
    auto *registryButtons = new QHBoxLayout;
    auto *registryInstall = new QPushButton(i18n("Install"), registryWidget);
    auto *registryUninstall = new QPushButton(i18n("Uninstall"), registryWidget);
    registryInstall->setEnabled(false);
    registryUninstall->setEnabled(false);
    registryButtons->addWidget(registryInstall);
    registryButtons->addWidget(registryUninstall);
    registryButtons->addStretch();
    registryLayout->addLayout(registryButtons);
    m_acpRegistryNetwork = m_plugin ? m_plugin->networkManager() : nullptr;
    if (!m_acpRegistryNetwork) {
        m_acpRegistryNetwork = new QNetworkAccessManager(this);
    }

    auto refreshRegistry = [this]() {
        m_acpRegistryStatus->setText(i18n("Loading ACP registry…"));
        QNetworkRequest request(QUrl(u"https://cdn.agentclientprotocol.com/registry/v1/latest/registry.json"_s));
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        request.setTransferTimeout(30000);
        QNetworkReply *reply = m_acpRegistryNetwork->get(request);
        reply->setReadBufferSize(4 * 1024 * 1024 + 1);
        connect(reply, &QNetworkReply::finished, this, [this, reply]() {
            // The registry is a small JSON document. A body beyond the cap is
            // treated as a failed fetch rather than parsed or retained.
            constexpr qint64 kMaxRegistryBodyBytes = 4 * 1024 * 1024;
            if (!replyBodyWithinLimit(reply, kMaxRegistryBodyBytes)) {
                reply->deleteLater();
                m_acpRegistryStatus->setText(i18n("Could not load registry: the response is larger than 4 MB."));
                return;
            }
            const QByteArray body = reply->readAll();
            const QString error = reply->errorString();
            const bool ok = reply->error() == QNetworkReply::NoError;
            reply->deleteLater();
            QJsonParseError parseError;
            const QJsonDocument document = QJsonDocument::fromJson(body, &parseError);
            if (!ok || !document.isObject() || !document.object().value(u"agents"_s).isArray()) {
                m_acpRegistryStatus->setText(i18n("Could not load registry: %1", ok ? parseError.errorString() : error));
                return;
            }
            m_acpRegistryAgents = document.object().value(u"agents"_s).toArray();
            int packageAgents = 0;
            for (const QJsonValue &value : m_acpRegistryAgents) {
                const QJsonObject distribution = value.toObject().value(u"distribution"_s).toObject();
                if (distribution.value(u"npx"_s).isObject() || distribution.value(u"uvx"_s).isObject()) {
                    ++packageAgents;
                }
            }
            // Do not hide binary-distributed ACP agents: the registry is the
            // catalogue of every available agent, not only the subset that npm
            // or uv can install on our behalf.
            m_acpRegistryStatus->setText(i18n("Loaded %1 ACP agents (%2 package-installable).",
                                               m_acpRegistryAgents.size(), packageAgents));
            m_acpRegistrySearch->textChanged(m_acpRegistrySearch->text());
        });
    };
    auto showRegistryResults = [this](const QString &query) {
        m_acpRegistryResults->clear();
        const QJsonArray installedAgents = QJsonDocument::fromJson(m_plugin->settings().acpInstalledAgents.toUtf8()).array();
        for (const QJsonValue &value : m_acpRegistryAgents) {
            const QJsonObject agent = value.toObject();
            const QString name = agent.value(u"name"_s).toString();
            const QString description = agent.value(u"description"_s).toString();
            if (!query.isEmpty() && !name.contains(query, Qt::CaseInsensitive)
                && !description.contains(query, Qt::CaseInsensitive)
                && !agent.value(u"id"_s).toString().contains(query, Qt::CaseInsensitive)) continue;
            const QJsonObject distribution = agent.value(u"distribution"_s).toObject();
            QString kind;
            QString package;
            bool installable = false;
            QString installType;
            QJsonObject installInfo;

            if (distribution.value(u"npx"_s).isObject()) {
                kind = u"npx"_s;
                package = distribution.value(u"npx"_s).toObject().value(u"package"_s).toString();
                installable = !package.isEmpty();
                installType = u"npx"_s;
                installInfo = distribution.value(u"npx"_s).toObject();
            } else if (distribution.value(u"uvx"_s).isObject()) {
                kind = u"uvx"_s;
                package = distribution.value(u"uvx"_s).toObject().value(u"package"_s).toString();
                installable = !package.isEmpty();
                installType = u"uvx"_s;
                installInfo = distribution.value(u"uvx"_s).toObject();
            } else if (distribution.value(u"binary"_s).isObject()) {
                kind = i18n("binary");
                const QJsonObject binary = distribution.value(u"binary"_s).toObject();
                installType = u"binary"_s;
                installInfo = binary;
                // Only offer a platform we actually have a binary for. The
                // registry often publishes a subset; enabling Install anyway
                // produced a guaranteed post-click failure.
                installable = binary.value(acpCurrentPlatformKey()).isObject();
                if (!installable) {
                    kind = i18n("binary (not available for this platform)");
                }
            }
            if (kind.isEmpty()) {
                kind = i18n("manual install");
            }
            bool isInstalled = false;
            QString installedVersion;
            for (const QJsonValue &installedValue : installedAgents) {
                if (installedValue.toObject().value(u"id"_s).toString() == agent.value(u"id"_s).toString()) {
                    isInstalled = true;
                    installedVersion = installedValue.toObject().value(u"version"_s).toString();
                    break;
                }
            }
            QString marker;
            if (isInstalled) {
                const QString registryVersion = agent.value(u"version"_s).toString();
                marker = (i18n("  ✓ Installed") + (!registryVersion.isEmpty() && registryVersion != installedVersion
                                                        ? i18n("  (update: %1)", registryVersion)
                                                        : QString()));
            }
            auto *item = new QListWidgetItem(u"%1%2  ·  %3  ·  %4\n%5"_s.arg(name, marker,
                                                                                      agent.value(u"version"_s).toString(),
                                                                                      kind, description),
                                             m_acpRegistryResults);
            item->setData(Qt::UserRole, agent);
            item->setData(Qt::UserRole + 1, isInstalled);
            item->setData(Qt::UserRole + 2, installable);
            item->setData(Qt::UserRole + 3, installType);
            item->setData(Qt::UserRole + 4, installInfo);
            item->setData(Qt::UserRole + 5, installedVersion);
            item->setData(Qt::UserRole + 6, agent.value(u"version"_s).toString());
            item->setToolTip(agent.value(u"license_url"_s).toString());
            if (isInstalled) item->setForeground(QColor(QStringLiteral("#75c991")));
        }
        if (m_acpRegistryResults->count() == 0) m_acpRegistryResults->addItem(i18n("No matching ACP agents."));
    };
    connect(registryRefresh, &QPushButton::clicked, this, refreshRegistry);
    connect(m_acpRegistrySearch, &QLineEdit::textChanged, this, showRegistryResults);
    connect(m_acpRegistryResults, &QListWidget::currentRowChanged, this, [this, registryInstall, registryUninstall](int) {
        const QListWidgetItem *item = m_acpRegistryResults->currentItem();
        if (!item || item->data(Qt::UserRole).toJsonObject().isEmpty()) {
            registryInstall->setEnabled(false);
            registryUninstall->setEnabled(false);
            return;
        }
        const bool alreadyInstalled = item->data(Qt::UserRole + 1).toBool();
        // Binary agents can be reinstalled: entries created before downloads
        // were implemented have a relative command but no unpacked executable.
        const bool isBinary = item->data(Qt::UserRole + 3).toString() == u"binary"_s;
        const QString installedVersion = item->data(Qt::UserRole + 5).toString();
        const QString registryVersion = item->data(Qt::UserRole + 6).toString();
        const bool updateAvailable = !installedVersion.isEmpty() && !registryVersion.isEmpty()
            && installedVersion != registryVersion;
        registryInstall->setEnabled((!alreadyInstalled || isBinary || updateAvailable)
                                    && item->data(Qt::UserRole + 2).toBool());
        registryUninstall->setEnabled(alreadyInstalled);
    });
    connect(registryInstall, &QPushButton::clicked, this, [this, showRegistryResults]() {
        QListWidgetItem *item = m_acpRegistryResults->currentItem();
        if (!item || item->data(Qt::UserRole).toJsonObject().isEmpty()) return;
        const QJsonObject agent = item->data(Qt::UserRole).toJsonObject();
        const QString installType = item->data(Qt::UserRole + 3).toString();
        const QJsonObject installInfo = item->data(Qt::UserRole + 4).toJsonObject();

        if (installType == u"npx"_s || installType == u"uvx"_s) {
            const bool npm = installType == u"npx"_s;
            const QString package = installInfo.value(u"package"_s).toString();
            if (package.isEmpty()) return;
            // Zed-style: no global package install. The launch line runs the
            // package through npx -y / uvx directly (cached by the package
            // manager on first run), pinned to the registry version, so
            // installing never needs write access to the global prefix and
            // never mutates the user's npm/uv state.
            QJsonObject installed = agent;
            QStringList argsList;
            for (const QJsonValue &arg : installInfo.value(u"args"_s).toArray()) argsList.append(arg.toString());
            QJsonArray fullArgs;
            // Pin to the registry version when the entry carries one. npm
            // spells a version as pkg@1.2.3; they are different package
            // managers with different syntax.
            QString pinned = package;
            const QString version = agent.value(u"version"_s).toString().trimmed();
            const bool alreadyPinned = npm ? (package.lastIndexOf(u'@') > 0)
                                           : (package.contains(u"=="_s) || package.lastIndexOf(u'@') > 0);
            if (!version.isEmpty() && !alreadyPinned) {
                const QString suffix = npm ? u"@"_s : u"=="_s;
                pinned = package + suffix + version;
            }
            if (npm) {
                fullArgs.append(u"--yes"_s);
            }
            fullArgs.append(pinned);
            for (const QString &arg : argsList) fullArgs.append(arg);
            installed.insert(u"command"_s, npm ? u"npx"_s : u"uvx"_s);
            installed.insert(u"args"_s, fullArgs);
            installed.insert(u"package"_s, package);
            installed.insert(u"pinnedPackage"_s, pinned);
            installed.insert(u"distributionType"_s, npm ? u"npx"_s : u"uvx"_s);
            QJsonArray agents = QJsonDocument::fromJson(m_plugin->settings().acpInstalledAgents.toUtf8()).array();
            const QString id = agent.value(u"id"_s).toString();
            for (qsizetype i = agents.size() - 1; i >= 0; --i) if (agents.at(i).toObject().value(u"id"_s).toString() == id) agents.removeAt(i);
            agents.append(installed);
            Settings settings = m_plugin->settings();
            settings.acpInstalledAgents = QString::fromUtf8(QJsonDocument(agents).toJson(QJsonDocument::Compact));
            m_plugin->setSettings(settings);
            refreshAcpAgentCombo();
            const QString name = agent.value(u"name"_s).toString();
            m_acpRegistryStatus->setText(npm
                ? i18n("Added %1. Kate uses an installed ACP CLI if available, with npm as a fallback. Select it under ACP in the model selector.", name)
                : i18n("Installed %1 via uvx. Select it under ACP in the model selector.", name));
            showRegistryResults(m_acpRegistrySearch->text());
        } else if (installType == u"binary"_s) {
            auto *installer = new AcpBinaryInstaller(agent, getBinaryPlatformKey(),
                                                     m_acpRegistryNetwork, this);
            installer->setPostQuantumMode(m_plugin->settings().tlsPostQuantum);
            connect(installer, &AcpBinaryInstaller::progress, this, [this](const QString &message) {
                m_acpRegistryStatus->setText(message);
            });
            connect(installer, &AcpBinaryInstaller::finished, this,
                    [this, installer, agent, showRegistryResults](const QJsonObject &installed) {
                QJsonArray agents = QJsonDocument::fromJson(m_plugin->settings().acpInstalledAgents.toUtf8()).array();
                const QString id = agent.value(u"id"_s).toString();
                for (qsizetype i = agents.size() - 1; i >= 0; --i) if (agents.at(i).toObject().value(u"id"_s).toString() == id) agents.removeAt(i);
                agents.append(installed);
                Settings settings = m_plugin->settings();
                settings.acpInstalledAgents = QString::fromUtf8(QJsonDocument(agents).toJson(QJsonDocument::Compact));
                m_plugin->setSettings(settings);
                refreshAcpAgentCombo();
                m_acpRegistryStatus->setText(i18n("Installed %1. Select it under ACP in the model selector.", agent.value(u"name"_s).toString()));
                showRegistryResults(m_acpRegistrySearch->text());
                installer->deleteLater();
            });
            connect(installer, &AcpBinaryInstaller::failed, this,
                    [this, installer](const QString &message) {
                m_acpRegistryStatus->setText(message);
                installer->deleteLater();
            });
            installer->start();
        }
    });
    connect(registryUninstall, &QPushButton::clicked, this, [this, showRegistryResults]() {
        QListWidgetItem *item = m_acpRegistryResults->currentItem();
        if (!item || item->data(Qt::UserRole).toJsonObject().isEmpty()) {
            return;
        }
        const QJsonObject agent = item->data(Qt::UserRole).toJsonObject();
        const QString agentId = agent.value(u"id"_s).toString();
        const QString name = agent.value(u"name"_s).toString();
        if (agentId.isEmpty()) {
            return;
        }

        const QJsonArray installedAgents = QJsonDocument::fromJson(m_plugin->settings().acpInstalledAgents.toUtf8()).array();
        QJsonArray remaining;
        QJsonObject installedEntry;
        for (const QJsonValue &value : installedAgents) {
            const QJsonObject entry = value.toObject();
            if (entry.value(u"id"_s).toString() == agentId) {
                installedEntry = entry;
            } else {
                remaining.append(value);
            }
        }
        if (installedEntry.isEmpty()) {
            return;
        }

        const bool isBinary = installedEntry.value(u"distributionType"_s).toString() == u"binary"_s
            || !installedEntry.value(u"binaryArchiveUrl"_s).toString().isEmpty();
        if (isBinary) {
            // Remove only the directory this id owns. The stored
            // binaryInstallDir comes from a hand-editable/synced settings file
            // and must not turn Uninstall into arbitrary recursive deletion.
            const QString installDir = acpBinaryInstallDir(agentId);
            if (!installDir.isEmpty()) {
                QDir(installDir).removeRecursively();
            }
        }

        Settings settings = m_plugin->settings();
        settings.acpInstalledAgents = QString::fromUtf8(QJsonDocument(remaining).toJson(QJsonDocument::Compact));
        if (settings.acpAgentId == agentId) {
            // The launch line points at files that were just removed; do not
            // try to start the deleted binary on the next turn.
            settings.acpAgentId = u"custom"_s;
            settings.acpCommand.clear();
            settings.acpArgs.clear();
            settings.acpApiKeyEnv.clear();
            settings.acpModel.clear();
            settings.acpEffort.clear();
        }
        // Clear cached models for this agent; the old binary command must not
        // be reused after the files are removed.
        QJsonObject agentModels;
        const QJsonDocument modelsDoc = QJsonDocument::fromJson(settings.acpAgentModels.toUtf8());
        if (modelsDoc.isObject()) {
            agentModels = modelsDoc.object();
        }
        agentModels.remove(agentId);
        settings.acpAgentModels = QString::fromUtf8(QJsonDocument(agentModels).toJson(QJsonDocument::Compact));
        m_plugin->setSettings(settings);
        refreshAcpAgentCombo();
        m_acpRegistryStatus->setText(i18n("Uninstalled %1.", name));
        showRegistryResults(m_acpRegistrySearch->text());
    });

    // The registry is a remote document, so fetch it when this tab is built --
    // that is, the first time it is opened -- rather than with the dialog.
    refreshRegistry();
    m_acpRegistryFetchStarted = true;

    return registryWidget;
}

QWidget *KateAiConfigPage::buildSecurityTab()
{
    // ==========================================
    // TAB 2: Security & Permissions
    // ==========================================
    auto *securityWidget = new QWidget(m_tabs);
    auto *securityForm = new QFormLayout(securityWidget);
    securityForm->setContentsMargins(12, 12, 12, 12);
    securityForm->setSpacing(8);

    m_permission = new QComboBox(securityWidget);
    m_permission->addItem(permissionModeLabel(PermissionMode::Ask), permissionModeId(PermissionMode::Ask));
    m_permission->addItem(permissionModeLabel(PermissionMode::AcceptEdits), permissionModeId(PermissionMode::AcceptEdits));
    m_permission->addItem(permissionModeLabel(PermissionMode::AlwaysApprove), permissionModeId(PermissionMode::AlwaysApprove));
    securityForm->addRow(i18n("Permission mode:"), m_permission);

    m_acceptAllAcpTools = new QCheckBox(i18n("Accept all ACP tools automatically"), securityWidget);
    m_acceptAllAcpTools->setToolTip(i18n("Avoids a second approval prompt after an ACP agent requests a tool. Kate-hosted ACP client methods also override mode access and ordinary policy rules; immutable hard denies and sandbox checks still apply."));
    securityForm->addRow(i18n("ACP tools:"), m_acceptAllAcpTools);

    m_sandbox = new QComboBox(securityWidget);
    m_sandbox->addItem(sandboxProfileLabel(SandboxProfile::Workspace), sandboxProfileId(SandboxProfile::Workspace));
    m_sandbox->addItem(sandboxProfileLabel(SandboxProfile::ReadOnly), sandboxProfileId(SandboxProfile::ReadOnly));
    m_sandbox->addItem(sandboxProfileLabel(SandboxProfile::Strict), sandboxProfileId(SandboxProfile::Strict));
    m_sandbox->addItem(sandboxProfileLabel(SandboxProfile::Off), sandboxProfileId(SandboxProfile::Off));
    securityForm->addRow(i18n("Sandbox profile:"), m_sandbox);

    m_tlsPostQuantum = new QComboBox(securityWidget);
    m_tlsPostQuantum->addItem(postQuantumModeLabel(PostQuantumMode::Prefer),
                              postQuantumModeId(PostQuantumMode::Prefer));
    m_tlsPostQuantum->addItem(postQuantumModeLabel(PostQuantumMode::Require),
                              postQuantumModeId(PostQuantumMode::Require));
    m_tlsPostQuantum->addItem(postQuantumModeLabel(PostQuantumMode::Off),
                              postQuantumModeId(PostQuantumMode::Off));
    m_tlsPostQuantum->setToolTip(i18n("TLS key exchange for provider, search and MCP requests. "
                                      "Prefer and Require pin the ML-KEM hybrid groups on OpenSSL 3.5+; "
                                      "Require needs TLS 1.3 and fails closed when the server cannot "
                                      "negotiate a hybrid group. Off leaves the library default alone."));
    if (!postQuantumAvailable()) {
        m_tlsPostQuantum->setToolTip(m_tlsPostQuantum->toolTip()
                                     + i18n("\n\nThe active TLS backend on this machine cannot offer "
                                            "post-quantum groups, so the setting has no effect here."));
    }
    securityForm->addRow(i18n("Post-quantum TLS:"), m_tlsPostQuantum);

    m_timeout = new QSpinBox(securityWidget);
    m_timeout->setRange(1, 600);
    m_timeout->setSuffix(i18n(" s"));
    securityForm->addRow(i18n("Command timeout:"), m_timeout);

    m_deny = new QPlainTextEdit(securityWidget);
    m_deny->setPlaceholderText(i18n("One glob per line, e.g. **/secrets/**"));
    m_deny->setMaximumHeight(100);
    m_deny->setStyleSheet(
        QStringLiteral(u"QPlainTextEdit { background: transparent; color: %1; border: 1px solid %2; border-radius: 4px; padding: 4px; font-size: 13px; }")
            .arg(ChatTheme::textPrimary(), ChatTheme::border()) + ChatTheme::menu());
    securityForm->addRow(i18n("Extra deny globs:"), m_deny);

    m_allowOutsideReads = new QCheckBox(i18n("Allow read tools to access files outside the workspace"), securityWidget);
    m_allowOutsideReads->setToolTip(i18n("The read tools are approved without a prompt. Keep this off to confine the agent to the project."));
    securityForm->addRow(i18n("Reads outside workspace:"), m_allowOutsideReads);

    m_editInBuffer = new QCheckBox(i18n("Apply edits to open documents in the buffer, leaving them unsaved for review"), securityWidget);
    m_editInBuffer->setToolTip(i18n("Changes to files that are open in the editor land in the buffer and stay unsaved; the review queue's Keep saves them and Revert restores the buffer. Note: while a change is unsaved, commands the agent runs (bash, tests) still read the previous state from disk."));
    securityForm->addRow(i18n("Edit open files in buffer:"), m_editInBuffer);

    m_editBanners = new QCheckBox(i18n("Show an in-editor banner on files the agent edited"), securityWidget);
    m_editBanners->setToolTip(i18n("A banner with Review and Reject actions appears in the editor on open documents the agent changed."));
    securityForm->addRow(i18n("Edit banners:"), m_editBanners);

    m_maxExpandedToolCards = new QSpinBox(securityWidget);
    m_maxExpandedToolCards->setRange(0, 200);
    m_maxExpandedToolCards->setSpecialValueText(i18n("Always expand all"));
    m_maxExpandedToolCards->setSuffix(i18n(" cards"));
    securityForm->addRow(i18n("Recent Kate AI chats kept expanded:"), m_maxExpandedToolCards);


    connect(m_permission, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    connect(m_sandbox, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    connect(m_tlsPostQuantum, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    connect(m_timeout, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_deny, &QPlainTextEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_allowOutsideReads, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_editInBuffer, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_editBanners, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_maxExpandedToolCards, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    resetSecurityTab();
    return securityWidget;
}

QWidget *KateAiConfigPage::buildAgentTab()
{
    // ==========================================
    // TAB 3: Agent & Context
    // ==========================================
    auto *agentScroll = new QScrollArea(m_tabs);
    agentScroll->setWidgetResizable(true);
    agentScroll->setFrameShape(QFrame::NoFrame);
    auto *agentWidget = new QWidget(agentScroll);
    auto *agentForm = new QFormLayout(agentWidget);
    agentForm->setContentsMargins(12, 12, 12, 12);
    agentForm->setSpacing(8);

    m_planMode = new QCheckBox(i18n("Only allow read-only tools and ask for an implementation plan"), agentWidget);
    agentForm->addRow(i18n("Plan mode:"), m_planMode);

    m_projectInstructions = new QCheckBox(i18n("Load KATEAI.md from workspace root"), agentWidget);
    agentForm->addRow(i18n("Project instructions:"), m_projectInstructions);

    m_speed = new QComboBox(agentWidget);
    m_speed->addItem(i18n("Slow"), 0);
    m_speed->addItem(i18n("Medium"), 1);
    m_speed->addItem(i18n("Fast"), 2);

    m_thinkingMode = new QCheckBox(i18n("Enable thinking mode (model outputs reasoning before answer)"), agentWidget);
    agentForm->addRow(i18n("Thinking mode:"), m_thinkingMode);

    m_maxIter = new QSpinBox(agentWidget);
    m_maxIter->setRange(0, 10000);
    m_maxIter->setSpecialValueText(i18n("Unlimited"));
    agentForm->addRow(i18n("Max tool calls per turn:"), m_maxIter);

    m_maxModelRequests = new QSpinBox(agentWidget);
    m_maxModelRequests->setRange(0, 10000);
    m_maxModelRequests->setSpecialValueText(i18n("Unlimited"));
    agentForm->addRow(i18n("Max model requests per task:"), m_maxModelRequests);

    m_requestsPerMinute = new QSpinBox(agentWidget);
    m_requestsPerMinute->setRange(1, 60);
    agentForm->addRow(i18n("Model requests per minute:"), m_requestsPerMinute);

    m_maxSavedConversations = new QSpinBox(agentWidget);
    m_maxSavedConversations->setRange(0, 1000);
    m_maxSavedConversations->setSpecialValueText(i18n("Unlimited"));
    agentForm->addRow(i18n("Max saved conversations:"), m_maxSavedConversations);

    m_system = new QPlainTextEdit(agentWidget);
    m_system->setPlaceholderText(i18n("Extra system prompt (optional)"));
    m_system->setMaximumHeight(80);
    m_system->setStyleSheet(
        QStringLiteral(u"QPlainTextEdit { background: transparent; color: %1; border: 1px solid %2; border-radius: 4px; padding: 4px; font-size: 13px; }")
            .arg(ChatTheme::textPrimary(), ChatTheme::border()) + ChatTheme::menu());
    agentForm->addRow(i18n("Extra instructions:"), m_system);

    // Context compression settings
    auto *compressionSeparator = new QLabel(i18n("--- Context Compression ---"), agentWidget);
    compressionSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    agentForm->addRow(compressionSeparator);

    m_compressionLevel = new QSpinBox(agentWidget);
    m_compressionLevel->setRange(0, 3);
    m_compressionLevel->setSuffix(i18n(" (0=full, 1=summary, 2=minimal, 3=ultra-minimal)"));
    agentForm->addRow(i18n("Context compression level:"), m_compressionLevel);

    m_maxGraphNodes = new QSpinBox(agentWidget);
    m_maxGraphNodes->setRange(10, 200);
    agentForm->addRow(i18n("Max project graph nodes:"), m_maxGraphNodes);

    m_maxGraphEdges = new QSpinBox(agentWidget);
    m_maxGraphEdges->setRange(10, 500);
    agentForm->addRow(i18n("Max project graph edges:"), m_maxGraphEdges);

    m_compressGraph = new QCheckBox(i18n("Include project graph summary in the system prompt"), agentWidget);
    agentForm->addRow(m_compressGraph);

    m_compressEditorContext = new QCheckBox(i18n("Compress editor context"), agentWidget);
    agentForm->addRow(m_compressEditorContext);

    m_maxEditorContextLength = new QSpinBox(agentWidget);
    m_maxEditorContextLength->setRange(50, 100000);
    m_maxEditorContextLength->setSuffix(i18n(" chars"));
    agentForm->addRow(i18n("Max editor context length:"), m_maxEditorContextLength);

    m_compressProjectInstructions = new QCheckBox(i18n("Compress project instructions (KATEAI.md)"), agentWidget);
    agentForm->addRow(m_compressProjectInstructions);

    m_maxProjectInstructionsLength = new QSpinBox(agentWidget);
    m_maxProjectInstructionsLength->setRange(500, 10000);
    m_maxProjectInstructionsLength->setSuffix(i18n(" chars"));
    agentForm->addRow(i18n("Max project instructions length:"), m_maxProjectInstructionsLength);

    m_compressSystemPrompt = new QCheckBox(i18n("Compress system prompt"), agentWidget);
    agentForm->addRow(m_compressSystemPrompt);

    m_maxSystemPromptLength = new QSpinBox(agentWidget);
    m_maxSystemPromptLength->setRange(256, 100000);
    m_maxSystemPromptLength->setSuffix(i18n(" chars"));
    agentForm->addRow(i18n("Max system prompt length:"), m_maxSystemPromptLength);

    // Optimal Intelligence Parameters
    auto *intelligenceSeparator = new QLabel(i18n("--- Optimal Intelligence Parameters ---"), agentWidget);
    intelligenceSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    agentForm->addRow(intelligenceSeparator);

    m_temperature = new QDoubleSpinBox(agentWidget);
    m_temperature->setRange(0.0, 2.0);
    m_temperature->setSingleStep(0.05);
    m_temperature->setDecimals(2);
    agentForm->addRow(i18n("Temperature (0.0-2.0):"), m_temperature);

    m_topP = new QDoubleSpinBox(agentWidget);
    m_topP->setRange(0.0, 1.0);
    m_topP->setSingleStep(0.05);
    m_topP->setDecimals(2);
    agentForm->addRow(i18n("Top-p (0.0-1.0):"), m_topP);

    m_maxTokens = new QSpinBox(agentWidget);
    m_maxTokens->setRange(0, 100000);
    m_maxTokens->setSpecialValueText(i18n("Auto (provider default)"));
    agentForm->addRow(i18n("Max tokens (0=auto):"), m_maxTokens);

    m_reasoningEffort = new QComboBox(agentWidget);
    m_reasoningEffort->addItem(i18n("Auto (provider default)"), QString());
    m_reasoningEffort->addItem(i18n("Off / None"), u"none"_s);
    m_reasoningEffort->addItem(i18n("Minimal"), u"minimal"_s);
    m_reasoningEffort->addItem(i18n("Low"), u"low"_s);
    m_reasoningEffort->addItem(i18n("Medium"), u"medium"_s);
    m_reasoningEffort->addItem(i18n("High"), u"high"_s);
    m_reasoningEffort->addItem(i18n("Extra high"), u"xhigh"_s);
    m_reasoningEffort->addItem(i18n("Max"), u"max"_s);
    m_reasoningEffort->setToolTip(i18n("Dynamic thinking effort adapted per provider and model (OpenAI, Anthropic, Gemini, OpenRouter, Kilo, DeepSeek, Grok, OpenCode, and local servers)."));
    agentForm->addRow(i18n("Reasoning effort:"), m_reasoningEffort);

    m_selfCritique = new QCheckBox(i18n("Ask model to self-critique before finishing"), agentWidget);
    agentForm->addRow(m_selfCritique);

    m_parallelToolCalls = new QCheckBox(i18n("Allow parallel tool calls"), agentWidget);
    agentForm->addRow(m_parallelToolCalls);

    m_verbosity = new QComboBox(agentWidget);
    m_verbosity->addItem(i18n("Terse"), 0);
    m_verbosity->addItem(i18n("Normal"), 1);
    m_verbosity->addItem(i18n("Detailed"), 2);
    agentForm->addRow(i18n("Verbosity:"), m_verbosity);

    // Enhanced Intelligence Parameters
    auto *enhancedSeparator = new QLabel(i18n("--- Enhanced Intelligence ---"), agentWidget);
    enhancedSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    agentForm->addRow(enhancedSeparator);

    m_structuredThinking = new QCheckBox(i18n("Require structured thinking block before response"), agentWidget);
    agentForm->addRow(i18n("Structured thinking:"), m_structuredThinking);

    m_structuredPlanning = new QCheckBox(i18n("Require structured plan after thinking"), agentWidget);
    agentForm->addRow(i18n("Structured planning:"), m_structuredPlanning);

    m_autoCollapseThinking = new QCheckBox(i18n("Auto-collapse thinking once answer starts"), agentWidget);
    agentForm->addRow(i18n("Auto-collapse thinking:"), m_autoCollapseThinking);

    m_showPlanAsChecklist = new QCheckBox(i18n("Show plan as interactive checklist"), agentWidget);
    agentForm->addRow(i18n("Show plan checklist:"), m_showPlanAsChecklist);

    m_maxThinkingTokens = new QSpinBox(agentWidget);
    m_maxThinkingTokens->setRange(512, 32768);
    m_maxThinkingTokens->setSuffix(i18n(" tokens"));
    agentForm->addRow(i18n("Max thinking tokens:"), m_maxThinkingTokens);

    m_maxPlanSteps = new QSpinBox(agentWidget);
    m_maxPlanSteps->setRange(5, 30);
    agentForm->addRow(i18n("Max plan steps:"), m_maxPlanSteps);

    m_requireVerification = new QCheckBox(i18n("Require verification after file mutations"), agentWidget);
    agentForm->addRow(i18n("Require verification:"), m_requireVerification);

    m_maxVerificationAttempts = new QSpinBox(agentWidget);
    m_maxVerificationAttempts->setRange(1, 5);
    agentForm->addRow(i18n("Max verification attempts:"), m_maxVerificationAttempts);

    auto *telemetrySeparator = new QLabel(i18n("--- Telemetry & Cost ---"), agentWidget);
    telemetrySeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    agentForm->addRow(telemetrySeparator);

    m_telemetryEnabled = new QCheckBox(
        i18n("Export local trace spans to an OTLP/HTTP collector (opt-in)"), agentWidget);
    agentForm->addRow(i18n("OTLP export:"), m_telemetryEnabled);

    m_telemetryEndpoint = new QLineEdit(agentWidget);
    m_telemetryEndpoint->setPlaceholderText(i18n("http://127.0.0.1:4318"));
    agentForm->addRow(i18n("OTLP endpoint:"), m_telemetryEndpoint);

    m_telemetryContentCapture = new QCheckBox(
        i18n("Include message/tool content in spans (off: sizes and hashes only)"),
        agentWidget);
    agentForm->addRow(i18n("Content capture:"), m_telemetryContentCapture);

    m_costBudget = new QDoubleSpinBox(agentWidget);
    m_costBudget->setRange(0.0, 10000.0);
    m_costBudget->setDecimals(2);
    m_costBudget->setSingleStep(0.5);
    m_costBudget->setSpecialValueText(i18n("No budget"));
    m_costBudget->setPrefix(u"$"_s);
    agentForm->addRow(i18n("Per-conversation budget:"), m_costBudget);






    // Context management: compact older turns to fit the model window so a
    // long chat never stops prompting on a hard message cap.
    auto *contextSeparator = new QLabel(i18n("--- Context ---"), agentWidget);
    contextSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    agentForm->addRow(contextSeparator);

    m_compressOldMessages = new QCheckBox(i18n("Auto-compact older turns as the window fills"), agentWidget);
    agentForm->addRow(i18n("Auto-compact:"), m_compressOldMessages);

    m_contextWindow = new QSpinBox(agentWidget);
    m_contextWindow->setRange(0, 2000000);
    m_contextWindow->setSuffix(i18n(" tokens"));
    m_contextWindow->setSpecialValueText(i18n("Auto"));
    agentForm->addRow(i18n("Context window:"), m_contextWindow);

    m_contextWindowReserve = new QSpinBox(agentWidget);
    m_contextWindowReserve->setRange(0, 128000);
    m_contextWindowReserve->setSuffix(i18n(" tokens"));
    m_contextWindowReserve->setSpecialValueText(i18n("Auto"));
    agentForm->addRow(i18n("Reserve for reply:"), m_contextWindowReserve);

    m_keepRecentTokens = new QSpinBox(agentWidget);
    m_keepRecentTokens->setRange(0, 500000);
    m_keepRecentTokens->setSuffix(i18n(" tokens"));
    m_keepRecentTokens->setSpecialValueText(i18n("Auto"));
    agentForm->addRow(i18n("Keep recent context:"), m_keepRecentTokens);

    agentScroll->setWidget(agentWidget);

    connect(m_planMode, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_projectInstructions, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_speed, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    connect(m_maxIter, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_maxModelRequests, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_requestsPerMinute, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_system, &QPlainTextEdit::textChanged, this, &KateAiConfigPage::markChanged);

    connect(m_compressionLevel, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_maxGraphNodes, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_maxGraphEdges, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_compressGraph, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_compressEditorContext, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_maxEditorContextLength, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_compressProjectInstructions, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_maxProjectInstructionsLength, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_compressSystemPrompt, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_maxSystemPromptLength, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);

    connect(m_thinkingMode, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_temperature, &QDoubleSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_topP, &QDoubleSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_maxTokens, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_reasoningEffort, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    connect(m_selfCritique, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_parallelToolCalls, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_verbosity, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);

    // Enhanced Intelligence Parameters
    connect(m_structuredThinking, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_structuredPlanning, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_autoCollapseThinking, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_showPlanAsChecklist, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_maxThinkingTokens, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_maxPlanSteps, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_requireVerification, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_maxVerificationAttempts, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_telemetryEnabled, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_telemetryEndpoint, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_telemetryContentCapture, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_costBudget, &QDoubleSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);

    // Context Management
    connect(m_contextWindow, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_keepRecentTokens, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_contextWindowReserve, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_compressOldMessages, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    resetAgentTab();
    return agentScroll;
}

QWidget *KateAiConfigPage::buildModesTab()
{
    // --- Modes, auto-approve, and rules ---------------------------------------
    auto *modesScroll = new QScrollArea(m_tabs);
    modesScroll->setWidgetResizable(true);
    auto *modesWidget = new QWidget(modesScroll);
    auto *modesForm = new QFormLayout(modesWidget);
    modesForm->setContentsMargins(12, 12, 12, 12);
    modesForm->setSpacing(8);

    auto *modesSeparator = new QLabel(i18n("--- Default mode ---"), modesWidget);
    modesSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    modesForm->addRow(modesSeparator);

    m_agentMode = new QComboBox(modesWidget);
    for (const ModeDefinition &mode : ModeRegistry::builtInModes()) {
        m_agentMode->addItem(mode.name, mode.id);
    }
    modesForm->addRow(i18n("Mode used when a chat starts:"), m_agentMode);

    auto *modeHelp = new QLabel(i18n("Ask and Architect are read-only. Orchestrator delegates all work to sub-agents. "
                                     "Add your own modes as Markdown files in <b>.kateai/modes/</b>."),
                                modesWidget);
    modeHelp->setWordWrap(true);
    modeHelp->setStyleSheet(QStringLiteral(u"color: %1;").arg(ChatTheme::textMuted()));
    modesForm->addRow(modeHelp);

    auto *approveSeparator = new QLabel(i18n("--- Auto-approve (never prompt) ---"), modesWidget);
    approveSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    modesForm->addRow(approveSeparator);

    m_autoApproveTools = new QWidget(modesWidget);
    auto *approveLayout = new QVBoxLayout(m_autoApproveTools);
    approveLayout->setContentsMargins(0, 0, 0, 0);
    for (const QString &tool : allBuiltInToolNames()) {
        auto *box = new QCheckBox(tool, m_autoApproveTools);
        m_autoApproveBoxes.insert(tool, box);
        approveLayout->addWidget(box);
    }
    modesForm->addRow(i18n("Tools:"), m_autoApproveTools);

    auto *rulesSeparator = new QLabel(i18n("--- Rules ---"), modesWidget);
    rulesSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    modesForm->addRow(rulesSeparator);

    m_loadAgentRules = new QCheckBox(i18n("Load project rules (.kateai/rules, .clinerules, AGENTS.md)"), modesWidget);
    modesForm->addRow(i18n("Project rules:"), m_loadAgentRules);

    m_globalRules = new QPlainTextEdit(modesWidget);
    m_globalRules->setPlaceholderText(i18n("Rules applied to every workspace before the project rules."));
    m_globalRules->setMaximumHeight(90);
    modesForm->addRow(i18n("Global rules:"), m_globalRules);

    modesScroll->setWidget(modesWidget);

    // Modes, auto-approve and rules
    connect(m_agentMode, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    for (auto it = m_autoApproveBoxes.constBegin(); it != m_autoApproveBoxes.constEnd(); ++it) {
        connect(it.value(), &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    }
    connect(m_loadAgentRules, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_globalRules, &QPlainTextEdit::textChanged, this, &KateAiConfigPage::markChanged);
    resetModesTab();
    return modesScroll;
}

QWidget *KateAiConfigPage::buildMcpTab()
{
    // --- MCP servers ----------------------------------------------------------
    auto *mcpScroll = new QScrollArea(m_tabs);
    mcpScroll->setWidgetResizable(true);
    auto *mcpWidget = new QWidget(mcpScroll);
    auto *mcpForm = new QFormLayout(mcpWidget);
    mcpForm->setContentsMargins(12, 12, 12, 12);
    mcpForm->setSpacing(8);

    m_mcpEnabled = new QCheckBox(i18n("Enable MCP servers"), mcpWidget);
    mcpForm->addRow(i18n("MCP:"), m_mcpEnabled);

    m_mcpAutoConnect = new QCheckBox(i18n("Connect configured servers when a workspace opens"), mcpWidget);
    mcpForm->addRow(i18n("Startup:"), m_mcpAutoConnect);

    m_mcpTimeout = new QSpinBox(mcpWidget);
    m_mcpTimeout->setRange(1000, 1800000);
    m_mcpTimeout->setSingleStep(1000);
    m_mcpTimeout->setSuffix(i18n(" ms"));
    mcpForm->addRow(i18n("Tool timeout:"), m_mcpTimeout);

    auto *mcpServersSeparator = new QLabel(i18n("--- Servers ---"), mcpWidget);
    mcpServersSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    mcpForm->addRow(mcpServersSeparator);

    m_mcpServers = new QTableWidget(mcpWidget);
    m_mcpServers->setColumnCount(3);
    m_mcpServers->setHorizontalHeaderLabels({i18n("Name"), i18n("Transport"), i18n("Endpoint")});
    m_mcpServers->horizontalHeader()->setStretchLastSection(true);
    m_mcpServers->verticalHeader()->setVisible(false);
    m_mcpServers->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_mcpServers->setMinimumHeight(180);
    mcpForm->addRow(m_mcpServers);

    auto *mcpButtons = new QWidget(mcpWidget);
    auto *mcpButtonLayout = new QHBoxLayout(mcpButtons);
    mcpButtonLayout->setContentsMargins(0, 0, 0, 0);
    auto *mcpAdd = new QPushButton(i18n("Add…"), mcpButtons);
    auto *mcpEdit = new QPushButton(i18n("Edit…"), mcpButtons);
    auto *mcpRemove = new QPushButton(i18n("Remove"), mcpButtons);
    mcpButtonLayout->addWidget(mcpAdd);
    mcpButtonLayout->addWidget(mcpEdit);
    mcpButtonLayout->addWidget(mcpRemove);
    mcpButtonLayout->addStretch();
    mcpForm->addRow(mcpButtons);

    auto *mcpPathHint = new QLabel(i18n("Servers are read from <b>&lt;workspace&gt;/.kateai/mcp.json</b> and written back "
                                       "when you save here. The <b>alwaysAllow</b> list per server auto-approves "
                                       "its tools; <b>*</b> and <b>prefix*</b> patterns are supported."),
                                  mcpWidget);
    mcpPathHint->setWordWrap(true);
    mcpPathHint->setStyleSheet(QStringLiteral(u"color: %1;").arg(ChatTheme::textMuted()));
    mcpForm->addRow(mcpPathHint);

    mcpScroll->setWidget(mcpWidget);

    // MCP
    connect(m_mcpEnabled, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_mcpAutoConnect, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_mcpTimeout, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);

    connect(mcpAdd, &QPushButton::clicked, this, &KateAiConfigPage::addMcpServer);
    connect(mcpEdit, &QPushButton::clicked, this, &KateAiConfigPage::editMcpServer);
    connect(mcpRemove, &QPushButton::clicked, this, &KateAiConfigPage::removeMcpServer);
    connect(m_mcpServers, &QTableWidget::itemDoubleClicked, this, [this] {
        editMcpServer();
    });
    resetMcpTab();
    return mcpScroll;
}

QWidget *KateAiConfigPage::buildWebTab()
{
    // --- Web search -----------------------------------------------------------
    auto *webScroll = new QScrollArea(m_tabs);
    webScroll->setWidgetResizable(true);
    auto *webWidget = new QWidget(webScroll);
    auto *webForm = new QFormLayout(webWidget);
    webForm->setContentsMargins(12, 12, 12, 12);
    webForm->setSpacing(8);

    m_webProvider = new QComboBox(webWidget);
    m_webProvider->addItem(i18n("DuckDuckGo (no key required)"), QStringLiteral("duckduckgo"));
    m_webProvider->addItem(i18n("Tavily"), QStringLiteral("tavily"));
    m_webProvider->addItem(i18n("Brave Search"), QStringLiteral("brave"));
    m_webProvider->addItem(i18n("SearXNG (self-hosted)"), QStringLiteral("searxng"));
    m_webProvider->addItem(i18n("Disabled"), QStringLiteral("disabled"));
    webForm->addRow(i18n("Provider:"), m_webProvider);

    m_webApiKey = new QLineEdit(webWidget);
    m_webApiKey->setEchoMode(QLineEdit::PasswordEchoOnEdit);
    m_webApiKey->setPlaceholderText(i18n("Required by Tavily and Brave"));
    webForm->addRow(i18n("API key:"), m_webApiKey);

    m_webEndpoint = new QLineEdit(webWidget);
    m_webEndpoint->setPlaceholderText(QStringLiteral("http://localhost:8888"));
    webForm->addRow(i18n("SearXNG URL:"), m_webEndpoint);

    m_webMaxResults = new QSpinBox(webWidget);
    m_webMaxResults->setRange(1, 20);
    webForm->addRow(i18n("Results per search:"), m_webMaxResults);

    m_webTimeout = new QSpinBox(webWidget);
    m_webTimeout->setRange(1, 120);
    m_webTimeout->setSuffix(i18n(" s"));
    webForm->addRow(i18n("Timeout:"), m_webTimeout);

    auto *webHint = new QLabel(i18n("web_search finds pages; web_fetch reads one and returns its text. "
                                    "Both are read-only: they cannot modify your workspace. "
                                    "Only the query text is sent to the provider, never file contents."),
                               webWidget);
    webHint->setWordWrap(true);
    webHint->setStyleSheet(QStringLiteral(u"color: %1;").arg(ChatTheme::textMuted()));
    webForm->addRow(webHint);

    // The API key and SearXNG URL only matter for some providers; hiding the
    // irrelevant rows keeps the tab to the choices that actually apply.
    auto syncWebRows = [this, webForm] {
        const QString provider = m_webProvider->currentData().toString();
        const bool needsKey = provider == QStringLiteral("tavily") || provider == QStringLiteral("brave");
        const bool needsEndpoint = provider == QStringLiteral("searxng");
        for (QWidget *widget : {static_cast<QWidget *>(m_webApiKey), static_cast<QWidget *>(m_webEndpoint)}) {
            if (widget->parentWidget()) {
                const int index = webForm->indexOf(widget);
                if (index >= 0) {
                    webForm->setRowVisible(index, (widget == m_webApiKey) ? needsKey : needsEndpoint);
                }
            }
        }
    };
    connect(m_webProvider, &QComboBox::currentIndexChanged, this, syncWebRows);
    syncWebRows();

    webScroll->setWidget(webWidget);

    // Web search
    connect(m_webProvider, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    connect(m_webApiKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_webEndpoint, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_webMaxResults, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_webTimeout, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    resetWebTab();
    return webScroll;
}

QWidget *KateAiConfigPage::buildCompletionTab()
{
    // --- AI completions at the cursor ------------------------------------------
    auto *completionScroll = new QScrollArea(m_tabs);
    completionScroll->setWidgetResizable(true);
    completionScroll->setFrameShape(QFrame::NoFrame);
    auto *completionWidget = new QWidget(completionScroll);
    auto *completionForm = new QFormLayout(completionWidget);
    completionForm->setContentsMargins(12, 12, 12, 12);
    completionForm->setSpacing(8);

    m_completionEnabled = new QCheckBox(i18n("Offer AI completions at the cursor, accepted with Tab"), completionWidget);
    m_completionEnabled->setToolTip(i18n("A short completion is requested from the configured provider and shown inline at the cursor (or in the completion list). It is never inserted without an explicit key press. Off while a chat turn is running."));
    completionForm->addRow(i18n("Enable completions:"), m_completionEnabled);

    m_completionTrigger = new QComboBox(completionWidget);
    m_completionTrigger->addItem(i18n("Manual (Alt+\\)"), QStringLiteral("manual"));
    m_completionTrigger->addItem(i18n("Automatic, after an idle pause"), QStringLiteral("auto"));
    completionForm->addRow(i18n("Trigger:"), m_completionTrigger);

    m_completionRenderMode = new QComboBox(completionWidget);
    m_completionRenderMode->addItem(i18n("Inline ghost text"), QStringLiteral("inline"));
    m_completionRenderMode->addItem(i18n("Completion popup"), QStringLiteral("popup"));
    completionForm->addRow(i18n("Render mode:"), m_completionRenderMode);

    m_completionModel = new QLineEdit(completionWidget);
    m_completionModel->setPlaceholderText(i18n("Empty = the chat model"));
    m_completionModel->setToolTip(i18n("A small, fast model costs less and answers sooner; leave empty to use the chat model."));
    completionForm->addRow(i18n("Completion model:"), m_completionModel);

    m_completionRequestsPerMinute = new QSpinBox(completionWidget);
    m_completionRequestsPerMinute->setRange(1, 120);
    m_completionRequestsPerMinute->setSuffix(i18n(" / min"));
    m_completionRequestsPerMinute->setToolTip(i18n("A budget enforced by the completion engine itself, so an automatic trigger cannot fire a metered key a hundred times an hour."));
    completionForm->addRow(i18n("Completion requests per minute:"), m_completionRequestsPerMinute);

    m_completionPrefixChars = new QSpinBox(completionWidget);
    m_completionPrefixChars->setRange(1, 100000);
    m_completionPrefixChars->setSingleStep(500);
    m_completionPrefixChars->setSuffix(i18n(" chars"));
    completionForm->addRow(i18n("Context before cursor:"), m_completionPrefixChars);

    m_completionSuffixChars = new QSpinBox(completionWidget);
    m_completionSuffixChars->setRange(1, 100000);
    m_completionSuffixChars->setSingleStep(500);
    m_completionSuffixChars->setSuffix(i18n(" chars"));
    completionForm->addRow(i18n("Context after cursor:"), m_completionSuffixChars);

    m_completionAutoDelay = new QSpinBox(completionWidget);
    m_completionAutoDelay->setRange(100, 10000);
    m_completionAutoDelay->setSingleStep(100);
    m_completionAutoDelay->setSuffix(i18n(" ms"));
    completionForm->addRow(i18n("Idle time before an automatic completion:"), m_completionAutoDelay);

    auto *completionHelp = new QLabel(i18n("Hovering a line the agent edited shows a hint that leads to the review queue; that part needs no setting and follows the review queue itself."), completionWidget);
    completionHelp->setWordWrap(true);
    completionHelp->setStyleSheet(QStringLiteral(u"color: %1;").arg(ChatTheme::textMuted()));
    completionForm->addRow(completionHelp);

    completionScroll->setWidget(completionWidget);

    connect(m_completionEnabled, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_completionTrigger, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    connect(m_completionRenderMode, &QComboBox::currentIndexChanged, this, &KateAiConfigPage::markChanged);
    connect(m_completionModel, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_completionRequestsPerMinute, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_completionPrefixChars, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_completionSuffixChars, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_completionAutoDelay, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    resetCompletionTab();
    return completionScroll;
}

QWidget *KateAiConfigPage::buildCheckpointsTab()
{
    // --- Checkpoints and subtasks ---------------------------------------------
    auto *safetyScroll = new QScrollArea(m_tabs);
    safetyScroll->setWidgetResizable(true);
    auto *safetyWidget = new QWidget(safetyScroll);
    auto *safetyForm = new QFormLayout(safetyWidget);
    safetyForm->setContentsMargins(12, 12, 12, 12);
    safetyForm->setSpacing(8);

    auto *cpSeparator = new QLabel(i18n("--- Checkpoints ---"), safetyWidget);
    cpSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    safetyForm->addRow(cpSeparator);

    m_checkpointsEnabled = new QCheckBox(i18n("Snapshot the workspace before the agent changes files"), safetyWidget);
    safetyForm->addRow(i18n("Checkpoints:"), m_checkpointsEnabled);

    m_checkpointRetention = new QSpinBox(safetyWidget);
    m_checkpointRetention->setRange(2, 200);
    safetyForm->addRow(i18n("Checkpoints to keep:"), m_checkpointRetention);

    auto *cpHelp = new QLabel(i18n("Snapshots are stored in a private git repository in the cache directory, so your own "
                                   "history is never touched. Restore or diff any snapshot from the toolbar menu."),
                              safetyWidget);
    cpHelp->setWordWrap(true);
    cpHelp->setStyleSheet(QStringLiteral(u"color: %1;").arg(ChatTheme::textMuted()));
    safetyForm->addRow(cpHelp);

    auto *subSeparator = new QLabel(i18n("--- Sub-agents ---"), safetyWidget);
    subSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    safetyForm->addRow(subSeparator);

    m_maxSubtaskDepth = new QSpinBox(safetyWidget);
    m_maxSubtaskDepth->setRange(0, 5);
    // The setting counts nesting levels and has a floor of one: 0 and 1 both
    // allow subtasks but no grandchildren, 2 adds grandchildren, and so on.
    m_maxSubtaskDepth->setToolTip(
        i18n("How many levels of subtasks may be nested. The minimum is one level; subtasks cannot be turned off."));
    safetyForm->addRow(i18n("Max subtask depth:"), m_maxSubtaskDepth);

    m_maxParallelSubtasks = new QSpinBox(safetyWidget);
    m_maxParallelSubtasks->setRange(1, 12);
    safetyForm->addRow(i18n("Parallel sub-agents:"), m_maxParallelSubtasks);

    m_subtaskTimeout = new QSpinBox(safetyWidget);
    m_subtaskTimeout->setRange(10000, 1800000);
    m_subtaskTimeout->setSingleStep(10000);
    m_subtaskTimeout->setSuffix(i18n(" ms"));
    safetyForm->addRow(i18n("Subtask timeout:"), m_subtaskTimeout);

    safetyScroll->setWidget(safetyWidget);

    // Checkpoints and subtasks
    connect(m_checkpointsEnabled, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_checkpointRetention, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_maxSubtaskDepth, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_maxParallelSubtasks, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    connect(m_subtaskTimeout, &QSpinBox::valueChanged, this, &KateAiConfigPage::markChanged);
    resetCheckpointsTab();
    return safetyScroll;
}

QWidget *KateAiConfigPage::buildAgentTeamTab()
{
    // --- Agent team --------------------------------------------------------------
    auto *teamScroll = new QScrollArea(m_tabs);
    teamScroll->setWidgetResizable(true);
    auto *teamWidget = new QWidget(teamScroll);
    auto *teamForm = new QFormLayout(teamWidget);
    teamForm->setContentsMargins(12, 12, 12, 12);
    teamForm->setSpacing(8);

    auto *rosterSeparator = new QLabel(i18n("--- Built-in agents ---"), teamWidget);
    rosterSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    teamForm->addRow(rosterSeparator);

    m_builtinRoster = new QTreeWidget(teamWidget);
    m_builtinRoster->setColumnCount(3);
    m_builtinRoster->setHeaderLabels({i18n("Agent"), i18n("Mode"), i18n("Use it for")});
    m_builtinRoster->setRootIsDecorated(false);
    m_builtinRoster->header()->setStretchLastSection(true);
    for (const AgentProfile &profile : AgentTeam::builtinAgents()) {
        auto *item = new QTreeWidgetItem(m_builtinRoster);
        item->setText(0, profile.name);
        item->setText(1, profile.modeId);
        item->setText(2, profile.description);
        item->setToolTip(2, profile.description);
    }
    m_builtinRoster->setMinimumHeight(140);
    teamForm->addRow(m_builtinRoster);

    auto *customSeparator = new QLabel(i18n("--- Custom agents ---"), teamWidget);
    customSeparator->setStyleSheet(u"font-weight: bold; margin-top: 10px;"_s);
    teamForm->addRow(customSeparator);

    m_customAgents = new QTableWidget(teamWidget);
    m_customAgents->setColumnCount(4);
    m_customAgents->setHorizontalHeaderLabels({i18n("Id"), i18n("Name"), i18n("Mode"), i18n("Description")});
    m_customAgents->horizontalHeader()->setStretchLastSection(true);
    m_customAgents->verticalHeader()->setVisible(false);
    m_customAgents->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_customAgents->setMinimumHeight(120);
    teamForm->addRow(m_customAgents);

    auto *agentButtons = new QWidget(teamWidget);
    auto *agentButtonLayout = new QHBoxLayout(agentButtons);
    agentButtonLayout->setContentsMargins(0, 0, 0, 0);
    auto *agentAdd = new QPushButton(i18n("Add…"), agentButtons);
    auto *agentEdit = new QPushButton(i18n("Edit…"), agentButtons);
    auto *agentRemove = new QPushButton(i18n("Remove"), agentButtons);
    agentButtonLayout->addWidget(agentAdd);
    agentButtonLayout->addWidget(agentEdit);
    agentButtonLayout->addWidget(agentRemove);
    agentButtonLayout->addStretch();
    teamForm->addRow(agentButtons);

    auto *agentHint = new QLabel(i18n("Custom agents can also be shared with the project as Markdown files in "
                                      "<b>&lt;workspace&gt;/.kateai/agents/</b> with <b>id</b>, <b>name</b>, "
                                      "<b>mode</b>, and <b>description</b> frontmatter."),
                                   teamWidget);
    agentHint->setWordWrap(true);
    agentHint->setStyleSheet(QStringLiteral(u"color: %1;").arg(ChatTheme::textMuted()));
    teamForm->addRow(agentHint);

    teamScroll->setWidget(teamWidget);

    connect(agentAdd, &QPushButton::clicked, this, &KateAiConfigPage::addCustomAgent);
    connect(agentEdit, &QPushButton::clicked, this, &KateAiConfigPage::editCustomAgent);
    connect(agentRemove, &QPushButton::clicked, this, &KateAiConfigPage::removeCustomAgent);
    connect(m_customAgents, &QTableWidget::itemDoubleClicked, this, [this] {
        editCustomAgent();
    });
    resetAgentTeamTab();
    return teamScroll;
}

QWidget *KateAiConfigPage::buildThemesTab()
{
    // ==========================================
    // TAB 9: Themes
    // ==========================================
    auto *themeScroll = new QScrollArea(m_tabs);
    themeScroll->setWidgetResizable(true);
    themeScroll->setFrameShape(QFrame::NoFrame);
    auto *themeWidget = new QWidget(themeScroll);
    auto *themeLayout = new QVBoxLayout(themeWidget);
    themeLayout->setContentsMargins(8, 8, 8, 8);
    themeLayout->setSpacing(10);

    // Theme source: built-in preset vs inherit from Kate editor
    auto *sourceForm = new QFormLayout;
    m_themeSource = new QComboBox(themeWidget);
    m_themeSource->addItem(i18n("Built-in preset"), u"preset"_s);
    m_themeSource->addItem(i18n("Inherit from Kate editor"), u"editor"_s);
    sourceForm->addRow(i18n("Theme source:"), m_themeSource);
    themeLayout->addLayout(sourceForm);

    auto *sourceHint = new QLabel(
        i18n("Inherit from Kate editor: both the chat panel and the window around it "
             "follow the editor's colour scheme."),
        themeWidget);
    sourceHint->setWordWrap(true);
    sourceHint->setStyleSheet(QStringLiteral(u"color: %1; font-size: 11px;").arg(ChatTheme::textMuted()));
    themeLayout->addWidget(sourceHint);

    // Preset selector (only enabled when source is "preset")
    auto *presetForm = new QFormLayout;
    m_themePreset = new QComboBox(themeWidget);
    for (const QString &id : ChatTheme::themePresetIds()) {
        m_themePreset->addItem(ChatTheme::themePresetLabel(id), id);
    }
    presetForm->addRow(i18n("Preset:"), m_themePreset);
    themeLayout->addLayout(presetForm);

    connect(m_themeSource, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateThemePresetEnabled();
        Q_EMIT changed();
    });
    connect(m_themePreset, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        Q_EMIT changed();
    });

    // Color overrides section
    auto *overridesGroup = new QGroupBox(i18n("Colour Overrides"), themeWidget);
    auto *overridesLayout = new QVBoxLayout(overridesGroup);
    overridesLayout->setContentsMargins(8, 8, 8, 8);

    auto *overridesHint = new QLabel(i18n("Override individual colours on top of the selected theme source. "
                                         "Leave a colour at its default to follow the source."),
                                     overridesGroup);
    overridesHint->setWordWrap(true);
    overridesHint->setStyleSheet(QStringLiteral(u"color: %1; font-size: 11px;").arg(ChatTheme::textMuted()));
    overridesLayout->addWidget(overridesHint);

    m_themeColors = new QTableWidget(overridesGroup);
    m_themeColors->setColumnCount(4);
    m_themeColors->setHorizontalHeaderLabels({i18n("Colour"), i18n("Preview"), i18n("Value"), i18n("Actions")});
    m_themeColors->horizontalHeader()->setStretchLastSection(true);
    m_themeColors->verticalHeader()->setVisible(false);
    m_themeColors->setSelectionMode(QAbstractItemView::NoSelection);
    m_themeColors->setMinimumHeight(300);
    overridesLayout->addWidget(m_themeColors);

    themeLayout->addWidget(overridesGroup);
    themeLayout->addStretch();

    themeScroll->setWidget(themeWidget);
    resetThemesTab();
    return themeScroll;
}

QWidget *KateAiConfigPage::buildVoiceTab()
{
    // ==========================================
    // TAB 10: Voice Prompting
    // ==========================================
    auto *voiceScroll = new QScrollArea(m_tabs);
    voiceScroll->setWidgetResizable(true);
    voiceScroll->setFrameShape(QFrame::NoFrame);
    auto *voiceWidget = new QWidget(voiceScroll);
    auto *voiceForm = new QFormLayout(voiceWidget);
    voiceForm->setContentsMargins(12, 12, 12, 12);
    voiceForm->setSpacing(8);

    auto *voiceIntro = new QLabel(
        i18n("Capture speech from your microphone, remove background noise, transcribe to text, and send to chat. "
             "Shortcuts: <b>Ctrl+Alt+V</b> (window-wide), <b>Ctrl+Alt+M</b> (inside Kate AI), "
             "<b>Ctrl+Alt+Shift+V</b> / <b>Esc</b> (cancel)."),
        voiceWidget);
    voiceIntro->setWordWrap(true);
    voiceIntro->setStyleSheet(QStringLiteral(u"color: %1; font-size: 11px;").arg(ChatTheme::textMuted()));
    voiceForm->addRow(voiceIntro);

    auto *micRow = new QWidget(voiceWidget);
    auto *micRowLayout = new QHBoxLayout(micRow);
    micRowLayout->setContentsMargins(0, 0, 0, 0);
    m_voiceMicStatus = new QLabel(micRow);
    m_voiceMicStatus->setWordWrap(true);
    auto *micRefreshBtn = new QPushButton(i18n("Re-check Mic"), micRow);
    connect(micRefreshBtn, &QPushButton::clicked, this, &KateAiConfigPage::updateVoiceMicStatus);
    micRowLayout->addWidget(m_voiceMicStatus, 1);
    micRowLayout->addWidget(micRefreshBtn);
    voiceForm->addRow(i18n("Microphone status:"), micRow);

    m_voiceToolsStatus = new QLabel(VoiceInput::detectedToolsSummary(), voiceWidget);
    m_voiceToolsStatus->setWordWrap(true);
    m_voiceToolsStatus->setStyleSheet(QStringLiteral(u"color: %1; font-size: 11px;").arg(ChatTheme::textMuted()));
    voiceForm->addRow(i18n("Detected tools:"), m_voiceToolsStatus);

    m_voiceProvider = new QComboBox(voiceWidget);
    m_voiceProvider->addItem(i18n("Auto (OpenAI key / custom endpoint / local Whisper)"), u"auto"_s);
    m_voiceProvider->addItem(i18n("OpenAI Whisper API"), u"openai"_s);
    m_voiceProvider->addItem(i18n("OpenAI-Compatible Endpoint (Groq, LocalAI, faster-whisper)"), u"openai_compatible"_s);
    m_voiceProvider->addItem(i18n("Local CLI (whisper-cli / whisper)"), u"local_cli"_s);
    voiceForm->addRow(i18n("Transcription backend:"), m_voiceProvider);

    m_voiceApiKey = createKeyField();
    m_voiceApiKey->setPlaceholderText(i18n("Optional — falls back to OpenAI / OpenAI-Compatible API key"));
    voiceForm->addRow(i18n("Voice API key:"), m_voiceApiKey);

    m_voiceEndpoint = new QLineEdit(voiceWidget);
    m_voiceEndpoint->setPlaceholderText(u"https://api.groq.com/openai/v1/audio/transcriptions"_s);
    voiceForm->addRow(i18n("Custom endpoint URL:"), m_voiceEndpoint);

    m_voiceModel = new QLineEdit(voiceWidget);
    m_voiceModel->setPlaceholderText(u"whisper-1"_s);
    voiceForm->addRow(i18n("Transcription model:"), m_voiceModel);

    m_voiceLanguage = new QLineEdit(voiceWidget);
    m_voiceLanguage->setPlaceholderText(i18n("Optional ISO-639-1 code (e.g. en, fr, de; empty = auto)"));
    voiceForm->addRow(i18n("Language hint:"), m_voiceLanguage);

    m_voiceLocalCommand = new QLineEdit(voiceWidget);
    m_voiceLocalCommand->setPlaceholderText(i18n("e.g. whisper-cli -m ~/.local/share/whisper/ggml-base.bin -f {file}"));
    voiceForm->addRow(i18n("Local CLI command:"), m_voiceLocalCommand);

    m_voiceInputDevice = new QLineEdit(voiceWidget);
    m_voiceInputDevice->setPlaceholderText(i18n("Optional — leave empty to use the system default microphone"));
    voiceForm->addRow(i18n("Input device:"), m_voiceInputDevice);

    m_voiceNoiseRemoval = new QCheckBox(i18n("Remove background noise before transcription"), voiceWidget);
    voiceForm->addRow(i18n("Noise removal:"), m_voiceNoiseRemoval);

    m_voiceAutoSend = new QCheckBox(i18n("Automatically send transcribed prompt to chat"), voiceWidget);
    voiceForm->addRow(i18n("Auto-send:"), m_voiceAutoSend);

    voiceScroll->setWidget(voiceWidget);

    // Voice prompting
    connect(m_voiceProvider, &QComboBox::currentIndexChanged, this, [this]() {
        updateVoiceFieldStates();
        markChanged();
    });
    connect(m_voiceApiKey, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_voiceEndpoint, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_voiceModel, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_voiceLanguage, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_voiceLocalCommand, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_voiceInputDevice, &QLineEdit::textChanged, this, &KateAiConfigPage::markChanged);
    connect(m_voiceNoiseRemoval, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    connect(m_voiceAutoSend, &QCheckBox::toggled, this, &KateAiConfigPage::markChanged);
    resetVoiceTab();
    return voiceScroll;
}

KateAiConfigPage::KateAiConfigPage(QWidget *parent, KateAiPlugin *plugin)
    : KTextEditor::ConfigPage(parent)
    , m_plugin(plugin)
{
    auto *rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(0, 0, 0, 0);

    m_tabs = new QTabWidget(this);
    // Match the editor's document tabs: flat, content-sized tabs that share the
    // pane edge, reorder by dragging, and scroll instead of wrapping when the
    // settings dialog is narrow.
    m_tabs->setDocumentMode(true);
    m_tabs->setMovable(true);
    m_tabs->tabBar()->setChangeCurrentOnDrag(true);
    m_tabs->setUsesScrollButtons(true);
    m_tabs->setElideMode(Qt::ElideRight);
    m_tabs->tabBar()->setExpanding(false);
    rootLayout->addWidget(m_tabs);

    // Settings is opened far more often than any one tab is read, so opening it
    // must not build twelve pages, their tables and their model combos. Every
    // label exists from the start -- a lazily built tab must stay reachable --
    // and a tab's widgets are created the first time it is shown.
    {
        const QSignalBlocker block(m_tabs);
        const QStringList labels = configTabLabels();
        for (int id = 0; id < labels.size(); ++id) {
            auto *placeholder = new QWidget(m_tabs);
            placeholder->setProperty("kateaiConfigTab", id);
            m_tabs->addTab(placeholder, labels.at(id));
            m_tabPages.append(placeholder);
            m_tabBuilt.append(false);
        }
    }
    connect(m_tabs, &QTabWidget::currentChanged, this, &KateAiConfigPage::showTab);

    // Initialize model fetcher
    m_modelFetcher = new LlmClient(this);
    if (m_plugin) {
        m_modelFetcher->setNetworkManager(m_plugin->networkManager());
        m_modelFetcher->setSettings(m_plugin->settings());
    }
    connect(m_modelFetcher, &LlmClient::modelsReceived, this, [this](Provider provider, const QStringList &models) {
        m_modelCatalog[provider] = models;
        updateModelCombo(provider);
    });
    connect(m_modelFetcher, &LlmClient::modelsFailed, this, [this](Provider provider, const QString &error) {
        // Silently ignore model fetch failures - user can still type manually
        Q_UNUSED(provider);
        Q_UNUSED(error);
    });

    // The page opens on the first tab, so that one is built immediately.
    buildTab(Tab::Providers);
}

KateAiConfigPage::~KateAiConfigPage()
{
    if (m_acpFetchClient) {
        m_acpFetchClient->disconnect(this);
        m_acpFetchClient->stop();
        delete m_acpFetchClient;
        m_acpFetchClient = nullptr;
    }
}

void KateAiConfigPage::refreshCustomAgentTable()
{
    m_customAgents->setRowCount(0);
    for (const AgentProfile &profile : m_customAgentList) {
        const int row = m_customAgents->rowCount();
        m_customAgents->insertRow(row);
        m_customAgents->setItem(row, 0, new QTableWidgetItem(profile.id));
        m_customAgents->setItem(row, 1, new QTableWidgetItem(profile.name));
        m_customAgents->setItem(row, 2, new QTableWidgetItem(profile.modeId));
        m_customAgents->setItem(row, 3, new QTableWidgetItem(profile.description));
    }
}

void KateAiConfigPage::addCustomAgent()
{
    AgentProfile profile;
    profile.id = i18n("my-agent");
    profile.name = profile.id;
    profile.modeId = u"code"_s;
    m_customAgentList.append(profile);
    refreshCustomAgentTable();
    m_customAgents->selectRow(m_customAgents->rowCount() - 1);
    editCustomAgent();
}

void KateAiConfigPage::removeCustomAgent()
{
    const int row = m_customAgents->currentRow();
    if (row < 0 || row >= m_customAgentList.size()) {
        return;
    }
    m_customAgentList.removeAt(row);
    refreshCustomAgentTable();
    Q_EMIT changed();
}

void KateAiConfigPage::editCustomAgent()
{
    const int row = m_customAgents->currentRow();
    if (row < 0 || row >= m_customAgentList.size()) {
        return;
    }
    const AgentProfile existing = m_customAgentList.at(row);

    QDialog dialog(this);
    dialog.setWindowTitle(i18n("Custom Agent"));
    dialog.setMinimumWidth(560);
    auto *form = new QFormLayout(&dialog);

    auto *idEdit = new QLineEdit(existing.id, &dialog);
    form->addRow(i18n("Id:"), idEdit);

    auto *nameEdit = new QLineEdit(existing.name, &dialog);
    form->addRow(i18n("Name:"), nameEdit);

    auto *modeCombo = new QComboBox(&dialog);
    for (const ModeDefinition &mode : ModeRegistry::builtInModes()) {
        modeCombo->addItem(QStringLiteral("%1 (%2)").arg(mode.name, mode.id), mode.id);
    }
    const int existingIndex = modeCombo->findData(existing.modeId);
    modeCombo->setCurrentIndex(existingIndex >= 0 ? existingIndex : 0);
    form->addRow(i18n("Mode:"), modeCombo);

    auto *descriptionEdit = new QPlainTextEdit(existing.description, &dialog);
    descriptionEdit->setMaximumHeight(90);
    descriptionEdit->setPlaceholderText(i18n("Shown to the orchestrator when it decides who to delegate to."));
    form->addRow(i18n("Description:"), descriptionEdit);

    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    AgentProfile profile;
    profile.id = ModeRegistry::slugify(idEdit->text().trimmed());
    profile.name = nameEdit->text().trimmed().isEmpty() ? profile.id : nameEdit->text().trimmed();
    profile.modeId = modeCombo->currentData().toString();
    profile.description = descriptionEdit->toPlainText().trimmed();
    profile.enabled = true;
    // The dialog only edits the original four fields; keep the AgentSpec
    // fields that a project file or JSON roster may have set.
    profile.model = existing.model;
    profile.effort = existing.effort;
    profile.permissionMode = existing.permissionMode;
    profile.tools = existing.tools;
    profile.disallowedTools = existing.disallowedTools;
    profile.skills = existing.skills;
    profile.maxTurns = existing.maxTurns;
    profile.isolation = existing.isolation;
    profile.memoryScope = existing.memoryScope;

    if (profile.id.isEmpty()) {
        QMessageBox::warning(this, i18n("Custom Agent"), i18n("The agent needs an id made of letters, digits, or dashes."));
        return;
    }
    // A custom agent must not shadow a built-in one.
    for (const AgentProfile &builtin : AgentTeam::builtinAgents()) {
        if (builtin.id == profile.id) {
            QMessageBox::warning(this, i18n("Custom Agent"), i18n("'%1' is a built-in agent. Choose another id.", profile.id));
            return;
        }
    }

    m_customAgentList.removeAt(row);
    m_customAgentList.append(profile);
    refreshCustomAgentTable();
    m_customAgents->selectRow(m_customAgents->rowCount() - 1);
    Q_EMIT changed();
}

void KateAiConfigPage::refreshMcpServerTable()
{
    if (!m_mcpServers) {
        return;
    }
    m_mcpServers->setRowCount(0);
    for (const McpServerConfig &config : m_mcpServerConfigs) {
        const int row = m_mcpServers->rowCount();
        m_mcpServers->insertRow(row);
        QString endpoint = config.url;
        if (config.transport != McpTransport::Http) {
            endpoint = config.command;
            for (const QString &arg : config.args) {
                endpoint += QLatin1Char(' ') + arg;
            }
        }
        m_mcpServers->setItem(row, 0, new QTableWidgetItem(config.enabled ? config.name : config.name + i18n(" (disabled)")));
        m_mcpServers->setItem(row, 1, new QTableWidgetItem(config.transportId()));
        m_mcpServers->setItem(row, 2, new QTableWidgetItem(endpoint));
    }
}

void KateAiConfigPage::addMcpServer()
{
    McpServerConfig config;
    config.name = i18n("new-server");
    m_mcpServerConfigs.append(config);
    refreshMcpServerTable();
    m_mcpServers->selectRow(m_mcpServers->rowCount() - 1);
    editMcpServer();
}

void KateAiConfigPage::removeMcpServer()
{
    const int row = m_mcpServers->currentRow();
    if (row < 0 || row >= m_mcpServerConfigs.size()) {
        return;
    }
    m_mcpServerConfigs.removeAt(row);
    refreshMcpServerTable();
    Q_EMIT changed();
}

void KateAiConfigPage::editMcpServer()
{
    const int row = m_mcpServers->currentRow();
    if (row < 0 || row >= m_mcpServerConfigs.size()) {
        return;
    }
    McpServerConfig config = m_mcpServerConfigs.at(row);

    QDialog dialog(this);
    dialog.setWindowTitle(i18n("MCP Server"));
    dialog.setMinimumWidth(560);
    auto *form = new QFormLayout(&dialog);

    auto *nameEdit = new QLineEdit(config.name, &dialog);
    form->addRow(i18n("Name:"), nameEdit);

    auto *transportCombo = new QComboBox(&dialog);
    transportCombo->addItem(i18n("stdio (local process)"), QStringLiteral("stdio"));
    transportCombo->addItem(i18n("HTTP (remote server)"), QStringLiteral("http"));
    transportCombo->setCurrentIndex(config.transport == McpTransport::Http ? 1 : 0);
    form->addRow(i18n("Transport:"), transportCombo);

    auto *commandEdit = new QLineEdit(config.command, &dialog);
    commandEdit->setPlaceholderText(i18n("npx"));
    form->addRow(i18n("Command:"), commandEdit);

    auto *argsEdit = new QLineEdit(config.args.join(u' '), &dialog);
    argsEdit->setPlaceholderText(i18n("-y @modelcontextprotocol/server-filesystem /path"));
    form->addRow(i18n("Arguments:"), argsEdit);

    auto *urlEdit = new QLineEdit(config.url, &dialog);
    urlEdit->setPlaceholderText(QStringLiteral("https://example.com/mcp"));
    form->addRow(i18n("URL:"), urlEdit);

    auto *cwdEdit = new QLineEdit(config.cwd, &dialog);
    form->addRow(i18n("Working directory:"), cwdEdit);

    auto *allowEdit = new QLineEdit(config.alwaysAllow.join(u", "_s), &dialog);
    allowEdit->setPlaceholderText(i18n("tool_name, prefix*, *"));
    form->addRow(i18n("Always allow:"), allowEdit);

    auto *timeoutSpin = new QSpinBox(&dialog);
    timeoutSpin->setRange(1000, 1800000);
    timeoutSpin->setSingleStep(1000);
    timeoutSpin->setSuffix(i18n(" ms"));
    timeoutSpin->setValue(config.timeoutMs);
    form->addRow(i18n("Timeout:"), timeoutSpin);

    auto *enabledBox = new QCheckBox(i18n("Enabled"), &dialog);
    enabledBox->setChecked(config.enabled);
    form->addRow(enabledBox);

    auto syncVisibility = [&dialog, transportCombo, commandEdit, argsEdit, urlEdit, cwdEdit]() {
        const bool http = transportCombo->currentData().toString() == QStringLiteral("http");
        commandEdit->setEnabled(!http);
        argsEdit->setEnabled(!http);
        cwdEdit->setEnabled(!http);
        urlEdit->setEnabled(http);
    };
    connect(transportCombo, &QComboBox::currentIndexChanged, &dialog, syncVisibility);
    syncVisibility();

    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const QString name = nameEdit->text().trimmed();
    if (name.isEmpty()) {
        QMessageBox::warning(this, i18n("MCP Server"), i18n("The server needs a name."));
        return;
    }
    QStringList args;
    const QStringList rawArgs = argsEdit->text().split(u' ', Qt::SkipEmptyParts);
    for (const QString &arg : rawArgs) {
        args.append(arg);
    }
    QStringList alwaysAllow;
    const QStringList rawAllow = allowEdit->text().split(u',', Qt::SkipEmptyParts);
    for (const QString &entry : rawAllow) {
        const QString trimmed = entry.trimmed();
        if (!trimmed.isEmpty()) {
            alwaysAllow.append(trimmed);
        }
    }

    McpServerConfig updated;
    updated.name = name;
    updated.transport = transportCombo->currentData().toString() == QStringLiteral("http") ? McpTransport::Http : McpTransport::Stdio;
    updated.command = commandEdit->text().trimmed();
    updated.args = args;
    updated.cwd = cwdEdit->text().trimmed();
    updated.url = urlEdit->text().trimmed();
    updated.alwaysAllow = alwaysAllow;
    updated.timeoutMs = timeoutSpin->value();
    updated.enabled = enabledBox->isChecked();

    QString error;
    if (!updated.isValid(&error)) {
        QMessageBox::warning(this, i18n("MCP Server"), error);
        return;
    }
    // Renaming a server must not leave the old entry behind.
    m_mcpServerConfigs.removeAt(row);
    m_mcpServerConfigs.append(updated);
    refreshMcpServerTable();
    m_mcpServers->selectRow(m_mcpServers->rowCount() - 1);
    Q_EMIT changed();
}

QString KateAiConfigPage::name() const
{
    return i18n("Kate AI");
}

QString KateAiConfigPage::fullName() const
{
    return i18n("Kate AI Configuration");
}

QIcon KateAiConfigPage::icon() const
{
    return QIcon::fromTheme(u"help-hint"_s);
}

void KateAiConfigPage::apply()
{
    Settings s = m_plugin->settings();

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Providers)) {
        s.provider = providerFromId(m_provider->currentData().toString());
        s.grokApiKey = m_grokKey->text();
        s.openaiApiKey = m_openaiKey->text();
        s.openrouterApiKey = m_openrouterKey->text();
        s.deepseekApiKey = m_deepseekKey->text();
        s.openaiCompatibleApiKey = m_openaiCompatibleKey->text();
        s.claudeCompatibleApiKey = m_claudeCompatibleKey->text();
            s.opencodeApiKey = m_opencodeKey->text();
        s.lumoApiKey = m_lumoKey->text();
        s.acpApiKey = m_acpKey->text();
        s.grokModel = m_grokModel->currentText().trimmed();
        s.openaiModel = m_openaiModel->currentText().trimmed();
        s.openrouterModel = m_openrouterModel->currentText().trimmed();
        s.deepseekModel = m_deepseekModel->currentText().trimmed();
        s.openaiCompatibleModel = m_openaiCompatibleModel->currentText().trimmed();
        s.claudeCompatibleModel = m_claudeCompatibleModel->currentText().trimmed();
    s.opencodeModel = m_opencodeModel->currentText().trimmed();
        s.opencodePlan = openCodePlanFromId(m_opencodePlan->currentData().toString());
        s.opencodeUrl = m_opencodeUrl->text().trimmed();
        s.lumoModel = m_lumoModel->currentText().trimmed();
        s.lumoUrl = m_lumoUrl->text().trimmed();
        s.acpModel = m_acpModel->currentText().trimmed();
        // The first entry is "Auto (agent default)" and maps to an empty value;
        // anything else (picked or typed) is an agent option id.
        s.acpEffort = m_acpEffort->currentIndex() == 0 && m_acpEffort->currentText() == m_acpEffort->itemText(0)
            ? QString()
            : m_acpEffort->currentText().trimmed();
        s.deepseekUrl = m_deepseekUrl->text().trimmed();
        s.openaiCompatibleUrl = m_openaiCompatibleUrl->text().trimmed();
        s.claudeCompatibleUrl = m_claudeCompatibleUrl->text().trimmed();
        s.acpUrl = m_acpUrl->text().trimmed();
        s.acpAgentId = m_acpAgent->currentData().toString();
        s.acpCommand = m_acpCommand->text().trimmed();
        s.acpArgs = m_acpArgs->text().trimmed();
        s.acpApiKeyEnv = m_acpApiKeyEnv->text().trimmed();
        s.apiFormat = apiFormatFromId(m_apiFormat->currentData().toString());
        if (m_orchestrationEnabled) {
            OrchestrationSettings orchestration;
            orchestration.enabled = m_orchestrationEnabled->isChecked();
            orchestration.planner.provider = providerFromId(m_orchestrationPlannerProvider->currentData().toString());
            orchestration.planner.model = m_orchestrationPlannerModel->currentText().trimmed();
            orchestration.planner.effort = m_orchestrationPlannerEffort->currentData().toString();
            orchestration.executor.provider = providerFromId(m_orchestrationExecutorProvider->currentData().toString());
            orchestration.executor.model = m_orchestrationExecutorModel->currentText().trimmed();
            orchestration.executor.effort = m_orchestrationExecutorEffort->currentData().toString();
            orchestration.maxReplans = m_orchestrationMaxReplans->value();
            orchestration.reviewMode = m_orchestrationReviewMode->currentData().toString();
            s.orchestration = orchestration;
        }
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Security)) {
        s.permissionMode = permissionModeFromId(m_permission->currentData().toString());
        s.acceptAllAcpTools = m_acceptAllAcpTools->isChecked();
        s.sandbox = sandboxProfileFromId(m_sandbox->currentData().toString());
        s.tlsPostQuantum = postQuantumModeId(
            postQuantumModeFromId(m_tlsPostQuantum->currentData().toString()));
        s.bashTimeoutMs = m_timeout->value() * 1000;
        s.maxExpandedToolCards = m_maxExpandedToolCards->value();
        s.extraDenyGlobs = m_deny->toPlainText().split(u'\n', Qt::SkipEmptyParts);
        s.allowReadsOutsideWorkspace = m_allowOutsideReads->isChecked();
        s.editInBuffer = m_editInBuffer->isChecked();
        s.editBannersEnabled = m_editBanners->isChecked();
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Agent)) {
        s.maxToolCalls = m_maxIter->value();
        s.maxIterations = s.maxToolCalls;
        s.maxModelRequests = m_maxModelRequests->value();
        s.requestsPerMinute = m_requestsPerMinute->value();
        s.maxSavedConversations = m_maxSavedConversations->value();
        s.planMode = m_planMode->isChecked();
        s.loadProjectInstructions = m_projectInstructions->isChecked();
        s.thinkingMode = m_thinkingMode->isChecked();
        s.extraSystemPrompt = m_system->toPlainText();
        s.contextCompressionLevel = m_compressionLevel->value();
        s.maxGraphNodes = m_maxGraphNodes->value();
        s.maxGraphEdges = m_maxGraphEdges->value();
        s.compressProjectGraph = m_compressGraph->isChecked();
        s.compressEditorContext = m_compressEditorContext->isChecked();
        s.maxEditorContextLength = m_maxEditorContextLength->value();
        s.compressProjectInstructions = m_compressProjectInstructions->isChecked();
        s.maxProjectInstructionsLength = m_maxProjectInstructionsLength->value();
        s.compressSystemPrompt = m_compressSystemPrompt->isChecked();
        s.maxSystemPromptLength = m_maxSystemPromptLength->value();
        // Optimal Intelligence Parameters
        s.temperature = m_temperature->value();
        s.topP = m_topP->value();
        s.maxTokens = m_maxTokens->value();
        s.reasoningEffort = m_reasoningEffort->currentData().toString();
        s.selfCritique = m_selfCritique->isChecked();
        s.parallelToolCalls = m_parallelToolCalls->isChecked();
        s.verbosity = m_verbosity->currentData().toInt();
        // Enhanced Intelligence Parameters
        s.structuredThinking = m_structuredThinking->isChecked();
        s.structuredPlanning = m_structuredPlanning->isChecked();
        s.autoCollapseThinking = m_autoCollapseThinking->isChecked();
        s.showPlanAsChecklist = m_showPlanAsChecklist->isChecked();
        s.maxThinkingTokens = m_maxThinkingTokens->value();
        s.maxPlanSteps = m_maxPlanSteps->value();
        s.requireVerification = m_requireVerification->isChecked();
        s.maxVerificationAttempts = m_maxVerificationAttempts->value();
        s.telemetryEnabled = m_telemetryEnabled->isChecked();
        s.telemetryEndpoint = m_telemetryEndpoint->text().trimmed();
        s.telemetryContentCapture = m_telemetryContentCapture->isChecked();
        s.costBudgetUsd = m_costBudget->value();
        // Context Management
        s.contextWindow = m_contextWindow->value();
        s.keepRecentTokens = m_keepRecentTokens->value();
        s.contextWindowReserve = m_contextWindowReserve->value();
        s.compressOldMessages = m_compressOldMessages->isChecked();
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Completion)) {
        s.completionEnabled = m_completionEnabled->isChecked();
        s.completionTrigger = m_completionTrigger->currentData().toString();
        s.completionRenderMode = m_completionRenderMode->currentData().toString();
        s.completionModel = m_completionModel->text().trimmed();
        s.completionRequestsPerMinute = m_completionRequestsPerMinute->value();
        s.completionContextPrefixChars = m_completionPrefixChars->value();
        s.completionContextSuffixChars = m_completionSuffixChars->value();
        s.completionAutoTriggerDelayMs = m_completionAutoDelay->value();
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Modes)) {
        // Modes, auto-approve and rules
        s.agentMode = m_agentMode->currentData().toString();
        s.autoApproveTools.clear();
        for (auto it = m_autoApproveBoxes.constBegin(); it != m_autoApproveBoxes.constEnd(); ++it) {
            if (it.value()->isChecked()) {
                s.autoApproveTools.append(it.key());
            }
        }
        s.loadAgentRules = m_loadAgentRules->isChecked();
        s.globalRules = m_globalRules->toPlainText();
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Mcp)) {
        // MCP
        s.mcpEnabled = m_mcpEnabled->isChecked();
        s.mcpAutoConnect = m_mcpAutoConnect->isChecked();
        s.mcpTimeoutMs = m_mcpTimeout->value();
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Web)) {
            // Web search
            s.webSearchProvider = m_webProvider->currentData().toString();
            s.webSearchApiKey = m_webApiKey->text().trimmed();
            s.webSearchEndpoint = m_webEndpoint->text().trimmed();
            s.webSearchMaxResults = m_webMaxResults->value();
            s.webSearchTimeoutMs = m_webTimeout->value() * 1000;
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Checkpoints)) {
        // Checkpoints and subtasks
        s.checkpointsEnabled = m_checkpointsEnabled->isChecked();
        s.checkpointRetention = m_checkpointRetention->value();
        s.maxSubtaskDepth = m_maxSubtaskDepth->value();
        s.maxParallelSubtasks = m_maxParallelSubtasks->value();
        s.subtaskTimeoutMs = m_subtaskTimeout->value();
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::AgentTeam)) {
        // The roster is stored as a JSON array so it stays readable in the config
        // file and can be copied between machines.
        QJsonArray rosterArray;
        for (const AgentProfile &profile : m_customAgentList) {
            rosterArray.append(profile.toJson());
        }
        s.agentRoster = rosterArray.isEmpty() ? QString() : QString::fromUtf8(QJsonDocument(rosterArray).toJson(QJsonDocument::Compact));
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Themes)) {
        // Appearance / Themes
        s.themeSource = m_themeSource->currentData().toString();
        s.themePreset = m_themePreset->currentData().toString();
        if (m_themeOverrideValues.isEmpty()) {
            s.themeOverrides.clear();
        } else {
            const QJsonObject overrides = QJsonObject::fromVariantMap(
                [&]() {
                    QVariantMap map;
                    for (auto it = m_themeOverrideValues.constBegin(); it != m_themeOverrideValues.constEnd(); ++it) {
                        map.insert(it.key(), it.value());
                    }
                    return map;
                }());
            s.themeOverrides = QString::fromUtf8(QJsonDocument(overrides).toJson(QJsonDocument::Compact));
        }
    }

    // A tab the user has not opened has no edits of its own, so its stored
    // values must survive Apply untouched.
    if (isTabBuilt(Tab::Voice)) {
        // Voice prompting
        s.voiceProvider = m_voiceProvider->currentData().toString();
        s.voiceApiKey = m_voiceApiKey->text();
        s.voiceEndpoint = m_voiceEndpoint->text().trimmed();
        s.voiceModel = m_voiceModel->text().trimmed().isEmpty() ? u"whisper-1"_s : m_voiceModel->text().trimmed();
        s.voiceLanguage = m_voiceLanguage->text().trimmed();
        s.voiceLocalCommand = m_voiceLocalCommand->text().trimmed();
        s.voiceInputDevice = m_voiceInputDevice->text().trimmed();
        s.voiceNoiseRemoval = m_voiceNoiseRemoval->isChecked();
        s.voiceAutoSend = m_voiceAutoSend->isChecked();
    }

    // The server list is workspace state: an unbuilt MCP tab must not rewrite
    // the stored file from a list that was never loaded.
    if (isTabBuilt(Tab::Mcp) && !m_workspace.isEmpty()) {
            QString error;
            if (!McpConfigStore::save(m_workspace, m_mcpServerConfigs, &error)) {
                qWarning().noquote() << u"Kate AI could not save MCP servers:"_s << error;
            }
    }

    m_plugin->setSettings(s);
}
void KateAiConfigPage::reset()
{
    // Only built tabs have widgets to refresh. A tab that is built later loads
    // the settings that are current at that moment, so this stays complete.
    resetProvidersTab();
    resetSecurityTab();
    resetAgentTab();
    resetModesTab();
    resetMcpTab();
    resetWebTab();
    resetCompletionTab();
    resetCheckpointsTab();
    resetAgentTeamTab();
    resetThemesTab();
    resetVoiceTab();
}

void KateAiConfigPage::setWorkspace(const QString &workspace)
{
    if (m_workspace == workspace) {
        return;
    }
    m_workspace = workspace;
    m_mcpServerConfigs = McpConfigStore::load(workspace);
    refreshMcpServerTable();
}

void KateAiConfigPage::refreshOrchestrationModels()
{
    if (!m_orchestrationPlannerProvider || !m_orchestrationExecutorProvider) {
        return;
    }
    auto fill = [this](QComboBox *providerCombo, QComboBox *modelCombo) {
        if (!providerCombo || !modelCombo) {
            return;
        }
        const Provider provider = providerFromId(providerCombo->currentData().toString());
        const QString current = modelCombo->currentText().trimmed();
        modelCombo->clear();
        modelCombo->addItems(m_modelCatalog.value(provider));
        if (!current.isEmpty()) {
            modelCombo->setCurrentText(current);
        }
    };
    fill(m_orchestrationPlannerProvider, m_orchestrationPlannerModel);
    fill(m_orchestrationExecutorProvider, m_orchestrationExecutorModel);
}


void KateAiConfigPage::updateModelCombo(Provider provider)
{
    QComboBox *combo = nullptr;
    switch (provider) {
        case Provider::Grok:
            combo = m_grokModel;
            break;
        case Provider::OpenAI:
            combo = m_openaiModel;
            break;
        case Provider::OpenRouter:
            combo = m_openrouterModel;
            break;
        case Provider::DeepSeek:
            combo = m_deepseekModel;
            break;
        case Provider::OpenAICompatible:
            combo = m_openaiCompatibleModel;
            break;
        case Provider::ClaudeCompatible:
            combo = m_claudeCompatibleModel;
            break;
        case Provider::OpenCode:
            combo = m_opencodeModel;
            break;
        case Provider::Lumo:
            combo = m_lumoModel;
            break;
        case Provider::Acp:
            combo = m_acpModel;
            break;
        default:
            return;
    }

    if (!combo) return;

    const QSignalBlocker blockCombo(combo);
    const QString currentText = combo->currentText();
    combo->clear();

    // Add models from catalog
    const QStringList models = m_modelCatalog.value(provider);
    if (!models.isEmpty()) {
        combo->addItems(models);
    } else {
        // Fallback to default models if catalog is empty
        combo->addItems(defaultModels(provider));
    }

    // Restore current text if it was set
    if (!currentText.isEmpty()) {
        const int idx = combo->findText(currentText);
        if (idx >= 0) {
            combo->setCurrentIndex(idx);
        } else {
            combo->setCurrentText(currentText);
        }
    }
    refreshOrchestrationModels();
}

void KateAiConfigPage::defaults()
{
    Settings defaults;
    defaults.acpInstalledAgents = m_plugin->settings().acpInstalledAgents;
    m_plugin->setSettings(defaults);
    reset();
}

void KateAiConfigPage::refreshAcpAgentCombo()
{
    if (!m_acpAgent) {
        return;
    }
    // Repopulating fires currentIndexChanged, which would push the preset's
    // launch line into the command fields and lose whatever the user typed.
    const QSignalBlocker blockAgent(m_acpAgent);
    const QString selectedId = m_acpAgent->currentData().toString();
    const QString selectedCommand = m_acpCommand ? m_acpCommand->text() : QString();

    m_acpAgent->clear();
    for (const AcpAgentPreset &preset : acpAgentChoices(m_plugin->settings())) {
        m_acpAgent->addItem(preset.label, preset.id);
    }
    int index = m_acpAgent->findData(selectedId);
    if (index < 0 && !selectedId.isEmpty()) {
        // Uninstalled under our feet, or typed by an older Kate: keep the id
        // instead of silently switching the page to another agent.
        m_acpAgent->addItem(selectedId, selectedId);
        index = m_acpAgent->count() - 1;
    }
    if (index >= 0) {
        m_acpAgent->setCurrentIndex(index);
    }
    if (m_acpCommand && m_acpCommand->text() != selectedCommand) {
        m_acpCommand->setText(selectedCommand);
    }
}

void KateAiConfigPage::applySelectedAcpPreset()
{
    const QString agentId = m_acpAgent->currentData().toString();
    // Registry-installed agents are not presets, so ask for the launch line by
    // id: the registry entry wins, the preset is the fallback. An empty command
    // means nothing is known about this agent (Custom) and the typed values are
    // left untouched.
    const AcpAgentPreset preset = acpAgentLaunchLine(m_plugin->settings(), agentId);
    if (preset.command.isEmpty()) {
        m_acpCommand->setPlaceholderText(i18n("agent binary or npx"));
        m_acpArgs->setPlaceholderText(i18n("stdio / --acp / acp"));
        m_acpApiKeyEnv->setPlaceholderText(i18n("optional env var for the API key"));
        m_acpKey->setPlaceholderText(i18n("Optional — most agents use their own CLI login"));
        return;
    }
    m_acpCommand->setText(preset.command);
    m_acpArgs->setText(preset.args);
    m_acpApiKeyEnv->setText(preset.apiKeyEnv);
    m_acpCommand->setPlaceholderText(preset.command);
    m_acpArgs->setPlaceholderText(preset.args);
    m_acpApiKeyEnv->setPlaceholderText(preset.apiKeyEnv);
    if (agentId == u"codex-acp"_s) {
        m_acpKey->setPlaceholderText(i18n("Optional — uses ChatGPT sign-in when empty"));
    } else {
        m_acpKey->setPlaceholderText(preset.apiKeyEnv.isEmpty()
                                         ? i18n("Optional — this agent uses its own CLI login")
                                         : i18n("Optional — also set as %1", preset.apiKeyEnv));
    }
    // Auto-fetch models when the preset changes the command/args
    if (usesAcpNative(m_plugin->settings())) {
        autoFetchAcpModels();
    }
}

void KateAiConfigPage::updateAcpNativeEnabled()
{
    const bool native = apiFormatFromId(m_apiFormat->currentData().toString()) == ApiFormat::AcpNative;
    m_acpAgent->setEnabled(native);
    m_acpCommand->setEnabled(native);
    m_acpArgs->setEnabled(native);
    m_acpApiKeyEnv->setEnabled(native);
    m_acpUrl->setEnabled(!native);
}

void KateAiConfigPage::updateAcpModelCombo()
{
    if (!usesAcpNative(m_plugin->settings())) {
        return;
    }

    const QString agentId = m_acpAgent->currentData().toString();
    Settings tempSettings = m_plugin->settings();
    tempSettings.acpAgentId = agentId;
    tempSettings.acpCommand = m_acpCommand->text().trimmed();
    tempSettings.acpArgs = m_acpArgs->text().trimmed();
    QStringList models = acpAgentAvailableModels(tempSettings, agentId);

    const QString currentText = m_acpModel->currentText();
    m_acpModel->clear();

    if (!models.isEmpty()) {
        m_acpModel->addItems(models);
    }

    // Restore the previous selection only when it still exists for this agent.
    // Carrying another agent's model id into the new agent makes its --model
    // flag or set_config_option invalid.
    if (!currentText.isEmpty() && (models.isEmpty() || models.contains(currentText))) {
        m_acpModel->setCurrentText(currentText);
    } else if (!models.isEmpty()) {
        m_acpModel->setCurrentIndex(-1);
    }
}

void KateAiConfigPage::invalidateAcpModelCache()
{
    const QString agentId = m_acpAgent->currentData().toString();
    if (agentId.isEmpty()) {
        return;
    }
    Settings s = m_plugin->settings();
    QJsonDocument doc = QJsonDocument::fromJson(s.acpAgentModels.toUtf8());
    QJsonObject agentModels = doc.isObject() ? doc.object() : QJsonObject();
    if (agentModels.contains(agentId)) {
        agentModels.remove(agentId);
        s.acpAgentModels = QString::fromUtf8(QJsonDocument(agentModels).toJson(QJsonDocument::Compact));
        m_plugin->setSettings(s);
    }
    m_lastAcpFetchSignature.clear();
}

void KateAiConfigPage::autoFetchAcpModels()
{
    if (!usesAcpNative(m_plugin->settings()) || !m_acpAutoFetchEnabled) {
        return;
    }
    const QString agentId = m_acpAgent->currentData().toString();
    const QString command = m_acpCommand->text().trimmed();
    const QString args = m_acpArgs->text().trimmed();
    const QString keyEnv = m_acpApiKeyEnv->text().trimmed();
    const QString signature = u"%1|%2|%3|%4"_s.arg(agentId, command, args, keyEnv);
    if (signature == m_lastAcpFetchSignature) {
        return;
    }
    m_lastAcpFetchSignature = signature;
    fetchAcpModels();
}

void KateAiConfigPage::fetchAcpModels()
{
    if (m_apiFormat && apiFormatFromId(m_apiFormat->currentData().toString()) != ApiFormat::AcpNative) {
        return;
    }

    if (m_acpFetchClient) {
        m_acpFetchClient->disconnect(this);
        m_acpFetchClient->stop();
        m_acpFetchClient->deleteLater();
        m_acpFetchClient = nullptr;
    }

    m_acpFetchButton->setEnabled(false);
    m_acpFetchButton->setText(i18n("Fetching..."));
    if (m_acpModelStatus) {
        m_acpModelStatus->setText(i18n("Loading models from agent..."));
        m_acpModelStatus->setToolTip(QString());
    }

    // Use the selected agent ID and current UI values
    const QString agentId = m_acpAgent->currentData().toString();

    // Create a temporary AcpClient to fetch models
    auto *client = new AcpClient(this);
    m_acpFetchClient = client;
    Settings tempSettings = m_plugin->settings();
    tempSettings.provider = Provider::Acp;
    tempSettings.apiFormat = ApiFormat::AcpNative;
    tempSettings.acpAgentId = agentId;
    tempSettings.acpCommand = m_acpCommand->text().trimmed();
    tempSettings.acpArgs = m_acpArgs->text().trimmed();
    tempSettings.acpApiKeyEnv = m_acpApiKeyEnv->text().trimmed();
    tempSettings.acpApiKey = m_acpKey->text().trimmed();
    client->setSettings(tempSettings);
    client->setWorkspace(m_workspace);

    QPointer<QPushButton> btnWeak(m_acpFetchButton);
    QPointer<QLabel> statusWeak(m_acpModelStatus);
    QPointer<QComboBox> modelComboWeak(m_acpModel);

    connect(client, &AcpClient::modelsReceived, this, [this, client, btnWeak, statusWeak, modelComboWeak, agentId](const QStringList &models) {
        if (btnWeak) {
            btnWeak->setEnabled(true);
            btnWeak->setText(i18n("Fetch Models"));
        }

        if (m_acpAgent->currentData().toString() == agentId) {
            const QSignalBlocker blocker(m_acpEffort);
            const bool useDefault = m_acpEffort->currentIndex() == 0
                && m_acpEffort->currentText() == m_acpEffort->itemText(0);
            const QString effort = m_acpEffort->currentText();
            m_acpEffort->clear();
            m_acpEffort->addItem(i18n("Auto (agent default)"), QString());
            m_acpEffort->addItems(client->agentEfforts());
            if (!useDefault && !effort.isEmpty()) {
                m_acpEffort->setCurrentText(effort);
            }
        }
        if (!models.isEmpty()) {
            // Update the combo box
            if (modelComboWeak && m_acpAgent->currentData().toString() == agentId) {
                const QString currentText = modelComboWeak->currentText();
                modelComboWeak->clear();
                modelComboWeak->addItems(models);
                if (!currentText.isEmpty()) {
                    modelComboWeak->setCurrentText(currentText);
                }
            }

            // Save to settings
            Settings s = m_plugin->settings();
            QJsonDocument doc = QJsonDocument::fromJson(s.acpAgentModels.toUtf8());
            QJsonObject agentModels = doc.isObject() ? doc.object() : QJsonObject();
            QJsonArray modelsArray;
            for (const QString &model : models) {
                modelsArray.append(model);
            }
            agentModels[agentId] = modelsArray;
            s.acpAgentModels = QString::fromUtf8(QJsonDocument(agentModels).toJson(QJsonDocument::Compact));
            m_plugin->setSettings(s);

            if (statusWeak) {
                statusWeak->setText(i18n("%1 models", models.size()));
            }
            Q_EMIT changed();
        } else {
            if (statusWeak) {
                statusWeak->setText(i18n("No models advertised"));
            }
        }

        if (m_acpFetchClient == client) {
            m_acpFetchClient = nullptr;
        }
        client->stop();
        client->deleteLater();
    });

    connect(client, &AcpClient::failed, this, [this, client, btnWeak, statusWeak](const QString &error) {
        if (btnWeak) {
            btnWeak->setEnabled(true);
            btnWeak->setText(i18n("Fetch Models"));
        }
        if (statusWeak) {
            statusWeak->setText(i18n("Failed to load models"));
            statusWeak->setToolTip(error);
        }
        if (m_acpFetchClient == client) {
            m_acpFetchClient = nullptr;
        }
        client->deleteLater();
    });

    client->probeModels();
}

void KateAiConfigPage::updateThemePresetEnabled()
{
    const bool isPreset = m_themeSource->currentData().toString() == u"preset"_s;
    m_themePreset->setEnabled(isPreset);
}

void KateAiConfigPage::refreshThemeColorTable()
{
    if (!m_themeColors) {
        return;
    }

    // Compute the base palette from the current UI selection so the preview
    // column shows what each colour would look like without overrides.
    Settings previewSettings = m_plugin->settings();
    previewSettings.themeSource = m_themeSource->currentData().toString();
    previewSettings.themePreset = m_themePreset->currentData().toString();
    previewSettings.themeOverrides.clear();
    const ChatTheme::ChatPalette basePalette = ChatTheme::paletteForSettings(previewSettings);

    const QStringList keys = ChatTheme::themeColorKeys();
    m_themeColors->setRowCount(keys.size());

    for (int row = 0; row < keys.size(); ++row) {
        const QString &key = keys[row];

        // Column 0: label
        auto *labelItem = new QTableWidgetItem(ChatTheme::themeColorLabel(key));
        labelItem->setFlags(labelItem->flags() & ~Qt::ItemIsEditable);
        m_themeColors->setItem(row, 0, labelItem);

        // Column 1: colour preview swatch
        const QString effectiveColor = m_themeOverrideValues.value(key, ChatTheme::paletteColor(basePalette, key));
        auto *previewItem = new QTableWidgetItem;
        previewItem->setFlags(previewItem->flags() & ~Qt::ItemIsEditable);
        previewItem->setBackground(QColor(effectiveColor));
        m_themeColors->setItem(row, 1, previewItem);

        // Column 2: hex value (or "default")
        const bool isOverridden = m_themeOverrideValues.contains(key);
        auto *valueItem = new QTableWidgetItem(isOverridden ? effectiveColor : i18n("(default)"));
        valueItem->setFlags(valueItem->flags() & ~Qt::ItemIsEditable);
        if (!isOverridden) {
            valueItem->setForeground(QColor(ChatTheme::textMuted()));
        }
        m_themeColors->setItem(row, 2, valueItem);

        // Column 3: action buttons (pick / reset)
        auto *actionsWidget = new QWidget;
        auto *actionsLayout = new QHBoxLayout(actionsWidget);
        actionsLayout->setContentsMargins(4, 2, 4, 2);
        actionsLayout->setSpacing(4);

        auto *pickBtn = new QPushButton(i18n("Pick…"), actionsWidget);
        pickBtn->setProperty("themeColorKey", key);
        connect(pickBtn, &QPushButton::clicked, this, [this, key]() {
            pickThemeColor(key);
        });

        auto *resetBtn = new QPushButton(i18n("Reset"), actionsWidget);
        resetBtn->setProperty("themeColorKey", key);
        resetBtn->setEnabled(isOverridden);
        connect(resetBtn, &QPushButton::clicked, this, [this, key]() {
            resetThemeColor(key);
        });

        actionsLayout->addWidget(pickBtn);
        actionsLayout->addWidget(resetBtn);
        actionsLayout->addStretch();
        m_themeColors->setCellWidget(row, 3, actionsWidget);
    }

    m_themeColors->resizeColumnsToContents();
    m_themeColors->horizontalHeader()->setStretchLastSection(true);
}

void KateAiConfigPage::pickThemeColor(const QString &key)
{
    // Start from the current override if set, otherwise the base palette colour.
    Settings previewSettings = m_plugin->settings();
    previewSettings.themeSource = m_themeSource->currentData().toString();
    previewSettings.themePreset = m_themePreset->currentData().toString();
    previewSettings.themeOverrides.clear();
    const ChatTheme::ChatPalette basePalette = ChatTheme::paletteForSettings(previewSettings);

    const QString initial = m_themeOverrideValues.value(key, ChatTheme::paletteColor(basePalette, key));
    const QColor chosen = QColorDialog::getColor(QColor(initial), this, ChatTheme::themeColorLabel(key));
    if (chosen.isValid()) {
        m_themeOverrideValues[key] = chosen.name();
        refreshThemeColorTable();
        Q_EMIT changed();
    }
}

void KateAiConfigPage::resetThemeColor(const QString &key)
{
    m_themeOverrideValues.remove(key);
    refreshThemeColorTable();
    Q_EMIT changed();
}

void KateAiConfigPage::updateVoiceMicStatus()
{
    if (!m_voiceMicStatus) {
        return;
    }
    const QString device = m_voiceInputDevice ? m_voiceInputDevice->text().trimmed() : QString();
    const VoiceInput::MicrophoneStatus status = VoiceInput::probeMicrophone(device);
    if (status.available) {
        m_voiceMicStatus->setText(i18n("Available: %1", status.deviceName.isEmpty() ? i18n("Default microphone") : status.deviceName));
        m_voiceMicStatus->setStyleSheet(QStringLiteral(u"color: %1; font-weight: 600;").arg(ChatTheme::success()));
    } else {
        m_voiceMicStatus->setText(status.reason.isEmpty() ? i18n("No microphone is available or usable.") : status.reason);
        m_voiceMicStatus->setStyleSheet(QStringLiteral(u"color: %1;").arg(ChatTheme::warning()));
    }
    if (m_voiceToolsStatus) {
        m_voiceToolsStatus->setText(VoiceInput::detectedToolsSummary());
    }
}

void KateAiConfigPage::updateVoiceFieldStates()
{
    if (!m_voiceProvider) {
        return;
    }
    const QString backend = m_voiceProvider->currentData().toString();
    const bool isLocal = (backend == u"local_cli"_s);
    const bool isOpenAI = (backend == u"openai"_s);
    m_voiceApiKey->setEnabled(!isLocal);
    m_voiceEndpoint->setEnabled(!isLocal && !isOpenAI);
    m_voiceModel->setEnabled(!isLocal);
    m_voiceLocalCommand->setEnabled(isLocal || backend == u"auto"_s);
}

Settings KateAiConfigPage::currentProviderSettings(Provider provider) const
{
    Settings s = m_plugin ? m_plugin->settings() : Settings{};
    if (isTabBuilt(Tab::Providers)) {
        if (m_grokKey) s.grokApiKey = m_grokKey->text().trimmed();
        if (m_openaiKey) s.openaiApiKey = m_openaiKey->text().trimmed();
        if (m_openrouterKey) s.openrouterApiKey = m_openrouterKey->text().trimmed();
        if (m_deepseekKey) s.deepseekApiKey = m_deepseekKey->text().trimmed();
        if (m_deepseekUrl) s.deepseekUrl = m_deepseekUrl->text().trimmed();
        if (m_openaiCompatibleKey) s.openaiCompatibleApiKey = m_openaiCompatibleKey->text().trimmed();
        if (m_openaiCompatibleUrl) s.openaiCompatibleUrl = m_openaiCompatibleUrl->text().trimmed();
        if (m_claudeCompatibleKey) s.claudeCompatibleApiKey = m_claudeCompatibleKey->text().trimmed();
        if (m_claudeCompatibleUrl) s.claudeCompatibleUrl = m_claudeCompatibleUrl->text().trimmed();
        if (m_opencodeKey) s.opencodeApiKey = m_opencodeKey->text().trimmed();
        if (m_lumoKey) s.lumoApiKey = m_lumoKey->text().trimmed();
        if (m_lumoUrl) s.lumoUrl = m_lumoUrl->text().trimmed();
        if (m_opencodePlan) s.opencodePlan = openCodePlanFromId(m_opencodePlan->currentData().toString());
        if (m_opencodeUrl) s.opencodeUrl = m_opencodeUrl->text().trimmed();
        if (m_acpKey) s.acpApiKey = m_acpKey->text().trimmed();
        if (m_acpUrl) s.acpUrl = m_acpUrl->text().trimmed();
    }
    s.provider = provider;
    return s;
}

bool KateAiConfigPage::canFetchProviderModels(const Settings &settings, Provider provider)
{
    if (!providerSupportsModelListing(provider)) {
        return false;
    }
    Settings copy = settings;
    copy.provider = provider;
    if (!apiKeyFor(copy).trimmed().isEmpty()) {
        return true;
    }
    return provider == Provider::OpenAICompatible
        && isLocalLoopbackUrl(providerBaseUrl(copy));
}

void KateAiConfigPage::resetProvidersTab()
{
    if (!isTabBuilt(Tab::Providers)) {
        return;
    }
    const Settings s = m_plugin->settings();
    {
        // Populate all provider fields with signals blocked so textChanged on
        // key fields does not fire model fetches before URLs and plans are set.
        const QSignalBlocker blockProvider(m_provider);
        const QSignalBlocker blockGrokKey(m_grokKey);
        const QSignalBlocker blockOpenAiKey(m_openaiKey);
        const QSignalBlocker blockOpenRouterKey(m_openrouterKey);
        const QSignalBlocker blockDeepSeekKey(m_deepseekKey);
        const QSignalBlocker blockOpenAiCompatKey(m_openaiCompatibleKey);
        const QSignalBlocker blockClaudeCompatKey(m_claudeCompatibleKey);
        const QSignalBlocker blockOpenCodeKey(m_opencodeKey);
        const QSignalBlocker blockLumoKey(m_lumoKey);
        const QSignalBlocker blockLumoUrl(m_lumoUrl);
        const QSignalBlocker blockOpenCodePlan(m_opencodePlan);
        const QSignalBlocker blockOpenCodeUrl(m_opencodeUrl);
        const QSignalBlocker blockDeepSeekUrl(m_deepseekUrl);
        const QSignalBlocker blockOpenAiCompatUrl(m_openaiCompatibleUrl);
        const QSignalBlocker blockClaudeCompatUrl(m_claudeCompatibleUrl);
        const QSignalBlocker blockAcpKey(m_acpKey);
        const QSignalBlocker blockAcpUrl(m_acpUrl);

        m_provider->setCurrentIndex(std::max(0, m_provider->findData(providerId(s.provider))));
        m_grokKey->setText(s.grokApiKey);
        m_openaiKey->setText(s.openaiApiKey);
        m_openrouterKey->setText(s.openrouterApiKey);
        m_deepseekKey->setText(s.deepseekApiKey);
        m_deepseekUrl->setText(s.deepseekUrl);
        m_openaiCompatibleKey->setText(s.openaiCompatibleApiKey);
        m_openaiCompatibleUrl->setText(s.openaiCompatibleUrl);
        m_claudeCompatibleKey->setText(s.claudeCompatibleApiKey);
        m_claudeCompatibleUrl->setText(s.claudeCompatibleUrl);
        m_opencodeKey->setText(s.opencodeApiKey);
        m_lumoKey->setText(s.lumoApiKey);
        m_lumoUrl->setText(s.lumoUrl);
        m_opencodePlan->setCurrentIndex(std::max(
            0, m_opencodePlan->findData(openCodePlanId(s.opencodePlan))));
        m_opencodeUrl->setText(s.opencodeUrl);
        m_acpKey->setText(s.acpApiKey);
        m_acpUrl->setText(s.acpUrl);
    }

    // Update model combos with catalog and set current model
    updateModelCombo(Provider::Grok);
    updateModelCombo(Provider::OpenAI);
    updateModelCombo(Provider::OpenRouter);
    updateModelCombo(Provider::DeepSeek);
    updateModelCombo(Provider::OpenAICompatible);
    updateModelCombo(Provider::ClaudeCompatible);
    updateModelCombo(Provider::OpenCode);
    updateModelCombo(Provider::Lumo);
    updateModelCombo(Provider::Acp);

    {
        const QSignalBlocker blockGrokModel(m_grokModel);
        const QSignalBlocker blockOpenAiModel(m_openaiModel);
        const QSignalBlocker blockOpenRouterModel(m_openrouterModel);
        const QSignalBlocker blockDeepSeekModel(m_deepseekModel);
        const QSignalBlocker blockOpenAiCompatModel(m_openaiCompatibleModel);
        const QSignalBlocker blockClaudeCompatModel(m_claudeCompatibleModel);
        const QSignalBlocker blockOpenCodeModel(m_opencodeModel);
        const QSignalBlocker blockLumoModel(m_lumoModel);
        const QSignalBlocker blockAcpModel(m_acpModel);
        const QSignalBlocker blockAcpEffort(m_acpEffort);

        m_grokModel->setCurrentText(s.grokModel);
        m_openaiModel->setCurrentText(s.openaiModel);
        m_openrouterModel->setCurrentText(s.openrouterModel);
        m_deepseekModel->setCurrentText(s.deepseekModel);
        m_openaiCompatibleModel->setCurrentText(s.openaiCompatibleModel);
        m_claudeCompatibleModel->setCurrentText(s.claudeCompatibleModel);
        m_opencodeModel->setCurrentText(s.opencodeModel);
        m_lumoModel->setCurrentText(s.lumoModel);
        m_acpModel->setCurrentText(s.acpModel);
        m_acpEffort->setCurrentText(s.acpEffort.trimmed().isEmpty() ? m_acpEffort->itemText(0) : s.acpEffort);
    }

    if (m_orchestrationEnabled) {
        m_orchestrationEnabled->setChecked(s.orchestration.enabled);
        m_orchestrationPlannerProvider->setCurrentIndex(std::max(
            0, m_orchestrationPlannerProvider->findData(providerId(s.orchestration.planner.provider))));
        m_orchestrationExecutorProvider->setCurrentIndex(std::max(
            0, m_orchestrationExecutorProvider->findData(providerId(s.orchestration.executor.provider))));
        refreshOrchestrationModels();
        m_orchestrationPlannerModel->setCurrentText(s.orchestration.planner.model);
        m_orchestrationExecutorModel->setCurrentText(s.orchestration.executor.model);
        m_orchestrationPlannerEffort->setCurrentIndex(std::max(
            0, m_orchestrationPlannerEffort->findData(s.orchestration.planner.effort)));
        m_orchestrationExecutorEffort->setCurrentIndex(std::max(
            0, m_orchestrationExecutorEffort->findData(s.orchestration.executor.effort)));
        m_orchestrationMaxReplans->setValue(s.orchestration.maxReplans);
        m_orchestrationReviewMode->setCurrentIndex(std::max(
            0, m_orchestrationReviewMode->findData(s.orchestration.reviewMode)));
    }
    {
        const QSignalBlocker blockAgent(m_acpAgent);
        int agentIndex = m_acpAgent->findData(s.acpAgentId);
        if (agentIndex < 0 && !s.acpAgentId.isEmpty()) {
            // An agent the combo does not know (installed from the registry in
            // another session, or removed since). Keep it selected and keep its
            // id: falling back to "custom" here silently rewrote the setting on
            // the next Apply and left the model combo showing another agent's
            // cached list.
            QString label = s.acpAgentId;
            for (const AcpAgentPreset &preset : acpAgentChoices(s)) {
                if (preset.id == s.acpAgentId) {
                    label = preset.label;
                    break;
                }
            }
            m_acpAgent->insertItem(m_acpAgent->count(), label, s.acpAgentId);
            agentIndex = m_acpAgent->count() - 1;
        }
        if (agentIndex < 0) {
            agentIndex = m_acpAgent->findData(u"custom"_s);
        }
        m_acpAgent->setCurrentIndex(std::max(0, agentIndex));
    }
    m_acpCommand->setText(s.acpCommand);
    m_acpArgs->setText(s.acpArgs);
    m_acpApiKeyEnv->setText(s.acpApiKeyEnv);
    {
        const QSignalBlocker blockFormat(m_apiFormat);
        m_apiFormat->setCurrentIndex(std::max(0, m_apiFormat->findData(apiFormatId(s.apiFormat))));
    }
    updateAcpNativeEnabled();
    updateAcpModelCombo();

    // Fetch models for all configured API-key providers (plus an active local
    // loopback OpenAI-compatible server) using the complete populated settings.
    if (m_modelFetcher) {
        m_modelFetcher->setSettings(s);
        for (Provider provider : {Provider::Grok, Provider::OpenAI, Provider::OpenRouter,
                                  Provider::DeepSeek, Provider::OpenAICompatible,
                                  Provider::ClaudeCompatible, Provider::Kilo,
                                  Provider::OpenCode, Provider::Lumo}) {
            if (providerIsSelectable(s, provider) && providerSupportsModelListing(provider)) {
                m_modelFetcher->fetchModels(provider);
            }
        }
        // ACP has no catalogue; keep the typed default model as-is.
    }
}

void KateAiConfigPage::resetSecurityTab()
{
    if (!isTabBuilt(Tab::Security)) {
        return;
    }
    const Settings s = m_plugin->settings();
    m_permission->setCurrentIndex(std::max(0, m_permission->findData(permissionModeId(s.permissionMode))));
    m_acceptAllAcpTools->setChecked(s.acceptAllAcpTools);
    m_sandbox->setCurrentIndex(std::max(0, m_sandbox->findData(sandboxProfileId(s.sandbox))));
    m_tlsPostQuantum->setCurrentIndex(std::max(
        0, m_tlsPostQuantum->findData(postQuantumModeId(postQuantumModeFromId(s.tlsPostQuantum)))));
    m_timeout->setValue(std::max(1, s.bashTimeoutMs / 1000));
    m_deny->setPlainText(s.extraDenyGlobs.join(u'\n'));
    m_allowOutsideReads->setChecked(s.allowReadsOutsideWorkspace);
    m_editInBuffer->setChecked(s.editInBuffer);
    m_editBanners->setChecked(s.editBannersEnabled);
    m_maxExpandedToolCards->setValue(s.maxExpandedToolCards);
}

void KateAiConfigPage::resetCompletionTab()
{
    if (!isTabBuilt(Tab::Completion)) {
        return;
    }
    const Settings s = m_plugin->settings();
    m_completionEnabled->setChecked(s.completionEnabled);
    m_completionTrigger->setCurrentIndex(std::max(0, m_completionTrigger->findData(s.completionTrigger)));
    m_completionRenderMode->setCurrentIndex(std::max(0, m_completionRenderMode->findData(s.completionRenderMode)));
    m_completionModel->setText(s.completionModel);
    m_completionRequestsPerMinute->setValue(s.completionRequestsPerMinute);
    m_completionPrefixChars->setValue(s.completionContextPrefixChars);
    m_completionSuffixChars->setValue(s.completionContextSuffixChars);
    m_completionAutoDelay->setValue(s.completionAutoTriggerDelayMs);
}

void KateAiConfigPage::resetAgentTab()
{
    if (!isTabBuilt(Tab::Agent)) {
        return;
    }
    const Settings s = m_plugin->settings();
    m_maxIter->setValue(s.maxToolCalls);
    m_maxModelRequests->setValue(s.maxModelRequests);
    m_requestsPerMinute->setValue(s.requestsPerMinute);
    m_maxSavedConversations->setValue(s.maxSavedConversations);
    m_planMode->setChecked(s.planMode);
    m_projectInstructions->setChecked(s.loadProjectInstructions);
    m_thinkingMode->setChecked(s.thinkingMode);
    m_system->setPlainText(s.extraSystemPrompt);

    m_compressionLevel->setValue(s.contextCompressionLevel);
    m_maxGraphNodes->setValue(s.maxGraphNodes);
    m_maxGraphEdges->setValue(s.maxGraphEdges);
    m_compressGraph->setChecked(s.compressProjectGraph);
    m_compressEditorContext->setChecked(s.compressEditorContext);
    m_maxEditorContextLength->setValue(s.maxEditorContextLength);
    m_compressProjectInstructions->setChecked(s.compressProjectInstructions);
    m_maxProjectInstructionsLength->setValue(s.maxProjectInstructionsLength);
    m_compressSystemPrompt->setChecked(s.compressSystemPrompt);
    m_maxSystemPromptLength->setValue(s.maxSystemPromptLength);

    // Optimal Intelligence Parameters
    m_temperature->setValue(s.temperature);
    m_topP->setValue(s.topP);
    m_maxTokens->setValue(s.maxTokens);
    int reasoningIdx = m_reasoningEffort->findData(s.reasoningEffort);
    m_reasoningEffort->setCurrentIndex(std::max(0, reasoningIdx));
    m_selfCritique->setChecked(s.selfCritique);
    m_parallelToolCalls->setChecked(s.parallelToolCalls);
    m_verbosity->setCurrentIndex(m_verbosity->findData(s.verbosity));

    // Enhanced Intelligence Parameters
    m_structuredThinking->setChecked(s.structuredThinking);
    m_structuredPlanning->setChecked(s.structuredPlanning);
    m_autoCollapseThinking->setChecked(s.autoCollapseThinking);
    m_showPlanAsChecklist->setChecked(s.showPlanAsChecklist);
    m_maxThinkingTokens->setValue(s.maxThinkingTokens);
    m_maxPlanSteps->setValue(s.maxPlanSteps);
    m_requireVerification->setChecked(s.requireVerification);
    m_maxVerificationAttempts->setValue(s.maxVerificationAttempts);
    m_telemetryEnabled->setChecked(s.telemetryEnabled);
    m_telemetryEndpoint->setText(s.telemetryEndpoint);
    m_telemetryContentCapture->setChecked(s.telemetryContentCapture);
    m_costBudget->setValue(s.costBudgetUsd);

    // Context Management
    m_contextWindow->setValue(s.contextWindow);
    m_keepRecentTokens->setValue(s.keepRecentTokens);
    m_contextWindowReserve->setValue(s.contextWindowReserve);
    m_compressOldMessages->setChecked(s.compressOldMessages);
}

void KateAiConfigPage::resetModesTab()
{
    if (!isTabBuilt(Tab::Modes)) {
        return;
    }
    const Settings s = m_plugin->settings();
    // Modes, auto-approve and rules
    int modeIndex = m_agentMode->findData(s.agentMode);
    if (modeIndex < 0) {
        modeIndex = m_agentMode->findData(QStringLiteral("code"));
    }
    m_agentMode->setCurrentIndex(std::max(0, modeIndex));
    for (auto it = m_autoApproveBoxes.constBegin(); it != m_autoApproveBoxes.constEnd(); ++it) {
        it.value()->setChecked(s.autoApproveTools.contains(it.key()));
    }
    m_loadAgentRules->setChecked(s.loadAgentRules);
    m_globalRules->setPlainText(s.globalRules);
}

void KateAiConfigPage::resetMcpTab()
{
    if (!isTabBuilt(Tab::Mcp)) {
        return;
    }
    const Settings s = m_plugin->settings();
    // MCP
    m_mcpEnabled->setChecked(s.mcpEnabled);
    m_mcpAutoConnect->setChecked(s.mcpAutoConnect);
    m_mcpTimeout->setValue(s.mcpTimeoutMs);
    if (!m_mcpServerConfigs.isEmpty()) {
        refreshMcpServerTable();
    }
}

void KateAiConfigPage::resetWebTab()
{
    if (!isTabBuilt(Tab::Web)) {
        return;
    }
    const Settings s = m_plugin->settings();
        // Web search
        {
            const int index = m_webProvider->findData(s.webSearchProvider);
            m_webProvider->setCurrentIndex(index >= 0 ? index : 0);
            m_webApiKey->setText(s.webSearchApiKey);
            m_webEndpoint->setText(s.webSearchEndpoint);
            m_webMaxResults->setValue(qBound(1, s.webSearchMaxResults, 20));
            m_webTimeout->setValue(qBound(1, s.webSearchTimeoutMs / 1000, 120));
        }
}

void KateAiConfigPage::resetCheckpointsTab()
{
    if (!isTabBuilt(Tab::Checkpoints)) {
        return;
    }
    const Settings s = m_plugin->settings();
    // Checkpoints and subtasks
    m_checkpointsEnabled->setChecked(s.checkpointsEnabled);
    m_checkpointRetention->setValue(s.checkpointRetention);
    m_maxSubtaskDepth->setValue(s.maxSubtaskDepth);
    m_maxParallelSubtasks->setValue(s.maxParallelSubtasks);
    m_subtaskTimeout->setValue(s.subtaskTimeoutMs);
}

void KateAiConfigPage::resetAgentTeamTab()
{
    if (!isTabBuilt(Tab::AgentTeam)) {
        return;
    }
    const Settings s = m_plugin->settings();
    m_customAgentList.clear();
    const QString roster = s.agentRoster.trimmed();
    if (!roster.isEmpty()) {
        const QJsonDocument document = QJsonDocument::fromJson(roster.toUtf8());
        if (document.isArray()) {
            const QJsonArray array = document.array();
            for (const QJsonValue &value : array) {
                const AgentProfile profile = AgentProfile::fromJson(value.toObject());
                if (profile.isValid()) {
                    m_customAgentList.append(profile);
                }
            }
        }
    }
    refreshCustomAgentTable();
}

void KateAiConfigPage::resetThemesTab()
{
    if (!isTabBuilt(Tab::Themes)) {
        return;
    }
    const Settings s = m_plugin->settings();
    // Appearance / Themes
    {
        const QSignalBlocker blockSource(m_themeSource);
        const int srcIdx = m_themeSource->findData(s.themeSource);
        m_themeSource->setCurrentIndex(srcIdx >= 0 ? srcIdx : 0);
    }
    {
        const QSignalBlocker blockPreset(m_themePreset);
        const int presetIdx = m_themePreset->findData(s.themePreset);
        m_themePreset->setCurrentIndex(presetIdx >= 0 ? presetIdx : 0);
    }
    updateThemePresetEnabled();

    // Load overrides from settings
    m_themeOverrideValues.clear();
    if (!s.themeOverrides.trimmed().isEmpty()) {
        const QJsonDocument doc = QJsonDocument::fromJson(s.themeOverrides.toUtf8());
        if (doc.isObject()) {
            const QJsonObject obj = doc.object();
            for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
                if (QColor(it.value().toString()).isValid()) {
                    m_themeOverrideValues.insert(it.key(), it.value().toString());
                }
            }
        }
    }
    refreshThemeColorTable();
}

void KateAiConfigPage::resetVoiceTab()
{
    if (!isTabBuilt(Tab::Voice)) {
        return;
    }
    const Settings s = m_plugin->settings();
    // Voice prompting
    {
        const QSignalBlocker blockVoice(m_voiceProvider);
        const int idx = m_voiceProvider->findData(s.voiceProvider);
        m_voiceProvider->setCurrentIndex(idx >= 0 ? idx : 0);
    }
    m_voiceApiKey->setText(s.voiceApiKey);
    m_voiceEndpoint->setText(s.voiceEndpoint);
    m_voiceModel->setText(s.voiceModel);
    m_voiceLanguage->setText(s.voiceLanguage);
    m_voiceLocalCommand->setText(s.voiceLocalCommand);
    m_voiceInputDevice->setText(s.voiceInputDevice);
    m_voiceNoiseRemoval->setChecked(s.voiceNoiseRemoval);
    m_voiceAutoSend->setChecked(s.voiceAutoSend);
    updateVoiceFieldStates();
    updateVoiceMicStatus();
}

} // namespace KateAi
