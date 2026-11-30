#include "AzerothVoicesProvider.h"
#include "AzerothVoicesEmotes.h"
#include "AzerothVoicesHttpPolicy.h"
#include "AzerothVoicesLanguage.h"

#include "AzerothVoicesReasoning.h"
#include "AzerothVoicesSocial.h"

#include "AzerothVoicesPersonality.h"
#include "AzerothVoicesSentiment.h"

#include "httplib.h"
#include "json.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>
#if defined(OPENSSL_VERSION_MAJOR) && OPENSSL_VERSION_MAJOR >= 3
#include <openssl/provider.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <memory>
#include <regex>
#include <sstream>
#include <unordered_set>
#include <mutex>
#include <unordered_map>

namespace AzerothVoices
{
    namespace
    {
        std::mutex s_activeClientsMutex;
        std::unordered_set<httplib::Client*> s_activeClients;

        struct ScopedActiveClient
        {
            httplib::Client* client;
            explicit ScopedActiveClient(httplib::Client* c) : client(c)
            {
                if (client)
                {
                    std::lock_guard<std::mutex> lock(s_activeClientsMutex);
                    s_activeClients.insert(client);
                }
            }
            ~ScopedActiveClient()
            {
                if (client)
                {
                    std::lock_guard<std::mutex> lock(s_activeClientsMutex);
                    s_activeClients.erase(client);
                }
            }
        };
    }

    void Provider::CancelAll()
    {
        std::lock_guard<std::mutex> lock(s_activeClientsMutex);
        for (httplib::Client* client : s_activeClients)
        {
            if (client)
                client->stop();
        }
    }

    namespace
    {
        using Json = nlohmann::json;

        struct ParsedEndpoint
        {
            std::string base;
            std::string host;
            std::string path;
            bool secure = false;
            bool local = false;
        };

        std::string Lower(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return value;
        }

        std::string Trim(std::string value)
        {
            auto notSpace = [](unsigned char c) { return !std::isspace(c); };
            value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
            value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
            return value;
        }

        bool StartsWith(std::string const& value, std::string const& prefix)
        {
            return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
        }

        std::string ModelLeaf(std::string model)
        {
            model = Lower(Trim(model));
            size_t const slash = model.rfind('/');
            if (slash != std::string::npos)
                model.erase(0, slash + 1);
            return model;
        }

        bool UsesModernCompletionLimit(Config const& config)
        {
            std::string const model = ModelLeaf(config.model);
            return StartsWith(model, "gpt-5") ||
                   StartsWith(model, "o1") ||
                   StartsWith(model, "o3") ||
                   StartsWith(model, "o4");
        }

        char const* TokenLimitField(Config const& config)
        {
            if (Lower(config.providerMode) == "responses")
                return "max_output_tokens";
            return UsesModernCompletionLimit(config)
                ? "max_completion_tokens" : "max_tokens";
        }

        bool SupportsLegacySamplingControls(Config const& config)
        {
            return !UsesModernCompletionLimit(config);
        }

        bool IsModelOrDatedSnapshot(std::string const& model, std::string const& base)
        {
            return model == base || StartsWith(model, base + "-20");
        }

        // V0.7 Thinking: policy and detection live in AzerothVoicesReasoning so
        // they stay testable. This only wires the decision into the request.
        struct ThinkingApplication
        {
            bool applied = false;
            std::string effort;
            Reasoning::Provider provider = Reasoning::Provider::None;
            Reasoning::Capability capability = Reasoning::Capability::Unknown;
            Reasoning::Decision decision;
        };

        ThinkingApplication ApplyThinking(Json& body, Config const& config,
                                          ChatRequest const& request, bool responsesMode,
                                          bool customTemplate)
        {
            using namespace Reasoning;
            ThinkingApplication result;
            result.provider = DetectProvider(config.endpoint);
            result.capability = DetectCapability(result.provider, config.model);

            // A custom AiPlayerbot.LLMApiJson template that already carries its
            // own reasoning field keeps it: nothing is duplicated or overridden.
            if (customTemplate && HasExplicitReasoningField(body))
            {
                result.decision.reason = "custom-template-field";
                return result;
            }
            if (request.suppressReasoning)
            {
                result.decision.reason = "retry-without-thinking";
                return result;
            }
            if (IsMarkedUnsupported(config.endpoint, config.model))
            {
                result.decision.reason = "marked-unsupported";
                return result;
            }

            Purpose const purpose = ClassifyPurpose(request.kind, request.trigger);
            result.decision = Decide(ParseMode(config.thinkingMode), config.thinkingAutoDetect,
                result.provider, result.capability, purpose,
                AutoKindEnabled(config.thinkingAutoKinds, purpose), config.thinkingEffort,
                responsesMode);
            if (!result.decision.apply)
                return result;

            std::string error;
            if (!ApplyToRequestJson(body, result.provider, responsesMode, result.decision.effort,
                    error))
                return result;
            result.applied = true;
            result.effort = result.decision.effort;
            return result;
        }

