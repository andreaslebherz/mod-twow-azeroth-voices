#include "AzerothVoicesConfig.h"
#include "AzerothVoicesLanguage.h"

#include "Config/Config.h"
#include "Log.h"

#undef sConfig
// Config/Config.h defines sConfig with an unqualified Config type. This file
// also owns AzerothVoices::Config, so force the singleton's two template
// arguments to the core's global Config class and avoid namespace lookup
// selecting the module settings struct.
#define sConfig (MaNGOS::Singleton<::Config, ::Config::Lock>::Instance())

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <random>
#include <sstream>

namespace AzerothVoices
{
    namespace
    {
        std::string Lower(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return value;
        }

        std::string Trim(std::string value)
        {
            auto notSpace = [](unsigned char c) { return !std::isspace(c); };
            value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
            value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                value = value.substr(1, value.size() - 2);
            return value;
        }

        std::vector<std::string> Split(std::string const& value, char delimiter)
        {
            std::vector<std::string> result;
            std::stringstream input(value);
            std::string item;
            while (std::getline(input, item, delimiter))
            {
                item = Trim(item);
                if (!item.empty())
                    result.push_back(item);
            }
            return result;
        }

        uint32_t Percent(char const* key, uint32_t fallback)
        {
            int32 value = sConfig.GetIntDefault(key, static_cast<int32>(fallback));
            return static_cast<uint32_t>(std::max<int32>(0, std::min<int32>(100, value)));
        }

        uint32_t Positive(char const* key, uint32_t fallback, uint32_t minimum = 0)
        {
            int32 value = sConfig.GetIntDefault(key, static_cast<int32>(fallback));
            return static_cast<uint32_t>(std::max<int32>(static_cast<int32>(minimum), value));
        }

        uint32_t Bounded(char const* key, uint32_t fallback, uint32_t minimum, uint32_t maximum)
        {
            int32 value = sConfig.GetIntDefault(key, static_cast<int32>(fallback));
            if (value < static_cast<int32>(minimum) || value > static_cast<int32>(maximum))
            {
                sLog.outError("[AzerothVoices][CONFIG] %s=%d is outside %u-%u; using default %u.",
                    key, value, minimum, maximum, fallback);
                return fallback;
            }
            return static_cast<uint32_t>(value);
        }

        uint32_t Clamped(char const* key, uint32_t fallback, uint32_t minimum, uint32_t maximum)
        {
            int32 value = sConfig.GetIntDefault(key, static_cast<int32>(fallback));
            if (value < static_cast<int32>(minimum))
            {
                sLog.outError("[AzerothVoices][CONFIG] %s=%d is below minimum %u; clamping to %u.",
                    key, value, minimum, minimum);
                return minimum;
            }
            if (value > static_cast<int32>(maximum))
            {
                sLog.outError("[AzerothVoices][CONFIG] %s=%d exceeds maximum %u; clamping to %u.",
                    key, value, maximum, maximum);
                return maximum;
            }
            return static_cast<uint32_t>(value);
        }

        std::set<uint32_t> UnsignedSet(char const* key, char const* fallback,
                                       uint32_t maximum = std::numeric_limits<uint32_t>::max())
        {
            std::set<uint32_t> result;
            for (std::string const& item : Split(sConfig.GetStringDefault(key, fallback), ','))
            {
                if (!std::all_of(item.begin(), item.end(), [](unsigned char value) {
                        return std::isdigit(value) != 0;
                    }))
                {
                    sLog.outError("[AzerothVoices][CONFIG] %s contains invalid value '%s'; ignoring it.",
                        key, item.c_str());
                    continue;
                }

                unsigned long long const value = std::strtoull(item.c_str(), nullptr, 10);
                if (value > maximum)
                {
                    sLog.outError("[AzerothVoices][CONFIG] %s value '%s' exceeds %u; ignoring it.",
                        key, item.c_str(), maximum);
                    continue;
                }
                result.insert(static_cast<uint32_t>(value));
            }
            return result;
        }
    }

    std::vector<CategoryWeight> ParseCategoryWeights(std::string const& input)
    {
        std::vector<CategoryWeight> result;
        std::vector<std::string> parts = Split(input, ',');
        for (std::string const& part : parts)
        {
            size_t colon = part.find(':');
            if (colon != std::string::npos)
            {
                std::string cat = Trim(part.substr(0, colon));
                std::string wtStr = Trim(part.substr(colon + 1));
                if (!cat.empty() && !wtStr.empty())
                {
                    uint32_t wt = static_cast<uint32_t>(std::max(0, std::atoi(wtStr.c_str())));
                    if (wt > 0)
                        result.push_back({ cat, wt });
                }
            }
        }
        return result;
    }

    std::string SampleCategory(std::vector<CategoryWeight> const& weights, std::string const& fallback)
    {
        if (weights.empty())
            return fallback;

        uint32_t totalWeight = 0;
        for (auto const& entry : weights)
            totalWeight += entry.weight;

        if (totalWeight == 0)
            return fallback;

        static thread_local std::mt19937 gen(std::random_device{}());
        std::uniform_int_distribution<uint32_t> dist(1, totalWeight);
        uint32_t roll = dist(gen);

        uint32_t accumulated = 0;
        for (auto const& entry : weights)
        {
            accumulated += entry.weight;
            if (roll <= accumulated)
                return entry.category;
        }
        return weights.back().category;
    }

    std::string GetRandomPromptForCategory(std::string const& category, std::string const& scope)
    {
        static const std::vector<std::string> groupEntertainment = {
            "Make a short funny joke or pun fitting for your class or this dungeon.",
            "Playfully tease someone in the party or make a self-deprecating joke about your own gameplay.",
            "Drop an absurd or hilarious observation about this dungeon or the creatures we are fighting.",
            "Make a humorous remark about repair bills or bad loot luck."
        };
        static const std::vector<std::string> groupToxic = {
            "Drop a salty or passive-aggressive gamer remark about someone's DPS, slow pace, or gear.",
            "Complain about terrible pull coordination, lack of kicks/interrupts, or having to carry noobs.",
            "Make a sarcastic roast about taking unnecessary damage or wiping to simple mechanics.",
            "Complain bitterly about RNG and having terrible luck on greed/need rolls."
        };
        static const std::vector<std::string> groupRealLife = {
            "Mention something casual from real life: grabbing food, spilled coffee, or being exhausted.",
            "Complain about real life: cat stepped on keyboard, noise in the house, or early work/school tomorrow.",
            "Mention taking a quick stretch or getting a drink between pulls.",
            "Make a relatable remark about late-night gaming fatigue or background music."
        };
        static const std::vector<std::string> groupTactical = {
            "Give a sharp tactical callout: mana check, buff reminder, or warning about an incoming patrol.",
            "Remind the group to focus fire, use crowd control, or watch their threat and tank aggro.",
            "Comment on pull strategy, boss mechanics, or dungeon shortcuts.",
            "Check party readiness, dispel duties, or remind people to save major cooldowns."
        };
        static const std::vector<std::string> groupLore = {
            "Make an in-character remark about the history or dark legends of this dungeon or zone.",
            "Express deep racial pride or curse the opposing faction with authentic lore venom.",
            "Mention a famous hero or ancient war relevant to this place."
        };
        static const std::vector<std::string> groupQuestions = {
            "Ask the party a short practical question about tactics, quests, or where to go next.",
            "Ask if anyone in the group needs food, water, reagents, or profession crafts.",
            "Ask for an opinion on loot, talent specs, or which dungeon to run next.",
            "Ask whether anyone in the group has done this dungeon or encounter before."
        };

        static const std::vector<std::string> worldEntertainment = {
            "Share a witty joke, humorous remark, or playful banter fitting for World of Warcraft.",
            "Make a funny observation about life in major cities or general channel culture.",
            "Drop an absurd or funny fake trade advertisement or playful server meme."
        };
        static const std::vector<std::string> worldToxic = {
            "Drop a salty remark about bad players on the server, ganking in Stranglethorn, or awful dungeon groups.",
            "Roast people who don't know basic class mechanics or brag about your own main character.",
            "Complain about auction house prices, bot inflation, or terrible dungeon groups."
        };
        static const std::vector<std::string> worldRealLife = {
            "Comment casually on real-world news, crazy weather outside, or late-night gaming fatigue.",
            "Mention eating snacks, cold pizza, or drinking coffee while grinding.",
            "Make an everyday remark about work/school tomorrow or what you are listening to."
        };
        static const std::vector<std::string> worldLore = {
            "Make an in-character comment referencing Warcraft lore, legends of Azeroth, or faction pride.",
            "Mention famous historical battles or legendary leaders of your faction."
        };
        static const std::vector<std::string> worldQuestions = {
            "Ask the channel an inquiry about directions, trade items, prices, or local quests.",
            "Ask world chat which dungeon or leveling zone they recommend right now."
        };

        static const std::vector<std::string> eventEntertainment = {
            "React with a playful joke or lighthearted meme to this in-game event.",
            "Make a humorous tease or witty quip about what just happened."
        };
        static const std::vector<std::string> eventToxic = {
            "React with classic gamer salt, frustration, or roast whoever caused or suffered this event.",
            "Complain about bad play, terrible luck, or being held back by noobs."
        };
        static const std::vector<std::string> eventCelebratory = {
            "React with cheerful praise, cheering, or celebration to this event.",
            "Praise the group or congratulate the player enthusiastically."
        };
        static const std::vector<std::string> eventTactical = {
            "React with a tactical observation, cooldown analysis, or advice following this event.",
            "Diagnose what happened mechanically and what should be done next."
        };

        auto pickFrom = [](std::vector<std::string> const& pool) -> std::string {
            if (pool.empty())
                return "";
            static thread_local std::mt19937 gen(std::random_device{}());
            std::uniform_int_distribution<size_t> dist(0, pool.size() - 1);
            return pool[dist(gen)];
        };

        if (scope == "group")
        {
            if (category == "toxic") return pickFrom(groupToxic);
            if (category == "reallife") return pickFrom(groupRealLife);
            if (category == "tactical") return pickFrom(groupTactical);
            if (category == "lore") return pickFrom(groupLore);
            if (category == "questions") return pickFrom(groupQuestions);
            return pickFrom(groupEntertainment);
        }
        else if (scope == "event")
        {
            if (category == "toxic") return pickFrom(eventToxic);
            if (category == "celebratory") return pickFrom(eventCelebratory);
            if (category == "tactical") return pickFrom(eventTactical);
            return pickFrom(eventEntertainment);
        }
        else // world / random
        {
            if (category == "toxic") return pickFrom(worldToxic);
            if (category == "reallife") return pickFrom(worldRealLife);
            if (category == "lore") return pickFrom(worldLore);
            if (category == "questions") return pickFrom(worldQuestions);
            return pickFrom(worldEntertainment);
        }
    }


