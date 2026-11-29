#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace AzerothVoices
{
    enum class ActorKind : uint8_t
    {
        PlayerBot,
        Creature
    };

    struct ExchangeId
    {
        uint32_t epoch = 0;
        uint32_t domain = 0; // 0 = General, 1 = Party, 2 = Guild, 3 = Proximity
        uint64_t id = 0;

        bool operator==(ExchangeId const& other) const
        {
            return epoch == other.epoch && domain == other.domain && id == other.id;
        }

        bool operator!=(ExchangeId const& other) const
        {
            return !(*this == other);
        }

        bool IsValid() const { return id != 0; }
    };


    enum class SpeakerKind : uint8_t
    {
        RealPlayer,
        PlayerBot,
        Creature
    };

    enum class ChatScope : uint8_t
    {
        Say,
        Yell,
        Whisper,
        Party,
        Raid,
        Guild,
        Officer,
        Channel,
        World
    };

    enum class RequestPriority : uint8_t
    {
        Ambient = 0,
        Nearby = 1,
        Group = 2,
        Direct = 3
    };

    enum class RequestKind : uint8_t
    {
        Dialogue,
        PersonalityGeneration,
        BarrensTopicGeneration,
        DirectorMinute
    };

    enum class EmoteGesture : uint32_t
    {
        None = 0,
        Talk = 1,        // EMOTE_ONESHOT_TALK
        Bow = 2,         // EMOTE_ONESHOT_BOW
        Cheer = 4,       // EMOTE_ONESHOT_CHEER
        Exclamation = 5, // EMOTE_ONESHOT_EXCLAMATION
        Question = 6,    // EMOTE_ONESHOT_QUESTION
        Laugh = 11,      // EMOTE_ONESHOT_LAUGH
        Applaud = 21     // EMOTE_ONESHOT_APPLAUD
    };

    struct ParsedEffects
    {
        bool hasSpeaker = false;
        EmoteGesture speaker = EmoteGesture::None;
        bool hasListener = false;
        EmoteGesture listener = EmoteGesture::None;
        bool hasRoleplay = false;
        std::string roleplay;

        bool Any() const { return hasSpeaker || hasListener || hasRoleplay; }
    };

    struct EffectsOffer
    {
        bool offerSpeaker = false;
        bool offerListener = false;
        bool offerRoleplay = false;

        bool Any() const { return offerSpeaker || offerListener || offerRoleplay; }
    };

    // Full: generate traits, tone, and background from scratch.
    // ReplaceTraits: three player-supplied traits are fixed and only tone and
    //                background are generated (the stock Chatter addon save).
    // BackgroundOnly: traits and tone are kept and only the background story is
    //                 regenerated.
    // ToneOnly: traits and background are kept and only the speaking tone is
    //           regenerated.
    enum class PersonalityGenerationMode : uint8_t
    {
        Full,
        ReplaceTraits,
        BackgroundOnly,
        ToneOnly
    };

    struct BotPersonality
    {
        uint64_t characterGuid = 0;
        std::string botName;
        std::vector<std::string> traits;
        std::string tone;
        std::string background;
        uint32_t backgroundMode = 0;
        uint32_t generationVersion = 0;
        uint64_t createdUnix = 0;
        uint64_t updatedUnix = 0;
    };

    struct SentimentKey
    {
        uint64_t actorGuid = 0;
        uint64_t targetGuid = 0;

        bool operator<(SentimentKey const& other) const
        {
            return actorGuid < other.actorGuid ||
                (actorGuid == other.actorGuid && targetGuid < other.targetGuid);
        }

        bool operator==(SentimentKey const& other) const
        {
            return actorGuid == other.actorGuid && targetGuid == other.targetGuid;
        }
    };

    struct SentimentRecord
    {
        SentimentKey key;
        int32_t score = 0;
        uint64_t createdUnix = 0;
        uint64_t updatedUnix = 0;
        uint64_t lastInteractionUnix = 0;
        uint64_t lastDecayUnix = 0;
        bool exists = false;
    };

    struct ActorSnapshot
    {
        ActorKind kind = ActorKind::PlayerBot;
        uint64_t guid = 0;
        uint64_t anchorPlayerGuid = 0;
        std::string name;
        std::string race;
        std::string className;
        std::string gender;
        std::string faction;
        std::string disposition;
        std::string guild;
        std::string groupStatus;
        std::string area;
        std::string zone;
        std::string map;
        std::string talentBuild;
        uint32_t level = 0;
        uint32_t mapId = 0;
        uint32_t areaId = 0;
        uint32_t zoneId = 0;
        // Creature-only snapshot metadata used by proximity and boss policy.
        uint32_t creatureEntry = 0;
        uint32_t creatureType = 0;
        uint32_t creatureRank = 0;
        uint32_t instanceId = 0;
        std::string role;
        std::string qualification;
        bool boss = false;
        bool guardOrService = false;
        bool staticSpawn = false;
        bool instance = false;
        bool inCombat = false;
    };

    struct SpeakerSnapshot
    {
        uint64_t guid = 0;
        std::string name;
        std::string race;
        std::string className;
        std::string gender;
        std::string faction;
        std::string guild;
        std::string groupStatus;
        uint32_t level = 0;
        uint32_t groupId = 0;
        uint32_t groupSubgroup = 0;
        uint32_t guildId = 0;
        bool isBot = false;
        uint64_t targetGuid = 0;
        std::string targetName;
        bool targetIsNpc = false;

        SpeakerKind ResolvedKind() const
        {
            // Creature speakers are value-snapshotted with the established NPC
            // race/class markers. Keep isBot for existing Manager call sites while
            // exposing one typed three-way participant distinction to new policy.
            if (race == "NPC" || className == "NPC")
                return SpeakerKind::Creature;
            return isBot ? SpeakerKind::PlayerBot : SpeakerKind::RealPlayer;
        }
    };

    struct HistoryTurn
    {
        std::string speakerMessage;
        std::string actorReply;
        std::chrono::steady_clock::time_point created;
        uint64_t createdUnix = 0;
    };

    struct RecentChatLine
    {
        uint64_t speakerGuid = 0;
        std::string speakerName;
        std::string message;
        std::chrono::steady_clock::time_point created;
    };

    struct SnapshotRecord
    {
        std::string text;
        std::chrono::steady_clock::time_point created;
        uint64_t createdUnix = 0;
    };

    struct ChatRequest
    {
        bool languageActive = false, languageClassify = false, languageAccepted = true;
        std::string languageSecondary, languagePrevious, languageKey;
        uint32_t languageEpoch = 0;
        char languageDecision = 0;

        uint64_t id = 0;
        RequestKind kind = RequestKind::Dialogue;
        RequestPriority priority = RequestPriority::Ambient;
        ActorSnapshot actor;
        SpeakerSnapshot speaker;
        BotPersonality personality;
        SentimentRecord sentiment;
        ChatScope scope = ChatScope::Say;
        std::string channelName;
        std::string trigger;
        std::string incomingMessage;
        std::string systemPrompt;
        std::string userPrompt;
        std::string context;
        std::string currentSnapshot;
        std::string personalityBlock;
        std::string sentimentBlock;
        std::string sentimentTargetName;
        std::string historyKey;
        std::string scopeKey;
        std::string pacingKey;
        ExchangeId exchangeId;
        // Progressive subsystem ownership: proximity scenes and boss dialogue
        // keep their own state instead of reusing generic ambient follow-ups.
        uint64_t sceneId = 0;
        uint32_t sceneLineIndex = 0;
        bool proximityScene = false;
        bool proximityConversation = false;
        bool bossLine = false;
        bool bossAutomatic = false;
        bool bossDirected = false;
        std::string bossKey;
        std::string bossName;
        std::string bossSubName;
        std::string bossLoreContext;
        // Group/raid chatter and the deterministic memory block.
        bool groupChatter = false;
        bool groupConversation = false;
        uint64_t groupConversationId = 0;
        uint32_t groupId = 0;
        uint32_t groupSubgroup = 0;
        uint32_t guildId = 0;
        std::string memoryBlock;
        std::string memoryTargetName;
        // Targeted NPC conversation observer.
        bool targetedNpcObserver = false;
        ActorSnapshot targetedNpc;
        // Targeted PlayerBot conversation observer.
        bool targetedBotObserver = false;
        ActorSnapshot targetedBot;
        // Guild player-reply controls
        bool guildPlayerReply = false;
        bool guildAddressByName = false;
        bool guildFollowupQuestion = false;
        std::string guildPlayerName;
        std::string guildCallbackTopic;
        uint32_t guildInitialDelaySeconds = 0;
        // General ambient World Chat conversation fields
        bool generalConversation = false;
        uint64_t generalConversationId = 0;
        uint32_t generalInitialDelaySeconds = 0;
        // Barrens World Chat conversation fields
        bool barrensScene = false;
        bool directorLine = false;
        uint64_t barrensSceneId = 0;
        uint32_t barrensTurnIndex = 0;
        uint32_t barrensEpoch = 0;
        std::string barrensAudienceKey;
        std::string barrensTopicFingerprint;

        // Addon-driven personality work.
        bool addonRequest = false;
        PersonalityGenerationMode personalityMode = PersonalityGenerationMode::Full;
        BotPersonality personalityFixed;
        uint32_t maxTokensOverride = 0;
        uint32_t maxLinesOverride = 0;
        uint32_t sentimentDeltaLimit = 0;
        int32_t sentimentDelta = 0;
        bool personalityGenerationNeeded = false;
        // Set only for the single retry after an official provider rejects the
        // thinking control itself.
        bool suppressReasoning = false;
        bool sentimentTracked = false;
        bool sentimentDeltaAvailable = false;
        bool ambient = false;
        bool allowFollowup = false;
        uint32_t conversationDepth = 1;
        EffectsOffer effectsOffer;
        ParsedEffects parsedEffects;
        std::chrono::steady_clock::time_point created;
        std::chrono::steady_clock::time_point expires;
    };

    struct ChatCompletion
    {
        ChatRequest request;
        bool success = false;
        int httpStatus = 0;
        std::string responseText;
        ParsedEffects effects;
        std::string rawResponse;
        std::string error;
        uint32_t elapsedMilliseconds = 0;
        uint32_t httpAttemptCount = 0;
    };

    struct ScheduledLine
    {
        ChatRequest request;
        std::string text;
        std::chrono::steady_clock::time_point due;
        bool firstLine = false;
        bool lastLine = false;
        size_t lineIndex = 0;
        size_t lineCount = 1;
        bool waitForOwner = false;
    };
}
