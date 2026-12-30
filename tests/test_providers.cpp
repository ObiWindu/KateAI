#include "acpclient.h"
#include "types.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTest>

using namespace Qt::Literals::StringLiterals;
using namespace KateAi;

class TestProviders : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void compressTextStaysInsideItsBudget()
    {
        // The indicator used to be added after the cut, so the result was
        // longer than the caller asked for.
        const QString text = QString(500, QLatin1Char('x'));
        const QString compressed = compressText(text, 100, true);
        QVERIFY2(compressed.size() <= 100,
                 qPrintable(QStringLiteral("compressText returned %1 characters").arg(compressed.size())));
        QVERIFY(compressed.contains(u"truncated"_s));
        // A budget smaller than the indicator itself must still be honoured.
        QCOMPARE(compressText(text, 5, true), QString(5, QLatin1Char('x')));
    }

    void apiEndpointDoesNotDoubleTheVersionSegment()
    {
        QCOMPARE(joinApiEndpoint(u"https://api.anthropic.com/v1"_s, u"/v1/messages"_s),
                 u"https://api.anthropic.com/v1/messages"_s);
        QCOMPARE(joinApiEndpoint(u"https://api.anthropic.com"_s, u"/v1/messages"_s),
                 u"https://api.anthropic.com/v1/messages"_s);
        QCOMPARE(joinApiEndpoint(u"https://api.openai.com/v1/"_s, u"/chat/completions"_s),
                 u"https://api.openai.com/v1/chat/completions"_s);
        QCOMPARE(joinApiEndpoint(u"http://localhost:8080"_s, u"/acp/v1/chat/completions"_s),
                 u"http://localhost:8080/acp/v1/chat/completions"_s);
    }

    void truncateSafeDoesNotSplitASurrogatePair()
    {
        // A cut in the middle of an astral character leaves half of it behind,
        // and a lone surrogate is serialised as U+FFFD.
        // An emoji (a surrogate pair in UTF-16) followed by three letters.
        const QString text = QString::fromUtf8("\xF0\x9F\x98\x80" "abc");
        const QString cut = truncateSafe(text, 1);
        QVERIFY2(cut.isEmpty() || !cut.at(cut.size() - 1).isHighSurrogate(),
                 "the cut left a lone high surrogate behind");
        const QString full = truncateSafe(text, 100);
        QCOMPARE(full, text);
    }

    void smartCompressContextStaysInsideItsBudget()
    {
        // The marker used to be added on top of the kept head and tail.
        const QString text = QString(2000, QLatin1Char('x'));
        const QString compressed = smartCompressContext(text, 500, true);
        QVERIFY2(compressed.size() <= 500,
                 qPrintable(QStringLiteral("smartCompressContext returned %1 characters").arg(compressed.size())));
    }

    void smartCompressContextDoesNotSplitASurrogatePair()
    {
        const QString text = QString::fromUtf8("\xF0\x9F\x98\x80") + QString(2000, QLatin1Char('x'));
        const QString compressed = smartCompressContext(text, 500, true);
        for (int i = 0; i < compressed.size(); ++i) {
            const QChar c = compressed.at(i);
            if (c.isHighSurrogate()) {
                QVERIFY2(i + 1 < compressed.size() && compressed.at(i + 1).isLowSurrogate(),
                         "the compression left a lone high surrogate behind");
                ++i;
            } else {
                QVERIFY2(!c.isLowSurrogate(), "the compression left a lone low surrogate behind");
            }
        }
    }

    void aTelegramProviderHasAnId()
    {
        // The enumerator fell through to "grok", so the provider could not be
        // selected at all.
        QCOMPARE(providerId(Provider::Telegram), u"telegram"_s);
        QCOMPARE(providerFromId(u"telegram"_s), Provider::Telegram);
    }

    void anEmptyBaseUrlFallsBackToTheProviderDefault()
    {
        Settings settings;
        settings.provider = Provider::OpenAICompatible;
        settings.openaiCompatibleUrl.clear();
        QVERIFY(!providerBaseUrl(settings).isEmpty());
        settings.provider = Provider::ClaudeCompatible;
        settings.claudeCompatibleUrl.clear();
        QVERIFY(!providerBaseUrl(settings).isEmpty());
    }

    void noProviderShipsHardCodedModelNames()
    {
        // Model names used to be baked into defaultModels() and into the
        // Settings defaults, which went stale on every release and offered
        // models a given key could not reach. Everything must come from the
        // provider's own catalogue now.
        const QList<Provider> all = {Provider::Grok,
                                     Provider::OpenAI,
                                     Provider::OpenRouter,
                                     Provider::DeepSeek,
                                     Provider::OpenAICompatible,
                                     Provider::ClaudeCompatible,
                                     Provider::Kilo,
                                     Provider::Acp,
                                     Provider::OpenCode,
                                     Provider::Lumo};
        for (const Provider provider : all) {
            QVERIFY2(defaultModels(provider).isEmpty(),
                     "defaultModels() must not hard-code model names");
        }

        Settings fresh;
        QVERIFY2(fresh.grokModel.isEmpty(), "Settings must not default to a model name");
        QVERIFY2(fresh.openaiModel.isEmpty(), "Settings must not default to a model name");
        QVERIFY2(fresh.openrouterModel.isEmpty(), "Settings must not default to a model name");
        QVERIFY2(fresh.deepseekModel.isEmpty(), "Settings must not default to a model name");
        QVERIFY2(fresh.kiloModel.isEmpty(), "Settings must not default to a model name");
        QVERIFY2(fresh.acpModel.isEmpty(), "Settings must not default to a model name");
        QVERIFY2(fresh.opencodeModel.isEmpty(), "Settings must not default to a model name");
        QVERIFY2(fresh.lumoModel.isEmpty(), "Settings must not default to a model name");
    }

    void openCodeIsAProvider()
    {
        QCOMPARE(providerId(Provider::OpenCode), u"opencode"_s);
        QCOMPARE(providerFromId(u"opencode"_s), Provider::OpenCode);
        QVERIFY(!providerLabel(Provider::OpenCode).isEmpty());

        // Documented Console endpoint: the catalogue and OpenAI-compatible
        // requests are served from /inference/v1.
        QCOMPARE(providerBaseUrl(Provider::OpenCode), u"https://opencode.ai/inference/v1"_s);

        Settings settings;
        settings.provider = Provider::OpenCode;
        settings.opencodeUrl.clear();
        QCOMPARE(providerBaseUrl(settings), u"https://opencode.ai/inference/v1"_s);
        settings.opencodePlan = OpenCodePlan::Go;
        QCOMPARE(providerBaseUrl(settings), u"https://opencode.ai/inference/go/v1"_s);
        settings.opencodeUrl = u"http://127.0.0.1:1234/v1"_s;
        QCOMPARE(providerBaseUrl(settings), u"http://127.0.0.1:1234/v1"_s);

        settings.opencodeApiKey = u"test-key"_s;
        QCOMPARE(apiKeyFor(settings), u"test-key"_s);
        settings.opencodeModel = u"gpt-5.5"_s;
        QCOMPARE(modelFor(settings), u"gpt-5.5"_s);

        // It is OpenAI-compatible, so its catalogue can be listed.
        QVERIFY(providerSupportsModelListing(Provider::OpenCode));
    }

    void openCodePlanIdsRoundTrip()
    {
        QCOMPARE(openCodePlanFromId(openCodePlanId(OpenCodePlan::PayAsYouGo)),
                 OpenCodePlan::PayAsYouGo);
        QCOMPARE(openCodePlanFromId(openCodePlanId(OpenCodePlan::Go)),
                 OpenCodePlan::Go);
        QCOMPARE(openCodePlanFromId(u"GO"_s), OpenCodePlan::Go);
        QCOMPARE(openCodePlanFromId(QString()), OpenCodePlan::PayAsYouGo);
        QVERIFY(!openCodePlanLabel(OpenCodePlan::Go).isEmpty());
    }

    void everyProviderRoundTripsThroughItsId()
    {
        const QList<Provider> all = {Provider::Grok,
                                     Provider::OpenAI,
                                     Provider::OpenRouter,
                                     Provider::DeepSeek,
                                     Provider::OpenAICompatible,
                                     Provider::ClaudeCompatible,
                                     Provider::Kilo,
                                     Provider::Acp,
                                     Provider::OpenCode,
                                     Provider::Lumo};
        for (const Provider provider : all) {
            const QString id = providerId(provider);
            QVERIFY(!id.isEmpty());
            QCOMPARE(providerFromId(id), provider);
            QVERIFY(!providerBaseUrl(provider).isEmpty());
            QVERIFY(!providerLabel(provider).isEmpty());
        }
    }

    void eachProviderHasItsOwnKeyAndModelSlot()
    {
        // A provider sharing another provider's slot is a silent bug: you set
        // the key and the model never reaches the wire.
        Settings settings;
        settings.openaiApiKey = u"a"_s;
        settings.openrouterApiKey = u"b"_s;
        settings.opencodeApiKey = u"c"_s;
        settings.openaiModel = u"m1"_s;
        settings.openrouterModel = u"m2"_s;
        settings.opencodeModel = u"m3"_s;

        settings.provider = Provider::OpenAI;
        QCOMPARE(apiKeyFor(settings), u"a"_s);
        QCOMPARE(modelFor(settings), u"m1"_s);
        settings.provider = Provider::OpenRouter;
        QCOMPARE(apiKeyFor(settings), u"b"_s);
        QCOMPARE(modelFor(settings), u"m2"_s);
        settings.provider = Provider::OpenCode;
        QCOMPARE(apiKeyFor(settings), u"c"_s);
        QCOMPARE(modelFor(settings), u"m3"_s);
    }

    void acpHasNoCatalogueEndpoint()
    {
        // ACP agents advertise themselves, so there is nothing to fetch and
        // the agent must not try.
        QVERIFY(!providerSupportsModelListing(Provider::Acp));
        QVERIFY(providerSupportsModelListing(Provider::OpenAI));
        QVERIFY(providerSupportsModelListing(Provider::OpenRouter));
    }

    void lumoIsAProvider()
    {
        // Proton Lumo documents an OpenAI-compatible endpoint at
        // https://lumo-api.proton.me/v1 with a catalogue at GET /models.
        QCOMPARE(providerId(Provider::Lumo), u"lumo"_s);
        QCOMPARE(providerFromId(u"lumo"_s), Provider::Lumo);
        QVERIFY(!providerLabel(Provider::Lumo).isEmpty());
        QCOMPARE(providerBaseUrl(Provider::Lumo), u"https://lumo-api.proton.me/v1"_s);

        Settings settings;
        settings.provider = Provider::Lumo;
        settings.lumoUrl.clear();
        QCOMPARE(providerBaseUrl(settings), u"https://lumo-api.proton.me/v1"_s);
        settings.lumoUrl = u"http://127.0.0.1:4321/v1"_s;
        QCOMPARE(providerBaseUrl(settings), u"http://127.0.0.1:4321/v1"_s);
        settings.lumoApiKey = u"lumo-test-key"_s;
        QCOMPARE(apiKeyFor(settings), u"lumo-test-key"_s);
        settings.lumoModel = u"lumo-max"_s;
        QCOMPARE(modelFor(settings), u"lumo-max"_s);

        // OpenAI-compatible, so its catalogue can be listed, and it needs a key.
        QVERIFY(providerSupportsModelListing(Provider::Lumo));
        QVERIFY(providerRequiresApiKey(settings, Provider::Lumo));
        QVERIFY(providerIsSelectable(settings, Provider::Lumo));
        QVERIFY(defaultModels(Provider::Lumo).isEmpty());
    }

    void lumoCodeIsAnAcpPreset()
    {
        // Lumo Code ships in the Lumo CLI: `lumo acp` is the stdio JSON-RPC
        // server the editor drives.
        const AcpAgentPreset preset = acpAgentPreset(u"lumo-code"_s);
        QCOMPARE(preset.id, u"lumo-code"_s);
        QCOMPARE(preset.command, u"lumo"_s);
        QCOMPARE(preset.args, u"acp"_s);
        QCOMPARE(preset.apiKeyEnv, u"LUMO_API_KEY"_s);
        QVERIFY(!preset.label.isEmpty());

        QCOMPARE(acpAgentIdMatching(u"lumo"_s, u"acp"_s), u"lumo-code"_s);
        QCOMPARE(acpAgentIdMatching(u"lumo"_s, QString()), u"lumo-code"_s);

        Settings settings;
        settings.provider = Provider::Acp;
        settings.acpAgentId = u"lumo-code"_s;
        settings.acpCommand = u"lumo"_s;
        settings.acpArgs = u"acp"_s;
        QVERIFY(acpAgentIsLumo(settings));
        QCOMPARE(acpAgentDisplayName(settings), u"Lumo Code"_s);

        // `lumo` without the subcommand opens the interactive session, so the
        // quirks table must supply `acp` the way it does for OpenCode.
        settings.acpArgs.clear();
        QCOMPARE(AcpClient::agentArguments(settings), (QStringList{u"acp"_s}));
        settings.acpArgs = u"--mode auto-edit acp"_s;
        QCOMPARE(AcpClient::agentArguments(settings),
                 (QStringList{u"--mode"_s, u"auto-edit"_s, u"acp"_s}));
    }

    void pickerSurfacesConfiguredAcpModelWithoutCatalogue()
    {
        Settings settings;
        settings.provider = Provider::Acp;
        settings.acpApiKey = u"acp-key"_s;
        settings.acpModel = u"workspace-agent"_s;

        QCOMPARE(pickerModelsFor(settings, Provider::Acp, {}),
                 QStringList{u"workspace-agent"_s});

        const QStringList catalog{u"other"_s, u"workspace-agent"_s};
        QCOMPARE(pickerModelsFor(settings, Provider::Acp, catalog), catalog);

        const QStringList withoutConfigured{u"alpha"_s, u"beta"_s};
        QCOMPARE(pickerModelsFor(settings, Provider::Acp, withoutConfigured),
                 (QStringList{u"workspace-agent"_s, u"alpha"_s, u"beta"_s}));

        settings.acpModel.clear();
        QVERIFY(pickerModelsFor(settings, Provider::Acp, {}).isEmpty());
    }

    void planParsingTerminatesOnATrailingLine()
    {
        // parsePlanFromText() used to spin forever once the plan section ended:
        // the final line was processed, `i` was never advanced past the end of
        // the text, and the loop re-entered on the same empty segment for as
        // long as fewer than 20 steps had been parsed.
        const QJsonArray noNewline = parsePlanFromText(u"Plan:\n1. Read the file\n2. Fix the bug"_s);
        QCOMPARE(noNewline.size(), 2);
        QCOMPARE(noNewline.at(0).toObject().value(u"description"_s).toString(), u"Read the file"_s);
        QCOMPARE(noNewline.at(1).toObject().value(u"description"_s).toString(), u"Fix the bug"_s);

        const QJsonArray withNewline = parsePlanFromText(u"Plan:\n1. Read the file\n2. Fix the bug\n"_s);
        QCOMPARE(withNewline.size(), 2);

        // A single step is enough to trigger the hang.
        const QJsonArray single = parsePlanFromText(u"Steps:\n- Do it"_s);
        QCOMPARE(single.size(), 1);

        // No plan heading means no plan, and no loop.
        QVERIFY(parsePlanFromText(u"Here is the answer."_s).isEmpty());

        // Steps stay capped so a runaway reply cannot grow the checklist.
        QString many = u"Plan:\n"_s;
        for (int i = 0; i < 40; ++i) {
            many += u"%1. step %2\n"_s.arg(i + 1).arg(i);
        }
        QCOMPARE(parsePlanFromText(many).size(), 20);
    }

    void planMergeKeepsIdsStable()
    {
        const QJsonArray plan = parsePlanFromText(u"Plan:\n1. one\n2. two"_s);
        const QJsonArray extended = mergePlanIntoAssistantMessage(plan, u"Plan:\n1. one\n2. two\n3. three"_s);
        QCOMPARE(extended.size(), 3);
        QCOMPARE(extended.at(0).toObject().value(u"id"_s).toString(), u"step1"_s);
        QCOMPARE(extended.at(2).toObject().value(u"description"_s).toString(), u"three"_s);
    }

    void acpNativeIsStdioTransport()
    {
        Settings settings;
        settings.provider = Provider::Acp;
        QCOMPARE(settings.apiFormat, ApiFormat::AcpNative);
        QVERIFY(usesAcpNative(settings));
        QVERIFY(!providerRequiresApiKey(settings, Provider::Acp));
        QVERIFY(providerIsSelectable(settings, Provider::Acp));
        QCOMPARE(settings.acpAgentId, u"grok-build"_s);
        QCOMPARE(settings.acpCommand, u"grok"_s);
        QCOMPARE(settings.acpArgs, u"agent stdio"_s);
        QCOMPARE(providerLabel(Provider::Acp), u"ACP"_s);
        QCOMPARE(acpAgentDisplayName(settings), u"Grok Build"_s);
        QCOMPARE(acpAgentPreset(u"gemini"_s).args, u"--acp"_s);
        QCOMPARE(acpAgentIdMatching(u"goose"_s, u"acp"_s), u"goose"_s);
        QCOMPARE(acpAgentIdMatching(u"python3"_s, u"agent.py"_s), u"custom"_s);

        settings.apiFormat = ApiFormat::OpenAICompatible;
        QVERIFY(!usesAcpNative(settings));
        QVERIFY(providerRequiresApiKey(settings, Provider::Acp));
        QCOMPARE(acpAgentDisplayName(settings), u"ACP"_s);
    }

    void installedAgentIsSelectableAndKeepsItsId()
    {
        // Agents installed from the ACP registry get ids the preset list does not
        // know ("opencode-v2" is not "opencode"). The config page used to fall
        // back to "custom" for them, which both hid the running agent from the
        // combo and showed the *custom* cache — a list of free models only — in
        // the model picker, even though the account was subscribed.
        Settings settings;
        settings.provider = Provider::Acp;

        QJsonArray installed;
        QJsonObject opencode;
        opencode.insert(u"id"_s, u"opencode-v2"_s);
        opencode.insert(u"name"_s, u"OpenCode V2"_s);
        opencode.insert(u"command"_s, u"/opt/kateai/acp-agents/opencode-v2/opencode"_s);
        opencode.insert(u"args"_s, QJsonArray{u"acp"_s});
        installed.append(opencode);
        // grok-build is both installed and a preset: the preset entry must win,
        // otherwise the combo would list the same agent twice.
        QJsonObject grok;
        grok.insert(u"id"_s, u"grok-build"_s);
        grok.insert(u"name"_s, u"Grok Build"_s);
        grok.insert(u"command"_s, u"npx"_s);
        installed.append(grok);
        settings.acpInstalledAgents =
            QString::fromUtf8(QJsonDocument(installed).toJson(QJsonDocument::Compact));

        const QList<AcpAgentPreset> choices = acpAgentChoices(settings);
        QStringList ids;
        for (const AcpAgentPreset &choice : choices) {
            ids.append(choice.id);
        }

        QVERIFY2(ids.contains(u"opencode-v2"_s),
                 "installed agent missing from the ACP Agent choices");
        QCOMPARE(ids.count(u"grok-build"_s), 1);
        // Custom stays selectable and stays last, so it is never the default.
        QCOMPARE(ids.count(u"custom"_s), 1);
        QCOMPARE(ids.constLast(), u"custom"_s);

        // The installed agent resolves to the registry name and launch line, so
        // selecting it does not wipe the command fields.
        const AcpAgentPreset launch = acpAgentLaunchLine(settings, u"opencode-v2"_s);
        QCOMPARE(launch.label, u"OpenCode V2"_s);
        QCOMPARE(launch.command, u"/opt/kateai/acp-agents/opencode-v2/opencode"_s);
        QCOMPARE(launch.args, u"acp"_s);
        QCOMPARE(acpAgentDisplayName(settings), u"Grok Build"_s);

        // An agent known to neither keeps an empty launch line: the typed
        // command/args must not be overwritten by it.
        settings.acpAgentId = u"something-new"_s;
        QVERIFY(acpAgentLaunchLine(settings, u"something-new"_s).command.isEmpty());
    }

    void installedAgentModelsAreReadFromItsOwnCacheKey()
    {
        // The picker reads the cache under the agent id, so an installed agent
        // must be looked up under its own key and never under "custom".
        Settings settings;
        QJsonArray installed;
        QJsonObject opencode;
        opencode.insert(u"id"_s, u"opencode-v2"_s);
        opencode.insert(u"name"_s, u"OpenCode V2"_s);
        installed.append(opencode);
        settings.acpInstalledAgents =
            QString::fromUtf8(QJsonDocument(installed).toJson(QJsonDocument::Compact));
        settings.acpAgentModels = u"{\"custom\":[\"opencode/free-only\"],"
                                  "\"opencode-v2\":[\"opencode/free\",\"opencode-go/paid\"]}"_s;

        const QStringList models = acpAgentAvailableModels(settings, u"opencode-v2"_s);
        QCOMPARE(models, (QStringList{u"opencode/free"_s, u"opencode-go/paid"_s}));
    }

    void localLoopbackOpenAiCompatibleIsSelectableWithoutApiKey()
    {
        QVERIFY(isLocalLoopbackUrl(u"http://localhost:11434/v1"_s));
        QVERIFY(isLocalLoopbackUrl(u"http://127.0.0.1:1234/v1"_s));
        QVERIFY(isLocalLoopbackUrl(u"http://[::1]:8000/v1"_s));
        QVERIFY(!isLocalLoopbackUrl(u"https://api.openai.com/v1"_s));
        QVERIFY(!isLocalLoopbackUrl(QString()));

        // Default settings keep OpenAICompatible hidden until selected or given a model/key.
        Settings defaults;
        QVERIFY(!providerIsSelectable(defaults, Provider::OpenAICompatible));

        // Selecting OpenAICompatible with a local loopback URL makes it selectable keyless.
        Settings activeLocal;
        activeLocal.provider = Provider::OpenAICompatible;
        activeLocal.openaiCompatibleUrl = u"http://localhost:11434/v1"_s;
        QVERIFY(providerIsSelectable(activeLocal, Provider::OpenAICompatible));

        // Configuring a model on a local loopback server also keeps it selectable.
        Settings configuredLocal;
        configuredLocal.provider = Provider::Acp;
        configuredLocal.openaiCompatibleUrl = u"http://127.0.0.1:1234/v1"_s;
        configuredLocal.openaiCompatibleModel = u"qwen3:32b"_s;
        QVERIFY(providerIsSelectable(configuredLocal, Provider::OpenAICompatible));

        // A remote OpenAI-compatible server without an API key is not selectable.
        Settings remoteKeyless;
        remoteKeyless.provider = Provider::OpenAICompatible;
        remoteKeyless.openaiCompatibleUrl = u"https://api.example.com/v1"_s;
        remoteKeyless.openaiCompatibleModel = u"custom-model"_s;
        QVERIFY(!providerIsSelectable(remoteKeyless, Provider::OpenAICompatible));
    }
};

QTEST_GUILESS_MAIN(TestProviders)
#include "test_providers.moc"