        void ApplyTokenReserve(Json& body, uint32_t reserve)
        {
            if (!reserve || !body.is_object())
                return;
            for (char const* field : { "max_tokens", "max_completion_tokens", "max_output_tokens" })
            {
                if (body.count(field) && body[field].is_number_integer())
                    body[field] = Reasoning::ReservedOutputTokens(
                        static_cast<uint32_t>(body[field].get<int64_t>()), reserve, true);
            }
        }

        void ReplaceAll(std::string& value, std::string const& from, std::string const& to)
        {
            if (from.empty())
                return;
            size_t offset = 0;
            while ((offset = value.find(from, offset)) != std::string::npos)
            {
                value.replace(offset, from.size(), to);
                offset += to.size();
            }
        }

        std::string RedactSecrets(Config const& config, std::string value)
        {
            std::string const apiKey = config.ResolveApiKey();
            if (!apiKey.empty())
                ReplaceAll(value, apiKey, "[REDACTED]");
            return value;
        }

        std::string ScopeName(ChatScope scope)
        {
            switch (scope)
            {
                case ChatScope::Say: return "say";
                case ChatScope::Yell: return "yell";
                case ChatScope::Whisper: return "whisper";
                case ChatScope::Party: return "party";
                case ChatScope::Raid: return "raid";
                case ChatScope::Guild: return "guild";
                case ChatScope::Officer: return "officer";
                case ChatScope::Channel: return "channel";
                case ChatScope::World: return "world";
            }
            return "say";
        }

        std::string SpeakerKindName(SpeakerKind kind)
        {
            switch (kind)
            {
                case SpeakerKind::PlayerBot: return "playerbot";
                case SpeakerKind::Creature: return "NPC";
                case SpeakerKind::RealPlayer: return "player";
            }
            return "player";
        }

        std::unordered_map<std::string, std::string> Placeholders(
            ChatRequest const& request, bool resolveCreatureSpeaker = true,
            bool includeProviderOnly = true)
        {
            std::unordered_map<std::string, std::string> values;
            values["<bot name>"] = request.actor.name;
            values["<bot level>"] = std::to_string(request.actor.level);
            values["<bot race>"] = request.actor.race;
            values["<bot class>"] = request.actor.className;
            values["<bot gender>"] = request.actor.gender;
            values["<bot faction>"] = request.actor.faction;
            values["<bot zone>"] = request.actor.zone;
            values["<bot subzone>"] = request.actor.area;
            values["<bot map>"] = request.actor.map;
            values["<bot guild>"] = request.actor.guild;
            values["<bot specialization>"] = request.actor.talentBuild;
            values["<bot personality>"] = JoinPersonalityTraits(request.personality.traits);
            values["<bot background>"] = request.personality.background;
            values["<bot tone>"] = request.personality.tone;
            values["<bot personality block>"] = request.personalityBlock;
            values["<bot type>"] = request.actor.kind == ActorKind::Creature ? "NPC" : "playerbot";
            values["<expansion name>"] = "Turtle WoW";
            values["<sender name>"] = request.speaker.name;
            values["<receiver name>"] = request.actor.name;
            values["<other name>"] = request.speaker.name;
            values["<other level>"] = std::to_string(request.speaker.level);
            values["<other race>"] = request.speaker.race;
            values["<other class>"] = request.speaker.className;
            values["<other gender>"] = request.speaker.gender;
            values["<other faction>"] = request.speaker.faction;
            SpeakerKind const speakerKind = resolveCreatureSpeaker
                ? request.speaker.ResolvedKind()
                : (request.speaker.isBot ? SpeakerKind::PlayerBot : SpeakerKind::RealPlayer);
            values["<other type>"] = SpeakerKindName(speakerKind);
            values["<unit type>"] = values["<other type>"];
            values["<unit name>"] = request.speaker.name;
            values["<unit subname>"] = "";
            values["<unit level>"] = std::to_string(request.speaker.level);
            values["<unit gender>"] = request.speaker.gender;
            values["<unit race>"] = request.speaker.race;
            values["<unit faction>"] = request.speaker.faction;
            values["<unit class>"] = request.speaker.className;
            values["<initial message>"] = request.incomingMessage;
            values["<channel name>"] = request.channelName.empty()
                ? ScopeName(request.scope) : request.channelName;
            values["<trigger>"] = request.trigger;
            if (includeProviderOnly)
            {
                values["<context>"] = request.context;
                values["<prompt>"] = request.userPrompt;
                values["<pre prompt>"] = request.systemPrompt;
                values["<post prompt>"] = "";
            }
            return values;
        }

