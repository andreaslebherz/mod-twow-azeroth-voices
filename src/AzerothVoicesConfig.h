#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "AzerothVoicesBarrens.h"

namespace AzerothVoices
{
    enum class GlobalMode : uint8_t
    {
        Roleplay,
        Normal
    };

    /**
     * @brief Style override for PlayerBot lines in World and custom channels (General included).
     *
     * Inherit keeps GlobalMode, so party/guild roleplay and public "real player" chatter can differ.
     */
    enum class PublicChannelMode : uint8_t
    {
        Inherit,
        Roleplay,
        Normal
    };

    struct ResponderLimit
    {
        uint32_t maximum = 2;
        bool falloffEnabled = true;
        uint32_t secondChance = 50;
        uint32_t chanceDelta = 20;

        ResponderLimit& operator=(uint32_t value)
        {
            maximum = value;
            return *this;
        }

        operator uint32_t() const
        {
            return maximum;
        }
    };

    struct TypingDelayRange
    {
        uint32_t minimum = 100;
        uint32_t maximum = 200;

        TypingDelayRange& operator=(uint32_t legacyDelayMilliseconds);
        operator uint32_t() const;
    };

    struct CategoryWeight
    {
        std::string category;
        uint32_t weight = 0;
    };

    std::vector<CategoryWeight> ParseCategoryWeights(std::string const& input);
    std::string SampleCategory(std::vector<CategoryWeight> const& weights, std::string const& fallback);
    std::string GetRandomPromptForCategory(std::string const& category, std::string const& scope);
    inline bool IsShortGreetingMessage(std::string const& message)
    {
        if (message.empty())
            return false;

        std::string cleaned;
        cleaned.reserve(message.size());
        for (char c : message)
        {
            if (c == '.' || c == '!' || c == '?' || c == ',' || c == ':' || c == ';' || c == '~')
                continue;
            cleaned.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }

        size_t start = 0;
        while (start < cleaned.size() && std::isspace(static_cast<unsigned char>(cleaned[start])))
            ++start;
        size_t end = cleaned.size();
        while (end > start && std::isspace(static_cast<unsigned char>(cleaned[end - 1])))
            --end;

        if (start >= end)
            return false;

        std::string const token = cleaned.substr(start, end - start);
        static std::set<std::string> const s_greetings = {
            "hi", "hey", "yo", "sup", "hello", "hola", "wb", "re",
            "ready", "rdy", "r", "o/", "\\o", "o7", "greetings", "salut"
        };

        return s_greetings.count(token) > 0;
    }

    struct Config
    {
        bool languageEnabled = false;
        bool languagePreserveGameTerms = true;
        std::map<std::string, uint32_t> languageScopeChances;
        bool languageRepair = true;
        std::string languageSecondary = "GR";

        bool enabled = true;
        bool debug = false;
        bool playerbotsLlmEnabled = false;
        bool consoleGeneratedMessages = false;
        bool consoleApiCallStats = false;
        uint32_t consoleApiCallStatsIntervalSeconds = 60;

        std::string providerMode;
        std::string endpoint;
        std::string apiKey;
        std::string model;
        std::string apiJsonTemplate;
        std::string caCertFile;
        bool allowInsecureLocalHttp = true;
        std::string allowedHttpHosts;
        uint32_t connectTimeoutSeconds = 10;
        uint32_t requestTimeoutSeconds = 60;
        uint32_t maxResponseBytes = 65536;
        uint32_t tokenRangeMode = 2; // 1 = Fixed (MaxTokens), 2 = Dynamic Range (MinTokens..MaxTokens)
        uint32_t minTokens = 20;
        uint32_t maxTokens = 100;
        bool adaptiveLengthGuidanceEnabled = true;
        std::string adaptiveLengthGuidanceShort = "Keep it very brief: one short, punchy sentence or quip.";
        std::string adaptiveLengthGuidanceMedium = "Say one or two natural sentences.";
        std::string adaptiveLengthGuidanceLong = "Feel free to share two or three sentences to elaborate.";
        std::string thinkingMode = "auto";
        bool thinkingAutoDetect = true;
        std::string thinkingEffort = "low";
        uint32_t thinkingTokenReserve = 1024;
        std::string thinkingAutoKinds = "PersonalityGeneration,EventChat";
        std::string reasoningEffort = "auto";
        float temperature = 0.8f;
        float topP = 0.95f;