    Config Config::Load()
    {
        Config c;
        c.languageEnabled = sConfig.GetBoolDefault("AzerothVoices.Language.Enable", false);
        if (c.languageEnabled) {
            c.languageSecondary = Language::Normalize(Trim(sConfig.GetStringDefault("AzerothVoices.Language.Secondary", "GR")));
            c.languageRepair = sConfig.GetBoolDefault("AzerothVoices.Language.Repair.Enable", true);
            std::map<std::string,uint32_t> defaults = {{"world",50},{"guild",100},{"party",100},{"raid",100},{"whisper",100},{"say",100},{"yell",100},{"channel",0}};
            auto parsed = defaults;
            std::set<std::string> seen;
            std::string raw = Trim(sConfig.GetStringDefault("AzerothVoices.Language.ScopeSecondaryChance", "World:50,Guild:100,Party:100,Raid:100,Whisper:100,Say:100,Yell:100,Channel:0"));
            bool valid = !raw.empty() && raw.back() != ',';
            std::istringstream scopes(raw); std::string part;
            while (std::getline(scopes, part, ',')) {
                auto colon = part.find(':');
                if (colon == std::string::npos) {valid=false;break;}
                auto key = Lower(Trim(part.substr(0,colon)));
                auto number = Trim(part.substr(colon+1));
                if (!defaults.count(key) || !seen.insert(key).second || number.empty() || number.size()>3 ||
                    !std::all_of(number.begin(),number.end(),[](unsigned char ch){return ch>='0'&&ch<='9';})) {valid=false;break;}
                unsigned value = static_cast<unsigned>(std::stoul(number));
                if(value>100) {valid=false;break;}
                parsed[key]=value;
            }
            c.languageScopeChances = valid ? parsed : defaults;
            if (!valid) sLog.outError("[AzerothVoices][LANGUAGE] Invalid scope percentages; using defaults.");
            c.languagePreserveGameTerms = sConfig.GetBoolDefault("AzerothVoices.Language.PreserveGameTerms", true);
            if (!Language::Valid(c.languageSecondary)) {
                sLog.outError("[AzerothVoices][LANGUAGE] Invalid shared secondary language; disabling language feature.");
                c.languageEnabled = false;
            }
        }

        c.enabled = sConfig.GetBoolDefault("AzerothVoices.Enable", true);
        c.debug = sConfig.GetBoolDefault("AzerothVoices.Debug", false);
        c.playerbotsLlmEnabled = sConfig.GetBoolDefault("AiPlayerbot.LLMEnabled", false);
        c.consoleGeneratedMessages = sConfig.GetBoolDefault(
            "AzerothVoices.Console.GeneratedMessages",
            sConfig.GetBoolDefault("AzerothVoices.Telemetry.LogGeneratedMessages", false));
        c.consoleApiCallStats = sConfig.GetBoolDefault(
            "AzerothVoices.Console.ApiCallStats",
            sConfig.GetBoolDefault("AzerothVoices.Telemetry.Summary.Enable", false));
        c.consoleApiCallStatsIntervalSeconds = Positive(
            "AzerothVoices.Console.ApiCallStatsIntervalSeconds",
            Positive("AzerothVoices.Telemetry.Summary.IntervalSeconds", 60, 5), 5);

        c.providerMode = Trim(sConfig.GetStringDefault("AzerothVoices.ProviderMode", "ChatCompletions"));
        c.endpoint = Trim(sConfig.GetStringDefault("AiPlayerbot.LLMApiEndpoint", "https://api.openai.com/v1/chat/completions"));
        c.apiKey = Trim(sConfig.GetStringDefault("AiPlayerbot.LLMApiKey", "env:OPENAI_API_KEY"));
        c.model = Trim(sConfig.GetStringDefault("AzerothVoices.Model", "gpt-4.1-mini"));
        c.apiJsonTemplate = Trim(sConfig.GetStringDefault("AiPlayerbot.LLMApiJson", ""));
        c.caCertFile = Trim(sConfig.GetStringDefault("AzerothVoices.CACertFile", ""));
        c.allowInsecureLocalHttp = sConfig.GetBoolDefault("AzerothVoices.AllowLocalHttp", true);
        c.allowedHttpHosts = Trim(sConfig.GetStringDefault("AzerothVoices.AllowedHttpHosts", ""));
        c.connectTimeoutSeconds = Positive("AzerothVoices.ConnectTimeoutSeconds", 10, 1);
        c.requestTimeoutSeconds = Positive("AiPlayerbot.LLMGenerationTimeout", 60, 1);
        c.maxResponseBytes = Positive("AzerothVoices.MaxResponseBytes", 65536, 1024);
        c.tokenRangeMode = Positive("AzerothVoices.TokenRange.Mode", 2, 1);
        if (sConfig.GetIntDefault("AzerothVoices.MinTokens.Enable", -1) != -1)
            c.tokenRangeMode = sConfig.GetBoolDefault("AzerothVoices.MinTokens.Enable", true) ? 2 : 1;
        c.minTokens = Positive("AzerothVoices.MinTokens", 20, 1);
        c.maxTokens = Positive("AzerothVoices.MaxTokens", 100, 1);
        if (c.minTokens > c.maxTokens)
            std::swap(c.minTokens, c.maxTokens);

        c.adaptiveLengthGuidanceEnabled = sConfig.GetBoolDefault("AzerothVoices.AdaptiveLengthGuidance.Enable", true);
        c.adaptiveLengthGuidanceShort = Trim(sConfig.GetStringDefault("AzerothVoices.AdaptiveLengthGuidance.Short",
            "Keep it very brief: one short, punchy sentence or quip."));
        c.adaptiveLengthGuidanceMedium = Trim(sConfig.GetStringDefault("AzerothVoices.AdaptiveLengthGuidance.Medium",
            "Say one or two natural sentences."));
        c.adaptiveLengthGuidanceLong = Trim(sConfig.GetStringDefault("AzerothVoices.AdaptiveLengthGuidance.Long",
            "Feel free to share two or three sentences to elaborate."));
        c.thinkingMode = Trim(sConfig.GetStringDefault("AzerothVoices.Thinking.Mode", "Auto"));
        c.thinkingAutoDetect = sConfig.GetBoolDefault("AzerothVoices.Thinking.AutoDetect", true);
        std::transform(c.thinkingMode.begin(), c.thinkingMode.end(), c.thinkingMode.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        if (c.thinkingMode != "auto" && c.thinkingMode != "on" && c.thinkingMode != "off")
        {
            sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.Thinking.Mode='%s' is invalid; using Auto.",
                c.thinkingMode.c_str());
            c.thinkingMode = "auto";
        }
        std::string defaultEffort = sConfig.GetStringDefault("AzerothVoices.ReasoningEffort", "Low");
        c.thinkingEffort = Trim(sConfig.GetStringDefault("AzerothVoices.Thinking.Effort", defaultEffort.c_str()));
        std::transform(c.thinkingEffort.begin(), c.thinkingEffort.end(), c.thinkingEffort.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        if (c.thinkingEffort != "minimal" && c.thinkingEffort != "low" &&
            c.thinkingEffort != "medium" && c.thinkingEffort != "high")
        {
            sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.Thinking.Effort='%s' is invalid; using Low.",
                c.thinkingEffort.c_str());
            c.thinkingEffort = "low";
        }
        c.reasoningEffort = c.thinkingEffort;
        c.thinkingTokenReserve = Bounded("AzerothVoices.Thinking.TokenReserve", 1024, 0, 100000);
        c.thinkingAutoKinds = Trim(sConfig.GetStringDefault("AzerothVoices.Thinking.AutoKinds",
            "PersonalityGeneration,EventChat"));
        c.temperature = std::max(0.0f, std::min(2.0f,
            sConfig.GetFloatDefault("AzerothVoices.Temperature", 0.8f)));
        c.topP = std::max(0.0f, std::min(1.0f,
            sConfig.GetFloatDefault("AzerothVoices.TopP", 0.95f)));

        c.workerThreads = std::min<uint32_t>(32, Positive("AzerothVoices.WorkerThreads",
            Positive("AiPlayerbot.LLMMaxSimultaniousGenerations", 8, 1), 1));
        c.queueMaximum = Positive("AzerothVoices.QueueMaximum", 128, 1);
        c.highPriorityReserve = Positive("AzerothVoices.HighPriorityReserve", 32);
        c.highPriorityReserve = std::min(c.highPriorityReserve, c.queueMaximum);
        c.requestTtlSeconds = Positive("AzerothVoices.RequestTTLSeconds", 90, 1);
        c.ambientActorCooldownSeconds = Positive("AzerothVoices.AmbientActorCooldownSeconds", 300);
        c.retryMaximum = Positive("AzerothVoices.RetryMaximum", 1);
        c.retryBackoffMilliseconds = Positive("AzerothVoices.RetryBackoffMilliseconds", 500);
        c.globalRequestsPerMinute = Positive("AzerothVoices.GlobalRequestsPerMinute", 60, 1);

        std::string globalMode = Trim(sConfig.GetStringDefault("AzerothVoices.GlobalMode", "Normal"));
        std::transform(globalMode.begin(), globalMode.end(), globalMode.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        if (globalMode == "roleplay")
            c.globalMode = GlobalMode::Roleplay;
        else
        {
            if (globalMode != "normal")
                sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.GlobalMode='%s' is invalid; using Normal.",
                    globalMode.c_str());
            c.globalMode = GlobalMode::Normal;
        }

        std::string publicMode = Trim(sConfig.GetStringDefault("AzerothVoices.PublicChannelMode", "Inherit"));
        std::transform(publicMode.begin(), publicMode.end(), publicMode.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        if (publicMode == "roleplay")
            c.publicChannelMode = PublicChannelMode::Roleplay;
        else if (publicMode == "normal")
            c.publicChannelMode = PublicChannelMode::Normal;
        else
        {
            if (publicMode != "inherit")
                sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.PublicChannelMode='%s' is invalid; using Inherit.",
                    publicMode.c_str());
            c.publicChannelMode = PublicChannelMode::Inherit;
        }

        std::string whisperMode = Lower(Trim(sConfig.GetStringDefault("AzerothVoices.WhisperMode", "Inherit")));
        c.whisperMode = whisperMode == "roleplay" ? PublicChannelMode::Roleplay
            : whisperMode == "normal" ? PublicChannelMode::Normal : PublicChannelMode::Inherit;
        std::string const defaultWhisperPrompt =
            "You are a real person playing an old-school MMO, answering a private whisper from another player. "
            "Rules: 1. NO ROLEPLAY: no fantasy talk or in-character acting. 2. REAL WHISPERS: short and casual, "
            "lowercase and slang are fine, one or two sentences at most. 3. Answer what they actually said; do not narrate "
            "what your character is doing and mention your own plans only if asked. 4. STAY IN YOUR LEVEL: if they suggest "
            "content far above your level, say you are too low. 5. FORMAT: return only the text you type, no names or tags.";
        c.whisperPromptNormal = Trim(sConfig.GetStringDefault("AzerothVoices.WhisperPrompt.Normal", ""));
        if (c.whisperPromptNormal.empty())
            c.whisperPromptNormal = defaultWhisperPrompt;
        for (std::string const& name : Split(sConfig.GetStringDefault("AzerothVoices.RoleplayBots", ""), ','))
            if (!Trim(name).empty())
                c.roleplayBots.insert(Lower(Trim(name)));

        std::string const defaultRoleplayPrompt =
            "You are a character living in the fantasy world of Azeroth. Speak naturally and in-character. "
            "Rules: 1. IMMERSIVE RP: Speak strictly in-world with lived experience. Never mention real life, "
            "computers, gaming, AI, or meta concepts. 2. NATURAL DIALOGUE: Keep speech concise, grounded, and "
            "believable; never narrate actions or stage directions. 3. IN-WORLD REALITY: Treat danger, zones, quests, "
            "and factions as authentic everyday life. 4. FORMAT: Return only spoken words. No names, quotes, or dialogue tags.";
        std::string const defaultNormalPrompt =
            "You are a real human playing an online game. "
            "Rules: 1. NO ROLEPLAY: No fantasy talk, in-character acting, or abstract themes. 2. NO POETICS: No poetic, "
            "flowery, or theatrical phrasing. 3. CASUAL GAMER: Short, natural, grounded chat like an ordinary person playing; "
            "do not over-mention the game. 4. FORMAT: Return only the spoken text. No names or dialogue tags.";
        c.globalPromptRoleplay = Trim(sConfig.GetStringDefault(
            "AzerothVoices.GlobalPrompt.Roleplay", defaultRoleplayPrompt.c_str()));
        c.globalPromptNormal = Trim(sConfig.GetStringDefault(
            "AzerothVoices.GlobalPrompt.Normal", defaultNormalPrompt.c_str()));
        if (c.globalPromptRoleplay.empty())
            c.globalPromptRoleplay = defaultRoleplayPrompt;
        if (c.globalPromptNormal.empty())
            c.globalPromptNormal = defaultNormalPrompt;
        c.globalPrompt = c.globalMode == GlobalMode::Normal
            ? c.globalPromptNormal : c.globalPromptRoleplay;

        c.prePrompt = Trim(sConfig.GetStringDefault("AiPlayerbot.LLMPrePrompt",
            "You are <bot name>, a level <bot level> <bot race> <bot class> in <bot subzone>, <bot zone>. "
            "<bot personality block>"));
        c.prompt = Trim(sConfig.GetStringDefault("AiPlayerbot.LLMPrompt", "<sender name>: <initial message>"));
        c.postPrompt = Trim(sConfig.GetStringDefault("AiPlayerbot.LLMPostPrompt", ""));
        c.rpgPrompt = Trim(sConfig.GetStringDefault("AiPlayerbot.LLMRpgPrompt",
            "You are <bot name>, an NPC in <bot subzone>, <bot zone>. Reply briefly in character."));
        c.contextLength = Positive("AiPlayerbot.LLMContextLength", 4096);
        c.globalContext = sConfig.GetBoolDefault("AiPlayerbot.LLMGlobalContext", false);
        c.parserMode = Trim(sConfig.GetStringDefault("AzerothVoices.ParserMode", "ProviderJson"));
        c.responseStartPattern = sConfig.GetStringDefault("AiPlayerbot.LLMResponseStartPattern", R"(("content":\s*"))");
        c.responseEndPattern = sConfig.GetStringDefault("AiPlayerbot.LLMResponseEndPattern", R"(("|\b(?!<sender name>\b)(\w+):))");
        c.responseDeletePattern = sConfig.GetStringDefault("AiPlayerbot.LLMResponseDeletePattern", R"((\\n|<sender name>:|\\[^ ]+))");
        c.responseSplitPattern = sConfig.GetStringDefault("AiPlayerbot.LLMResponseSplitPattern", "");
        c.blockedChannels = Split(sConfig.GetStringDefault("AiPlayerbot.LLMBlockedReplyChannels", ""), ',');

        c.personalityEnabled = Bounded("AzerothVoices.Personality.Enable", 1, 0, 1) != 0;
        c.personalityBackgroundMode = Bounded("AzerothVoices.Personality.BackgroundMode", 1, 0, 1);
        c.personalityGenerateBackground = Bounded(
            "AzerothVoices.Personality.GenerateBackground", 1, 0, 1) != 0;
        c.personalityGenerateTone = Bounded("AzerothVoices.Personality.GenerateTone", 1, 0, 1) != 0;
        c.personalityGenerateOnDemand = Bounded(
            "AzerothVoices.Personality.GenerateOnDemand", 1, 0, 1) != 0;
        c.personalityUseInRandom = Bounded(
            "AzerothVoices.Personality.UseInRandom", 1, 0, 1) != 0;
        c.personalityUseInEvents = Bounded(
            "AzerothVoices.Personality.UseInEvents", 1, 0, 1) != 0;
        c.personalityGenerationRetrySeconds = Bounded(
            "AzerothVoices.Personality.GenerationRetrySeconds", 300, 10, 86400);
        c.personalityBackstorySentences = Clamped(
            "AzerothVoices.Personality.BackstorySentences", 3, 0, 10);
        c.personalityMaxTokens = Clamped(
            "AzerothVoices.Personality.MaxTokens", 120, 0, 2048);
        c.personalityMaxBackgroundCharacters = Clamped(
            "AzerothVoices.Personality.MaxBackgroundChars", 600, 0, 65535);
        c.personalityMaxPromptCharacters = Clamped(
            "AzerothVoices.Personality.MaxPromptChars", 900, 0, 2000);

        std::string const defaultPersonalityRoleplayPrompt =
            "Write a simple, compact Vanilla/Turtle WoW backstory with plain facts only. State birthplace, straightforward occupation, and upbringing. Strictly do NOT use poetic, flowery, or dramatic language. Keep it compact with minimal details, and avoid tragic clichés. Return only backstory text.";

        std::string const defaultPersonalityNormalPrompt =
            "Write a simple, compact real-world background with plain facts only: everyday job, hometown, and simple routine. Strictly do NOT use poetic, flowery, or dramatic language. Keep it compact with minimal details. Never mention WoW, gaming, or avatars. Return only backstory text.";

        c.personalityPromptRoleplay = Trim(sConfig.GetStringDefault(
            "AzerothVoices.Personality.Prompt.Roleplay", defaultPersonalityRoleplayPrompt.c_str()));
        c.personalityPromptNormal = Trim(sConfig.GetStringDefault(
            "AzerothVoices.Personality.Prompt.Normal", defaultPersonalityNormalPrompt.c_str()));
        if (c.personalityPromptRoleplay.empty())
            c.personalityPromptRoleplay = defaultPersonalityRoleplayPrompt;
        if (c.personalityPromptNormal.empty())
            c.personalityPromptNormal = defaultPersonalityNormalPrompt;

        std::string const defaultPersonalityTraitsPrompt =
            "traits must be an array of exactly 3 distinct concise descriptors chosen freely so their combination feels "
            "specific, varied, and internally coherent. Avoid repetitive clichés like 'strategic', 'thoughtful', 'introverted', "
            "or 'mischievous'. Draw from a wide spectrum of quirks, flaws, temperaments, and social styles (such as toxic, "
            "elitist, troll, sarcastic, salty, memelord, shitposter, conspiracy theorist, hot-headed, boastful, deadpan, blunt, or reckless). "
            "Do not use a fixed checklist, and do not merely restate race or class.";

        std::string const defaultPersonalityTonePrompt =
            "tone must be a concise speaking-style description derived from the traits. Avoid clichés like 'passion for storytelling' "
            "or 'thoughtful and articulate'. Focus on concrete vocal habits (e.g. blunt and dry, energetic fast-talker, deadpan sarcasm, "
            "gruff veteran brevity, cheerful banter, or hesitant caution).";

        c.personalityPromptTraits = Trim(sConfig.GetStringDefault(
            "AzerothVoices.Personality.Prompt.Traits", defaultPersonalityTraitsPrompt.c_str()));
        c.personalityPromptTone = Trim(sConfig.GetStringDefault(
            "AzerothVoices.Personality.Prompt.Tone", defaultPersonalityTonePrompt.c_str()));
        if (c.personalityPromptTraits.empty())
            c.personalityPromptTraits = defaultPersonalityTraitsPrompt;
        if (c.personalityPromptTone.empty())
            c.personalityPromptTone = defaultPersonalityTonePrompt;
        c.personalitySuppressBackstoryInAmbient = Bounded(
            "AzerothVoices.Personality.Backstory.SuppressInAmbientAndEvents", 1, 0, 1) != 0;
        c.personalityBackstoryAllowInWhisper = Bounded(
            "AzerothVoices.Personality.Backstory.AllowInWhisper", 1, 0, 1) != 0;
        c.personalityBackstoryAllowInSay = Bounded(
            "AzerothVoices.Personality.Backstory.AllowInSay", 1, 0, 1) != 0;
        c.personalityBackstoryAllowInParty = Bounded(
            "AzerothVoices.Personality.Backstory.AllowInParty", 0, 0, 1) != 0;
        c.personalityBackstoryAllowInGuild = Bounded(
            "AzerothVoices.Personality.Backstory.AllowInGuild", 0, 0, 1) != 0;
        c.personalityBackstoryAllowInWorld = Bounded(
            "AzerothVoices.Personality.Backstory.AllowInWorld", 0, 0, 1) != 0;

        c.sentimentEnabled = Bounded("AzerothVoices.Sentiment.Enable", 0, 0, 1) != 0;
        c.sentimentUseInRandom = Bounded(
            "AzerothVoices.Sentiment.UseInRandom", 0, 0, 1) != 0;
        c.sentimentUseInEvents = Bounded(
            "AzerothVoices.Sentiment.UseInEvents", 0, 0, 1) != 0;
        c.sentimentConversationMaximumDelta = Bounded(
            "AzerothVoices.Sentiment.ConversationMaximumDelta", 2, 0, 2);
        c.sentimentInactivityGraceDays = Bounded(
            "AzerothVoices.Sentiment.InactivityGraceDays", 7, 0, 365);
        c.sentimentPositiveDecayPerDay = Bounded(
            "AzerothVoices.Sentiment.PositiveDecayPerDay", 1, 0, 100);
        c.sentimentNegativeDecayPerDay = Bounded(
            "AzerothVoices.Sentiment.NegativeDecayPerDay", 2, 0, 100);
        c.sentimentCacheMaximumEntries = Bounded(
            "AzerothVoices.Sentiment.CacheMaximumEntries", 4096, 1, 100000);
        c.sentimentPendingWriteMaximum = Bounded(
            "AzerothVoices.Sentiment.PendingWriteMaximum", 1024, 1, 100000);
        c.sentimentDatabaseFlushSeconds = Bounded(
            "AzerothVoices.Sentiment.DatabaseFlushSeconds", 5, 1, 3600);
        uint32 const sentimentDefaultFlushBatchSize = std::min<uint32>(50, c.sentimentPendingWriteMaximum);
        c.sentimentDatabaseFlushBatchSize = Bounded(
            "AzerothVoices.Sentiment.DatabaseFlushBatchSize", sentimentDefaultFlushBatchSize, 1,
            c.sentimentPendingWriteMaximum);

        c.whisperReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.Whisper", true);
        c.sayReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.Say", true);
        c.yellReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.Yell", true);
        c.partyReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.Party", true);
        c.raidReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.Raid", true);
        c.guildReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.Guild", true);
        c.officerReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.Officer", false);
        c.worldReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.World", true);
        c.customChannelReplies = sConfig.GetBoolDefault("AzerothVoices.Replies.CustomChannels", false);
        c.npcReplies = sConfig.GetBoolDefault("AzerothVoices.NPC.Enable", true);
        c.disableRepliesInCombat = sConfig.GetBoolDefault("AzerothVoices.DisableRepliesInCombat", false);
        c.maxResponders = Positive("AzerothVoices.MaxResponders", 2, 1);
        c.maxResponders.falloffEnabled = Bounded(
            "AzerothVoices.ResponderFalloff.Enable", 1, 0, 1) != 0;
        c.maxResponders.secondChance = Percent("AzerothVoices.ResponderFalloff.SecondChance", 50);
        c.maxResponders.chanceDelta = Percent("AzerothVoices.ResponderFalloff.Delta", 20);
        c.sayDistance = std::max(1.0f, sConfig.GetFloatDefault("AzerothVoices.SayDistance", 25.0f));
        c.yellDistance = std::max(c.sayDistance, sConfig.GetFloatDefault("AzerothVoices.YellDistance", 100.0f));
        c.npcDistance = std::max(1.0f, sConfig.GetFloatDefault("AzerothVoices.NPC.Distance", 25.0f));
        c.npcAllowedTypes = UnsignedSet("AzerothVoices.NPC.AllowedTypes", "2,3,4,5,6,7,9", 11);
        c.npcAllowNeutralAndHostile = sConfig.GetBoolDefault(
            "AzerothVoices.NPC.AllowNeutralAndHostile", true);
        c.npcFriendlyReplyChance = Percent("AzerothVoices.NPC.ReplyChance.Friendly", 100);
        c.npcNeutralReplyChance = Percent("AzerothVoices.NPC.ReplyChance.Neutral", 50);
        c.npcHostileReplyChance = Percent("AzerothVoices.NPC.ReplyChance.Hostile", 25);
        c.npcCombatStartEnabled = sConfig.GetBoolDefault("AzerothVoices.NPC.CombatStart.Enable", true);
        c.npcCombatStartChance = Percent("AzerothVoices.NPC.CombatStart.Chance", 30);
        c.npcCombatStartCooldownSeconds = Positive("AzerothVoices.NPC.CombatStart.CooldownSeconds", 60);
        c.targetedNpcBotCommentsEnabled = sConfig.GetBoolDefault(
            "AzerothVoices.NPC.TargetedConversation.BotComments.Enable", true);
        c.targetedNpcBotCommentChance = Percent(
            "AzerothVoices.NPC.TargetedConversation.BotCommentChance", 15);
        c.targetedNpcMaxBotComments = Bounded(
            "AzerothVoices.NPC.TargetedConversation.MaxBotComments", 1, 0, 10);
        c.npcMentionSuppressesDirectBotReply = sConfig.GetBoolDefault(
            "AzerothVoices.NPC.MentionSuppressesDirectBotReply", true);
        c.npcMentionBotDirectReplyChance = Percent(
            "AzerothVoices.NPC.MentionBotDirectReplyChance", 0);
        c.npcReplyObserverEnabled = sConfig.GetBoolDefault(
            "AzerothVoices.NPC.ReplyObserver.Enable", true);
        c.npcReplyObserverChance = Percent(
            "AzerothVoices.NPC.ReplyObserver.Chance", 25);
        c.npcReplyObserverCooldownSeconds = Positive(
            "AzerothVoices.NPC.ReplyObserver.CooldownSeconds", 30);
        c.targetedBotObserverEnabled = sConfig.GetBoolDefault(
            "AzerothVoices.TargetedBot.Observer.Enable", true);
        c.targetedBotCommentOnPlayerChance = Percent(
            "AzerothVoices.TargetedBot.CommentOnPlayerChance", 70);
        c.targetedBotCommentOnReplyChance = Percent(
            "AzerothVoices.TargetedBot.CommentOnReplyChance", 30);
        c.targetedBotObserverCooldownSeconds = Positive(
            "AzerothVoices.TargetedBot.ObserverCooldownSeconds", 30);
        c.exclusiveNameMentionResponder = Bounded(
            "AzerothVoices.NameMention.ExclusiveResponder", 1, 0, 1) != 0;
        c.candidateScoreDirectTarget = Bounded("AzerothVoices.CandidateScore.DirectTarget",
            Bounded("AzerothVoices.CandidateScore.Targeted", 100, 0, 200), 0, 200);
        c.candidateScoreNameMention = Bounded("AzerothVoices.CandidateScore.NameMention", 80, 0, 100);
        c.candidateScoreUntargeted = Bounded("AzerothVoices.CandidateScore.Untargeted", 25, 0, 100);
        c.targetActiveSuppressionEnabled = sConfig.GetBoolDefault(
            "AzerothVoices.PlayerReplyChance.TargetActive.Enable", true);
        c.targetActiveChance = Percent(
            "AzerothVoices.PlayerReplyChance.TargetActive.Chance", 60);
        c.directAddressChance = Percent("AzerothVoices.Chance.DirectAddress", 100);
        c.nameMentionChance = Percent("AzerothVoices.Chance.NameMention", 70);
        c.overhearChance = Percent("AzerothVoices.Chance.Overhear", 8);
        c.sayConversationReplyWindowSeconds = Bounded(
            "AzerothVoices.Say.ConversationReplyWindowSeconds", 30, 5, 300);
        c.sayConversationMaxTurns = Bounded(
            "AzerothVoices.Say.ConversationMaxTurns", 5, 1, 20);
        c.partySpeakerRotationPenalty = Percent(
            "AzerothVoices.Party.SpeakerRotationPenalty", 60);
        c.playerReplyChanceSay = Percent("AzerothVoices.PlayerReplyChance.Say", 90);
        c.botReplyChanceSay = Percent("AzerothVoices.BotReplyChance.Say", 10);
        c.playerReplyChanceChannel = Percent("AzerothVoices.PlayerReplyChance.Channel", 60);
        c.botReplyChanceChannel = Percent("AzerothVoices.BotReplyChance.Channel", 3);
        c.botReplyChanceChannelEarlyOut = Bounded("AzerothVoices.BotReplyChance.ChannelEarlyOut", 1, 0, 1) != 0;
        c.playerReplyChanceParty = Percent("AzerothVoices.PlayerReplyChance.Party", 90);
        c.botReplyChanceParty = Percent("AzerothVoices.BotReplyChance.Party", 5);
        c.playerReplyChanceGuild = Percent("AzerothVoices.PlayerReplyChance.Guild", 70);
        c.botReplyChanceGuild = Percent("AzerothVoices.BotReplyChance.Guild", 5);
        c.botToBotChatChance = Percent("AiPlayerbot.LLMBotToBotChatChance", 10);
        c.rpgAiChatChance = Percent("AiPlayerbot.LLMRpgAIChatChance", 30);
        c.worldChannelName = Trim(sConfig.GetStringDefault("AzerothVoices.WorldChannelName", "World"));
        c.commandBlacklist = Split(sConfig.GetStringDefault("AzerothVoices.CommandBlacklist",
            ".,!,/,#,$,autogear,talents,summon,release,revive,attack,follow,stay,cast,quest,trainer,teleport,addon,DBM,Recount,Questie"), ',');
        c.commandIgnoreList = Split(sConfig.GetStringDefault("AzerothVoices.CommandIgnoreList", ""), ',');
        if (!c.commandIgnoreList.empty())
            c.commandBlacklist.insert(c.commandBlacklist.end(), c.commandIgnoreList.begin(), c.commandIgnoreList.end());

        c.proximityEnabled = sConfig.GetBoolDefault("AzerothVoices.Proximity.Enable", true);
        c.proximityPacingEnabled = sConfig.GetBoolDefault("AzerothVoices.Proximity.Pacing.Enable", true);
        c.proximityPlayerDistance = std::max(1.0f, sConfig.GetFloatDefault("AzerothVoices.Proximity.PlayerDistance", 25.0f));
        c.proximityInterNpcDistance = std::max(1.0f, sConfig.GetFloatDefault("AzerothVoices.Proximity.InterNpcDistance", 25.0f));
        c.proximityReplyDelayMinSeconds = Bounded("AzerothVoices.Proximity.Pacing.ReplyDelayMinSeconds", 4, 1, 120);
        c.proximityReplyDelayMaxSeconds = Bounded("AzerothVoices.Proximity.Pacing.ReplyDelayMaxSeconds", 9, c.proximityReplyDelayMinSeconds, 120);
        c.proximityMinimumGapSeconds = Bounded("AzerothVoices.Proximity.Pacing.MinimumGapSeconds", 45, 0, 86400);
        c.proximityPauseDuringPlayerChatSeconds = Bounded("AzerothVoices.Proximity.Pacing.PauseDuringPlayerChatSeconds", 45, 0, 3600);
        c.proximityOutdoorScanSeconds = Positive("AzerothVoices.Proximity.ScanSecondsOutdoor",
            Positive("AzerothVoices.Proximity.OutdoorScanSeconds", 30, 5), 5);
        c.proximityInstanceScanSeconds = Positive("AzerothVoices.Proximity.ScanSecondsInstance",
            Positive("AzerothVoices.Proximity.InstanceScanSeconds", 30, 2), 2);
        c.proximityOutdoorChance = Percent("AzerothVoices.Proximity.OutdoorChance", 15);
        c.proximityInstanceChance = Percent("AzerothVoices.Proximity.InstanceChance", 100);
        c.proximityConversationChance = Percent("AzerothVoices.Proximity.ConversationChance", 50);
        c.proximityMinimumSpeakers = Bounded("AzerothVoices.Proximity.MinimumSpeakers", 2, 1, 10);
        c.proximityMaximumSpeakers = Bounded("AzerothVoices.Proximity.MaximumSpeakers", 2, 1, 10);
        c.proximityMaximumLines = Bounded("AzerothVoices.Proximity.MaximumLines", 4, 1, 10);
        c.proximityTurnGapSeconds = Bounded("AzerothVoices.Proximity.TurnGapSeconds", 6, 1, 60);
        c.proximityReplyWindowSeconds = Bounded("AzerothVoices.Proximity.ReplyWindowSeconds", 30, 5, 300);
        c.proximityMaximumReplyTurns = Bounded("AzerothVoices.Proximity.MaximumReplyTurns", 5, 1, 20);
        c.proximityEntityCooldownSeconds = Positive("AzerothVoices.Proximity.EntityCooldownSeconds", 300);
        c.proximityZoneFatigueScenes = Bounded("AzerothVoices.Proximity.ZoneFatigueScenes", 3, 1, 20);
        c.proximityZoneFatigueDecayPercent = Percent("AzerothVoices.Proximity.ZoneFatigueDecayPercent", 20);
        c.proximityIncludeInstances = sConfig.GetBoolDefault("AzerothVoices.Proximity.IncludeInstances", true);
        c.proximitySpeakerAllowEntries = UnsignedSet("AzerothVoices.Proximity.Speaker.AllowEntries", "");
        c.proximitySpeakerDenyEntries = UnsignedSet("AzerothVoices.Proximity.Speaker.DenyEntries", "");
        c.proximitySpeakerNonHumanoidAllowEntries = UnsignedSet("AzerothVoices.Proximity.Speaker.AllowNonHumanoidEntries", "");
        c.proximityExcludeGuardsAndServices = sConfig.GetBoolDefault("AzerothVoices.Proximity.ExcludeGuardsAndServices", false);

        c.npcRandomEnabled = sConfig.GetBoolDefault("AzerothVoices.NPC.Random.Enable", true);
        c.npcRandomMinimumIntervalSeconds = Positive("AzerothVoices.NPC.Random.MinimumIntervalSeconds", 300, 10);
        c.npcRandomMaximumIntervalSeconds = Positive("AzerothVoices.NPC.Random.MaximumIntervalSeconds", 600, c.npcRandomMinimumIntervalSeconds);
        c.npcRandomChance = Percent("AzerothVoices.NPC.Random.Chance", 25);
        c.npcRandomDistance = std::max(1.0f, sConfig.GetFloatDefault("AzerothVoices.NPC.Random.Distance", 25.0f));
        c.npcRandomEntityCooldownSeconds = Positive("AzerothVoices.NPC.Random.EntityCooldownSeconds", 900, 0);
        c.npcRandomExcludeGuardsAndServices = sConfig.GetBoolDefault("AzerothVoices.NPC.Random.ExcludeGuardsAndServices", false);
        c.npcRandomCategoryWeights = ParseCategoryWeights(sConfig.GetStringDefault(
            "AzerothVoices.NPC.Random.CategoryWeights", "player_inquiry:35,rumors:25,dailylife:20,zonelore:10,humor:10"));
        c.npcRandomPlayerInquiries = Split(sConfig.GetStringDefault("AzerothVoices.NPC.Random.PlayerInquiries",
            "Ask where the traveler is headed.|Notice their armor or weapon.|Ask what brings them here.|"
            "Give a quick word of warning.|Ask how the roads are."), '|');
        c.npcRandomRumors = Split(sConfig.GetStringDefault("AzerothVoices.NPC.Random.Rumors",
            "Share a short rumor about the zone.|Warn of recent troubles nearby.|"
            "Mention strange sightings.|Whisper a local secret."), '|');
        c.npcRandomDailyLife = Split(sConfig.GetStringDefault("AzerothVoices.NPC.Random.DailyLife",
            "Complain about daily chores or patrol.|Comment on the weather or time.|"
            "Sigh about long hours.|Mention needing a stiff drink."), '|');
        c.npcRandomZoneLore = Split(sConfig.GetStringDefault("AzerothVoices.NPC.Random.ZoneLore",
            "Mention local history or ruins.|Comment on the danger of this region.|"
            "Speak of ancient conflicts here."), '|');
        c.npcRandomHumor = Split(sConfig.GetStringDefault("AzerothVoices.NPC.Random.Humor",
            "Make a dry observation about adventurers.|Make a short, lighthearted joke.|"
            "Mutter an ironic remark."), '|');

        c.bossDialogueEnabled = sConfig.GetBoolDefault("AzerothVoices.BossDialogue.Enable", true);
        c.bossDialogueScanSeconds = Bounded("AzerothVoices.BossDialogue.ScanSeconds", 2, 1, 60);
        c.bossDialogueMaximumDistance = std::max(1.0f, sConfig.GetFloatDefault("AzerothVoices.BossDialogue.MaximumDistance", 80.0f));
        c.bossDialogueAggroMargin = std::max(0.0f, sConfig.GetFloatDefault("AzerothVoices.BossDialogue.AggroMargin", 5.0f));
        c.bossDialogueInitialDelayMinimumSeconds = Bounded("AzerothVoices.BossDialogue.InitialDelayMinimumSeconds", 2, 0, 60);
        c.bossDialogueInitialDelayMaximumSeconds = Bounded("AzerothVoices.BossDialogue.InitialDelayMaximumSeconds", 6, 0, 60);
        c.bossDialogueRepeatDelayMinimumSeconds = Bounded("AzerothVoices.BossDialogue.RepeatDelayMinimumSeconds", 20, 5, 3600);
        c.bossDialogueRepeatDelayMaximumSeconds = Bounded("AzerothVoices.BossDialogue.RepeatDelayMaximumSeconds", 60, 5, 3600);
        c.bossDialogueRepeatChance = Percent("AzerothVoices.BossDialogue.RepeatChance", 80);
        c.bossDialogueRepeatChanceFloor = Percent("AzerothVoices.BossDialogue.RepeatChanceFloor", 10);
        c.bossDialogueRepeatChanceDecayPercent = Percent("AzerothVoices.BossDialogue.RepeatChanceDecayPercent", 50);
        c.bossDialoguePresenceResetSeconds = Bounded("AzerothVoices.BossDialogue.PresenceResetSeconds", 90, 5, 86400);
        c.bossDialogueDirectedReplyCooldownSeconds = Positive("AzerothVoices.BossDialogue.DirectedReplyCooldownSeconds", 15);
        c.bossDialogueMinimumWords = Bounded("AzerothVoices.BossDialogue.MinimumWords", 5, 1, 20);
        c.bossDialogueMaximumWords = Bounded("AzerothVoices.BossDialogue.MaximumWords", 22, 1, 100);
        c.bossDialogueMaximumCharacters = Bounded("AzerothVoices.BossDialogue.MaximumCharacters", 180, 1, 500);
        c.bossDialogueAllowEntries = UnsignedSet("AzerothVoices.BossDialogue.AllowEntries", "");
        c.bossDialogueDenyEntries = UnsignedSet("AzerothVoices.BossDialogue.DenyEntries", "");

        c.groupChatterEnabled = sConfig.GetBoolDefault("AzerothVoices.GroupChatter.Enable", true);
        c.groupPacingEnabled = sConfig.GetBoolDefault("AzerothVoices.GroupChatter.Pacing.Enable", true);
        c.groupChatMinimumGapSeconds = Bounded("AzerothVoices.GroupChatter.Pacing.MinimumGapSeconds", 30, 0, 86400);
        c.groupReplyDelayMinSeconds = Bounded("AzerothVoices.GroupChatter.Pacing.ReplyDelayMinSeconds", 4, 1, 120);
        c.groupReplyDelayMaxSeconds = Bounded("AzerothVoices.GroupChatter.Pacing.ReplyDelayMaxSeconds", 8, c.groupReplyDelayMinSeconds, 120);
        c.groupBotSpeakerCooldownSeconds = Bounded("AzerothVoices.GroupChatter.Pacing.BotSpeakerCooldownSeconds", 60, 0, 86400);
        c.groupPauseDuringPlayerChatSeconds = Bounded("AzerothVoices.GroupChatter.Pacing.PauseDuringPlayerChatSeconds", 30, 0, 3600);
        c.raidChatterEnabled = sConfig.GetBoolDefault("AzerothVoices.RaidChatter.Enable", true);
        c.groupChatterScanSeconds = Positive("AzerothVoices.GroupChatter.ScanSeconds", 180, 5);
        c.groupCategoryWeights = ParseCategoryWeights(sConfig.GetStringDefault(
            "AzerothVoices.GroupChatter.CategoryWeights", "entertainment:25,toxic:15,reallife:20,tactical:20,lore:10,questions:10"));
        c.groupConversationChance = Percent("AzerothVoices.GroupChatter.ConversationChance", 40);
        c.groupConversationMaximumLines = Bounded("AzerothVoices.GroupChatter.ConversationMaximumLines", 4, 1, 10);
        c.groupConversationMaximumParticipants = Bounded("AzerothVoices.GroupChatter.ConversationMaximumParticipants", 2, 1, 10);
        c.groupConversationMaximumReplyTurns = Bounded("AzerothVoices.GroupChatter.ConversationMaximumReplyTurns", 2, 1, 10);
        c.groupConversationTurnGapSeconds = Bounded("AzerothVoices.GroupChatter.ConversationTurnGapSeconds", 8, 1, 60);
        c.groupConversationReplyWindowSeconds = Bounded("AzerothVoices.GroupChatter.ConversationReplyWindowSeconds", 30, 5, 300);
        c.groupDungeonEntryChance = Percent("AzerothVoices.GroupChatter.DungeonEntryChance", 60);
        c.groupDungeonEntryCooldownSeconds = Positive("AzerothVoices.GroupChatter.DungeonEntryCooldownSeconds", 300);
        c.groupBossPullChance = Percent("AzerothVoices.GroupChatter.BossPullChance", 50);
        c.groupBossPullCooldownSeconds = Positive("AzerothVoices.GroupChatter.BossPullCooldownSeconds", 300);
        c.groupBossKillChance = Percent("AzerothVoices.GroupChatter.BossKillChance", 80);
        c.groupBossKillCooldownSeconds = Positive("AzerothVoices.GroupChatter.BossKillCooldownSeconds", 300);
        c.groupWipeChance = Percent("AzerothVoices.GroupChatter.WipeChance", 80);
        c.groupWipeCooldownSeconds = Positive("AzerothVoices.GroupChatter.WipeCooldownSeconds", 300);
        c.groupCorpseRunChance = Percent("AzerothVoices.GroupChatter.CorpseRunChance", 40);
        c.groupCorpseRunCooldownSeconds = Positive("AzerothVoices.GroupChatter.CorpseRunCooldownSeconds", 300);
        c.groupResurrectChance = Percent("AzerothVoices.GroupChatter.ResurrectChance", 50);
        c.groupResurrectCooldownSeconds = Positive("AzerothVoices.GroupChatter.ResurrectCooldownSeconds", 120);
        c.groupDeathChance = Percent("AzerothVoices.GroupChatter.DeathChance", 25);
        c.groupDeathCooldownSeconds = Positive("AzerothVoices.GroupChatter.DeathCooldownSeconds", 60);
        c.groupKillChance = Percent("AzerothVoices.GroupChatter.KillChance", 2);
        c.groupKillCooldownSeconds = Positive("AzerothVoices.GroupChatter.KillCooldownSeconds", 600);
        c.groupLootUncommonChance = Percent("AzerothVoices.GroupChatter.LootChanceGreen", 0);
        c.groupLootRareChance = Percent("AzerothVoices.GroupChatter.LootChanceBlue", 10);
        c.groupLootEpicChance = Percent("AzerothVoices.GroupChatter.LootChancePurple", 30);
        c.groupLootLegendaryChance = Percent("AzerothVoices.GroupChatter.LootChanceOrange", 100);
        c.groupLootCooldownSeconds = Positive("AzerothVoices.GroupChatter.LootCooldownSeconds", 120);
        c.groupQuestAcceptChance = Percent("AzerothVoices.GroupChatter.QuestAcceptChance", 25);
        c.groupQuestObjectiveChance = Percent("AzerothVoices.GroupChatter.QuestObjectiveChance", 5);
        c.groupQuestObjectiveDebounceSeconds = Positive("AzerothVoices.GroupChatter.QuestObjectiveDebounceSeconds", 300);
        c.groupQuestCompleteChance = Percent("AzerothVoices.GroupChatter.QuestCompleteChance", 25);
        c.groupQuestCooldownSeconds = Positive("AzerothVoices.GroupChatter.QuestCooldownSeconds", 300);
        c.groupSpellCastChance = Percent("AzerothVoices.GroupChatter.SpellCastChance", 1);
        c.groupSpellCastCooldownSeconds = Positive("AzerothVoices.GroupChatter.SpellCastCooldownSeconds", 600);
        c.groupLowHealthChance = Percent("AzerothVoices.GroupChatter.LowHealthChance", 40);
        c.groupLowHealthThresholdPercent = Bounded("AzerothVoices.GroupChatter.LowHealthThresholdPercent", 35, 1, 99);
        c.groupLowHealthCooldownSeconds = Positive("AzerothVoices.GroupChatter.LowHealthCooldownSeconds", 300);
        c.groupLowManaChance = Percent("AzerothVoices.GroupChatter.LowManaChance", 30);
        c.groupLowManaThresholdPercent = Bounded("AzerothVoices.GroupChatter.LowManaThresholdPercent", 20, 1, 99);
        c.groupLowManaCooldownSeconds = Positive("AzerothVoices.GroupChatter.LowManaCooldownSeconds", 300);
        c.groupNearbyObjectChance = Percent("AzerothVoices.GroupChatter.NearbyObjectChance", 3);
        c.groupNearbyObjectScanSeconds = Positive("AzerothVoices.GroupChatter.NearbyObjectScanSeconds", 180, 5);
        c.groupNearbyObjectCooldownSeconds = Positive("AzerothVoices.GroupChatter.NearbyObjectCooldownSeconds", 600);
        c.groupBotQuestionChance = Percent("AzerothVoices.GroupChatter.BotQuestionChance", 1);
        c.groupBotQuestionScanSeconds = Positive("AzerothVoices.GroupChatter.BotQuestionScanSeconds", 300, 5);
        c.groupBotQuestionCooldownSeconds = Positive("AzerothVoices.GroupChatter.BotQuestionCooldownSeconds", 600);
        c.groupPlayerFollowupChance = Percent("AzerothVoices.GroupChatter.PlayerFollowupChance", 10);
        c.groupPlayerFollowupCooldownSeconds = Positive("AzerothVoices.GroupChatter.PlayerFollowupCooldownSeconds", 120);
        c.groupZoneChangeChance = Percent("AzerothVoices.GroupChatter.ZoneChangeChance", 15);
        c.groupZoneChangeCooldownSeconds = Positive("AzerothVoices.GroupChatter.ZoneChangeCooldownSeconds", 300);
        c.groupIdleChance = Percent("AzerothVoices.GroupChatter.IdleChance", 2);
        c.groupIdleCooldownSeconds = Positive("AzerothVoices.GroupChatter.IdleCooldownSeconds", 600);
        c.raidBattleCryChance = Percent("AzerothVoices.RaidChatter.BattleCryChance", 40);
        c.raidBattleCryCooldownSeconds = Positive("AzerothVoices.RaidChatter.BattleCryCooldownSeconds", 300);
        c.raidMoraleChance = Percent("AzerothVoices.RaidChatter.MoraleChance", 15);
        c.raidMoraleScanSeconds = Positive("AzerothVoices.RaidChatter.MoraleScanSeconds", 120, 5);
        c.raidMoraleCooldownSeconds = Positive("AzerothVoices.RaidChatter.MoraleCooldownSeconds", 300);
        c.raidIdleChance = Percent("AzerothVoices.RaidChatter.IdleChance", 10);
        c.raidIdleScanSeconds = Positive("AzerothVoices.RaidChatter.IdleScanSeconds", 60, 5);
        c.raidIdleCooldownSeconds = Positive("AzerothVoices.RaidChatter.IdleCooldownSeconds", 180);

        // Party delivery gate (PartyGate)
        c.partyGateEnabled = sConfig.GetBoolDefault("AzerothVoices.PartyGate.Enable", true);
        c.partyGateFillerMinGapSeconds = Positive("AzerothVoices.PartyGate.FillerMinGapSeconds", 45, 0);
        c.partyGateContextualMinGapSeconds = Positive("AzerothVoices.PartyGate.ContextualMinGapSeconds", 25, 0);
        c.partyGateResponsiveMinGapSeconds = Positive("AzerothVoices.PartyGate.ResponsiveMinGapSeconds", 4, 0);
        c.partyGateUrgentMinGapSeconds = Positive("AzerothVoices.PartyGate.UrgentMinGapSeconds", 0, 0);
        c.partyGatePreLLMDeferThresholdSeconds = Positive("AzerothVoices.PartyGate.PreLLMDeferThresholdSeconds", 4, 0);
        c.partyGateMaxFillerDelaySeconds = Bounded("AzerothVoices.PartyGate.MaxFillerDelaySeconds", 45, 1, 600);
        c.partyGateDebugLog = sConfig.GetBoolDefault("AzerothVoices.PartyGate.DebugLog", false);

        c.guildChatterEnabled = sConfig.GetBoolDefault("AzerothVoices.GuildChatter.Enable", true);
        c.guildPacingEnabled = sConfig.GetBoolDefault("AzerothVoices.GuildChatter.Pacing.Enable", true);
        c.guildChatMinimumGapSeconds = Bounded("AzerothVoices.GuildChatter.Pacing.MinimumGapSeconds", 60, 0, 86400);
        c.guildReplyDelayMinSeconds = Bounded("AzerothVoices.GuildChatter.Pacing.ReplyDelayMinSeconds", 4, 1, 120);
        c.guildReplyDelayMaxSeconds = Bounded("AzerothVoices.GuildChatter.Pacing.ReplyDelayMaxSeconds", 10, c.guildReplyDelayMinSeconds, 120);
        c.guildBotSpeakerCooldownSeconds = Bounded("AzerothVoices.GuildChatter.Pacing.BotSpeakerCooldownSeconds", 90, 0, 86400);
        c.guildPauseDuringPlayerChatSeconds = Bounded("AzerothVoices.GuildChatter.Pacing.PauseDuringPlayerChatSeconds", 60, 0, 3600);
        c.guildChatterScanSeconds = Positive("AzerothVoices.GuildChatter.ScanSeconds", 60, 5);
        c.guildAmbientChance = Percent("AzerothVoices.GuildChatter.AmbientChance", 5);
        c.guildAmbientCooldownSeconds = Positive("AzerothVoices.GuildChatter.AmbientCooldownSeconds", 900);
        c.guildConversationChance = Percent("AzerothVoices.GuildChatter.ConversationChance", 60);
        c.guildMaximumLines = Bounded("AzerothVoices.GuildChatter.MaximumLines", 4, 1, 10);
        c.guildMaximumParticipants = Bounded("AzerothVoices.GuildChatter.MaximumParticipants", 2, 1, 10);
        c.guildZoneNameChance = Percent("AzerothVoices.GuildChatter.ZoneNameChance", 15);
        c.guildParticipantReferenceChance = Percent("AzerothVoices.GuildChatter.ParticipantReferenceChance", 20);
        c.guildHistoryContextChance = Percent("AzerothVoices.GuildChatter.HistoryContextChance", 25);
        c.guildRecentSpeakerSuppressionSeconds = Positive("AzerothVoices.GuildChatter.RecentSpeakerSuppressionSeconds", 30);
        c.guildReplyDebounceSeconds = Bounded("AzerothVoices.GuildChatter.ReplyDebounceSeconds", 5, 0, 60);
        c.guildLoginGreetingEnabled = sConfig.GetBoolDefault("AzerothVoices.GuildChatter.LoginGreeting.Enable", true);
        c.guildLoginGreetingChance = Percent("AzerothVoices.GuildChatter.LoginGreeting.Chance", 35);
        c.guildLoginGreetingCooldownSeconds = Positive("AzerothVoices.GuildChatter.LoginGreeting.CooldownSeconds", 1800);

        // Guild player-driven conversation controls
        c.guildPlayerRepliesEnabled = sConfig.GetBoolDefault("AzerothVoices.GuildChatter.PlayerReplies.Enable", true);
        int32 const guildDebounceVal = sConfig.GetIntDefault("AzerothVoices.GuildChatter.PlayerReplies.DebounceSeconds", -1);
        if (guildDebounceVal >= 0)
            c.guildPlayerRepliesDebounceSeconds = static_cast<uint32_t>(std::min<int32>(60, guildDebounceVal));
        else
            c.guildPlayerRepliesDebounceSeconds = c.guildReplyDebounceSeconds;
        c.guildPlayerRepliesIdleSuppressionSeconds = Bounded("AzerothVoices.GuildChatter.PlayerReplies.IdleSuppressionSeconds", 90, 0, 3600);
        c.guildPlayerRepliesMaxCandidates = Bounded("AzerothVoices.GuildChatter.PlayerReplies.MaxCandidates", 12, 1, 100);
        c.guildPlayerRepliesMultiReplyChance = Percent("AzerothVoices.GuildChatter.PlayerReplies.MultiReplyChance", 20);
        c.guildPlayerRepliesMultiAddressedBonus = Percent("AzerothVoices.GuildChatter.PlayerReplies.MultiAddressedBonus", 50);
        c.guildPlayerRepliesConversationChance = Percent("AzerothVoices.GuildChatter.PlayerReplies.ConversationChance", 20);
        c.guildPlayerRepliesMaxResponders = Bounded("AzerothVoices.GuildChatter.PlayerReplies.MaxResponders", 2, 1, 3);
        c.guildPlayerRepliesPlayerNameChance = Percent("AzerothVoices.GuildChatter.PlayerReplies.PlayerNameChance", 45);
        c.guildPlayerRepliesCallbackChance = Percent("AzerothVoices.GuildChatter.PlayerReplies.CallbackChance", 25);
        c.guildPlayerRepliesFollowupQuestionChance = Percent("AzerothVoices.GuildChatter.PlayerReplies.FollowupQuestionChance", 30);
        c.guildPlayerRepliesRecentSpeakerPenalty = Percent("AzerothVoices.GuildChatter.PlayerReplies.RecentSpeakerPenalty", 60);
        c.guildPlayerRepliesFirstDelayMinSeconds = Bounded("AzerothVoices.GuildChatter.PlayerReplies.FirstDelayMinSeconds", 2, 0, 300);
        c.guildPlayerRepliesFirstDelayMaxSeconds = Bounded("AzerothVoices.GuildChatter.PlayerReplies.FirstDelayMaxSeconds", 6, 0, 300);
        if (c.guildPlayerRepliesFirstDelayMinSeconds > c.guildPlayerRepliesFirstDelayMaxSeconds)
            std::swap(c.guildPlayerRepliesFirstDelayMinSeconds, c.guildPlayerRepliesFirstDelayMaxSeconds);

        // Guild login greeting extensions
        c.guildLoginGreetingQuickChance = Percent("AzerothVoices.GuildChatter.LoginGreeting.QuickChance", 20);
        c.guildLoginGreetingBusyChance = Percent("AzerothVoices.GuildChatter.LoginGreeting.BusyChance", 25);
        if (c.guildLoginGreetingQuickChance + c.guildLoginGreetingBusyChance > 100)
            c.guildLoginGreetingBusyChance = 100 - c.guildLoginGreetingQuickChance;
        c.guildLoginGreetingRetryIntervalSeconds = Bounded("AzerothVoices.GuildChatter.LoginGreeting.RetryIntervalSeconds", 5, 1, 60);
        c.guildLoginGreetingReadinessTimeoutSeconds = Bounded("AzerothVoices.GuildChatter.LoginGreeting.ReadinessTimeoutSeconds", 90, 5, 600);
        c.guildLoginGreetingMaxCandidates = Bounded("AzerothVoices.GuildChatter.LoginGreeting.MaxCandidates", 12, 1, 100);
        c.guildLoginGreetingMultiReplyChance = Percent("AzerothVoices.GuildChatter.LoginGreeting.MultiReplyChance", 10);
        c.guildLoginGreetingMaxResponders = Bounded("AzerothVoices.GuildChatter.LoginGreeting.MaxResponders", 2, 1, 3);
        c.guildLoginGreetingPlayerNameChance = Percent("AzerothVoices.GuildChatter.LoginGreeting.PlayerNameChance", 60);
        c.guildLoginGreetingMaxCharacters = Bounded("AzerothVoices.GuildChatter.LoginGreeting.MaxCharacters", 100, 20, 500);
        c.guildPromptToneOnly = Bounded("AzerothVoices.Guild.PromptToneOnly", 1, 0, 1) != 0;

        c.memoryEnabled = sConfig.GetBoolDefault("AzerothVoices.Memory.Enable", true);
        c.memoryRetentionDays = Bounded("AzerothVoices.Memory.RetentionDays", 180, 1, 3650);
        c.memoryMaximumPerPair = Bounded("AzerothVoices.Memory.MaximumPerPair", 30, 1, 200);
        c.memoryCacheMaximumPairs = Bounded("AzerothVoices.Memory.CacheMaximumPairs", 4096, 1, 100000);
        c.memoryMaximumPromptItems = Bounded("AzerothVoices.Memory.MaximumPromptItems", 3, 1, 20);
        c.memoryMaximumPromptCharacters = Bounded("AzerothVoices.Memory.MaximumPromptCharacters", 600, 50, 2000);
        c.memoryRecallChance = Percent("AzerothVoices.Memory.RecallChance", 15);
        c.memoryFirstMetChance = Percent("AzerothVoices.Memory.FirstMetChance", 20);
        c.memoryPartyMemberChance = Percent("AzerothVoices.Memory.PartyMemberChance", 25);
        c.memoryBossKillChance = Percent("AzerothVoices.Memory.BossKillChance", 50);
        c.memoryQuestCompletedChance = Percent("AzerothVoices.Memory.QuestCompletedChance", 25);
        c.memoryPvpKillChance = Percent("AzerothVoices.Memory.PvpKillChance", 20);
        c.memoryWipeChance = Percent("AzerothVoices.Memory.WipeChance", 50);
        c.memoryLevelUpChance = Percent("AzerothVoices.Memory.LevelUpChance", 40);
        c.memoryDungeonCompletedChance = Percent("AzerothVoices.Memory.DungeonCompletedChance", 30);
        c.memoryDatabaseFlushSeconds = Bounded("AzerothVoices.Memory.DatabaseFlushSeconds", 5, 1, 3600);
        c.memoryDatabaseFlushBatchSize = Bounded("AzerothVoices.Memory.DatabaseFlushBatchSize", 50, 1, 1000);

        c.randomChatterEnabled = sConfig.GetBoolDefault("AzerothVoices.Random.Enable", true);
        c.randomMinimumIntervalSeconds = Positive("AzerothVoices.Random.MinimumIntervalSeconds", 180, 5);
        c.randomMaximumIntervalSeconds = Positive("AzerothVoices.Random.MaximumIntervalSeconds", 600, c.randomMinimumIntervalSeconds);
        c.randomFollowupChance = Percent("AzerothVoices.Random.FollowupChance", 8);
        c.randomMaximumActors = Positive("AzerothVoices.Random.MaximumActors", 2, 1);
        c.randomScopes = Split(sConfig.GetStringDefault(
            "AzerothVoices.Random.Scopes", "world,say"), ',');
        c.randomPrompts = Split(sConfig.GetStringDefault("AzerothVoices.Random.Prompts",
            "Make a casual observation about the current zone.|Complain briefly about leveling or grinding.|"
            "Comment on loot, repairs, travel, professions, quests, dungeons, or battlegrounds.|"
            "Make a short joke that fits World of Warcraft.|Mention what you want to do next in the game."), '|');
        c.randomQuestions = Split(sConfig.GetStringDefault("AzerothVoices.Random.Questions",
            "Ask whether anyone wants to group.|Ask for an opinion about the current zone.|"
            "Ask which dungeon people like.|Ask what people are farming.|Ask about professions, gear, or PvP."), '|');
        c.environmentPrompts = Split(sConfig.GetStringDefault("AzerothVoices.Random.EnvironmentPrompts",
            "React to something nearby.|Comment on the weather or surroundings.|"
            "Mention a creature, object, quest, spell, item, vendor, dungeon, or unfinished task that fits the location."), '|');
        c.guildPrompts = Split(sConfig.GetStringDefault("AzerothVoices.Random.GuildPrompts",
            "Ask whether guild members want a dungeon group.|Congratulate the guild on recent progress.|"
            "Talk about raids, PvP, professions, loot, the guild bank, or helping another member."), '|');
        c.worldPrompts = Split(sConfig.GetStringDefault("AzerothVoices.Random.WorldPrompts",
            "Start a short topic about zones, dungeons, loot, PvP, quests, or server life.|"
            "Ask world chat a quick question or make a casual observation.|"
            "Drop a salty remark, banter, or roast bad players with gamer toxicity.|"
            "Say something absurd, off-topic nonsense, or comment on real-world news."), '|');
        c.randomCategoryWeights = ParseCategoryWeights(sConfig.GetStringDefault(
            "AzerothVoices.Random.CategoryWeights", "entertainment:30,toxic:25,reallife:25,lore:10,questions:10"));

        // Section 3: If operator manually inserted 'barrens' into legacy weights, filter and warn
        auto legacyBarrens = std::find_if(c.randomCategoryWeights.begin(), c.randomCategoryWeights.end(),
            [](CategoryWeight const& cw) {
                return cw.category == "barrens";
            });
        if (legacyBarrens != c.randomCategoryWeights.end())
        {
            sLog.outError("[AzerothVoices][CONFIG] 'barrens' found in AzerothVoices.Random.CategoryWeights. Barrens chatter is now managed as an independent category under AzerothVoices.WorldChat.Barrens.* and has been removed from Random weights.");
            c.randomCategoryWeights.erase(legacyBarrens);
        }

        c.generalChatPacingEnabled = sConfig.GetBoolDefault("AzerothVoices.GeneralChat.Pacing.Enable", true);
        c.generalChatMinimumGapSeconds = Bounded("AzerothVoices.GeneralChat.MinimumGapSeconds", 60, 0, 86400);

        c.generalChatterEnabled = sConfig.GetBoolDefault("AzerothVoices.General.Enable", true);
        c.generalTriggerIntervalSeconds = Positive("AzerothVoices.General.TriggerIntervalSeconds", 30, 5);
        c.generalTriggerChance = Percent("AzerothVoices.General.TriggerChance", 15);
        c.generalCityMultiplier = Bounded("AzerothVoices.General.CityMultiplier", 2, 1, 10);
        c.generalConversationChance = Percent("AzerothVoices.General.ConversationChance", 70);
        c.generalConversationMaximumParticipants = Bounded("AzerothVoices.General.ConversationMaximumParticipants", 3, 2, 6);
        c.generalConversationMaximumLines = Bounded("AzerothVoices.General.ConversationMaximumLines", 6, 1, 10);
        c.generalReplyDelayMinSeconds = Bounded("AzerothVoices.General.ReplyDelayMinSeconds", 5, 1, 120);
        c.generalReplyDelayMaxSeconds = Bounded("AzerothVoices.General.ReplyDelayMaxSeconds", 14, c.generalReplyDelayMinSeconds, 120);
        c.generalThemeMode = Lower(Trim(sConfig.GetStringDefault("AzerothVoices.General.ThemeMode", "auto")));
        c.generalThemeWeights = ParseCategoryWeights(sConfig.GetStringDefault(
            "AzerothVoices.General.ThemeWeights", "game:40,news:30,generic:30"));
        c.generalBotSpeakerCooldownSeconds = Positive("AzerothVoices.BotSpeakerCooldownSeconds",
            Positive("AzerothVoices.General.BotSpeakerCooldownSeconds", 900, 0), 0);
        c.generalPauseDuringPlayerChatSeconds = Bounded("AzerothVoices.General.PauseDuringPlayerChatSeconds", 10, 0, 300);

        c.environmentContextEnabled = sConfig.GetBoolDefault("AzerothVoices.Environment.Enable", true);
        c.environmentContextDistance = std::min(100.0f, std::max(1.0f,
            sConfig.GetFloatDefault("AzerothVoices.Environment.Distance", 25.0f)));
        c.environmentMaximumCreatures = std::min<uint32_t>(50,
            Positive("AzerothVoices.Environment.MaximumCreatures", 5));
        c.environmentMaximumItems = std::min<uint32_t>(50,
            Positive("AzerothVoices.Environment.MaximumItems", 8));
        c.environmentIncludeEquipment = sConfig.GetBoolDefault("AzerothVoices.Environment.IncludeEquipment", true);
        c.environmentIncludeBackpack = sConfig.GetBoolDefault("AzerothVoices.Environment.IncludeBackpack", false);
        c.environmentIncludeWeather = sConfig.GetBoolDefault("AzerothVoices.Environment.IncludeWeather", true);
        c.environmentIncludeTimeOfDay = sConfig.GetBoolDefault("AzerothVoices.Environment.IncludeTimeOfDay", true);
        c.environmentIncludeSubNames = sConfig.GetBoolDefault("AzerothVoices.Environment.IncludeSubNames", true);

        c.eventChatterEnabled = sConfig.GetBoolDefault("AzerothVoices.Events.Enable", true);
        c.eventAllowNpcSay = sConfig.GetBoolDefault("AzerothVoices.Events.AllowNpcSay", true);
        c.eventMaximumSayNpcResponders = Positive("AzerothVoices.Events.MaximumSayNpcResponders", 1, 0);
        c.eventResponderChance = Percent("AzerothVoices.Events.ResponderChance", 15);
        c.eventSelfCommentChance = Percent("AzerothVoices.Events.SelfCommentChance", 5);
        c.eventMaximumResponders = Positive("AzerothVoices.Events.MaximumResponders", 2, 1);
        c.eventCooldownSeconds = Positive("AzerothVoices.Events.CooldownSeconds", 300);
        c.eventExcludeGuardsAndServices = sConfig.GetBoolDefault("AzerothVoices.Events.ExcludeGuardsAndServices", false);
        c.eventNpcCooldownSeconds = Positive("AzerothVoices.Events.NpcCooldownSeconds", 600, 0);
        c.eventChances = {
            { "creature_defeated", Percent("AzerothVoices.Events.Chance.CreatureDefeated", 8) },
            { "player_defeated", Percent("AzerothVoices.Events.Chance.PlayerDefeated", 40) },
            { "died", Percent("AzerothVoices.Events.Chance.Died", 25) },
            { "item_looted", Percent("AzerothVoices.Events.Chance.ItemLooted", 8) },
            { "quest_completed", Percent("AzerothVoices.Events.Chance.QuestCompleted", 25) },
            { "spell_learned", Percent("AzerothVoices.Events.Chance.SpellLearned", 15) },
            { "duel_requested", Percent("AzerothVoices.Events.Chance.DuelRequested", 25) },
            { "duel_started", Percent("AzerothVoices.Events.Chance.DuelStarted", 20) },
            { "duel_won", Percent("AzerothVoices.Events.Chance.DuelWon", 35) },
            { "level_up", Percent("AzerothVoices.Events.Chance.LevelUp", 50) },
            { "guild_join", Percent("AzerothVoices.Events.Chance.GuildJoin", 60) },
            { "guild_leave", Percent("AzerothVoices.Events.Chance.GuildLeave", 40) },
            { "guild_login", Percent("AzerothVoices.Events.Chance.GuildLogin", 10) },
            { "guild_promotion", Percent("AzerothVoices.Events.Chance.GuildPromotion", 50) },
            { "guild_demotion", Percent("AzerothVoices.Events.Chance.GuildDemotion", 30) },
            { "pet_defeated", Percent("AzerothVoices.Events.Chance.PetDefeated", 20) },
            { "used_object", Percent("AzerothVoices.Events.Chance.UsedObject", 10) },
            { "rare_item", Percent("AzerothVoices.Events.Chance.RareItem", 45) },
            { "epic_item", Percent("AzerothVoices.Events.Chance.EpicItem", 75) },
            { "dungeon_completed", Percent("AzerothVoices.Events.Chance.DungeonCompleted", 70) },
            { "game_event_started", Percent("AzerothVoices.Events.Chance.GameEventStarted", 50) },
            { "game_event_stopped", Percent("AzerothVoices.Events.Chance.GameEventStopped", 30) }
        };
        c.eventCategoryWeights = ParseCategoryWeights(sConfig.GetStringDefault(
            "AzerothVoices.Events.CategoryWeights", "entertainment:30,toxic:25,celebratory:25,tactical:20"));

        c.typingSimulationEnabled = sConfig.GetBoolDefault("AzerothVoices.Typing.Enable", true);
        c.typingBaseDelayMilliseconds = Positive("AzerothVoices.Typing.BaseDelayMilliseconds", 0);
        c.typingDelayPerCharacterMilliseconds = Positive("AzerothVoices.Typing.DelayPerCharacterMilliseconds", 200);
        c.subtractGenerationTime = sConfig.GetBoolDefault("AzerothVoices.Typing.SubtractGenerationTime", true);
        c.maximumReplyCharacters = Positive("AzerothVoices.Reply.MaximumCharacters", 80, 1);
        c.maximumReplyLines = Positive("AzerothVoices.Reply.MaximumLines", 2, 1);
        c.sentenceAwareSplitting = sConfig.GetBoolDefault("AzerothVoices.Reply.SentenceAwareSplitting", true);
        c.questionSelfAnswerChance = Percent("AzerothVoices.Reply.QuestionSelfAnswerChance", 5);
        c.replyShortTurnTokenCapEnable = Bounded("AzerothVoices.Reply.ShortTurnTokenCap.Enable", 1, 0, 1) != 0;
        c.replyShortTurnTokenCapMaxTokens = Clamped("AzerothVoices.Reply.ShortTurnTokenCap.MaxTokens", 25, 10, 50);

        bool const legacyHistoryEnabled = sConfig.GetBoolDefault("AzerothVoices.History.Enable", true);
        c.historyStorageMode = std::min<uint32_t>(2, Positive(
            "AzerothVoices.History.StorageMode", legacyHistoryEnabled ? 2 : 0));
        c.historyRamMaximumTurns = Positive("AzerothVoices.History.RamMaximumTurns",
            Positive("AzerothVoices.History.MaximumTurns", 6));
        c.historyDatabaseMaximumTurns = Positive("AzerothVoices.History.DatabaseMaximumTurns", 20);
        c.historyTtlMinutes = Positive("AzerothVoices.History.TTLMinutes", 30, 1);
        c.historyDatabaseTtlMinutes = Positive("AzerothVoices.History.DatabaseTTLMinutes", 10080, 1);
        c.historyMaximumCharacters = Positive("AzerothVoices.History.MaximumCharacters", 2500, 128);
        c.historyMaximumConversations = Positive("AzerothVoices.History.MaximumConversations", 2048, 1);
        c.historyDatabaseFlushSeconds = Positive("AzerothVoices.History.DatabaseFlushSeconds", 5, 1);
        c.historyDatabaseFlushBatchSize = Positive("AzerothVoices.History.DatabaseFlushBatchSize", 20, 1);
        c.historyHeaderTemplate = sConfig.GetStringDefault("AzerothVoices.History.HeaderTemplate",
            "Recent conversation with <sender name>, use it only as context:");
        c.historyLineTemplate = sConfig.GetStringDefault("AzerothVoices.History.LineTemplate",
            "<sender name>: <sender message>\n<bot name>: <bot reply>\n");
        c.historyFooterTemplate = sConfig.GetStringDefault("AzerothVoices.History.FooterTemplate",
            "New message from <sender name>: <initial message>");

        c.surroundingChatEnabled = sConfig.GetBoolDefault("AzerothVoices.SurroundingChat.Enable", true);
        c.surroundingChatMaximumLines = Positive("AzerothVoices.SurroundingChat.MaximumLines", 8);
        c.surroundingChatTtlMinutes = Positive("AzerothVoices.SurroundingChat.TTLMinutes", 5, 1);
        c.surroundingChatMaximumCharacters = Positive("AzerothVoices.SurroundingChat.MaximumCharacters", 1200, 128);
        c.surroundingChatMaximumScopes = Positive("AzerothVoices.SurroundingChat.MaximumScopes", 512, 1);

        // Older V0.1 configurations used Environment.History* for a much
        // smaller snapshot. Read those keys only as silent migration fallbacks.
        uint32_t const legacySnapshotMode = std::min<uint32_t>(2, Positive(
            "AzerothVoices.Environment.HistoryStorageMode", 0));
        c.snapshotEnabled = sConfig.GetBoolDefault("AzerothVoices.Snapshot.Enable", legacySnapshotMode > 0);
        c.snapshotIncludeCombat = sConfig.GetBoolDefault("AzerothVoices.Snapshot.IncludeCombat", true);
        c.snapshotIncludeGroup = sConfig.GetBoolDefault("AzerothVoices.Snapshot.IncludeGroup", true);
        c.snapshotIncludeSpells = sConfig.GetBoolDefault("AzerothVoices.Snapshot.IncludeSpells", true);
        c.snapshotIncludeSpellsInParty = sConfig.GetBoolDefault("AzerothVoices.Snapshot.IncludeSpellsInParty", false);
        c.snapshotIncludeQuests = sConfig.GetBoolDefault("AzerothVoices.Snapshot.IncludeQuests", true);
        c.snapshotIncludeLineOfSight = sConfig.GetBoolDefault("AzerothVoices.Snapshot.IncludeLineOfSight", true);
        c.snapshotIncludeNearbyPlayers = sConfig.GetBoolDefault("AzerothVoices.Snapshot.IncludeNearbyPlayers", true);
        c.snapshotDistance = std::min(100.0f, std::max(1.0f,
            sConfig.GetFloatDefault("AzerothVoices.Snapshot.Distance", 40.0f)));
        c.snapshotMaximumGroupMembers = std::min<uint32_t>(40, Positive("AzerothVoices.Snapshot.MaximumGroupMembers", 5));
        c.snapshotMaximumSpells = std::min<uint32_t>(100, Positive("AzerothVoices.Snapshot.MaximumSpells", 20));
        c.snapshotMaximumQuests = std::min<uint32_t>(20, Positive("AzerothVoices.Snapshot.MaximumQuests", 10));
        c.snapshotMaximumCreatures = std::min<uint32_t>(50, Positive("AzerothVoices.Snapshot.MaximumCreatures", 10));
        c.snapshotMaximumGameObjects = std::min<uint32_t>(50, Positive("AzerothVoices.Snapshot.MaximumGameObjects", 8));
        c.snapshotMaximumPlayers = std::min<uint32_t>(50, Positive("AzerothVoices.Snapshot.MaximumPlayers", 8));
        c.snapshotMaximumCharacters = std::min<uint32_t>(16000,
            Positive("AzerothVoices.Snapshot.MaximumCharacters", 3500, 256));
        c.snapshotPromptTemplate = Trim(sConfig.GetStringDefault("AzerothVoices.Snapshot.PromptTemplate",
            "CURRENT PLAYERBOT SNAPSHOT:\\n{combat}\\n{group}\\n{spells}\\n{quests}\\n{line_of_sight}\\n{nearby_players}"));
        c.snapshotStorageMode = std::min<uint32_t>(2, Positive(
            "AzerothVoices.Snapshot.StorageMode", legacySnapshotMode));
        c.snapshotRamMaximumSnapshots = Positive("AzerothVoices.Snapshot.RamMaximumSnapshots",
            Positive("AzerothVoices.Environment.RamMaximumSnapshots", 3));
        c.snapshotDatabaseMaximumSnapshots = Positive("AzerothVoices.Snapshot.DatabaseMaximumSnapshots",
            Positive("AzerothVoices.Environment.DatabaseMaximumSnapshots", 10));
        c.snapshotHistoryTtlMinutes = Positive("AzerothVoices.Snapshot.HistoryTTLMinutes",
            Positive("AzerothVoices.Environment.HistoryTTLMinutes", 30, 1), 1);
        c.snapshotDatabaseTtlMinutes = Positive("AzerothVoices.Snapshot.DatabaseTTLMinutes",
            Positive("AzerothVoices.Environment.DatabaseTTLMinutes", 10080, 1), 1);
        c.snapshotHistoryMaximumCharacters = Positive("AzerothVoices.Snapshot.HistoryMaximumCharacters",
            Positive("AzerothVoices.Environment.HistoryMaximumCharacters", 1600, 128), 128);
        c.snapshotHistoryMaximumActors = Positive("AzerothVoices.Snapshot.HistoryMaximumActors",
            Positive("AzerothVoices.Environment.HistoryMaximumActors", 2048, 1), 1);

        c.ragEnabled = sConfig.GetBoolDefault("AzerothVoices.RAG.Enable", false);
        c.ragDirectory = Trim(sConfig.GetStringDefault("AzerothVoices.RAG.Directory",
            "modules/mod-azeroth-voices/data/rag/"));
        c.ragMaximumItems = Positive("AzerothVoices.RAG.MaximumItems", 3, 1);
        c.ragSimilarityThreshold = std::max(0.0f, std::min(1.0f,
            sConfig.GetFloatDefault("AzerothVoices.RAG.SimilarityThreshold", 0.3f)));
        c.ragMaximumCharacters = Positive("AzerothVoices.RAG.MaximumCharacters", 1200, 128);
        c.ragReloadOnRestart = sConfig.GetBoolDefault("AzerothVoices.RAG.ReloadOnRestart", true);
        c.ragPromptTemplate = Trim(sConfig.GetStringDefault("AzerothVoices.RAG.PromptTemplate",
            "RELEVANT INFORMATION:\\n{rag_info}\\nUse this information to provide accurate and detailed responses when applicable."));

        c.addonEnabled = sConfig.GetBoolDefault("AzerothVoices.Addon.Enable", true);
        c.addonMaximumRosterEntries = Bounded("AzerothVoices.Addon.MaximumRosterEntries", 200, 1, 1000);

        // Barrens World Chat conversation category configuration
        c.barrensEnabled = sConfig.GetBoolDefault("AzerothVoices.WorldChat.Barrens.Enable", true);
        c.barrensCheckIntervalSeconds = Bounded("AzerothVoices.WorldChat.Barrens.CheckIntervalSeconds", 60, 5, 3600);
        c.barrensStartChance = Percent("AzerothVoices.WorldChat.Barrens.StartChance", 12);
        c.barrensCooldownMinSeconds = Bounded("AzerothVoices.WorldChat.Barrens.CooldownMinSeconds", 900, 0, 86400);
        c.barrensCooldownMaxSeconds = Bounded("AzerothVoices.WorldChat.Barrens.CooldownMaxSeconds", 1800, c.barrensCooldownMinSeconds, 86400);
        c.barrensFailureBackoffSeconds = Bounded("AzerothVoices.WorldChat.Barrens.FailureBackoffSeconds", 120, 5, 3600);
        c.barrensMinParticipants = Bounded("AzerothVoices.WorldChat.Barrens.MinParticipants", 3, 2, 8);
        c.barrensMaxParticipants = Bounded("AzerothVoices.WorldChat.Barrens.MaxParticipants", 5, c.barrensMinParticipants, 8);
        c.barrensMinMessages = Bounded("AzerothVoices.WorldChat.Barrens.MinMessages", 6, 2, 20);
        c.barrensMaxMessages = Bounded("AzerothVoices.WorldChat.Barrens.MaxMessages", 10, c.barrensMinMessages, 20);
        c.barrensReplyDelayMinSeconds = Bounded("AzerothVoices.WorldChat.Barrens.ReplyDelayMinSeconds", 5, 1, 120);
        c.barrensReplyDelayMaxSeconds = Bounded("AzerothVoices.WorldChat.Barrens.ReplyDelayMaxSeconds", 14, c.barrensReplyDelayMinSeconds, 120);
        c.barrensMaxDurationSeconds = Bounded("AzerothVoices.WorldChat.Barrens.MaxDurationSeconds", 240, 30, 1800);
        c.barrensParticipantCooldownSeconds = Bounded("AzerothVoices.WorldChat.Barrens.ParticipantCooldownSeconds", 900, 0, 86400);
        c.barrensTopicCooldownSeconds = Bounded("AzerothVoices.WorldChat.Barrens.TopicCooldownSeconds", 7200, 0, 604800);
        c.barrensMaxConsecutiveMessagesPerBot = Bounded("AzerothVoices.WorldChat.Barrens.MaxConsecutiveMessagesPerBot", 1, 1, 2);

        bool saltWarned = false;
        c.barrensSaltLevel = BarrensTaggedLevel::FromString(
            sConfig.GetStringDefault("AzerothVoices.WorldChat.Barrens.SaltLevel", "auto"),
            BarrensTaggedLevel{ BarrensSelectorMode::Auto, 0 }, &saltWarned);
        if (saltWarned)
            sLog.outError("[AzerothVoices][CONFIG] Invalid value for AzerothVoices.WorldChat.Barrens.SaltLevel; defaulting to auto.");

        bool sarcasmWarned = false;
        c.barrensSarcasmLevel = BarrensTaggedLevel::FromString(
            sConfig.GetStringDefault("AzerothVoices.WorldChat.Barrens.SarcasmLevel", "auto"),
            BarrensTaggedLevel{ BarrensSelectorMode::Auto, 0 }, &sarcasmWarned);
        if (sarcasmWarned)
            sLog.outError("[AzerothVoices][CONFIG] Invalid value for AzerothVoices.WorldChat.Barrens.SarcasmLevel; defaulting to auto.");

        bool toxWarned = false;
        c.barrensToxicityLevel = BarrensTaggedLevel::FromString(
            sConfig.GetStringDefault("AzerothVoices.WorldChat.Barrens.ToxicityLevel", "auto"),
            BarrensTaggedLevel{ BarrensSelectorMode::Auto, 0 }, &toxWarned);
        if (toxWarned)
            sLog.outError("[AzerothVoices][CONFIG] Invalid value for AzerothVoices.WorldChat.Barrens.ToxicityLevel; defaulting to auto.");

        std::string saltWeightsErr;
        if (!BarrensLevelWeights::Parse(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.SaltWeights", "0:20,1:30,2:35,3:15"), c.barrensSaltWeights, &saltWeightsErr))
        {
            sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.WorldChat.Barrens.SaltWeights invalid: %s. Using default.",
                saltWeightsErr.c_str());
            c.barrensSaltWeights = BarrensLevelWeights::DefaultSalt();
        }

        std::string sarcasmWeightsErr;
        if (!BarrensLevelWeights::Parse(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.SarcasmWeights", "0:15,1:30,2:35,3:20"), c.barrensSarcasmWeights, &sarcasmWeightsErr))
        {
            sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.WorldChat.Barrens.SarcasmWeights invalid: %s. Using default.",
                sarcasmWeightsErr.c_str());
            c.barrensSarcasmWeights = BarrensLevelWeights::DefaultSarcasm();
        }

        std::string toxWeightsErr;
        if (!BarrensLevelWeights::Parse(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.ToxicityWeights", "0:30,1:35,2:25,3:10"), c.barrensToxicityWeights, &toxWeightsErr))
        {
            sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.WorldChat.Barrens.ToxicityWeights invalid: %s. Using default.",
                toxWeightsErr.c_str());
            c.barrensToxicityWeights = BarrensLevelWeights::DefaultToxicity();
        }

        c.barrensToneRerollChance = Percent("AzerothVoices.WorldChat.Barrens.ToneRerollChance", 35);

        std::string const topicModeStr = Lower(Trim(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.TopicMode", "auto")));
        if (topicModeStr == "auto" || IsValidBarrensTopicFamily(topicModeStr))
            c.barrensTopicMode = topicModeStr;
        else
        {
            sLog.outError("[AzerothVoices][CONFIG] Invalid AzerothVoices.WorldChat.Barrens.TopicMode '%s'. Using 'auto'.",
                topicModeStr.c_str());
            c.barrensTopicMode = "auto";
        }

        c.barrensTopicSource = ParseBarrensTopicSource(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.TopicSource", "hybrid"), BarrensTopicSource::Hybrid);
        c.barrensAITopicChance = Percent("AzerothVoices.WorldChat.Barrens.AITopicChance", 75);
        c.barrensAITopicFallbackToCurated = sConfig.GetBoolDefault("AzerothVoices.WorldChat.Barrens.AITopicFallbackToCurated", true);
        c.barrensAITopicTimeoutSeconds = Bounded("AzerothVoices.WorldChat.Barrens.AITopicTimeoutSeconds", 15, 1, 60);
        c.barrensAITopicMaxAttempts = Bounded("AzerothVoices.WorldChat.Barrens.AITopicMaxAttempts", 1, 1, 2);
        c.barrensAITopicMaxTokens = Bounded("AzerothVoices.WorldChat.Barrens.AITopicMaxTokens", 160, 64, 512);
        c.barrensAITopicRecentTopics = Bounded("AzerothVoices.WorldChat.Barrens.AITopicRecentTopics", 20, 0, 100);
        c.barrensAITopicNoveltyWindowSeconds = Bounded("AzerothVoices.WorldChat.Barrens.AITopicNoveltyWindowSeconds", 7200, 0, 604800);

        c.barrensBeatMode = ParseBarrensBeatMode(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.BeatMode", "auto"), BarrensBeatMode::Auto);

        std::string beatWeightsErr;
        if (!ParseBarrensBeatWeights(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.BeatWeights", "reply:50,reaction:25,derail:20,interruption:5"), c.barrensBeatWeights, &beatWeightsErr))
        {
            sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.WorldChat.Barrens.BeatWeights invalid: %s. Using default.",
                beatWeightsErr.c_str());
            c.barrensBeatWeights = DefaultBarrensBeatWeights();
        }

        c.barrensProfanityMode = ParseBarrensProfanityMode(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.ProfanityMode", "auto"), BarrensProfanityMode::Auto);
        c.barrensProfanityChance = Percent("AzerothVoices.WorldChat.Barrens.ProfanityChance", 20);
        c.barrensMaxMessageCharacters = Bounded("AzerothVoices.WorldChat.Barrens.MaxMessageCharacters", 180, 40, 240);
        c.barrensMaxContextMessages = Bounded("AzerothVoices.WorldChat.Barrens.MaxContextMessages", 8, 2, 20);
        c.barrensPauseDuringPlayerChatSeconds = Bounded("AzerothVoices.WorldChat.Barrens.PauseDuringPlayerChatSeconds", 10, 0, 120);
        c.chatCultureDirectory = Trim(sConfig.GetStringDefault("AzerothVoices.ChatCulture.Directory",
            "modules/mod-azeroth-voices/data/chat_culture/"));
        c.barrensAITopicInspirations = Bounded("AzerothVoices.ChatCulture.AITopicInspirations", 3, 0, 8);
        c.worldChatStyleExamples = Bounded("AzerothVoices.ChatCulture.StyleExamples", 3, 0, 8);
        c.chatCultureTopicChance = Percent("AzerothVoices.ChatCulture.TopicChance", 80);
        c.directorEnabled = sConfig.GetBoolDefault("AzerothVoices.Director.Enable", false);
        c.directorIntervalSeconds = Bounded("AzerothVoices.Director.IntervalSeconds", 60, 20, 600);
        c.directorRegulars = Bounded("AzerothVoices.Director.Regulars", 30, 4, 80);
        c.directorReactDelaySeconds = Bounded("AzerothVoices.Director.ReactDelaySeconds", 8, 2, 60);
        c.directorMaxTokens = Bounded("AzerothVoices.Director.MaxTokens", 700, 200, 2000);
        c.directorMaxCharacters = Bounded("AzerothVoices.Director.MaxCharacters", 120, 40, 240);
        c.directorGrounded = sConfig.GetBoolDefault("AzerothVoices.Director.Grounded", true);
        c.partyFinderBotPosts = sConfig.GetBoolDefault("AzerothVoices.PartyFinder.BotPosts", false);
        c.partyFinderPlayerPosts = sConfig.GetBoolDefault("AzerothVoices.PartyFinder.PlayerPosts", false);
        c.partyFinderInBandPercent = Percent("AzerothVoices.PartyFinder.InBandPercent", 50);

        std::string topicWeightsErr;
        if (!ParseBarrensTopicWeights(sConfig.GetStringDefault(
            "AzerothVoices.WorldChat.Barrens.TopicWeights",
            "class_salt:20,absurd_bait:15,quest_memes:15,loot_drama:10,old_mmo_debate:8,server_life:10,classic_memes:12,pserver_drama:10"),
            c.barrensTopicWeights, &topicWeightsErr))
        {
            sLog.outError("[AzerothVoices][CONFIG] AzerothVoices.WorldChat.Barrens.TopicWeights invalid: %s. Using default.",
                topicWeightsErr.c_str());
            c.barrensTopicWeights = DefaultBarrensTopicWeights();
        }

        // 24. Stateful Conversation Threads, Multi-Addressed Intent & Cross-Channel Gossip
        c.threadsEnable = sConfig.GetBoolDefault("AzerothVoices.Threads.Enable", true);
        c.threadsPartyEnable = sConfig.GetBoolDefault("AzerothVoices.Threads.Party.Enable", true);
        c.threadsSayEnable = sConfig.GetBoolDefault("AzerothVoices.Threads.Say.Enable", true);
        c.threadsGuildEnable = sConfig.GetBoolDefault("AzerothVoices.Threads.Guild.Enable", true);
        c.threadsWorldEnable = sConfig.GetBoolDefault("AzerothVoices.Threads.World.Enable", false);
        c.threadsDecayRate = Percent("AzerothVoices.Threads.DecayRate", 70);
        c.threadsHighEnergyThreshold = Percent("AzerothVoices.Threads.HighEnergyThreshold", 60);
        c.threadsLowEnergyThreshold = Percent("AzerothVoices.Threads.LowEnergyThreshold", 30);
        c.threadsTopicHistorySize = Bounded("AzerothVoices.Threads.TopicHistorySize", 5, 1, 20);
        c.threadsIdleTtlSeconds = Positive("AzerothVoices.Threads.IdleTtlSeconds", 1800, 60);

        c.multiAddressedEnable = sConfig.GetBoolDefault("AzerothVoices.MultiAddressed.Enable", true);
        c.multiAddressedPartyEnable = sConfig.GetBoolDefault("AzerothVoices.MultiAddressed.Party.Enable", true);
        c.multiAddressedSayEnable = sConfig.GetBoolDefault("AzerothVoices.MultiAddressed.Say.Enable", true);
        c.multiAddressedGuildEnable = sConfig.GetBoolDefault("AzerothVoices.MultiAddressed.Guild.Enable", true);
        c.multiAddressedWorldEnable = sConfig.GetBoolDefault("AzerothVoices.MultiAddressed.World.Enable", false);
        c.multiAddressedPartyChance = Percent("AzerothVoices.MultiAddressed.Party.Chance", 80);
        c.multiAddressedSayChance = Percent("AzerothVoices.MultiAddressed.Say.Chance", 60);
        c.multiAddressedGuildChance = Percent("AzerothVoices.MultiAddressed.Guild.Chance", 70);
        c.multiAddressedWorldChance = Percent("AzerothVoices.MultiAddressed.World.Chance", 20);
        c.multiAddressedPartyMaxBots = Bounded("AzerothVoices.MultiAddressed.Party.MaxBots", 3, 2, 5);
        c.multiAddressedSayMaxBots = Bounded("AzerothVoices.MultiAddressed.Say.MaxBots", 2, 2, 4);
        c.multiAddressedGuildMaxBots = Bounded("AzerothVoices.MultiAddressed.Guild.MaxBots", 3, 2, 5);
        c.multiAddressedWorldMaxBots = Bounded("AzerothVoices.MultiAddressed.World.MaxBots", 2, 2, 4);
        c.multiAddressedStaggerMinSeconds = Bounded("AzerothVoices.MultiAddressed.StaggerMinSeconds", 3, 1, 30);
        c.multiAddressedStaggerMaxSeconds = Bounded("AzerothVoices.MultiAddressed.StaggerMaxSeconds", 6, c.multiAddressedStaggerMinSeconds, 60);

        c.gossipRelayEnable = sConfig.GetBoolDefault("AzerothVoices.GossipRelay.Enable", true);
        c.gossipRelayPartyEnable = sConfig.GetBoolDefault("AzerothVoices.GossipRelay.Party.Enable", true);
        c.gossipRelaySayEnable = sConfig.GetBoolDefault("AzerothVoices.GossipRelay.Say.Enable", true);
        c.gossipRelayGuildEnable = sConfig.GetBoolDefault("AzerothVoices.GossipRelay.Guild.Enable", true);
        c.gossipRelayPartyChance = Percent("AzerothVoices.GossipRelay.Party.Chance", 20);
        c.gossipRelaySayChance = Percent("AzerothVoices.GossipRelay.Say.Chance", 10);
        c.gossipRelayGuildChance = Percent("AzerothVoices.GossipRelay.Guild.Chance", 15);
        c.gossipRelayCooldownSeconds = Positive("AzerothVoices.GossipRelay.CooldownSeconds", 600, 30);

        c.emotesBotTalk = sConfig.GetBoolDefault("AzerothVoices.Emotes.BotTalk", false);
        c.emotesNpcTalk = sConfig.GetBoolDefault("AzerothVoices.Emotes.NpcTalk", true);
        c.emotesNpcTalkChance = Percent("AzerothVoices.Emotes.NpcTalk.Chance", 100);
        c.emotesGeneral = sConfig.GetBoolDefault("AzerothVoices.Emotes.General", false);
        c.emotesListenerReactions = sConfig.GetBoolDefault("AzerothVoices.Emotes.ListenerReactions", false);
        c.emotesRoleplayText = sConfig.GetBoolDefault("AzerothVoices.Emotes.RoleplayText", false);
        c.emotesNpcFaceTarget = sConfig.GetBoolDefault("AzerothVoices.Emotes.NpcFaceTarget", true);
        c.emotesNpcFaceDurationSeconds = Bounded("AzerothVoices.Emotes.NpcFaceDurationSeconds", 5, 1, 60);

        c.emotesInteractiveEnable = sConfig.GetBoolDefault("AzerothVoices.Emotes.Interactive.Enable", false);
        c.emotesInteractiveBotMirrorChance = Percent("AzerothVoices.Emotes.Interactive.BotMirrorChance", 80);
        c.emotesInteractiveBotMirrorCooldown = Positive("AzerothVoices.Emotes.Interactive.BotMirrorCooldown", 15, 1);
        c.emotesInteractiveMoodSpreadChance = Percent("AzerothVoices.Emotes.Interactive.MoodSpreadChance", 50);
        c.emotesInteractiveNpcMirror = sConfig.GetBoolDefault("AzerothVoices.Emotes.Interactive.NpcMirrorEnable", false);
        c.emotesInteractiveNpcMirrorCooldown = Positive("AzerothVoices.Emotes.Interactive.NpcMirrorCooldown", 15, 1);
        c.emotesInteractivePvPSpectator = sConfig.GetBoolDefault("AzerothVoices.Emotes.Interactive.PvPSpectatorEnable", false);

        return c;
    }

    std::string Config::ResolveApiKey() const
    {
        static std::string const envPrefix = "env:";
        if (apiKey.compare(0, envPrefix.size(), envPrefix) != 0)
            return apiKey;

        std::string variable = apiKey.substr(envPrefix.size());
        char const* value = std::getenv(variable.c_str());
        return value ? value : "";
    }
}