        void ApplyPlaceholders(std::string& value, ChatRequest const& request,
                               bool resolveCreatureSpeaker = true,
                               bool includeProviderOnly = true)
        {
            for (auto const& pair : Placeholders(
                     request, resolveCreatureSpeaker, includeProviderOnly))
                ReplaceAll(value, pair.first, pair.second);
        }

        void ApplyPlaceholders(Json& value, ChatRequest const& request,
                               bool resolveCreatureSpeaker = true,
                               bool includeProviderOnly = true)
        {
            if (value.is_string())
            {
                std::string text = value.get<std::string>();
                ApplyPlaceholders(text, request, resolveCreatureSpeaker, includeProviderOnly);
                value = text;
                return;
            }

            if (value.is_array() || value.is_object())
            {
                for (auto it = value.begin(); it != value.end(); ++it)
                    ApplyPlaceholders(*it, request, resolveCreatureSpeaker, includeProviderOnly);
            }
        }

        void ApplyTokenOverride(Json& body, Config const& config, ChatRequest const& request)
        {
            if (!request.maxTokensOverride || !body.is_object())
                return;

            bool applied = false;
            if (body.count("max_tokens"))
            {
                body["max_tokens"] = request.maxTokensOverride;
                applied = true;
            }
            if (body.count("max_completion_tokens"))
            {
                body["max_completion_tokens"] = request.maxTokensOverride;
                applied = true;
            }
            if (body.count("max_output_tokens"))
            {
                body["max_output_tokens"] = request.maxTokensOverride;
                applied = true;
            }
            if (applied)
                return;

            body[TokenLimitField(config)] = request.maxTokensOverride;
        }