        uint32_t workerThreads = 8;
        uint32_t queueMaximum = 128;
        uint32_t highPriorityReserve = 32;
        uint32_t requestTtlSeconds = 90;
        uint32_t ambientActorCooldownSeconds = 120;
        uint32_t retryMaximum = 1;
        uint32_t retryBackoffMilliseconds = 500;
        uint32_t globalRequestsPerMinute = 60;

        GlobalMode globalMode = GlobalMode::Normal;
        PublicChannelMode publicChannelMode = PublicChannelMode::Inherit;
        PublicChannelMode whisperMode = PublicChannelMode::Inherit;
        std::string whisperPromptNormal;
        std::set<std::string> roleplayBots;
        std::string globalPromptRoleplay;
        std::string globalPromptNormal;
        std::string globalPrompt;
        std::string prePrompt;
        std::string prompt;
        std::string postPrompt;
        std::string rpgPrompt;
        uint32_t contextLength = 4096;
        bool globalContext = false;
        std::string parserMode;
        std::string responseStartPattern;
        std::string responseEndPattern;
        std::string responseDeletePattern;
        std::string responseSplitPattern;
        std::vector<std::string> blockedChannels;

        bool personalityEnabled = true;
        uint32_t personalityBackgroundMode = 1;
        bool personalityGenerateBackground = true;
        bool personalityGenerateTone = true;
        bool personalityGenerateOnDemand = true;
        bool personalityUseInRandom = true;
        bool personalityUseInEvents = true;
        uint32_t personalityGenerationRetrySeconds = 300;
        uint32_t personalityBackstorySentences = 3;
        uint32_t personalityMaxTokens = 120;
        uint32_t personalityMaxBackgroundCharacters = 600;
        uint32_t personalityMaxPromptCharacters = 900;
        std::string personalityPromptRoleplay;
        std::string personalityPromptNormal;
        std::string personalityPromptTraits;
        std::string personalityPromptTone;
        bool personalitySuppressBackstoryInAmbient = true;
        bool personalityBackstoryAllowInWhisper = true;
        bool personalityBackstoryAllowInSay = true;
        bool personalityBackstoryAllowInParty = false;
        bool personalityBackstoryAllowInGuild = false;
        bool personalityBackstoryAllowInWorld = false;

        bool sentimentEnabled = false;
        bool sentimentUseInRandom = false;
        bool sentimentUseInEvents = false;
        uint32_t sentimentConversationMaximumDelta = 2;
        uint32_t sentimentInactivityGraceDays = 7;
        uint32_t sentimentPositiveDecayPerDay = 1;
        uint32_t sentimentNegativeDecayPerDay = 2;
        uint32_t sentimentCacheMaximumEntries = 4096;
        uint32_t sentimentPendingWriteMaximum = 1024;
        uint32_t sentimentDatabaseFlushSeconds = 5;
        uint32_t sentimentDatabaseFlushBatchSize = 50;

