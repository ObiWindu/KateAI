/*
 * SPDX-FileCopyrightText: 2026 ObiWindu <Obi.wandu@proton.me>
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include "models.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>

using namespace Qt::Literals::StringLiterals;

namespace KateAi
{
namespace
{

ModelProfile makeProfile(const QString &id, const QString &family, const QString &name,
                         int window, int output)
{
    ModelProfile profile;
    profile.id = id;
    profile.family = family;
    profile.displayName = name;
    profile.contextWindow = window;
    profile.maxOutputTokens = output;
    profile.known = true;
    return profile;
}

bool startsWithAny(const QString &name, const QStringList &prefixes)
{
    for (const QString &prefix : prefixes) {
        if (name.startsWith(prefix)) {
            return true;
        }
    }
    return false;
}

bool containsAny(const QString &name, const QStringList &needles)
{
    for (const QString &needle : needles) {
        if (name.contains(needle)) {
            return true;
        }
    }
    return false;
}

// The fallback is intentionally small and conservative. A model Kate does not
// recognise gets the legacy 32k budget and exact editing.
ModelProfile fallbackProfile(Provider provider, const QString &model)
{
    ModelProfile profile;
    profile.id = model;
    profile.family = QStringLiteral("unknown");
    profile.displayName = model.isEmpty() ? QStringLiteral("unknown") : model;
    profile.provider = provider;
    profile.contextWindow = 32768;
    profile.maxOutputTokens = 8192;
    profile.cacheStyle = CacheStyle::None;
    profile.promptVariant = PromptVariant::Local;
    profile.editDialect = EditDialect::Exact;
    profile.toolSchemaDialect = QStringLiteral("openai");
    profile.known = false;
    return profile;
}

// Resolve by the stable profile id, not by a hard-coded list index. Indexing
// made inserting a profile silently map a whole family to the wrong row.
ModelProfile profileById(const QList<ModelProfile> &all, const QString &id,
                         Provider provider, const QString &model)
{
    for (const ModelProfile &profile : all) {
        if (profile.id == id) {
            ModelProfile copy = profile;
            copy.id = model;
            copy.provider = provider;
            return copy;
        }
    }
    return fallbackProfile(provider, model);
}

} // namespace

QList<ModelProfile> ModelProfiles::catalog()
{
    // The catalogue is immutable. Building it once avoids re-allocating a
    // dozen profiles for every resolve() call (prompt, context, reports and
    // every edit-dialect lookup).
    static const QList<ModelProfile> cached = []() {
    QList<ModelProfile> profiles;

    {
        ModelProfile p = makeProfile(u"claude"_s, u"anthropic"_s, u"Claude"_s, 200000, 64000);
        p.inputPrice = 3.0;
        p.outputPrice = 15.0;
        p.cacheReadPrice = 0.3;
        p.cacheWritePrice = 3.75;
        p.cacheStyle = CacheStyle::Anthropic;
        p.promptVariant = PromptVariant::Anthropic;
        p.editDialect = EditDialect::Exact;
        p.toolSchemaDialect = u"anthropic"_s;
        p.supportsReasoning = true;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"gpt-4.1"_s, u"openai"_s, u"GPT-4.1"_s, 1047576, 32768);
        p.inputPrice = 2.0;
        p.outputPrice = 8.0;
        p.cacheReadPrice = 0.5;
        p.cacheStyle = CacheStyle::Automatic;
        p.promptVariant = PromptVariant::OpenAI;
        p.editDialect = EditDialect::PatchFirst;
        p.supportsReasoning = false;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"gpt-4o"_s, u"openai"_s, u"GPT-4o"_s, 128000, 16384);
        p.inputPrice = 2.5;
        p.outputPrice = 10.0;
        p.cacheReadPrice = 1.25;
        p.cacheStyle = CacheStyle::Automatic;
        p.promptVariant = PromptVariant::OpenAI;
        p.editDialect = EditDialect::PatchFirst;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"gpt-5"_s, u"openai"_s, u"GPT-5"_s, 400000, 128000);
        p.inputPrice = 1.25;
        p.outputPrice = 10.0;
        p.cacheReadPrice = 0.125;
        p.cacheStyle = CacheStyle::Automatic;
        p.promptVariant = PromptVariant::OpenAI;
        p.editDialect = EditDialect::PatchFirst;
        p.supportsReasoning = true;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"o3"_s, u"openai"_s, u"o3"_s, 200000, 100000);
        p.inputPrice = 2.0;
        p.outputPrice = 8.0;
        p.cacheReadPrice = 0.5;
        p.cacheStyle = CacheStyle::Automatic;
        p.promptVariant = PromptVariant::OpenAI;
        p.editDialect = EditDialect::PatchFirst;
        p.supportsReasoning = true;
        p.supportsParallelToolCalls = false;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"deepseek"_s, u"deepseek"_s, u"DeepSeek"_s, 128000, 8192);
        p.inputPrice = 0.28;
        p.outputPrice = 0.42;
        p.cacheReadPrice = 0.028;
        p.cacheStyle = CacheStyle::Automatic;
        p.promptVariant = PromptVariant::DeepSeek;
        p.editDialect = EditDialect::Exact;
        p.supportsReasoning = true;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"gemini"_s, u"gemini"_s, u"Gemini"_s, 1000000, 65536);
        p.inputPrice = 1.25;
        p.outputPrice = 10.0;
        p.cacheReadPrice = 0.31;
        p.cacheStyle = CacheStyle::Gemini;
        p.promptVariant = PromptVariant::Gemini;
        p.editDialect = EditDialect::Exact;
        p.supportsReasoning = true;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"grok"_s, u"grok"_s, u"Grok"_s, 256000, 16384);
        p.inputPrice = 3.0;
        p.outputPrice = 15.0;
        p.cacheReadPrice = 0.75;
        p.cacheStyle = CacheStyle::Automatic;
        p.promptVariant = PromptVariant::Grok;
        p.editDialect = EditDialect::Exact;
        p.supportsReasoning = true;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"qwen"_s, u"qwen"_s, u"Qwen"_s, 131072, 16384);
        p.promptVariant = PromptVariant::Local;
        p.editDialect = EditDialect::Exact;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"glm"_s, u"glm"_s, u"GLM"_s, 128000, 8192);
        p.promptVariant = PromptVariant::Local;
        p.editDialect = EditDialect::Exact;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"kimi"_s, u"kimi"_s, u"Kimi"_s, 256000, 16384);
        p.promptVariant = PromptVariant::Local;
        p.editDialect = EditDialect::Exact;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"mistral"_s, u"mistral"_s, u"Mistral"_s, 128000, 8192);
        p.promptVariant = PromptVariant::Local;
        p.editDialect = EditDialect::Exact;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"command-r"_s, u"cohere"_s, u"Command R"_s, 128000, 4096);
        p.promptVariant = PromptVariant::Local;
        p.editDialect = EditDialect::Exact;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"lumo"_s, u"lumo"_s, u"Lumo Max"_s, 131072, 16384);
        p.inputPrice = 1.5;
        p.outputPrice = 5.0;
        p.cacheReadPrice = 0.3;
        p.cacheStyle = CacheStyle::Automatic;
        p.promptVariant = PromptVariant::Local;
        p.editDialect = EditDialect::Exact;
        p.supportsReasoning = true;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"lumo-lite"_s, u"lumo"_s, u"Lumo Lite"_s, 131072, 16384);
        p.inputPrice = 0.25;
        p.outputPrice = 1.0;
        p.cacheReadPrice = 0.03;
        p.cacheStyle = CacheStyle::Automatic;
        p.promptVariant = PromptVariant::Local;
        p.editDialect = EditDialect::Exact;
        p.supportsReasoning = true;
        profiles.append(p);
    }
    {
        ModelProfile p = makeProfile(u"llama"_s, u"local"_s, u"Local model"_s, 32768, 4096);
        p.promptVariant = PromptVariant::Local;
        p.editDialect = EditDialect::Exact;
        profiles.append(p);
    }
    return profiles;
    }();
    return cached;
}

// Strips a gateway prefix ("openai/o3" -> "o3", "models/gemini-2.5-pro" ->
// "gemini-2.5-pro") and any trailing variant tag (":free", ":thinking") so
// family matching works consistently across OpenRouter, Kilo, OpenCode, and
// direct provider endpoints.
static QString bareModelName(const QString &model)
{
    QString bare = model.trimmed().toLower();
    const qsizetype slash = bare.lastIndexOf(u'/');
    if (slash >= 0) {
        bare = bare.mid(slash + 1);
    }
    const qsizetype colon = bare.indexOf(u':');
    if (colon >= 0) {
        bare = bare.left(colon);
    }
    return bare;
}

// The bundled family defaults. Callers normally go through resolve(), which
// first consults the metadata learned from a provider's model list.
static ModelProfile staticProfile(Provider provider, const QString &model)
{
    const QString name = model.trimmed().toLower();
    if (name.isEmpty()) {
        return fallbackProfile(provider, model);
    }
    const QString bare = bareModelName(name);
    const QList<ModelProfile> all = ModelProfiles::catalog();

    // Provider-specific gateway prefixes still carry the family in the name;
    // matching on the id is more reliable than on the transport.
    if (containsAny(name, {u"claude"_s})) {
        ModelProfile p = profileById(all, u"claude"_s, provider, model);
        if (containsAny(bare, {u"claude-3-5"_s, u"claude-3.5"_s, u"claude-3-opus"_s,
                               u"claude-3-sonnet"_s, u"claude-3-haiku"_s})) {
            p.supportsReasoning = false;
        }
        return p;
    }
    if (containsAny(name, {u"deepseek"_s})) {
        return profileById(all, u"deepseek"_s, provider, model);
    }
    if (containsAny(name, {u"gemini"_s})) {
        ModelProfile p = profileById(all, u"gemini"_s, provider, model);
        if (containsAny(bare, {u"gemini-1.5"_s, u"gemini-1.0"_s})
            || (bare.contains(u"gemini-2.0"_s) && !bare.contains(u"thinking"_s))) {
            p.supportsReasoning = false;
        }
        return p;
    }
    if (containsAny(name, {u"grok"_s})) {
        ModelProfile p = profileById(all, u"grok"_s, provider, model);
        if (containsAny(bare, {u"grok-2"_s})
            || (bare.startsWith(u"grok-3"_s) && !bare.contains(u"mini"_s))) {
            p.supportsReasoning = false;
        }
        return p;
    }
    if (containsAny(name, {u"qwen"_s, u"qwq"_s})) {
        ModelProfile p = profileById(all, u"qwen"_s, provider, model);
        if (containsAny(bare, {u"qwq"_s, u"qwen3"_s, u"qwen-3"_s, u"thinking"_s})) {
            p.supportsReasoning = true;
        }
        return p;
    }
    if (containsAny(name, {u"glm"_s})) {
        ModelProfile p = profileById(all, u"glm"_s, provider, model);
        if (containsAny(bare, {u"glm-4.5"_s, u"glm-4.6"_s, u"glm-4.7"_s, u"glm-5"_s, u"z1"_s})) {
            p.supportsReasoning = true;
        }
        return p;
    }
    if (containsAny(name, {u"kimi"_s, u"moonshot"_s})) {
        ModelProfile p = profileById(all, u"kimi"_s, provider, model);
        if (containsAny(bare, {u"kimi-k2"_s, u"thinking"_s})) {
            p.supportsReasoning = true;
        }
        return p;
    }
    if (containsAny(name, {u"mistral"_s, u"codestral"_s, u"magistral"_s, u"devstral"_s})) {
        ModelProfile p = profileById(all, u"mistral"_s, provider, model);
        if (bare.contains(u"magistral"_s)) {
            p.supportsReasoning = true;
        }
        return p;
    }
    if (containsAny(name, {u"command-a"_s})) {
        ModelProfile p = profileById(all, u"command-r"_s, provider, model);
        p.contextWindow = 256000;
        return p;
    }
    if (containsAny(name, {u"command-r"_s, u"cohere"_s})) {
        return profileById(all, u"command-r"_s, provider, model);
    }
    if (containsAny(name, {u"minimax"_s})) {
        ModelProfile p = profileById(all, u"qwen"_s, provider, model);
        p.family = u"minimax"_s;
        p.displayName = u"MiniMax"_s;
        p.contextWindow = 200000;
        p.maxOutputTokens = 16384;
        if (containsAny(bare, {u"m1"_s, u"m2"_s, u"thinking"_s, u"reason"_s})) {
            p.supportsReasoning = true;
        }
        return p;
    }
    if (containsAny(name, {u"nemotron"_s, u"sonar"_s})) {
        ModelProfile p = profileById(all, u"mistral"_s, provider, model);
        p.contextWindow = 128000;
        return p;
    }
    if (containsAny(name, {u"nova-pro"_s, u"nova-lite"_s, u"nova-premier"_s, u"amazon/nova"_s})) {
        ModelProfile p = profileById(all, u"mistral"_s, provider, model);
        p.family = u"nova"_s;
        p.displayName = u"Amazon Nova"_s;
        p.contextWindow = 300000;
        return p;
    }
    if (containsAny(name, {u"lumo-lite"_s})) {
        return profileById(all, u"lumo-lite"_s, provider, model);
    }
    if (containsAny(name, {u"lumo"_s})) {
        return profileById(all, u"lumo"_s, provider, model);
    }
    if (containsAny(name, {u"apertus"_s})) {
        // Apertus 1.5 ships through Lumo at the same 128k window. Its per-token
        // rates are not published next to the Lite/Max table, so the prices stay
        // at 0 and the cost report says they are not known.
        ModelProfile p = profileById(all, u"lumo"_s, provider, model);
        p.family = u"apertus"_s;
        p.displayName = u"Apertus"_s;
        p.inputPrice = 0.0;
        p.outputPrice = 0.0;
        p.cacheReadPrice = 0.0;
        p.cacheStyle = CacheStyle::None;
        return p;
    }
    if (containsAny(name, {u"llama"_s, u"phi"_s, u"gemma"_s, u"local"_s})) {
        ModelProfile p = profileById(all, u"llama"_s, provider, model);
        if (containsAny(bare, {u"llama-3.1"_s, u"llama-3.2"_s, u"llama-3.3"_s,
                               u"llama3.1"_s, u"llama3.2"_s, u"llama3.3"_s,
                               u"llama-4"_s, u"llama4"_s,
                               u"gemma-3"_s, u"gemma3"_s})) {
            p.contextWindow = 128000;
            p.maxOutputTokens = 8192;
        }
        return p;
    }

    if (startsWithAny(bare, {u"gpt-4.1"_s})) {
        return profileById(all, u"gpt-4.1"_s, provider, model);
    }
    if (startsWithAny(bare, {u"gpt-4o"_s, u"gpt-4-turbo"_s})) {
        return profileById(all, u"gpt-4o"_s, provider, model);
    }
    if (startsWithAny(bare, {u"gpt-5"_s, u"gpt-6"_s, u"codex"_s})) {
        return profileById(all, u"gpt-5"_s, provider, model);
    }
    if (startsWithAny(bare, {u"o1"_s, u"o3"_s, u"o4"_s})) {
        return profileById(all, u"o3"_s, provider, model);
    }
    if (bare.contains(u"gpt-3.5"_s)) {
        ModelProfile p = fallbackProfile(provider, model);
        p.family = u"openai"_s;
        p.displayName = u"GPT-3.5"_s;
        p.contextWindow = 16384;
        p.maxOutputTokens = 4096;
        p.promptVariant = PromptVariant::OpenAI;
        p.known = true;
        return p;
    }
    if (bare.contains(u"gpt"_s)) {
        ModelProfile p = fallbackProfile(provider, model);
        p.family = u"openai"_s;
        p.displayName = u"GPT"_s;
        p.contextWindow = 128000;
        p.maxOutputTokens = 16384;
        p.promptVariant = PromptVariant::OpenAI;
        p.editDialect = EditDialect::PatchFirst;
        p.cacheStyle = CacheStyle::Automatic;
        p.known = true;
        return p;
    }

    return fallbackProfile(provider, model);
}

namespace
{

QHash<QString, ModelProfile> &dynamicModels()
{
    static QHash<QString, ModelProfile> models;
    return models;
}

QString dynamicKey(Provider provider, const QString &model)
{
    QString normalized = model.trimmed();
    if (normalized.startsWith(u"models/"_s)) {
        normalized = normalized.mid(7);
    }
    return providerId(provider) + u':' + normalized;
}

double jsonPrice(const QJsonObject &object, double fallback = -1.0)
{
    const QJsonValue value = object.value(u"price"_s);
    return value.isDouble() ? value.toDouble() : fallback;
}

double parsePerTokenPriceToPerMillion(const QJsonValue &value)
{
    double perToken = -1.0;
    if (value.isDouble()) {
        perToken = value.toDouble();
    } else if (value.isString()) {
        bool ok = false;
        const double parsed = value.toString().trimmed().toDouble(&ok);
        if (ok) {
            perToken = parsed;
        }
    }
    if (perToken < 0.0) {
        return -1.0;
    }
    return perToken * 1000000.0;
}

int positiveIntValue(const QJsonValue &value)
{
    if (value.isDouble()) {
        const double raw = value.toDouble();
        if (raw > 0.0 && raw <= 100000000.0) {
            return static_cast<int>(raw);
        }
    } else if (value.isString()) {
        bool ok = false;
        const int parsed = value.toString().trimmed().toInt(&ok);
        if (ok && parsed > 0) {
            return parsed;
        }
    }
    return 0;
}

int firstPositiveInt(const QJsonObject &object, const QStringList &keys)
{
    for (const QString &key : keys) {
        const int value = positiveIntValue(object.value(key));
        if (value > 0) {
            return value;
        }
    }
    return 0;
}

void appendUniqueEffort(QStringList *efforts, const QString &raw)
{
    const QString level = raw.trimmed().toLower();
    if (!level.isEmpty() && !efforts->contains(level)) {
        efforts->append(level);
    }
}

bool parseDynamicModelEntry(Provider provider, const QJsonObject &object,
                            const ModelProfile *existing, ModelProfile *out,
                            QStringList *aliasesOut = nullptr)
{
    QString id = object.value(u"id"_s).toString().trimmed();
    bool idFromGeminiName = false;
    if (id.isEmpty()) {
        QString nameId = object.value(u"name"_s).toString().trimmed();
        if (nameId.startsWith(u"models/"_s)) {
            nameId = nameId.mid(7);
            idFromGeminiName = true;
        }
        id = nameId;
    }
    if (id.isEmpty()) {
        id = object.value(u"model"_s).toString().trimmed();
    }
    if (id.isEmpty()) {
        return false;
    }

    // Archived entries are retired models the provider still lists for
    // bookkeeping (Lumo marks them archived instead of removing them).
    if (object.value(u"archived"_s).toBool()) {
        return false;
    }

    // Exclude explicitly non-chat entries (embeddings, audio, image, video,
    // moderation, rerank) while accepting any chat/text/completion/model type.
    const QString type = object.value(u"type"_s).toString().trimmed().toLower();
    if (!type.isEmpty()
        && (type == u"embedding"_s || type == u"embeddings"_s
            || type == u"audio"_s || type == u"image"_s || type == u"video"_s
            || type == u"moderation"_s || type == u"rerank"_s
            || type == u"tts"_s || type == u"stt"_s
            || type == u"whisper"_s || type == u"speech"_s
            || type == u"realtime"_s)) {
        return false;
    }

    // Gemini native lists embedding/aqa/imagen models alongside chat models;
    // ignore entries that cannot answer generateContent.
    if (object.contains(u"supportedGenerationMethods"_s)) {
        const QJsonArray methods = object.value(u"supportedGenerationMethods"_s).toArray();
        if (!methods.isEmpty()) {
            bool supportsChat = false;
            for (const QJsonValue &m : methods) {
                if (m.toString() == u"generateContent"_s) {
                    supportsChat = true;
                    break;
                }
            }
            if (!supportsChat) {
                return false;
            }
        }
    }

    // Start from the existing registered entry (when enriching) or from the
    // bundled family defaults so partial metadata preserves prompt/edit dialect.
    ModelProfile profile = existing ? *existing : staticProfile(provider, id);
    profile.id = id;
    profile.provider = provider;
    profile.known = true;

    QString displayName = object.value(u"display_name"_s).toString().trimmed();
    if (displayName.isEmpty()) {
        displayName = object.value(u"displayName"_s).toString().trimmed();
    }
    if (displayName.isEmpty() && !idFromGeminiName) {
        displayName = object.value(u"name"_s).toString().trimmed();
    }
    if (!displayName.isEmpty()) {
        profile.displayName = displayName;
    }

    const QString family = object.value(u"family"_s).toString().trimmed();
    if (!family.isEmpty()) {
        profile.family = family;
    }

    // --- Context window & max output tokens across all provider schemas ---
    const QJsonObject limit = object.value(u"limit"_s).toObject();
    const QJsonObject limits = object.value(u"limits"_s).toObject();
    const QJsonObject topProvider = object.value(u"top_provider"_s).toObject();
    const QJsonObject architecture = object.value(u"architecture"_s).toObject();
    int context = firstPositiveInt(limit, {u"context"_s, u"input"_s});
    if (context <= 0) {
        context = firstPositiveInt(limits, {u"context"_s, u"input"_s, u"context_length"_s});
    }
    if (context <= 0) {
        context = firstPositiveInt(object, {
            u"context_length"_s, u"inputTokenLimit"_s, u"max_input_tokens"_s,
            u"max_model_len"_s, u"loaded_context_length"_s, u"max_context_length"_s,
            u"context_window"_s, u"max_prompt_length"_s, u"input_token_limit"_s,
            u"max_context_tokens"_s, u"max_input_length"_s, u"context_size"_s,
            u"contextWindow"_s, u"contextLength"_s, u"max_seq_len"_s,
            u"n_ctx"_s, u"n_ctx_train"_s
        });
    }
    if (context <= 0) {
        context = firstPositiveInt(topProvider, {u"context_length"_s, u"max_input_tokens"_s});
    }
    if (context <= 0) {
        context = firstPositiveInt(architecture, {u"context_length"_s, u"context_window"_s});
    }
    if (context <= 0 && object.value(u"model_info"_s).isObject()) {
        // Ollama /api/show nests context length under "<arch>.context_length"
        // (e.g. "llama.context_length", "qwen3.context_length").
        const QJsonObject modelInfo = object.value(u"model_info"_s).toObject();
        for (auto it = modelInfo.constBegin(); it != modelInfo.constEnd(); ++it) {
            if (it.key().endsWith(u".context_length"_s) || it.key() == u"context_length"_s) {
                const int candidate = positiveIntValue(it.value());
                if (candidate > 0) {
                    context = candidate;
                    break;
                }
            }
        }
    }
    if (context > 0) {
        profile.contextWindow = context;
    }

    int output = positiveIntValue(limit.value(u"output"_s));
    if (output <= 0) {
        output = firstPositiveInt(object, {
            u"outputTokenLimit"_s, u"max_tokens"_s, u"max_output_tokens"_s,
            u"max_completion_tokens"_s, u"output_token_limit"_s
        });
    }
    if (output <= 0) {
        output = firstPositiveInt(topProvider, {u"max_completion_tokens"_s, u"max_output_tokens"_s});
    }
    if (output > 0) {
        profile.maxOutputTokens = output;
    }

    // --- Pricing: OpenCode / models.dev (USD per 1M) & OpenRouter / Kilo (USD per token) ---
    const QJsonObject textCost = object.value(u"cost"_s).toObject()
                                     .value(u"text"_s).toObject();
    const QJsonObject inputCost = textCost.value(u"input"_s).toObject();
    const QJsonObject cacheCost = inputCost.value(u"cache"_s).toObject();
    const double inputPrice = jsonPrice(inputCost);
    if (inputPrice >= 0.0) {
        profile.inputPrice = inputPrice;
    }
    const double outputPrice = jsonPrice(textCost.value(u"output"_s).toObject());
    if (outputPrice >= 0.0) {
        profile.outputPrice = outputPrice;
    }
    const QJsonValue cacheReadValue = cacheCost.value(u"read"_s);
    if (cacheReadValue.isDouble()) {
        profile.cacheReadPrice = cacheReadValue.toDouble();
    }
    const QJsonValue cacheWriteValue = cacheCost.value(u"write"_s);
    if (cacheWriteValue.isDouble()) {
        profile.cacheWritePrice = cacheWriteValue.toDouble();
    }
    // OpenCode caches a stable session prefix automatically. Publishing a
    // cache price means the model has prompt caching at all.
    if (cacheCost.contains(u"read"_s) || cacheCost.contains(u"write"_s)) {
        profile.cacheStyle = CacheStyle::Automatic;
    }

    if (object.value(u"pricing"_s).isObject()) {
        const QJsonObject pricing = object.value(u"pricing"_s).toObject();
        const double promptPerM = parsePerTokenPriceToPerMillion(pricing.value(u"prompt"_s));
        if (promptPerM >= 0.0) {
            profile.inputPrice = promptPerM;
        }
        const double completionPerM = parsePerTokenPriceToPerMillion(pricing.value(u"completion"_s));
        if (completionPerM >= 0.0) {
            profile.outputPrice = completionPerM;
        }
        const double cacheReadPerM = parsePerTokenPriceToPerMillion(pricing.value(u"input_cache_read"_s));
        if (cacheReadPerM >= 0.0) {
            profile.cacheReadPrice = cacheReadPerM;
        }
        const double cacheWritePerM = parsePerTokenPriceToPerMillion(pricing.value(u"input_cache_write"_s));
        if (cacheWritePerM >= 0.0) {
            profile.cacheWritePrice = cacheWritePerM;
        }
    }

    // --- Capabilities & dynamic thinking efforts ---
    const QJsonValue capValue = object.value(u"capabilities"_s);
    if (capValue.isObject()) {
        const QJsonObject capabilities = capValue.toObject();

        // OpenCode / models.dev shape: capabilities.reasoning.{supported, effort[]}
        if (capabilities.value(u"reasoning"_s).isObject()) {
            const QJsonObject reasoning = capabilities.value(u"reasoning"_s).toObject();
            if (reasoning.contains(u"supported"_s)) {
                profile.supportsReasoning = reasoning.value(u"supported"_s).toBool();
            }
            if (reasoning.contains(u"effort"_s) || !profile.supportsReasoning) {
                profile.reasoningEfforts.clear();
            }
            if (profile.supportsReasoning) {
                const QJsonArray efforts = reasoning.value(u"effort"_s).toArray();
                for (const QJsonValue &effort : efforts) {
                    appendUniqueEffort(&profile.reasoningEfforts, effort.toString());
                }
            }
        }

        // Anthropic /v1/models shape:
        // capabilities.thinking.supported + capabilities.effort.{supported, low/medium/high/max}
        if (capabilities.value(u"thinking"_s).isObject()) {
            const QJsonObject thinking = capabilities.value(u"thinking"_s).toObject();
            if (thinking.contains(u"supported"_s)) {
                profile.supportsReasoning = thinking.value(u"supported"_s).toBool();
            }
        }
        if (capabilities.value(u"effort"_s).isObject()) {
            const QJsonObject effortObj = capabilities.value(u"effort"_s).toObject();
            const bool effortSupported = !effortObj.contains(u"supported"_s)
                || effortObj.value(u"supported"_s).toBool();
            if (effortSupported) {
                QStringList parsedEfforts;
                static const QStringList kOrderedLevels = {
                    u"none"_s, u"minimal"_s, u"low"_s, u"medium"_s,
                    u"high"_s, u"xhigh"_s, u"max"_s
                };
                for (const QString &level : kOrderedLevels) {
                    const QJsonValue lv = effortObj.value(level);
                    if ((lv.isBool() && lv.toBool())
                        || (lv.isObject() && lv.toObject().value(u"supported"_s).toBool())) {
                        appendUniqueEffort(&parsedEfforts, level);
                    }
                }
                if (!parsedEfforts.isEmpty()) {
                    profile.supportsReasoning = true;
                    profile.reasoningEfforts = parsedEfforts;
                }
            }
        }

        if (capabilities.value(u"tools"_s).isObject()) {
            const QJsonObject tools = capabilities.value(u"tools"_s).toObject();
            if (tools.contains(u"supported"_s)) {
                const bool supported = tools.value(u"supported"_s).toBool();
                profile.supportsToolChoice = supported;
                if (!supported) {
                    profile.supportsParallelToolCalls = false;
                }
            }
        }

        // Lumo /v1/models shape: flat boolean capabilities
        // (completion_chat, function_calling, vision).
        if (capabilities.contains(u"function_calling"_s)) {
            const bool supported = capabilities.value(u"function_calling"_s).toBool();
            profile.supportsToolChoice = supported;
            if (!supported) {
                profile.supportsParallelToolCalls = false;
            }
        }
        if (capabilities.contains(u"completion_chat"_s)
            && !capabilities.value(u"completion_chat"_s).toBool()) {
            return false;
        }
    } else if (capValue.isArray()) {
        // Ollama /api/show returns capabilities: ["completion", "tools", "thinking"]
        const QJsonArray caps = capValue.toArray();
        if (!caps.isEmpty()) {
            bool hasThinking = false;
            bool hasTools = false;
            for (const QJsonValue &c : caps) {
                const QString cap = c.toString().trimmed().toLower();
                if (cap == u"thinking"_s || cap == u"reasoning"_s) {
                    hasThinking = true;
                } else if (cap == u"tools"_s) {
                    hasTools = true;
                }
            }
            profile.supportsReasoning = hasThinking;
            if (!hasThinking) {
                profile.reasoningEfforts.clear();
            }
            profile.supportsToolChoice = hasTools;
            if (!hasTools) {
                profile.supportsParallelToolCalls = false;
            }
        }
    }

    // Gemini native /v1beta/models publishes a top-level boolean "thinking".
    if (object.contains(u"thinking"_s) && object.value(u"thinking"_s).isBool()) {
        profile.supportsReasoning = object.value(u"thinking"_s).toBool();
        if (!profile.supportsReasoning) {
            profile.reasoningEfforts.clear();
        }
    }

    // OpenRouter / Kilo publish supported_parameters: ["reasoning", "reasoning_effort", "tools", ...]
    if (object.value(u"supported_parameters"_s).isArray()) {
        const QJsonArray params = object.value(u"supported_parameters"_s).toArray();
        if (!params.isEmpty()) {
            bool supportsReasoning = false;
            bool supportsTools = false;
            bool supportsToolChoice = false;
            for (const QJsonValue &p : params) {
                const QString param = p.toString().trimmed().toLower();
                if (param == u"reasoning"_s || param == u"include_reasoning"_s
                    || param == u"reasoning_effort"_s) {
                    supportsReasoning = true;
                } else if (param == u"tools"_s) {
                    supportsTools = true;
                } else if (param == u"tool_choice"_s) {
                    supportsToolChoice = true;
                }
            }
            profile.supportsReasoning = supportsReasoning;
            if (!supportsReasoning) {
                profile.reasoningEfforts.clear();
            }
            if (!supportsTools && !supportsToolChoice) {
                profile.supportsToolChoice = false;
                profile.supportsParallelToolCalls = false;
            } else {
                profile.supportsToolChoice = supportsToolChoice || supportsTools;
            }
        }
    }

    // Optional top-level effort arrays (custom gateways / future OpenRouter extensions)
    for (const QString &key : {u"reasoning_efforts"_s, u"supported_reasoning_efforts"_s}) {
        if (object.value(key).isArray()) {
            const QJsonArray efforts = object.value(key).toArray();
            QStringList parsedEfforts;
            for (const QJsonValue &effort : efforts) {
                appendUniqueEffort(&parsedEfforts, effort.toString());
            }
            if (!parsedEfforts.isEmpty()) {
                profile.supportsReasoning = true;
                profile.reasoningEfforts = parsedEfforts;
            }
        }
    }

    if (aliasesOut && object.value(u"aliases"_s).isArray()) {
        for (const QJsonValue &a : object.value(u"aliases"_s).toArray()) {
            const QString alias = a.toString().trimmed();
            if (!alias.isEmpty() && alias != id) {
                aliasesOut->append(alias);
            }
        }
    }

    *out = profile;
    return true;
}

} // namespace

bool ModelProfiles::hasCatalogMetadata(const QJsonObject &entry)
{
    static const QStringList kMetadataKeys = {
        u"limit"_s, u"limits"_s, u"cost"_s, u"capabilities"_s, u"family"_s,
        u"context_length"_s, u"top_provider"_s, u"pricing"_s, u"supported_parameters"_s,
        u"inputTokenLimit"_s, u"outputTokenLimit"_s, u"thinking"_s,
        u"max_input_tokens"_s, u"max_tokens"_s,
        u"max_model_len"_s, u"max_context_length"_s, u"loaded_context_length"_s,
        u"context_window"_s, u"max_prompt_length"_s,
        u"max_context_tokens"_s, u"max_input_length"_s, u"context_size"_s,
        u"contextWindow"_s, u"contextLength"_s, u"max_seq_len"_s,
        u"n_ctx"_s, u"n_ctx_train"_s,
        u"max_output_tokens"_s, u"max_completion_tokens"_s,
        u"input_token_limit"_s, u"output_token_limit"_s,
        u"reasoning_efforts"_s, u"supported_reasoning_efforts"_s,
        u"model_info"_s
    };
    for (const QString &key : kMetadataKeys) {
        if (entry.contains(key)) {
            return true;
        }
    }
    return false;
}

void ModelProfiles::registerModels(Provider provider, const QJsonArray &models)
{
    QHash<QString, ModelProfile> &registry = dynamicModels();
    const QString prefix = providerId(provider) + u':';
    for (auto it = registry.begin(); it != registry.end();) {
        if (it.key().startsWith(prefix)) {
            it = registry.erase(it);
        } else {
            ++it;
        }
    }

    for (const QJsonValue &value : models) {
        const QJsonObject object = value.toObject();
        ModelProfile profile;
        QStringList aliases;
        if (!parseDynamicModelEntry(provider, object, nullptr, &profile, &aliases)) {
            continue;
        }
        registry.insert(dynamicKey(provider, profile.id), profile);
        for (const QString &alias : std::as_const(aliases)) {
            ModelProfile aliasProfile = profile;
            aliasProfile.id = alias;
            registry.insert(dynamicKey(provider, alias), aliasProfile);
        }
    }
}

bool ModelProfiles::mergeModel(Provider provider, const QJsonObject &entry)
{
    QHash<QString, ModelProfile> &registry = dynamicModels();
    QString rawId = entry.value(u"id"_s).toString().trimmed();
    if (rawId.isEmpty()) {
        rawId = entry.value(u"name"_s).toString().trimmed();
        if (rawId.startsWith(u"models/"_s)) {
            rawId = rawId.mid(7);
        }
    }
    if (rawId.isEmpty()) {
        rawId = entry.value(u"model"_s).toString().trimmed();
    }
    const auto existingIt = rawId.isEmpty()
        ? registry.constEnd()
        : registry.constFind(dynamicKey(provider, rawId));
    const ModelProfile *existing = existingIt != registry.constEnd() ? &existingIt.value() : nullptr;

    ModelProfile profile;
    QStringList aliases;
    if (!parseDynamicModelEntry(provider, entry, existing, &profile, &aliases)) {
        return false;
    }
    registry.insert(dynamicKey(provider, profile.id), profile);
    for (const QString &alias : std::as_const(aliases)) {
        ModelProfile aliasProfile = profile;
        aliasProfile.id = alias;
        registry.insert(dynamicKey(provider, alias), aliasProfile);
    }
    return true;
}

void ModelProfiles::clearRegisteredModels(Provider provider)
{
    QHash<QString, ModelProfile> &registry = dynamicModels();
    const QString prefix = providerId(provider) + u':';
    for (auto it = registry.begin(); it != registry.end();) {
        if (it.key().startsWith(prefix)) {
            it = registry.erase(it);
        } else {
            ++it;
        }
    }
}

bool ModelProfiles::hasRegisteredModels(Provider provider)
{
    const QHash<QString, ModelProfile> &registry = dynamicModels();
    const QString prefix = providerId(provider) + u':';
    for (auto it = registry.constBegin(); it != registry.constEnd(); ++it) {
        if (it.key().startsWith(prefix)) {
            return true;
        }
    }
    return false;
}

ModelProfile ModelProfiles::resolve(Provider provider, const QString &model)
{
    const QHash<QString, ModelProfile> &registry = dynamicModels();
    const QString key = dynamicKey(provider, model);
    const auto it = registry.constFind(key);
    if (it != registry.constEnd()) {
        return it.value();
    }
    // Case-insensitive match for dynamic entries so user-typed casing still
    // picks up the live context window and capabilities.
    const QString prefix = providerId(provider) + u':';
    for (auto cit = registry.constBegin(); cit != registry.constEnd(); ++cit) {
        if (cit.key().startsWith(prefix) && cit.key().compare(key, Qt::CaseInsensitive) == 0) {
            return cit.value();
        }
    }
    return staticProfile(provider, model);
}

QStringList ModelProfiles::reasoningEfforts(Provider provider, const QString &model)
{
    const ModelProfile profile = resolve(provider, model);
    if (!profile.reasoningEfforts.isEmpty()) {
        return profile.reasoningEfforts;
    }
    if (!profile.supportsReasoning) {
        return {};
    }

    const QString bare = bareModelName(model);

    // OpenAI o1/o3/o4 accept low/medium/high (minimal is rejected with HTTP 400).
    if (startsWithAny(bare, {u"o1"_s, u"o3"_s, u"o4"_s})) {
        return {u"low"_s, u"medium"_s, u"high"_s};
    }
    // GPT-5.1+ / Codex support none..xhigh; base GPT-5 supports minimal..high.
    if (startsWithAny(bare, {u"gpt-5.1"_s, u"gpt-5.2"_s, u"gpt-5.3"_s, u"gpt-5.4"_s,
                             u"gpt-6"_s, u"codex"_s})
        || bare.contains(u"codex"_s)) {
        return {u"none"_s, u"low"_s, u"medium"_s, u"high"_s, u"xhigh"_s};
    }
    if (startsWithAny(bare, {u"gpt-5"_s})) {
        return {u"minimal"_s, u"low"_s, u"medium"_s, u"high"_s};
    }

    // Anthropic Claude models: 4.5/4.6/5+ support effort up to max; 3.7/4 use
    // low/medium/high budgets.
    if (bare.contains(u"claude"_s)) {
        if (containsAny(bare, {u"4-6"_s, u"4.6"_s, u"opus-4-5"_s, u"opus-4.5"_s,
                               u"claude-5"_s, u"sonnet-5"_s, u"opus-5"_s})) {
            return {u"low"_s, u"medium"_s, u"high"_s, u"max"_s};
        }
        return {u"low"_s, u"medium"_s, u"high"_s};
    }

    // Google Gemini: Gemini 3 uses thinkingLevel (minimal..high); Gemini 2.5
    // uses thinkingBudget (flash/lite also allow disabling with "none").
    if (bare.contains(u"gemini"_s)) {
        if (bare.contains(u"gemini-3"_s)) {
            return {u"minimal"_s, u"low"_s, u"medium"_s, u"high"_s};
        }
        if (bare.contains(u"gemini-2.5"_s)
            && (bare.contains(u"flash"_s) || bare.contains(u"lite"_s))) {
            return {u"none"_s, u"low"_s, u"medium"_s, u"high"_s};
        }
        return {u"low"_s, u"medium"_s, u"high"_s};
    }

    // xAI Grok: grok-3-mini only accepts low/high; grok-4 uses built-in
    // reasoning and rejects reasoning_effort on the direct xAI endpoint.
    if (bare.contains(u"grok"_s)) {
        if (bare.contains(u"grok-3-mini"_s)) {
            return {u"low"_s, u"high"_s};
        }
        if (provider == Provider::Grok) {
            return {};
        }
        return {u"low"_s, u"medium"_s, u"high"_s};
    }

    // DeepSeek: deepseek-reasoner has always-on reasoning and rejects
    // reasoning_effort on api.deepseek.com; deepseek-chat (V3.2) supports
    // thinking enabled/disabled toggle.
    if (bare.contains(u"deepseek"_s)) {
        if (provider == Provider::DeepSeek) {
            if (bare.contains(u"reasoner"_s) || bare.contains(u"r1"_s)) {
                return {};
            }
            return {u"off"_s, u"on"_s};
        }
        return {u"low"_s, u"medium"_s, u"high"_s};
    }

    // Lumo (lumo-lite / lumo-max / apertus): the API accepts none, medium,
    // high and max; every other level is rejected.
    if (bare.contains(u"lumo"_s) || bare.contains(u"apertus"_s)) {
        return {u"none"_s, u"medium"_s, u"high"_s, u"max"_s};
    }

    return {u"minimal"_s, u"low"_s, u"medium"_s, u"high"_s};
}

QString ModelProfiles::resolveReasoningEffort(Provider provider, const QString &model,
                                              const QString &requested)
{
    const QString level = requested.trimmed().toLower();
    if (level.isEmpty()) {
        return {};
    }

    const ModelProfile profile = resolve(provider, model);
    // An explicit catalogue list (OpenCode, Anthropic capabilities.effort, etc.)
    // is authoritative: never send a level the provider did not advertise.
    if (!profile.reasoningEfforts.isEmpty()) {
        return profile.reasoningEfforts.contains(level) ? level : QString();
    }

    // Unknown/custom models keep pass-through behaviour so users on custom
    // servers can still experiment with reasoning_effort.
    if (!profile.known) {
        return level;
    }

    const QStringList supported = reasoningEfforts(provider, model);
    if (supported.isEmpty()) {
        return {};
    }
    if (supported.contains(level)) {
        return level;
    }

    // Proton Lumo (lumo-lite / lumo-max / apertus) accepts none, medium, high
    // and max. Any other level is rejected, so map it onto one it does take
    // instead of sending a value that fails with HTTP 400.
    const QString bare = bareModelName(model);
    if (bare.contains(u"lumo"_s) || bare.contains(u"apertus"_s)) {
        if (level == u"minimal"_s || level == u"low"_s) {
            return supported.contains(u"medium"_s) ? u"medium"_s : QString();
        }
    }

    // Map near-equivalent levels to the closest valid level for this family so
    // switching models does not trigger HTTP 400 errors.
    auto pickFirst = [&supported](const QStringList &candidates) -> QString {
        for (const QString &candidate : candidates) {
            if (supported.contains(candidate)) {
                return candidate;
            }
        }
        return {};
    };

    if (level == u"none"_s || level == u"off"_s) {
        return pickFirst({u"none"_s, u"off"_s, u"minimal"_s});
    }
    if (level == u"on"_s) {
        return pickFirst({u"on"_s, u"medium"_s, u"high"_s, u"low"_s});
    }
    if (level == u"minimal"_s) {
        return pickFirst({u"minimal"_s, u"low"_s, u"on"_s});
    }
    if (level == u"low"_s) {
        return pickFirst({u"low"_s, u"minimal"_s, u"on"_s});
    }
    if (level == u"medium"_s) {
        return pickFirst({u"medium"_s, u"high"_s, u"low"_s, u"on"_s});
    }
    if (level == u"high"_s) {
        return pickFirst({u"high"_s, u"max"_s, u"xhigh"_s, u"on"_s});
    }
    if (level == u"xhigh"_s) {
        return pickFirst({u"xhigh"_s, u"max"_s, u"high"_s, u"on"_s});
    }
    if (level == u"max"_s) {
        return pickFirst({u"max"_s, u"xhigh"_s, u"high"_s, u"on"_s});
    }
    return {};
}

int ModelProfiles::contextWindow(Provider provider, const QString &model)
{
    return resolve(provider, model).contextWindow;
}

PromptVariant ModelProfiles::variantFor(Provider provider, const QString &model)
{
    return resolve(provider, model).promptVariant;
}

EditDialect ModelProfiles::editDialectFor(Provider provider, const QString &model)
{
    return resolve(provider, model).editDialect;
}

CacheStyle ModelProfiles::cacheStyleFor(Provider provider, const QString &model)
{
    return resolve(provider, model).cacheStyle;
}

QString ModelProfiles::familyId(Provider provider, const QString &model)
{
    return resolve(provider, model).family;
}

bool ModelProfiles::isKnown(Provider provider, const QString &model)
{
    return resolve(provider, model).known;
}

QJsonObject ModelProfiles::toJson(const ModelProfile &profile)
{
    QJsonObject obj;
    obj.insert(u"id"_s, profile.id);
    obj.insert(u"family"_s, profile.family);
    obj.insert(u"displayName"_s, profile.displayName);
    obj.insert(u"provider"_s, providerId(profile.provider));
    obj.insert(u"contextWindow"_s, profile.contextWindow);
    obj.insert(u"maxOutputTokens"_s, profile.maxOutputTokens);
    obj.insert(u"inputPrice"_s, profile.inputPrice);
    obj.insert(u"outputPrice"_s, profile.outputPrice);
    obj.insert(u"cacheReadPrice"_s, profile.cacheReadPrice);
    obj.insert(u"cacheWritePrice"_s, profile.cacheWritePrice);
    QString cache;
    switch (profile.cacheStyle) {
    case CacheStyle::None:
        cache = u"none"_s;
        break;
    case CacheStyle::Automatic:
        cache = u"automatic"_s;
        break;
    case CacheStyle::Anthropic:
        cache = u"anthropic"_s;
        break;
    case CacheStyle::Gemini:
        cache = u"gemini"_s;
        break;
    }
    obj.insert(u"cacheStyle"_s, cache);
    QString variant;
    switch (profile.promptVariant) {
    case PromptVariant::Local:
        variant = u"local"_s;
        break;
    case PromptVariant::Anthropic:
        variant = u"anthropic"_s;
        break;
    case PromptVariant::OpenAI:
        variant = u"openai"_s;
        break;
    case PromptVariant::DeepSeek:
        variant = u"deepseek"_s;
        break;
    case PromptVariant::Gemini:
        variant = u"gemini"_s;
        break;
    case PromptVariant::Grok:
        variant = u"grok"_s;
        break;
    }
    obj.insert(u"promptVariant"_s, variant);
    QString dialect;
    switch (profile.editDialect) {
    case EditDialect::Exact:
        dialect = u"exact"_s;
        break;
    case EditDialect::PatchFirst:
        dialect = u"patch-first"_s;
        break;
    case EditDialect::Fuzzy:
        dialect = u"fuzzy"_s;
        break;
    }
    obj.insert(u"editDialect"_s, dialect);
    obj.insert(u"toolSchemaDialect"_s, profile.toolSchemaDialect);
    obj.insert(u"supportsParallelToolCalls"_s, profile.supportsParallelToolCalls);
    obj.insert(u"supportsReasoning"_s, profile.supportsReasoning);
    QJsonArray efforts;
    for (const QString &effort : profile.reasoningEfforts) {
        efforts.append(effort);
    }
    obj.insert(u"reasoningEfforts"_s, efforts);
    obj.insert(u"tokenFactor"_s, profile.tokenFactor);
    obj.insert(u"known"_s, profile.known);
    return obj;
}

} // namespace KateAi