        bool ParseEndpoint(std::string const& endpoint, ParsedEndpoint& parsed, std::string& error)
        {
            static std::regex const expression(R"(^(https?)://([^/]+)(/.*)?$)", std::regex::icase);
            std::smatch match;
            if (!std::regex_match(endpoint, match, expression))
            {
                error = "endpoint must start with http:// or https:// and contain a host";
                return false;
            }

            std::string scheme = Lower(match[1].str());
            std::string authority = match[2].str();
            if (authority.empty())
            {
                error = "endpoint authority cannot be empty";
                return false;
            }

            std::string hostPart;
            std::string portStr;

            if (authority.front() == '[')
            {
                size_t closeBracket = authority.find(']');
                if (closeBracket == std::string::npos)
                {
                    error = "malformed IPv6 endpoint missing closing bracket";
                    return false;
                }
                hostPart = authority.substr(0, closeBracket + 1);
                if (closeBracket + 1 < authority.size())
                {
                    if (authority[closeBracket + 1] != ':')
                    {
                        error = "malformed IPv6 endpoint authority";
                        return false;
                    }
                    portStr = authority.substr(closeBracket + 2);
                }
            }
            else
            {
                size_t colon = authority.rfind(':');
                if (colon != std::string::npos)
                {
                    hostPart = authority.substr(0, colon);
                    portStr = authority.substr(colon + 1);
                }
                else
                {
                    hostPart = authority;
                }
            }

            if (hostPart.empty())
            {
                error = "endpoint host cannot be empty";
                return false;
            }

            if (!portStr.empty())
            {
                if (portStr.size() > 5 || !std::all_of(portStr.begin(), portStr.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
                {
                    error = "endpoint port must be a numeric value between 1 and 65535";
                    return false;
                }
                errno = 0;
                char* endPtr = nullptr;
                unsigned long pVal = std::strtoul(portStr.c_str(), &endPtr, 10);
                if (errno != 0 || !endPtr || *endPtr != '\0' || pVal == 0 || pVal > 65535)
                {
                    error = "endpoint port must be between 1 and 65535";
                    return false;
                }
            }

            parsed.host = hostPart;
            parsed.base = scheme + "://" + authority;
            parsed.path = match[3].matched ? match[3].str() : "/";
            parsed.secure = scheme == "https";

            std::string hostLower = Lower(hostPart);
            if (hostLower == "[::1]" || hostLower == "::1" || hostLower == "127.0.0.1" || hostLower == "localhost")
                parsed.local = true;
            else
                parsed.local = false;

            return true;
        }

        std::string OpenSslError()
        {
            unsigned long code = ERR_get_error();
            if (!code)
                return "unknown OpenSSL error";
            char buffer[256] = {};
            ERR_error_string_n(code, buffer, sizeof(buffer));
            return buffer;
        }

        std::string ExtractContent(Json const& root)
        {
            if (root.is_object() && root.count("choices") && root["choices"].is_array() && !root["choices"].empty())
            {
                Json const& choice = root["choices"][0];
                if (choice.is_object() && choice.count("message") && choice["message"].is_object())
                {
                    Json const& message = choice["message"];
                    if (message.count("content"))
                    {
                        Json const& content = message["content"];
                        if (content.is_string())
                            return content.get<std::string>();
                        if (content.is_array())
                        {
                            std::string combined;
                            for (auto const& part : content)
                            {
                                if (part.is_object() && part.count("text") && part["text"].is_string())
                                {
                                    if (!combined.empty())
                                        combined += '\n';
                                    combined += part["text"].get<std::string>();
                                }
                            }
                            if (!combined.empty())
                                return combined;
                        }
                    }
                }
                if (choice.is_object() && choice.count("text") && choice["text"].is_string())
                    return choice["text"].get<std::string>();
            }

            if (root.is_object() && root.count("output_text") && root["output_text"].is_string())
                return root["output_text"].get<std::string>();
            if (root.is_object() && root.count("response") && root["response"].is_string())
                return root["response"].get<std::string>();
            if (root.is_object() && root.count("content") && root["content"].is_string())
                return root["content"].get<std::string>();

            if (root.is_object() && root.count("output") && root["output"].is_array())
            {
                std::string combined;
                for (auto const& output : root["output"])
                {
                    if (!output.is_object() || !output.count("content") || !output["content"].is_array())
                        continue;
                    for (auto const& part : output["content"])
                    {
                        if (part.is_object() && part.count("text") && part["text"].is_string())
                        {
                            if (!combined.empty())
                                combined += '\n';
                            combined += part["text"].get<std::string>();
                        }
                    }
                }
                if (!combined.empty())
                    return combined;
            }

            if (root.is_object() && root.count("candidates") && root["candidates"].is_array() && !root["candidates"].empty())
            {
                Json const& candidate = root["candidates"][0];
                if (candidate.is_object() && candidate.count("content") && candidate["content"].is_object())
                {
                    Json const& content = candidate["content"];
                    if (content.count("parts") && content["parts"].is_array() && !content["parts"].empty())
                    {
                        std::string combined;
                        for (auto const& part : content["parts"])
                        {
                            if (part.is_object() && part.count("text") && part["text"].is_string())
                            {
                                if (part.count("thought") && part["thought"].is_boolean() && part["thought"].get<bool>())
                                    continue;
                                if (!combined.empty())
                                    combined += '\n';
                                combined += part["text"].get<std::string>();
                            }
                        }
                        if (!combined.empty())
                            return combined;
                    }
                }
            }

            return "";
        }

        std::string DescribeEmptyText(Json const& root)
        {
            if (root.is_object() && root.count("choices") && root["choices"].is_array() && !root["choices"].empty())
            {
                Json const& choice = root["choices"][0];
                if (choice.is_object() && choice.count("message") && choice["message"].is_object() &&
                    choice["message"].count("content"))
                {
                    std::ostringstream detail;
                    detail << "provider returned no visible text";
                    if (choice.count("finish_reason") && choice["finish_reason"].is_string())
                        detail << "; finish_reason=" << choice["finish_reason"].get<std::string>();

                    if (root.count("usage") && root["usage"].is_object())
                    {
                        Json const& usage = root["usage"];
                        if (usage.count("completion_tokens") && usage["completion_tokens"].is_number_integer())
                            detail << "; completion_tokens=" << usage["completion_tokens"].get<long long>();
                        if (usage.count("completion_tokens_details") && usage["completion_tokens_details"].is_object())
                        {
                            Json const& details = usage["completion_tokens_details"];
                            if (details.count("reasoning_tokens") && details["reasoning_tokens"].is_number_integer())
                                detail << "; reasoning_tokens=" << details["reasoning_tokens"].get<long long>();
                        }
                    }
                    return detail.str();
                }
            }

            if (root.is_object() && root.count("output") && root["output"].is_array())
            {
                std::ostringstream detail;
                detail << "provider returned no visible text";
                if (root.count("status") && root["status"].is_string())
                    detail << "; status=" << root["status"].get<std::string>();
                return detail.str();
            }

            return "provider JSON did not contain a supported text field";
        }

        std::string LegacyParse(Config const& config, ChatRequest const& request, std::string const& raw, std::string& error)
        {
            try
            {
                std::string text = raw;
                std::string startPattern = config.responseStartPattern;
                std::string endPattern = config.responseEndPattern;
                std::string deletePattern = config.responseDeletePattern;
                ReplaceAll(startPattern, "<sender name>", request.speaker.name);
                ReplaceAll(endPattern, "<sender name>", request.speaker.name);
                ReplaceAll(deletePattern, "<sender name>", request.speaker.name);

                if (!startPattern.empty())
                {
                    std::smatch match;
                    if (!std::regex_search(text, match, std::regex(startPattern)))
                    {
                        error = "legacy response start pattern did not match";
                        return "";
                    }
                    text = text.substr(static_cast<size_t>(match.position() + match.length()));
                }

                if (!endPattern.empty())
                {
                    std::smatch match;
                    if (std::regex_search(text, match, std::regex(endPattern)))
                        text = text.substr(0, static_cast<size_t>(match.position()));
                }

                if (!deletePattern.empty())
                    text = std::regex_replace(text, std::regex(deletePattern), "");
                ReplaceAll(text, R"(\")", "'");
                return text;
            }
            catch (std::regex_error const& exception)
            {
                error = std::string("legacy response regex error: ") + exception.what();
                return "";
            }
        }

        /**
         * @brief Drops a leading chat slash command such as "/say" from a generated line.
         *
         * Small models echo the channel name from the prompt; the line is already
         * delivered on the right channel, so the command would show up as literal text.
         */
        std::string StripLeadingChatCommand(std::string value)
        {
            static char const* const commands[] = {
                "/say", "/s", "/yell", "/y", "/party", "/p", "/guild", "/g", "/raid"
            };
            if (value.empty() || value.front() != '/')
                return value;
            size_t const end = value.find_first_of(" \t");
            std::string const word = Lower(value.substr(0, end));
            for (char const* command : commands)
                if (word == command)
                    return end == std::string::npos ? std::string() : Trim(value.substr(end));
            return value;
        }

        /** @brief The line a reply carries when the model wrapped it in a {"speaker","message"} array or object. */
        std::string UnwrapSpeakerJson(std::string const& value, std::string const& actorName)
        {
            std::string const trimmed = Trim(value);
            if (trimmed.empty() || (trimmed.front() != '[' && trimmed.front() != '{'))
                return value;
            Json root = Json::parse(trimmed, nullptr, false);
            if (root.is_discarded())
                return value;
            auto lineOf = [](Json const& entry) -> std::string {
                for (char const* key : { "message", "text" })
                    if (entry.is_object() && entry.count(key) && entry[key].is_string())
                        return entry[key].get<std::string>();
                return std::string();
            };
            std::string line;
            if (root.is_object())
                line = lineOf(root);
            else if (root.is_array())
            {
                for (Json const& entry : root)
                    if (entry.is_object() && entry.count("speaker") && entry["speaker"].is_string() &&
                        Lower(entry["speaker"].get<std::string>()) == Lower(actorName))
                        line = lineOf(entry);
                if (line.empty() && !root.empty())
                    line = lineOf(root.front());
            }
            // An echoed template placeholder is no line at all.
            std::string const bare = Trim(line);
            if (bare.find_first_not_of(".\u2026 ") == std::string::npos)
                return std::string();
            return bare;
        }

        std::string SanitizeReply(std::string value)
        {
            ReplaceAll(value, "```json", "");
            ReplaceAll(value, "```", "");
            ReplaceAll(value, "\r", "");
            value.erase(std::remove_if(value.begin(), value.end(), [](unsigned char c) {
                return c < 0x20 && c != '\n' && c != '\t';
            }), value.end());
            value = StripLeadingChatCommand(Trim(value));
            if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                                      (value.front() == '\'' && value.back() == '\'')))
                value = value.substr(1, value.size() - 2);
            return Trim(value);
        }