        bool whisperReplies = true;
        bool sayReplies = true;
        bool yellReplies = true;
        bool partyReplies = true;
        bool raidReplies = true;
        bool guildReplies = true;
        bool officerReplies = false;
        bool worldReplies = true;
        bool customChannelReplies = false;
        bool npcReplies = true;
        bool disableRepliesInCombat = false;
        ResponderLimit maxResponders;
        float sayDistance = 25.0f;
        float yellDistance = 100.0f;
        float npcDistance = 25.0f;
        std::set<uint32_t> npcAllowedTypes = { 2, 3, 4, 5, 6, 7, 9 };
        bool npcAllowNeutralAndHostile = true;
        uint32_t npcFriendlyReplyChance = 100;
        uint32_t npcNeutralReplyChance = 50;
        uint32_t npcHostileReplyChance = 25;
        bool npcCombatStartEnabled = true;
        uint32_t npcCombatStartChance = 30;
        uint32_t npcCombatStartCooldownSeconds = 60;
        bool targetedNpcBotCommentsEnabled = true;
        uint32_t targetedNpcBotCommentChance = 15;
        uint32_t targetedNpcMaxBotComments = 1;
        bool npcMentionSuppressesDirectBotReply = true;
        uint32_t npcMentionBotDirectReplyChance = 0;
        bool npcReplyObserverEnabled = true;
        uint32_t npcReplyObserverChance = 25;
        uint32_t npcReplyObserverCooldownSeconds = 30;
        bool targetedBotObserverEnabled = true;
        uint32_t targetedBotCommentOnPlayerChance = 70;
        uint32_t targetedBotCommentOnReplyChance = 30;
        uint32_t targetedBotObserverCooldownSeconds = 30;
        bool exclusiveNameMentionResponder = true;
        int32_t candidateScoreDirectTarget = 100;
        int32_t candidateScoreNameMention = 80;
        int32_t candidateScoreUntargeted = 25;
        bool targetActiveSuppressionEnabled = true;
        uint32_t targetActiveChance = 60;
        uint32_t directAddressChance = 100;
        uint32_t nameMentionChance = 70;
        uint32_t overhearChance = 8;
        uint32_t sayConversationReplyWindowSeconds = 30;
        uint32_t sayConversationMaxTurns = 5;
        uint32_t partySpeakerRotationPenalty = 40;
        uint32_t playerReplyChanceSay = 90;
        uint32_t botReplyChanceSay = 10;
        uint32_t playerReplyChanceChannel = 60;
        uint32_t botReplyChanceChannel = 3;
        bool botReplyChanceChannelEarlyOut = true;
        uint32_t playerReplyChanceParty = 90;
        uint32_t botReplyChanceParty = 10;
        uint32_t playerReplyChanceGuild = 70;
        uint32_t botReplyChanceGuild = 5;
        uint32_t botToBotChatChance = 10;
        uint32_t rpgAiChatChance = 30;
        std::string worldChannelName = "World";
        std::vector<std::string> commandBlacklist;
        std::vector<std::string> commandIgnoreList;

        bool proximityEnabled = true;
        bool proximityPacingEnabled = true;
        float proximityPlayerDistance = 25.0f;
        float proximityInterNpcDistance = 25.0f;
        uint32_t proximityReplyDelayMinSeconds = 4;
        uint32_t proximityReplyDelayMaxSeconds = 9;
        uint32_t proximityMinimumGapSeconds = 60;
        uint32_t proximityPauseDuringPlayerChatSeconds = 15;
        uint32_t proximityOutdoorScanSeconds = 30;
        uint32_t proximityInstanceScanSeconds = 30;
        uint32_t proximityOutdoorChance = 15;
        uint32_t proximityInstanceChance = 100;
        uint32_t proximityConversationChance = 50;
        uint32_t proximityMinimumSpeakers = 2;
        uint32_t proximityMaximumSpeakers = 2;
        uint32_t proximityMaximumLines = 4;
        uint32_t proximityTurnGapSeconds = 6;
        uint32_t proximityReplyWindowSeconds = 30;
        uint32_t proximityMaximumReplyTurns = 5;
        uint32_t proximityEntityCooldownSeconds = 300;
        uint32_t proximityZoneFatigueScenes = 3;
        uint32_t proximityZoneFatigueDecayPercent = 20;
        bool proximityIncludeInstances = true;
        std::set<uint32_t> proximitySpeakerAllowEntries;
        std::set<uint32_t> proximitySpeakerDenyEntries;
        std::set<uint32_t> proximitySpeakerNonHumanoidAllowEntries;
        bool proximityExcludeGuardsAndServices = false;

        // NPC Solo Random Chatter (Section 14B)
        bool npcRandomEnabled = true;
        uint32_t npcRandomMinimumIntervalSeconds = 300;
        uint32_t npcRandomMaximumIntervalSeconds = 600;
        uint32_t npcRandomChance = 25;
        float npcRandomDistance = 25.0f;
        uint32_t npcRandomEntityCooldownSeconds = 900;
        bool npcRandomExcludeGuardsAndServices = false;
        std::vector<CategoryWeight> npcRandomCategoryWeights;
        std::vector<std::string> npcRandomPlayerInquiries;
        std::vector<std::string> npcRandomRumors;
        std::vector<std::string> npcRandomDailyLife;
        std::vector<std::string> npcRandomZoneLore;
        std::vector<std::string> npcRandomHumor;

