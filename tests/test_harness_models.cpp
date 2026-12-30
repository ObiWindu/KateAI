/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "contextmanager.h"
#include "harness/models.h"

#include <QTest>

using namespace Qt::Literals::StringLiterals;
using namespace KateAi;

class TestHarnessModels : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void resolvesKnownFamilies()
    {
        const ModelProfile claude = ModelProfiles::resolve(Provider::ClaudeCompatible, u"claude-sonnet-4"_s);
        QVERIFY(claude.known);
        QCOMPARE(claude.contextWindow, 200000);
        QCOMPARE(claude.cacheStyle, CacheStyle::Anthropic);
        QCOMPARE(claude.promptVariant, PromptVariant::Anthropic);
        QCOMPARE(claude.toolSchemaDialect, u"anthropic"_s);

        const ModelProfile deepseek = ModelProfiles::resolve(Provider::DeepSeek, u"deepseek-chat"_s);
        QCOMPARE(deepseek.contextWindow, 128000);
        QCOMPARE(deepseek.promptVariant, PromptVariant::DeepSeek);

        const ModelProfile gemini = ModelProfiles::resolve(Provider::OpenAICompatible, u"gemini-2.5-pro"_s);
        QCOMPARE(gemini.contextWindow, 1000000);
        QCOMPARE(gemini.cacheStyle, CacheStyle::Gemini);

        const ModelProfile grok = ModelProfiles::resolve(Provider::Grok, u"grok-4"_s);
        QCOMPARE(grok.contextWindow, 256000);

        const ModelProfile gpt = ModelProfiles::resolve(Provider::OpenAI, u"gpt-5-codex"_s);
        QCOMPARE(gpt.editDialect, EditDialect::PatchFirst);
        QVERIFY(gpt.supportsReasoning);
    }

    void legacyWindowFamiliesStillResolve()
    {
        const ModelProfile cohere =
            ModelProfiles::resolve(Provider::OpenAICompatible, u"command-r-plus"_s);
        QVERIFY(cohere.known);
        QCOMPARE(cohere.contextWindow, 128000);
    }

    void unknownModelGetsConservativeFallback()
    {
        const ModelProfile unknown = ModelProfiles::resolve(Provider::OpenAICompatible, u"mystery-1"_s);
        QVERIFY(!unknown.known);
        QCOMPARE(unknown.contextWindow, 32768);
        QCOMPARE(unknown.editDialect, EditDialect::Exact);
        QCOMPARE(unknown.cacheStyle, CacheStyle::None);
        QCOMPARE(unknown.family, u"unknown"_s);
    }

    void contextManagerUsesTheSameRegistry()
    {
        QCOMPARE(ContextManager::contextWindowFor(u"gemini-2.5-pro"_s), 1000000);
        QCOMPARE(ContextManager::contextWindowFor(u"deepseek-chat"_s), 128000);
        QCOMPARE(ContextManager::contextWindowFor(u"totally-unknown"_s), 32768);
    }

    void jsonIsStable()
    {
        const ModelProfile profile = ModelProfiles::resolve(Provider::OpenAI, u"gpt-4.1"_s);
        const QJsonObject json = ModelProfiles::toJson(profile);
        QCOMPARE(json.value(u"family"_s).toString(), u"openai"_s);
        QCOMPARE(json.value(u"cacheStyle"_s).toString(), u"automatic"_s);
        QCOMPARE(json.value(u"editDialect"_s).toString(), u"patch-first"_s);
        QVERIFY(json.value(u"known"_s).toBool());
    }

    void catalogueMetadataOverridesFamilyDefaults()
    {
        // OpenCode Console publishes models.dev v2 metadata. The resolver must
        // use the live window, prices, cache support and thinking levels
        // instead of the bundled Claude family defaults.
        QJsonObject model;
        model.insert(u"id"_s, u"claude-sonnet-5-5"_s);
        model.insert(u"name"_s, u"Claude Sonnet 5.5"_s);
        model.insert(u"family"_s, u"claude-sonnet"_s);
        model.insert(u"limit"_s, QJsonObject{{u"context"_s, 1000000},
                                             {u"output"_s, 128000}});
        model.insert(u"cost"_s, QJsonObject{
            {u"text"_s, QJsonObject{
                {u"input"_s, QJsonObject{
                    {u"price"_s, 2.0},
                    {u"cache"_s, QJsonObject{{u"read"_s, 0.1}, {u"write"_s, 2.5}}}}},
                {u"output"_s, QJsonObject{{u"price"_s, 10.0}}}}}});
        model.insert(u"capabilities"_s, QJsonObject{
            {u"reasoning"_s, QJsonObject{
                {u"supported"_s, true},
                {u"effort"_s, QJsonArray{u"low"_s, u"medium"_s, u"high"_s, u"xhigh"_s, u"max"_s}}}},
            {u"tools"_s, QJsonObject{{u"supported"_s, true}}}});

        ModelProfiles::registerModels(Provider::OpenCode, QJsonArray{model});
        const ModelProfile profile =
            ModelProfiles::resolve(Provider::OpenCode, u"claude-sonnet-5-5"_s);
        QVERIFY(profile.known);
        QCOMPARE(profile.provider, Provider::OpenCode);
        QCOMPARE(profile.displayName, u"Claude Sonnet 5.5"_s);
        QCOMPARE(profile.contextWindow, 1000000);
        QCOMPARE(profile.maxOutputTokens, 128000);
        QCOMPARE(profile.inputPrice, 2.0);
        QCOMPARE(profile.outputPrice, 10.0);
        QCOMPARE(profile.cacheReadPrice, 0.1);
        QCOMPARE(profile.cacheWritePrice, 2.5);
        QCOMPARE(profile.cacheStyle, CacheStyle::Automatic);
        QVERIFY(profile.supportsReasoning);
        QCOMPARE(profile.reasoningEfforts,
                 (QStringList{u"low"_s, u"medium"_s, u"high"_s, u"xhigh"_s, u"max"_s}));
        QCOMPARE(ModelProfiles::reasoningEfforts(Provider::OpenCode, u"claude-sonnet-5-5"_s),
                 profile.reasoningEfforts);

        // The learned entry belongs to OpenCode only; another gateway still
        // gets the bundled family profile.
        const ModelProfile elsewhere =
            ModelProfiles::resolve(Provider::ClaudeCompatible, u"claude-sonnet-5-5"_s);
        QCOMPARE(elsewhere.cacheStyle, CacheStyle::Anthropic);
        QCOMPARE(elsewhere.contextWindow, 200000);

        ModelProfiles::clearRegisteredModels(Provider::OpenCode);
        const ModelProfile cleared =
            ModelProfiles::resolve(Provider::OpenCode, u"claude-sonnet-5-5"_s);
        QCOMPARE(cleared.contextWindow, 200000);
        QCOMPARE(cleared.cacheStyle, CacheStyle::Anthropic);
        QVERIFY(cleared.reasoningEfforts.isEmpty());
    }

    void gatewayPrefixedModelsResolveAccurately()
    {
        const ModelProfile o3 = ModelProfiles::resolve(Provider::OpenRouter, u"openai/o3"_s);
        QVERIFY(o3.known);
        QCOMPARE(o3.contextWindow, 200000);
        QVERIFY(o3.supportsReasoning);
        QCOMPARE(ModelProfiles::reasoningEfforts(Provider::OpenRouter, u"openai/o3"_s),
                 (QStringList{u"low"_s, u"medium"_s, u"high"_s}));

        const ModelProfile gpt5 = ModelProfiles::resolve(Provider::OpenRouter, u"openai/gpt-5-codex:free"_s);
        QVERIFY(gpt5.known);
        QCOMPARE(gpt5.contextWindow, 400000);
        QVERIFY(gpt5.supportsReasoning);
        QVERIFY(ModelProfiles::reasoningEfforts(Provider::OpenRouter, u"openai/gpt-5-codex:free"_s)
                    .contains(u"xhigh"_s));

        const ModelProfile gpt41 = ModelProfiles::resolve(Provider::OpenAI, u"gpt-4.1"_s);
        QVERIFY(gpt41.known);
        QCOMPARE(gpt41.contextWindow, 1047576);
        QVERIFY(!gpt41.supportsReasoning);
        QVERIFY(ModelProfiles::reasoningEfforts(Provider::OpenAI, u"gpt-4.1"_s).isEmpty());

        QCOMPARE(ModelProfiles::reasoningEfforts(Provider::Grok, u"grok-3-mini"_s),
                 (QStringList{u"low"_s, u"high"_s}));
        QVERIFY(ModelProfiles::reasoningEfforts(Provider::Grok, u"grok-4"_s).isEmpty());
        QCOMPARE(ModelProfiles::reasoningEfforts(Provider::DeepSeek, u"deepseek-chat"_s),
                 (QStringList{u"off"_s, u"on"_s}));
        QVERIFY(ModelProfiles::reasoningEfforts(Provider::DeepSeek, u"deepseek-reasoner"_s).isEmpty());
    }

    void dynamicMetadataParsesAllProviderSchemas()
    {
        // OpenRouter / Kilo schema
        QJsonObject orReasoning;
        orReasoning.insert(u"id"_s, u"acme/coder-pro"_s);
        orReasoning.insert(u"name"_s, u"Acme Coder Pro"_s);
        orReasoning.insert(u"context_length"_s, 131072);
        orReasoning.insert(u"top_provider"_s, QJsonObject{{u"max_completion_tokens"_s, 16384}});
        orReasoning.insert(u"pricing"_s, QJsonObject{
            {u"prompt"_s, u"0.000003"_s},
            {u"completion"_s, u"0.000015"_s},
            {u"input_cache_read"_s, u"0.0000003"_s}});
        orReasoning.insert(u"supported_parameters"_s, QJsonArray{u"tools"_s, u"reasoning"_s});

        QJsonObject orPlain;
        orPlain.insert(u"id"_s, u"acme/plain-chat"_s);
        orPlain.insert(u"context_length"_s, 65536);
        orPlain.insert(u"supported_parameters"_s, QJsonArray{u"tools"_s});

        ModelProfiles::registerModels(Provider::OpenRouter, QJsonArray{orReasoning, orPlain});
        const ModelProfile orProf = ModelProfiles::resolve(Provider::OpenRouter, u"acme/coder-pro"_s);
        QCOMPARE(orProf.contextWindow, 131072);
        QCOMPARE(ContextManager::contextWindowFor(Provider::OpenRouter, u"acme/coder-pro"_s), 131072);
        QCOMPARE(orProf.maxOutputTokens, 16384);
        QVERIFY(qAbs(orProf.inputPrice - 3.0) < 1e-6);
        QVERIFY(qAbs(orProf.outputPrice - 15.0) < 1e-6);
        QVERIFY(qAbs(orProf.cacheReadPrice - 0.3) < 1e-6);
        QVERIFY(orProf.supportsReasoning);

        const ModelProfile orPlainProf = ModelProfiles::resolve(Provider::OpenRouter, u"acme/plain-chat"_s);
        QCOMPARE(orPlainProf.contextWindow, 65536);
        QVERIFY(!orPlainProf.supportsReasoning);
        QVERIFY(ModelProfiles::reasoningEfforts(Provider::OpenRouter, u"acme/plain-chat"_s).isEmpty());

        // Gemini native schema
        QJsonObject gem3;
        gem3.insert(u"name"_s, u"models/gemini-3-pro"_s);
        gem3.insert(u"displayName"_s, u"Gemini 3 Pro"_s);
        gem3.insert(u"inputTokenLimit"_s, 2097152);
        gem3.insert(u"outputTokenLimit"_s, 65536);
        gem3.insert(u"thinking"_s, true);
        gem3.insert(u"supportedGenerationMethods"_s, QJsonArray{u"generateContent"_s});

        QJsonObject gemEmbed;
        gemEmbed.insert(u"name"_s, u"models/text-embedding-004"_s);
        gemEmbed.insert(u"inputTokenLimit"_s, 2048);
        gemEmbed.insert(u"supportedGenerationMethods"_s, QJsonArray{u"embedContent"_s});

        ModelProfiles::registerModels(Provider::OpenAICompatible, QJsonArray{gem3, gemEmbed});
        const ModelProfile gemProf = ModelProfiles::resolve(Provider::OpenAICompatible, u"gemini-3-pro"_s);
        QCOMPARE(gemProf.contextWindow, 2097152);
        QCOMPARE(gemProf.maxOutputTokens, 65536);
        QVERIFY(gemProf.supportsReasoning);
        QCOMPARE(ModelProfiles::reasoningEfforts(Provider::OpenAICompatible, u"gemini-3-pro"_s),
                 (QStringList{u"minimal"_s, u"low"_s, u"medium"_s, u"high"_s}));
        QVERIFY(!ModelProfiles::resolve(Provider::OpenAICompatible, u"text-embedding-004"_s).known);

        // Anthropic /v1/models schema
        QJsonObject claude;
        claude.insert(u"id"_s, u"claude-opus-4-6"_s);
        claude.insert(u"display_name"_s, u"Claude Opus 4.6"_s);
        claude.insert(u"max_input_tokens"_s, 1000000);
        claude.insert(u"max_tokens"_s, 128000);
        claude.insert(u"capabilities"_s, QJsonObject{
            {u"thinking"_s, QJsonObject{{u"supported"_s, true}}},
            {u"effort"_s, QJsonObject{
                {u"supported"_s, true},
                {u"low"_s, QJsonObject{{u"supported"_s, true}}},
                {u"medium"_s, QJsonObject{{u"supported"_s, true}}},
                {u"high"_s, QJsonObject{{u"supported"_s, true}}},
                {u"max"_s, QJsonObject{{u"supported"_s, true}}}}}});
        ModelProfiles::registerModels(Provider::ClaudeCompatible, QJsonArray{claude});
        const ModelProfile claudeProf = ModelProfiles::resolve(Provider::ClaudeCompatible, u"claude-opus-4-6"_s);
        QCOMPARE(claudeProf.contextWindow, 1000000);
        QCOMPARE(claudeProf.maxOutputTokens, 128000);
        QCOMPARE(claudeProf.reasoningEfforts, (QStringList{u"low"_s, u"medium"_s, u"high"_s, u"max"_s}));

        // Ollama /api/show incremental mergeModel
        QJsonObject ollamaShow;
        ollamaShow.insert(u"id"_s, u"qwen3:32b"_s);
        ollamaShow.insert(u"model_info"_s, QJsonObject{{u"qwen3.context_length"_s, 65536}});
        ollamaShow.insert(u"capabilities"_s, QJsonArray{u"completion"_s, u"tools"_s, u"thinking"_s});
        QVERIFY(ModelProfiles::mergeModel(Provider::OpenAICompatible, ollamaShow));
        const ModelProfile ollamaProf = ModelProfiles::resolve(Provider::OpenAICompatible, u"qwen3:32b"_s);
        QCOMPARE(ollamaProf.contextWindow, 65536);
        QVERIFY(ollamaProf.supportsReasoning);
        QVERIFY(ollamaProf.supportsToolChoice);

        ModelProfiles::clearRegisteredModels(Provider::OpenRouter);
        ModelProfiles::clearRegisteredModels(Provider::OpenAICompatible);
        ModelProfiles::clearRegisteredModels(Provider::ClaudeCompatible);
    }

    void reasoningEffortResolutionMapsAndValidates()
    {
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::OpenAI, u"o3"_s, u"minimal"_s), u"low"_s);
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::OpenAI, u"o3"_s, u"xhigh"_s), u"high"_s);
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::Grok, u"grok-3-mini"_s, u"medium"_s), u"high"_s);
        QVERIFY(ModelProfiles::resolveReasoningEffort(Provider::Grok, u"grok-4"_s, u"high"_s).isEmpty());
        QVERIFY(ModelProfiles::resolveReasoningEffort(Provider::DeepSeek, u"deepseek-reasoner"_s, u"high"_s).isEmpty());
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::DeepSeek, u"deepseek-chat"_s, u"high"_s), u"on"_s);
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::DeepSeek, u"deepseek-chat"_s, u"none"_s), u"off"_s);
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::ClaudeCompatible, u"claude-opus-4-6"_s, u"xhigh"_s), u"max"_s);
    }

    void lumoModelsCarryTheDocumentedWindowAndEffortLevels()
    {
        // Proton publishes lumo-lite, lumo-max and apertus-15 at 128k tokens,
        // with reasoning_effort limited to none/medium/high/max.
        const ModelProfile max = ModelProfiles::resolve(Provider::Lumo, u"lumo-max"_s);
        QVERIFY(max.known);
        QCOMPARE(max.family, u"lumo"_s);
        QCOMPARE(max.contextWindow, 131072);
        QCOMPARE(max.inputPrice, 1.5);
        QCOMPARE(max.outputPrice, 5.0);
        QCOMPARE(max.cacheStyle, CacheStyle::Automatic);
        QVERIFY(max.supportsReasoning);

        const ModelProfile lite = ModelProfiles::resolve(Provider::Lumo, u"lumo-lite"_s);
        QVERIFY(lite.known);
        QCOMPARE(lite.contextWindow, 131072);
        QCOMPARE(lite.inputPrice, 0.25);
        QCOMPARE(lite.outputPrice, 1.0);

        QCOMPARE(ModelProfiles::reasoningEfforts(Provider::Lumo, u"lumo-max"_s),
                 (QStringList{u"none"_s, u"medium"_s, u"high"_s, u"max"_s}));
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::Lumo, u"lumo-max"_s, u"max"_s), u"max"_s);
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::Lumo, u"lumo-max"_s, u"none"_s), u"none"_s);
        // Levels Lumo rejects are mapped onto the closest level it accepts.
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::Lumo, u"lumo-max"_s, u"low"_s), u"medium"_s);
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::Lumo, u"lumo-max"_s, u"minimal"_s), u"medium"_s);
        QCOMPARE(ModelProfiles::resolveReasoningEffort(Provider::Lumo, u"lumo-max"_s, u"xhigh"_s), u"max"_s);

        // Apertus 1.5 has no published rates; the report must not invent one.
        const ModelProfile apertus = ModelProfiles::resolve(Provider::Lumo, u"apertus-15"_s);
        QVERIFY(apertus.known);
        QCOMPARE(apertus.family, u"apertus"_s);
        QCOMPARE(apertus.contextWindow, 131072);
        QVERIFY(!apertus.hasPricing());
    }

    void lumoModelListMetadataTeachesContextAndSkipsArchived()
    {
        // The Lumo /models response is OpenAI-shaped: data[].id, name,
        // max_context_length, capabilities booleans and an archived flag.
        QJsonArray entries;
        entries.append(QJsonObject{
            {u"id"_s, u"lumo-max"_s},
            {u"name"_s, u"Lumo Max"_s},
            {u"max_context_length"_s, 131072},
            {u"capabilities"_s, QJsonObject{{u"completion_chat"_s, true},
                                            {u"function_calling"_s, true},
                                            {u"vision"_s, true}}},
            {u"archived"_s, false}});
        entries.append(QJsonObject{
            {u"id"_s, u"lumo-legacy"_s},
            {u"name"_s, u"Lumo Legacy"_s},
            {u"max_context_length"_s, 32768},
            {u"archived"_s, true}});
        ModelProfiles::registerModels(Provider::Lumo, entries);

        const ModelProfile max = ModelProfiles::resolve(Provider::Lumo, u"lumo-max"_s);
        QVERIFY(max.known);
        QCOMPARE(max.contextWindow, 131072);
        QVERIFY(max.supportsToolChoice);

        // Archived entries are retired models and must not enter the dynamic
        // catalogue. Resolve still knows the family from the static table, so
        // check the window: the archived entry advertised 32768 and would have
        // won if it had been registered.
        const ModelProfile legacy = ModelProfiles::resolve(Provider::Lumo, u"lumo-legacy"_s);
        QCOMPARE(legacy.contextWindow, 131072);

        ModelProfiles::clearRegisteredModels(Provider::Lumo);
        QVERIFY(!ModelProfiles::hasRegisteredModels(Provider::Lumo));
    }

    void dynamicSchemasAcceptTextTypesAndExtendedContextKeys()
    {
        QJsonArray entries;
        entries.append(QJsonObject{
            {u"id"_s, u"gateway/text-model"_s},
            {u"type"_s, u"text"_s},
            {u"max_context_tokens"_s, 131072}
        });
        entries.append(QJsonObject{
            {u"id"_s, u"gateway/nested-limits"_s},
            {u"type"_s, u"completion"_s},
            {u"limits"_s, QJsonObject{{u"context"_s, 262144}}}
        });
        entries.append(QJsonObject{
            {u"id"_s, u"gateway/embed-only"_s},
            {u"type"_s, u"embedding"_s},
            {u"context_length"_s, 8192}
        });

        QVERIFY(ModelProfiles::hasCatalogMetadata(entries.at(0).toObject()));
        QVERIFY(ModelProfiles::hasCatalogMetadata(entries.at(1).toObject()));

        ModelProfiles::registerModels(Provider::OpenRouter, entries);
        QCOMPARE(ModelProfiles::contextWindow(Provider::OpenRouter, u"gateway/text-model"_s), 131072);
        QCOMPARE(ModelProfiles::contextWindow(Provider::OpenRouter, u"gateway/nested-limits"_s), 262144);
        // Embedding model must not be registered as a chat profile.
        QVERIFY(!ModelProfiles::resolve(Provider::OpenRouter, u"gateway/embed-only"_s).known);
        ModelProfiles::clearRegisteredModels(Provider::OpenRouter);

        // Modern high-context families resolve without falling back to 32768.
        QCOMPARE(ModelProfiles::contextWindow(Provider::OpenRouter, u"meta-llama/llama-3.3-70b-instruct"_s), 128000);
        QCOMPARE(ModelProfiles::contextWindow(Provider::OpenRouter, u"google/gemma-3-27b-it"_s), 128000);
        QCOMPARE(ModelProfiles::contextWindow(Provider::OpenCode, u"minimax-m2.5"_s), 200000);
        QCOMPARE(ModelProfiles::contextWindow(Provider::OpenAICompatible, u"command-a-03-2025"_s), 256000);
        // Generic/older local models remain on the conservative 32k fallback.
        QCOMPARE(ModelProfiles::contextWindow(Provider::OpenAICompatible, u"llama-2-7b"_s), 32768);
    }
};

QTEST_GUILESS_MAIN(TestHarnessModels)
#include "test_harness_models.moc"