        struct ThreadClient
        {
            std::string base;
            std::unique_ptr<httplib::Client> client;
        };
    }

    bool Provider::InitializeTls(std::string& error)
    {
#if defined(OPENSSL_VERSION_MAJOR) && OPENSSL_VERSION_MAJOR >= 3
        static OSSL_PROVIDER* const defaultProvider = OSSL_PROVIDER_load(nullptr, "default");
        if (!defaultProvider)
        {
            error = "failed to load OpenSSL default provider: " + OpenSslError();
            return false;
        }
        if (OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS | OPENSSL_INIT_LOAD_CRYPTO_STRINGS, nullptr) != 1)
        {
            error = "failed to initialize OpenSSL: " + OpenSslError();
            return false;
        }
#else
        SSL_library_init();
        SSL_load_error_strings();
        OpenSSL_add_all_algorithms();
#endif
        return true;
    }

    std::string Provider::BuildBody(Config const& config, ChatRequest const& request, std::string& error)
    {
        try
        {
            ChatRequest prepared = request;
            if (prepared.kind == RequestKind::Dialogue)
            {
                bool const npcInteraction = prepared.actor.kind == ActorKind::Creature ||
                    prepared.speaker.ResolvedKind() == SpeakerKind::Creature;
                bool const publicChannel = prepared.scope == ChatScope::World || prepared.scope == ChatScope::Channel;
                GlobalMode effectiveMode = config.globalMode;
                if (publicChannel && config.publicChannelMode != PublicChannelMode::Inherit)
                    effectiveMode = config.publicChannelMode == PublicChannelMode::Normal
                        ? GlobalMode::Normal : GlobalMode::Roleplay;
                bool const whisper = prepared.scope == ChatScope::Whisper;
                if (whisper && config.whisperMode != PublicChannelMode::Inherit)
                    effectiveMode = config.whisperMode == PublicChannelMode::Normal
                        ? GlobalMode::Normal : GlobalMode::Roleplay;
                // Named companions keep their roleplay voice everywhere, whatever the channel defaults say.
                if (config.roleplayBots.count(Lower(prepared.actor.name)))
                    effectiveMode = GlobalMode::Roleplay;
                std::string desiredGlobalPrompt =
                    (npcInteraction || effectiveMode == GlobalMode::Roleplay)
                        ? config.globalPromptRoleplay
                        : (whisper && !config.whisperPromptNormal.empty() ? config.whisperPromptNormal : config.globalPromptNormal);
                std::string currentGlobalPrompt = config.globalPrompt;

                // Manager currently expands the configured global prompt before the
                // value-owned request reaches a worker. Recreate that exact legacy
                // expansion only to identify the prefix, then replace it with the
                // typed effective prompt. This keeps history/sentiment/personality
                // layers untouched while making NPC roleplay a C++-enforced rule.
                ApplyPlaceholders(currentGlobalPrompt, prepared, false, false);
                ApplyPlaceholders(desiredGlobalPrompt, prepared, true, false);
                if (!currentGlobalPrompt.empty() &&
                    prepared.systemPrompt.compare(0, currentGlobalPrompt.size(), currentGlobalPrompt) == 0)
                {
                    prepared.systemPrompt.replace(
                        0, currentGlobalPrompt.size(), desiredGlobalPrompt);
                }
            }

            std::string const sentimentDeltaInstruction =
                BuildSentimentDeltaInstruction(prepared.sentimentDeltaLimit);
            if (!sentimentDeltaInstruction.empty())
            {
                if (!prepared.systemPrompt.empty())
                    prepared.systemPrompt += "\n\n";
                prepared.systemPrompt += sentimentDeltaInstruction;
            }

            if (prepared.languageActive) {
                std::string secondary = prepared.languageSecondary;
                std::string previous = prepared.languagePrevious;
                prepared.systemPrompt += "\n" + Language::Instruction(secondary,
                    previous, prepared.languageClassify, config.languagePreserveGameTerms);

            }

            if (prepared.effectsOffer.Any())
            {
                bool allowOffer = true;
                if (!config.apiJsonTemplate.empty())
                {
                    if (config.apiJsonTemplate.find("<pre prompt>") == std::string::npos &&
                        config.apiJsonTemplate.find("<system_prompt>") == std::string::npos)
                    {
                        allowOffer = false;
                    }
                }
                if (allowOffer)
                {
                    std::string const effectsInstruction = BuildEffectsInstruction(prepared.effectsOffer);
                    if (!effectsInstruction.empty())
                    {
                        if (!prepared.systemPrompt.empty())
                            prepared.systemPrompt += "\n\n";
                        prepared.systemPrompt += effectsInstruction;
                    }
                }
            }

            uint32_t const headroom = CalculateTokenHeadroom(prepared.effectsOffer);

            Json body;
            if (!config.apiJsonTemplate.empty())
            {
                body = Json::parse(config.apiJsonTemplate);
                ApplyPlaceholders(body, prepared);
                if (headroom > 0 && prepared.maxTokensOverride)
                    prepared.maxTokensOverride = std::min<uint32_t>(prepared.maxTokensOverride + headroom, 2048);
                ApplyTokenOverride(body, config, prepared);
                ThinkingApplication const thinking =
                    ApplyThinking(body, config, prepared, false, true);
                if (thinking.applied)
                {
                    if (!(prepared.kind == RequestKind::PersonalityGeneration && config.personalityMaxTokens > 0))
                        ApplyTokenReserve(body, config.thinkingTokenReserve);
                }
            }
            else if (Lower(config.providerMode) == "responses")
            {
                uint32_t const baseTokens = prepared.maxTokensOverride
                    ? prepared.maxTokensOverride : config.maxTokens;
                uint32_t const budgetedTokens = (headroom > 0)
                    ? std::min<uint32_t>(baseTokens + headroom, 2048)
                    : baseTokens;
                body["model"] = config.model;
                body["instructions"] = prepared.systemPrompt;
                body["input"] = prepared.context.empty() ? prepared.userPrompt : prepared.context + "\n\n" + prepared.userPrompt;
                ThinkingApplication const thinking =
                    ApplyThinking(body, config, prepared, true, false);
                uint32_t finalTokens = budgetedTokens;
                if (thinking.applied)
                {
                    if (prepared.kind == RequestKind::PersonalityGeneration && config.personalityMaxTokens > 0)
                        finalTokens = budgetedTokens;
                    else
                        finalTokens = Reasoning::ReservedOutputTokens(budgetedTokens,
                            config.thinkingTokenReserve, true);
                }
                body["max_output_tokens"] = finalTokens;
            }
            else
            {
                uint32_t const baseTokens = prepared.maxTokensOverride
                    ? prepared.maxTokensOverride : config.maxTokens;
                uint32_t const budgetedTokens = (headroom > 0)
                    ? std::min<uint32_t>(baseTokens + headroom, 2048)
                    : baseTokens;
                body["model"] = config.model;
                body["messages"] = Json::array();
                body["messages"].push_back({ { "role", "system" }, { "content", prepared.systemPrompt } });
                if (!prepared.context.empty())
                    body["messages"].push_back({ { "role", "system" }, { "content", prepared.context } });
                body["messages"].push_back({ { "role", "user" }, { "content", prepared.userPrompt } });
                ThinkingApplication const thinking =
                    ApplyThinking(body, config, prepared, false, false);
                uint32_t finalTokens = budgetedTokens;
                if (thinking.applied)
                {
                    if (prepared.kind == RequestKind::PersonalityGeneration && config.personalityMaxTokens > 0)
                        finalTokens = budgetedTokens;
                    else
                        finalTokens = Reasoning::ReservedOutputTokens(budgetedTokens,
                            config.thinkingTokenReserve, true);
                }
                body[TokenLimitField(config)] = finalTokens;
                if (SupportsLegacySamplingControls(config))
                {
                    body["temperature"] = config.temperature;
                    body["top_p"] = config.topP;
                }
            }

            if (!body.count("model") && !config.model.empty())
                body["model"] = config.model;
            if (prepared.kind == RequestKind::DirectorMinute)
                body["response_format"] = Json{{"type", "json_object"}};
            return body.dump();
        }
        catch (std::exception const& exception)
        {
            error = std::string("request JSON error: ") + exception.what();
            return "";
        }
    }

    std::string Provider::ParseResponse(Config const& config, ChatRequest const& request,
                                        std::string const& raw, std::string& error,
                                        ParsedEffects* outEffects)
    {
        std::string content;
        if (Lower(config.parserMode) == "legacyregex")
            content = LegacyParse(config, request, raw, error);
        else
        {
            try
            {
                Json root = Json::parse(raw);
                content = ExtractContent(root);
                if (content.empty())
                {
                    error = DescribeEmptyText(root);
                    return "";
                }
            }
            catch (std::exception const& exception)
            {
                error = std::string("response JSON error: ") + exception.what();
                return "";
            }
        }

        ParsedEffects parsed;
        bool const parserActive = config.emotesGeneral || config.emotesListenerReactions || config.emotesRoleplayText;
        ExtractAndStripEffects(content, parsed, request.effectsOffer, parserActive);
        if (outEffects)
            *outEffects = parsed;

        return SanitizeReply(UnwrapSpeakerJson(SanitizeReply(content), request.actor.name));
    }

    ChatCompletion Provider::Execute(Config const& config, ChatRequest const& request)
    {
        ChatCompletion completion;
        completion.request = request;
        auto const started = std::chrono::steady_clock::now();
        auto finish = [&completion, started]() {
            completion.elapsedMilliseconds = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count());
            return completion;
        };

        ParsedEndpoint endpoint;
        if (!ParseEndpoint(config.endpoint, endpoint, completion.error))
            return finish();
        if (!endpoint.secure && !endpoint.local && !IsAllowedHttpHost(endpoint.host, config.allowedHttpHosts))
        {
            completion.error = "plain HTTP to this host is disabled; use HTTPS or explicitly list the trusted host in AzerothVoices.AllowedHttpHosts";
            return finish();
        }
        if (!endpoint.secure && endpoint.local && !config.allowInsecureLocalHttp)
        {
            completion.error = "local HTTP endpoint is disabled by configuration";
            return finish();
        }
        std::string body = BuildBody(config, request, completion.error);
        if (body.empty())
            return finish();

        try
        {
            thread_local ThreadClient slot;
            if (!slot.client || slot.base != endpoint.base)
            {
                slot.base = endpoint.base;
                slot.client.reset(new httplib::Client(endpoint.base));
            }

            slot.client->set_connection_timeout(static_cast<time_t>(config.connectTimeoutSeconds), 0);
            slot.client->set_read_timeout(static_cast<time_t>(config.requestTimeoutSeconds), 0);
            slot.client->set_write_timeout(static_cast<time_t>(config.requestTimeoutSeconds), 0);
            slot.client->set_keep_alive(true);
            slot.client->enable_server_certificate_verification(true);
            if (!config.caCertFile.empty())
                slot.client->set_ca_cert_path(config.caCertFile.c_str());

            httplib::Headers headers;
            headers.emplace("Accept", "application/json");
            headers.emplace("Content-Type", "application/json");
            std::string apiKey = config.ResolveApiKey();
            if (!apiKey.empty())
                headers.emplace("Authorization", "Bearer " + apiKey);

            completion.httpAttemptCount = 1;

            ScopedActiveClient activeClientGuard(slot.client.get());

            auto const deadline = std::chrono::steady_clock::now() +
                std::chrono::seconds(std::max<uint32_t>(1, config.requestTimeoutSeconds));

            std::string responseBody;
            int responseStatus = 0;
            bool exceededMaxBytes = false;
            bool deadlineExceeded = false;

            httplib::Request req;
            req.method = "POST";
            req.path = endpoint.path;
            req.headers = std::move(headers);
            req.body = std::move(body);

            req.response_handler = [&](httplib::Response const& res) -> bool {
                responseStatus = res.status;
                if (res.has_header("Content-Length"))
                {
                    uint64_t const declaredLen = res.get_header_value_u64("Content-Length");
                    if (declaredLen > config.maxResponseBytes)
                    {
                        exceededMaxBytes = true;
                        return false;
                    }
                }
                return true;
            };

            req.content_receiver = [&](char const* data, size_t data_length, uint64_t /*offset*/, uint64_t /*total_length*/) -> bool {
                if (std::chrono::steady_clock::now() > deadline)
                {
                    deadlineExceeded = true;
                    return false;
                }
                if (responseBody.size() + data_length > config.maxResponseBytes)
                {
                    exceededMaxBytes = true;
                    return false;
                }
                responseBody.append(data, data_length);
                return true;
            };

            req.progress = [&](uint64_t /*current*/, uint64_t /*total*/) -> bool {
                if (std::chrono::steady_clock::now() > deadline)
                {
                    deadlineExceeded = true;
                    return false;
                }
                return true;
            };

            auto result = slot.client->send(req);

            if (exceededMaxBytes)
            {
                completion.httpStatus = responseStatus ? responseStatus : 413;
                completion.error = "provider response exceeded MaxResponseBytes";
                return finish();
            }

            if (deadlineExceeded)
            {
                completion.httpStatus = 0;
                completion.error = "request exceeded transport deadline";
                return finish();
            }

            if (!result)
            {
                completion.httpStatus = responseStatus;
                completion.error = std::string("HTTP transport error: ") + httplib::to_string(result.error());
                if (result.error() == httplib::Error::Connection)
                    completion.error += "; check provider DNS, port and listening address from the mangosd network environment; in Docker/VMs, 127.0.0.1 refers to that container/VM";
                return finish();
            }

            completion.httpStatus = result->status;
            completion.rawResponse = responseBody;
            if (result->status < 200 || result->status >= 300)
            {
                std::string preview = responseBody.substr(0, std::min<size_t>(responseBody.size(), 512));
                completion.error = "provider returned HTTP " + std::to_string(result->status) + ": " +
                    RedactSecrets(config, preview);
                return finish();
            }

            completion.responseText = ParseResponse(config, request, responseBody, completion.error, &completion.effects);
            completion.request.parsedEffects = completion.effects;
            completion.success = !completion.responseText.empty();
            return finish();
        }
        catch (std::exception const& ex)
        {
            completion.httpStatus = 0;
            completion.error = std::string("HTTP transport exception: ") + ex.what();
            return finish();
        }
        catch (...)
        {
            completion.httpStatus = 0;
            completion.error = "Unknown exception in HTTP transport";
            return finish();
        }
    }

    std::vector<std::string> Provider::SplitReply(Config const& config, std::string text, std::string const& speakerName, uint32_t maxLinesOverride)
    {
        uint32_t const effectiveMaxLines = (maxLinesOverride > 0) ? maxLinesOverride : config.maximumReplyLines;
        text = StripSpeakerPrefix(text, speakerName);
        std::vector<std::string> rawLines;
        if (Lower(config.parserMode) == "legacyregex" && !config.responseSplitPattern.empty())
        {
            try
            {
                std::regex pattern(config.responseSplitPattern);
                for (std::sregex_iterator it(text.begin(), text.end(), pattern), end; it != end; ++it)
                    rawLines.push_back(it->str());
            }
            catch (std::regex_error const&)
            {
                rawLines.clear();
            }
        }

        if (rawLines.empty())
        {
            return SplitReplyLinesStructured(
                text,
                speakerName,
                config.maximumReplyCharacters,
                effectiveMaxLines,
                config.sentenceAwareSplitting);
        }

        std::vector<std::string> result;
        for (std::string const& raw : rawLines)
        {
            if (result.size() >= effectiveMaxLines)
                break;

            size_t remainingLines = effectiveMaxLines - result.size();
            std::vector<std::string> parts = SplitReplyLinesStructured(
                raw,
                speakerName,
                config.maximumReplyCharacters,
                remainingLines,
                config.sentenceAwareSplitting);

            for (std::string& p : parts)
            {
                result.push_back(std::move(p));
                if (result.size() >= effectiveMaxLines)
                    break;
            }
        }
        return result;
    }
}