        bool bossDialogueEnabled = true;
        uint32_t bossDialogueScanSeconds = 2;
        float bossDialogueMaximumDistance = 80.0f;
        float bossDialogueAggroMargin = 5.0f;
        uint32_t bossDialogueInitialDelayMinimumSeconds = 2;
        uint32_t bossDialogueInitialDelayMaximumSeconds = 6;
        uint32_t bossDialogueRepeatDelayMinimumSeconds = 20;
        uint32_t bossDialogueRepeatDelayMaximumSeconds = 60;
        uint32_t bossDialogueRepeatChance = 80;
        uint32_t bossDialogueRepeatChanceFloor = 10;
        uint32_t bossDialogueRepeatChanceDecayPercent = 50;
        uint32_t bossDialoguePresenceResetSeconds = 90;
        uint32_t bossDialogueDirectedReplyCooldownSeconds = 15;
        uint32_t bossDialogueMinimumWords = 5;
        uint32_t bossDialogueMaximumWords = 22;
        uint32_t bossDialogueMaximumCharacters = 180;
        std::set<uint32_t> bossDialogueAllowEntries;
        std::set<uint32_t> bossDialogueDenyEntries;

        bool groupChatterEnabled = true;
        bool groupPacingEnabled = true;
        uint32_t groupChatMinimumGapSeconds = 30;
        uint32_t groupReplyDelayMinSeconds = 4;
        uint32_t groupReplyDelayMaxSeconds = 8;
        uint32_t groupBotSpeakerCooldownSeconds = 60;
        uint32_t groupPauseDuringPlayerChatSeconds = 30;
        bool raidChatterEnabled = true;
        uint32_t groupChatterScanSeconds = 180;
        std::vector<CategoryWeight> groupCategoryWeights;
        uint32_t groupConversationChance = 40;
        uint32_t groupConversationMaximumLines = 4;
        uint32_t groupConversationMaximumParticipants = 2;
        uint32_t groupConversationMaximumReplyTurns = 2;
        uint32_t groupConversationTurnGapSeconds = 12;
        uint32_t groupConversationReplyWindowSeconds = 30;
        uint32_t groupDungeonEntryChance = 60;
        uint32_t groupDungeonEntryCooldownSeconds = 300;
        uint32_t groupBossPullChance = 50;
        uint32_t groupBossPullCooldownSeconds = 300;
        uint32_t groupBossKillChance = 80;
        uint32_t groupBossKillCooldownSeconds = 300;
        uint32_t groupWipeChance = 80;
        uint32_t groupWipeCooldownSeconds = 300;
        uint32_t groupCorpseRunChance = 40;
        uint32_t groupCorpseRunCooldownSeconds = 300;
        uint32_t groupResurrectChance = 50;
        uint32_t groupResurrectCooldownSeconds = 120;
        uint32_t groupDeathChance = 25;
        uint32_t groupDeathCooldownSeconds = 60;
        uint32_t groupKillChance = 2;
        uint32_t groupKillCooldownSeconds = 600;
        uint32_t groupLootUncommonChance = 0;
        uint32_t groupLootRareChance = 10;
        uint32_t groupLootEpicChance = 30;
        uint32_t groupLootLegendaryChance = 100;
        uint32_t groupLootCooldownSeconds = 120;
        uint32_t groupQuestAcceptChance = 25;
        uint32_t groupQuestObjectiveChance = 5;
        uint32_t groupQuestObjectiveDebounceSeconds = 300;
        uint32_t groupQuestCompleteChance = 25;
        uint32_t groupQuestCooldownSeconds = 60;
        uint32_t groupSpellCastChance = 1;
        uint32_t groupSpellCastCooldownSeconds = 600;
        uint32_t groupLowHealthChance = 40;
        uint32_t groupLowHealthThresholdPercent = 35;
        uint32_t groupLowHealthCooldownSeconds = 180;
        uint32_t groupLowManaChance = 30;
        uint32_t groupLowManaThresholdPercent = 20;
        uint32_t groupLowManaCooldownSeconds = 180;
        uint32_t groupNearbyObjectChance = 3;
        uint32_t groupNearbyObjectScanSeconds = 180;
        uint32_t groupNearbyObjectCooldownSeconds = 600;
        uint32_t groupBotQuestionChance = 1;
        uint32_t groupBotQuestionScanSeconds = 60;
        uint32_t groupBotQuestionCooldownSeconds = 300;
        uint32_t groupPlayerFollowupChance = 10;
        uint32_t groupPlayerFollowupCooldownSeconds = 120;
        uint32_t groupZoneChangeChance = 15;
        uint32_t groupZoneChangeCooldownSeconds = 180;
        uint32_t groupIdleChance = 2;
        uint32_t groupIdleCooldownSeconds = 300;
        uint32_t raidBattleCryChance = 40;
        uint32_t raidBattleCryCooldownSeconds = 300;
        uint32_t raidMoraleChance = 15;
        uint32_t raidMoraleScanSeconds = 120;
        uint32_t raidMoraleCooldownSeconds = 300;
        uint32_t raidIdleChance = 10;
        uint32_t raidIdleScanSeconds = 60;
        uint32_t raidIdleCooldownSeconds = 180;

        // Party delivery gate (PartyGate)
        bool partyGateEnabled = true;
        uint32_t partyGateFillerMinGapSeconds = 45;
        uint32_t partyGateContextualMinGapSeconds = 25;
        uint32_t partyGateResponsiveMinGapSeconds = 4;
        uint32_t partyGateUrgentMinGapSeconds = 0;
        uint32_t partyGatePreLLMDeferThresholdSeconds = 4;
        uint32_t partyGateMaxFillerDelaySeconds = 45;
        bool partyGateDebugLog = false;

        bool guildChatterEnabled = true;
        bool guildPacingEnabled = true;
        uint32_t guildChatMinimumGapSeconds = 60;
        uint32_t guildReplyDelayMinSeconds = 4;
        uint32_t guildReplyDelayMaxSeconds = 10;
        uint32_t guildBotSpeakerCooldownSeconds = 90;
        uint32_t guildPauseDuringPlayerChatSeconds = 60;
        uint32_t guildChatterScanSeconds = 60;
        uint32_t guildAmbientChance = 5;
        uint32_t guildAmbientCooldownSeconds = 900;
        uint32_t guildConversationChance = 60;
        uint32_t guildMaximumLines = 4;
        uint32_t guildMaximumParticipants = 2;
        uint32_t guildZoneNameChance = 15;
        uint32_t guildParticipantReferenceChance = 20;
        uint32_t guildHistoryContextChance = 25;
        uint32_t guildRecentSpeakerSuppressionSeconds = 30;
        uint32_t guildReplyDebounceSeconds = 5;
        bool guildLoginGreetingEnabled = true;
        uint32_t guildLoginGreetingChance = 35;
        uint32_t guildLoginGreetingCooldownSeconds = 1800;

        // Guild player-driven conversation controls
        bool guildPlayerRepliesEnabled = true;
        uint32_t guildPlayerRepliesDebounceSeconds = 5;
        uint32_t guildPlayerRepliesIdleSuppressionSeconds = 90;
        uint32_t guildPlayerRepliesMaxCandidates = 12;
        uint32_t guildPlayerRepliesMultiReplyChance = 20;
        uint32_t guildPlayerRepliesMultiAddressedBonus = 50;
        uint32_t guildPlayerRepliesConversationChance = 20;
        uint32_t guildPlayerRepliesMaxResponders = 2;
        uint32_t guildPlayerRepliesPlayerNameChance = 45;
        uint32_t guildPlayerRepliesCallbackChance = 25;
        uint32_t guildPlayerRepliesFollowupQuestionChance = 30;
        uint32_t guildPlayerRepliesRecentSpeakerPenalty = 60;
        uint32_t guildPlayerRepliesFirstDelayMinSeconds = 2;
        uint32_t guildPlayerRepliesFirstDelayMaxSeconds = 6;

        // Guild login greeting extensions
        uint32_t guildLoginGreetingQuickChance = 20;
        uint32_t guildLoginGreetingBusyChance = 25;
        uint32_t guildLoginGreetingRetryIntervalSeconds = 5;
        uint32_t guildLoginGreetingReadinessTimeoutSeconds = 90;
        uint32_t guildLoginGreetingMaxCandidates = 12;
        uint32_t guildLoginGreetingMultiReplyChance = 10;
        uint32_t guildLoginGreetingMaxResponders = 2;
        uint32_t guildLoginGreetingPlayerNameChance = 60;
        uint32_t guildLoginGreetingMaxCharacters = 100;
        bool guildPromptToneOnly = true;

        bool memoryEnabled = true;
        uint32_t memoryRetentionDays = 180;
        uint32_t memoryMaximumPerPair = 30;
        uint32_t memoryCacheMaximumPairs = 4096;
        uint32_t memoryMaximumPromptItems = 3;
        uint32_t memoryMaximumPromptCharacters = 600;
        uint32_t memoryRecallChance = 15;
        uint32_t memoryFirstMetChance = 20;
        uint32_t memoryPartyMemberChance = 25;
        uint32_t memoryBossKillChance = 50;
        uint32_t memoryQuestCompletedChance = 25;
        uint32_t memoryPvpKillChance = 20;
        uint32_t memoryWipeChance = 50;
        uint32_t memoryLevelUpChance = 40;
        uint32_t memoryDungeonCompletedChance = 30;
        uint32_t memoryDatabaseFlushSeconds = 5;
        uint32_t memoryDatabaseFlushBatchSize = 50;

        bool randomChatterEnabled = true;
        uint32_t randomMinimumIntervalSeconds = 180;
        uint32_t randomMaximumIntervalSeconds = 240;
        uint32_t randomFollowupChance = 8;
        uint32_t randomMaximumActors = 2;
        std::vector<std::string> randomScopes;
        std::vector<std::string> randomPrompts;
        std::vector<std::string> randomQuestions;
        std::vector<std::string> environmentPrompts;
        std::vector<std::string> guildPrompts;
        std::vector<std::string> worldPrompts;
        std::vector<CategoryWeight> randomCategoryWeights;

        bool generalChatPacingEnabled = true;
        uint32_t generalChatMinimumGapSeconds = 60;

        bool generalChatterEnabled = true;
        uint32_t generalTriggerIntervalSeconds = 30;
        uint32_t generalTriggerChance = 15;
        uint32_t generalCityMultiplier = 2;
        uint32_t generalConversationChance = 70;
        uint32_t generalConversationMaximumParticipants = 3;
        uint32_t generalConversationMaximumLines = 6;
        uint32_t generalReplyDelayMinSeconds = 5;
        uint32_t generalReplyDelayMaxSeconds = 14;
        std::string generalThemeMode = "auto";
        std::vector<CategoryWeight> generalThemeWeights;
        uint32_t generalBotSpeakerCooldownSeconds = 900;
        uint32_t generalPauseDuringPlayerChatSeconds = 10;

        bool environmentContextEnabled = true;
        float environmentContextDistance = 25.0f;
        uint32_t environmentMaximumCreatures = 5;
        uint32_t environmentMaximumItems = 8;
        bool environmentIncludeEquipment = true;
        bool environmentIncludeBackpack = false;
        bool environmentIncludeWeather = true;
        bool environmentIncludeTimeOfDay = true;
        bool environmentIncludeSubNames = true;

        bool eventChatterEnabled = true;
        bool eventAllowNpcSay = true;
        uint32_t eventMaximumSayNpcResponders = 1;
        uint32_t eventResponderChance = 15;
        uint32_t eventSelfCommentChance = 5;
        uint32_t eventMaximumResponders = 2;
        uint32_t eventCooldownSeconds = 300;
        bool eventExcludeGuardsAndServices = false;
        uint32_t eventNpcCooldownSeconds = 600;
        std::map<std::string, uint32_t> eventChances;
        std::vector<CategoryWeight> eventCategoryWeights;

        bool typingSimulationEnabled = true;
        uint32_t typingBaseDelayMilliseconds = 0;
        TypingDelayRange typingDelayPerCharacterMilliseconds;
        bool subtractGenerationTime = true;
        uint32_t maximumReplyCharacters = 80;
        uint32_t maximumReplyLines = 2;
        bool sentenceAwareSplitting = true;
        uint32_t questionSelfAnswerChance = 5;
        bool replyShortTurnTokenCapEnable = true;
        uint32_t replyShortTurnTokenCapMaxTokens = 25;

        uint32_t historyStorageMode = 2;
        uint32_t historyRamMaximumTurns = 6;
        uint32_t historyDatabaseMaximumTurns = 20;
        uint32_t historyTtlMinutes = 30;
        uint32_t historyDatabaseTtlMinutes = 10080;
        uint32_t historyMaximumCharacters = 2500;
        uint32_t historyMaximumConversations = 2048;
        uint32_t historyDatabaseFlushSeconds = 5;
        uint32_t historyDatabaseFlushBatchSize = 20;
        std::string historyHeaderTemplate;
        std::string historyLineTemplate;
        std::string historyFooterTemplate;

        bool surroundingChatEnabled = true;
        uint32_t surroundingChatMaximumLines = 8;
        uint32_t surroundingChatTtlMinutes = 5;
        uint32_t surroundingChatMaximumCharacters = 1200;
        uint32_t surroundingChatMaximumScopes = 512;

        bool snapshotEnabled = false;
        bool snapshotIncludeCombat = true;
        bool snapshotIncludeGroup = true;
        bool snapshotIncludeSpells = true;
        bool snapshotIncludeSpellsInParty = false;
        bool snapshotIncludeQuests = true;
        bool snapshotIncludeLineOfSight = true;
        bool snapshotIncludeNearbyPlayers = true;
        float snapshotDistance = 40.0f;
        uint32_t snapshotMaximumGroupMembers = 5;
        uint32_t snapshotMaximumSpells = 20;
        uint32_t snapshotMaximumQuests = 10;
        uint32_t snapshotMaximumCreatures = 10;
        uint32_t snapshotMaximumGameObjects = 8;
        uint32_t snapshotMaximumPlayers = 8;
        uint32_t snapshotMaximumCharacters = 3500;
        std::string snapshotPromptTemplate;
        uint32_t snapshotStorageMode = 0;
        uint32_t snapshotRamMaximumSnapshots = 3;
        uint32_t snapshotDatabaseMaximumSnapshots = 10;
        uint32_t snapshotHistoryTtlMinutes = 30;
        uint32_t snapshotDatabaseTtlMinutes = 10080;
        uint32_t snapshotHistoryMaximumCharacters = 1600;
        uint32_t snapshotHistoryMaximumActors = 2048;

        bool ragEnabled = false;
        std::string ragDirectory;
        uint32_t ragMaximumItems = 3;
        float ragSimilarityThreshold = 0.3f;
        uint32_t ragMaximumCharacters = 1200;
        bool ragReloadOnRestart = true;
        std::string ragPromptTemplate;

        bool addonEnabled = true;
        uint32_t addonMaximumRosterEntries = 200;

        // Barrens World Chat conversation configuration
        bool barrensEnabled = true;
        uint32_t barrensCheckIntervalSeconds = 60;
        uint32_t barrensStartChance = 12;
        uint32_t barrensCooldownMinSeconds = 900;
        uint32_t barrensCooldownMaxSeconds = 1800;
        uint32_t barrensFailureBackoffSeconds = 120;
        uint32_t barrensMinParticipants = 3;
        uint32_t barrensMaxParticipants = 5;
        uint32_t barrensMinMessages = 6;
        uint32_t barrensMaxMessages = 10;
        uint32_t barrensReplyDelayMinSeconds = 5;
        uint32_t barrensReplyDelayMaxSeconds = 14;
        uint32_t barrensMaxDurationSeconds = 240;
        uint32_t barrensParticipantCooldownSeconds = 900;
        uint32_t barrensTopicCooldownSeconds = 7200;
        uint32_t barrensMaxConsecutiveMessagesPerBot = 1;

        BarrensTaggedLevel barrensSaltLevel;
        BarrensTaggedLevel barrensSarcasmLevel;
        BarrensTaggedLevel barrensToxicityLevel;
        BarrensLevelWeights barrensSaltWeights = BarrensLevelWeights::DefaultSalt();
        BarrensLevelWeights barrensSarcasmWeights = BarrensLevelWeights::DefaultSarcasm();
        BarrensLevelWeights barrensToxicityWeights = BarrensLevelWeights::DefaultToxicity();
        uint32_t barrensToneRerollChance = 35;

        std::string barrensTopicMode = "auto";
        BarrensTopicSource barrensTopicSource = BarrensTopicSource::Hybrid;
        uint32_t barrensAITopicChance = 75;
        bool barrensAITopicFallbackToCurated = true;
        uint32_t barrensAITopicTimeoutSeconds = 15;
        uint32_t barrensAITopicMaxAttempts = 1;
        uint32_t barrensAITopicMaxTokens = 160;
        uint32_t barrensAITopicRecentTopics = 20;
        uint32_t barrensAITopicNoveltyWindowSeconds = 7200;

        BarrensBeatMode barrensBeatMode = BarrensBeatMode::Auto;
        std::vector<std::pair<BarrensBeat, uint32_t>> barrensBeatWeights = DefaultBarrensBeatWeights();
        BarrensProfanityMode barrensProfanityMode = BarrensProfanityMode::Auto;
        uint32_t barrensProfanityChance = 20;
        uint32_t barrensMaxMessageCharacters = 180;
        uint32_t barrensMaxContextMessages = 8;
        uint32_t barrensPauseDuringPlayerChatSeconds = 10;
        std::vector<std::pair<std::string, uint32_t>> barrensTopicWeights = DefaultBarrensTopicWeights();
        std::string chatCultureDirectory;
        uint32_t barrensAITopicInspirations = 3;
        uint32_t worldChatStyleExamples = 3;
        uint32_t chatCultureTopicChance = 80;
        bool directorEnabled = false;
        uint32_t directorIntervalSeconds = 60;
        uint32_t directorRegulars = 30;
        uint32_t directorReactDelaySeconds = 8;
        uint32_t directorMaxTokens = 700;
        uint32_t directorMaxCharacters = 120;
        bool directorGrounded = true;
        bool partyFinderBotPosts = false;     // tell the bot module about the director's LFM/LFG posts
        bool partyFinderPlayerPosts = false;  // tell the bot module about real players' LFM/LFG posts
        uint32_t partyFinderInBandPercent = 50; // share of new bot group posts a real player online can answer

        // 24. Stateful Conversation Threads, Multi-Addressed Intent & Cross-Channel Gossip
        bool threadsEnable = true;
        bool threadsPartyEnable = true;
        bool threadsSayEnable = true;
        bool threadsGuildEnable = true;
        bool threadsWorldEnable = false;
        uint32_t threadsDecayRate = 70;
        uint32_t threadsHighEnergyThreshold = 60;
        uint32_t threadsLowEnergyThreshold = 30;
        uint32_t threadsTopicHistorySize = 5;
        uint32_t threadsIdleTtlSeconds = 1800;

        bool multiAddressedEnable = true;
        bool multiAddressedPartyEnable = true;
        bool multiAddressedSayEnable = true;
        bool multiAddressedGuildEnable = true;
        bool multiAddressedWorldEnable = false;
        uint32_t multiAddressedPartyChance = 80;
        uint32_t multiAddressedSayChance = 60;
        uint32_t multiAddressedGuildChance = 70;
        uint32_t multiAddressedWorldChance = 20;
        uint32_t multiAddressedPartyMaxBots = 3;
        uint32_t multiAddressedSayMaxBots = 2;
        uint32_t multiAddressedGuildMaxBots = 3;
        uint32_t multiAddressedWorldMaxBots = 2;
        uint32_t multiAddressedStaggerMinSeconds = 3;
        uint32_t multiAddressedStaggerMaxSeconds = 6;

        bool gossipRelayEnable = true;
        bool gossipRelayPartyEnable = true;
        bool gossipRelaySayEnable = true;
        bool gossipRelayGuildEnable = true;
        uint32_t gossipRelayPartyChance = 20;
        uint32_t gossipRelaySayChance = 10;
        uint32_t gossipRelayGuildChance = 15;
        uint32_t gossipRelayCooldownSeconds = 600;

        // 25. Emotes and Conversation Facing
        bool emotesBotTalk = false;
        bool emotesNpcTalk = true;
        uint32_t emotesNpcTalkChance = 100;
        bool emotesGeneral = false;
        bool emotesListenerReactions = false;
        bool emotesRoleplayText = false;
        bool emotesNpcFaceTarget = true;
        uint32_t emotesNpcFaceDurationSeconds = 5;

        // 25B. Interactive 0-Token Emotes & Mood Spread
        bool emotesInteractiveEnable = false;
        uint32_t emotesInteractiveBotMirrorChance = 80;
        uint32_t emotesInteractiveBotMirrorCooldown = 15;
        uint32_t emotesInteractiveMoodSpreadChance = 50;
        bool emotesInteractiveNpcMirror = false;
        uint32_t emotesInteractiveNpcMirrorCooldown = 15;
        bool emotesInteractivePvPSpectator = false;

        static Config Load();
        std::string ResolveApiKey() const;
    };
}
