#include "AzerothVoicesManager.h"
#include "AzerothVoicesEmotes.h"
#include "AzerothVoicesLanguage.h"

#include "AzerothVoicesAddon.h"
#include "AzerothVoicesBossDialogue.h"
#include "AzerothVoicesPersonality.h"
#include "AzerothVoicesProximity.h"
#include "AzerothVoicesProvider.h"
#include "AzerothVoicesReasoning.h"
#include "AzerothVoicesSentiment.h"
#include "AzerothVoicesSocial.h"
#include "AuctionHouse/AuctionHouseMgr.h"

#include "Cell.h"
#include "CellImpl.h"
#include "Channel.h"
#include "AzerothVoicesChannelMembership.h"
#include "ChannelMgr.h"
#include "Chat.h"
#include "Creature.h"
#include "Database/DatabaseEnv.h"
#include "Database/DBCStores.h"
#include "GameEventMgr.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Group.h"
#include "Guild.h"
#include "GuildMgr.h"
#include "GameObject.h"
#include "Item.h"
#include "Log.h"
#include "Map.h"
#include "MapManager.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
#include "ReputationMgr.h"
#include "ScriptMgr.h"
#include "ScriptObjects.h"
#include "AzerothVoicesGroupIntent.h"
#include "AzerothVoicesInBand.h"
#include "SharedDefines.h"
#include "SpellMgr.h"
#include "WorldPacket.h"
#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <list>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>

namespace AzerothVoices
{
    struct Manager::Candidate
    {
        ActorSnapshot actor;
        uint32_t chance = 0;
        int score = 0;
    };

    struct Manager::RagItem
    {
        std::string id;
        std::string title;
        std::string category;
        std::string source;
        std::vector<std::string> keywords;
        std::set<std::string> keywordWords;
        std::set<std::string> headingWords;
        std::set<std::string> contentWords;
        std::string text;
    };

    namespace
    {
        using Clock = std::chrono::steady_clock;
        namespace fs = std::filesystem;
        using Json = nlohmann::json;
        constexpr size_t MaximumPersonalityCacheEntries = 2048;
        constexpr uint64_t SecondsPerDay = 24 * 60 * 60;
        constexpr uint32_t SentimentNeutralRetentionDays = 90;

        uint64_t UnixNow()
        {
            return static_cast<uint64_t>(std::time(nullptr));
        }

        std::mt19937& RandomEngine()
        {
            static thread_local std::mt19937 engine(std::random_device{}());
            return engine;
        }

        uint32_t RandomUInt(uint32_t minimum, uint32_t maximum)
        {
            if (maximum <= minimum)
                return minimum;
            return std::uniform_int_distribution<uint32_t>(minimum, maximum)(RandomEngine());
        }

        bool Roll(uint32_t chance)
        {
            return chance >= 100 || (chance > 0 && RandomUInt(1, 100) <= chance);
        }

        bool IsOnlineRealPlayer(Player const* player)
        {
            return player && player->IsInWorld() && player->GetSession() &&
                !Script_IsAIControlled(player);
        }

        bool IsDirectSentimentConversation(Player const* actor, Player const* target,
                                           ChatScope scope, std::string const& message)
        {
            if (!actor || !actor->IsInWorld() || !Script_IsAIControlled(actor) ||
                !IsOnlineRealPlayer(target))
                return false;

            if (scope == ChatScope::Whisper)
                return true;

            bool const named = IsExplicitPlayerBotNameMention(message, actor->GetName());
            if (scope == ChatScope::Say || scope == ChatScope::World)
                return named;
            if (scope != ChatScope::Party)
                return false;

            Group const* group = target->GetGroup();
            if (!group || actor->GetGroup() != group || !group->SameSubGroup(target, actor))
                return false;

            uint32_t playerBotsInSubgroup = 0;
            uint8_t const subgroup = group->GetMemberGroup(target->GetObjectGuid());
            for (Group::MemberSlot const& slot : group->GetMemberSlots())
            {
                if (slot.group != subgroup)
                    continue;
                Player* member = ObjectAccessor::FindPlayer(slot.guid);
                if (!member || !member->IsInWorld() || !Script_IsAIControlled(member))
                    continue;
                if (++playerBotsInSubgroup > 1)
                    break;
            }
            return playerBotsInSubgroup == 1 || named;
        }

        Player* FindOnlineRealPlayer()
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (IsOnlineRealPlayer(player))
                    return player;
            }
            return nullptr;
        }

        Player* FindNearbyRealPlayer(WorldObject const* center, float distance)
        {
            if (!center || !center->IsInWorld())
                return nullptr;

            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (!IsOnlineRealPlayer(player) || player == center ||
                    player->GetInstanceId() != center->GetInstanceId() ||
                    player->GetMapId() != center->GetMapId())
                    continue;
                if (center->IsWithinDistInMap(player, distance, false))
                    return player;
            }
            return nullptr;
        }

        bool HasNearbyRealPlayer(WorldObject const* center, float distance)
        {
            return FindNearbyRealPlayer(center, distance) != nullptr;
        }

        enum class NpcEligibilityResult : uint8_t
        {
            Eligible,
            Invalid,
            Temporary,
            Filtered,
            Neutral,
            Hostile,
            NoHumanNearby,
            Boss
        };

        enum class NpcDisposition : uint8_t
        {
            Friendly,
            Neutral,
            Hostile
        };

        NpcDisposition ClassifyNpcDisposition(Creature const* creature,
                                              WorldObject const* counterpart)
        {
            ReputationRank const reaction = creature && counterpart
                ? creature->GetReactionTo(counterpart) : REP_NEUTRAL;
            if (reaction >= REP_FRIENDLY)
                return NpcDisposition::Friendly;
            if (reaction == REP_NEUTRAL)
                return NpcDisposition::Neutral;
            return NpcDisposition::Hostile;
        }

        std::string NpcDispositionName(NpcDisposition disposition)
        {
            switch (disposition)
            {
                case NpcDisposition::Friendly:
                    return "friendly";
                case NpcDisposition::Neutral:
                    return "neutral";
                case NpcDisposition::Hostile:
                    return "hostile";
            }
            return "neutral";
        }

        uint32_t NpcDispositionReplyChance(NpcDisposition disposition, Config const& config)
        {
            switch (disposition)
            {
                case NpcDisposition::Friendly:
                    return config.npcFriendlyReplyChance;
                case NpcDisposition::Neutral:
                    return config.npcNeutralReplyChance;
                case NpcDisposition::Hostile:
                    return config.npcHostileReplyChance;
            }
            return config.npcNeutralReplyChance;
        }

        ReputationRank NpcPlayableFactionReaction(Creature const* creature)
        {
            FactionTemplateEntry const* creatureFaction = creature
                ? creature->GetFactionTemplateEntry() : nullptr;
            if (!creatureFaction)
                return REP_NEUTRAL;

            bool hostileToPlayableFaction = false;
            if (FactionEntry const* reputationFaction =
                    sObjectMgr.GetFactionEntry(creatureFaction->faction))
            {
                if (reputationFaction->CanHaveReputation())
                {
                    for (uint8 race = 1; race < MAX_RACES; ++race)
                    {
                        uint32 const raceMask = 1u << (race - 1);
                        if (!(RACEMASK_ALL_PLAYABLE & raceMask))
                            continue;
                        for (uint8 playerClass = 1; playerClass < MAX_CLASSES; ++playerClass)
                        {
                            uint32 const classMask = 1u << (playerClass - 1);
                            if (!(CLASSMASK_ALL_PLAYABLE & classMask))
                                continue;
                            int const index = reputationFaction->GetIndexFitTo(raceMask, classMask);
                            ReputationRank rank = index >= 0
                                ? ReputationMgr::ReputationToRank(reputationFaction->BaseRepValue[index])
                                : REP_NEUTRAL;
                            if (index >= 0 &&
                                (reputationFaction->ReputationFlags[index] & FACTION_FLAG_AT_WAR))
                                rank = std::min(rank, REP_NEUTRAL);
                            if (rank >= REP_FRIENDLY)
                                return REP_FRIENDLY;
                            if (rank < REP_NEUTRAL)
                                hostileToPlayableFaction = true;
                        }
                    }
                    return hostileToPlayableFaction ? REP_HOSTILE : REP_NEUTRAL;
                }
            }

            for (uint8 race = 1; race < MAX_RACES; ++race)
            {
                if (!(RACEMASK_ALL_PLAYABLE & (1u << (race - 1))))
                    continue;
                FactionTemplateEntry const* playableFaction = sObjectMgr.GetFactionTemplateEntry(
                    Player::GetFactionForRace(race));
                if (!playableFaction)
                    continue;
                if (creatureFaction->IsHostileTo(*playableFaction))
                    hostileToPlayableFaction = true;
                else if (creatureFaction->IsFriendlyTo(*playableFaction) ||
                         playableFaction->IsFriendlyTo(*creatureFaction))
                    return REP_FRIENDLY;
            }
            return hostileToPlayableFaction ? REP_HOSTILE : REP_NEUTRAL;
        }

        BossClassification ClassifyCreatureBoss(Creature const* creature, Config const& config)
        {
            if (!creature || !creature->GetCreatureInfo())
                return BossClassification();
            CreatureInfo const* info = creature->GetCreatureInfo();
            Map const* map = creature->FindMap();
            bool const inDungeonOrRaid = map && map->IsDungeon();
            return ClassifyBoss(info->entry, info->rank, info->flags_extra, inDungeonOrRaid,
                config.bossDialogueAllowEntries.count(info->entry) != 0,
                config.bossDialogueDenyEntries.count(info->entry) != 0);
        }

        NpcEligibilityResult EvaluateNpcSpeaker(Creature const* creature, float observerDistance,
                                                Config const& config)
        {
            if (!creature || !creature->IsInWorld() || !creature->IsAlive() ||
                !creature->GetCreatureInfo())
                return NpcEligibilityResult::Invalid;
            if (creature->IsPet() || creature->IsTotem() || creature->IsTemporarySummon() ||
                creature->IsCharmed() || !creature->GetCharmerOrOwnerGuid().IsEmpty() ||
                creature->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_PLAYER_CONTROLLED | UNIT_FLAG_POSSESSED) ||
                creature->IsTrigger() || IsCreatureCritter(creature) ||
                !creature->HasStaticDBSpawnData())
                return NpcEligibilityResult::Temporary;

            if (!config.npcAllowedTypes.count(creature->GetCreatureInfo()->type))
                return NpcEligibilityResult::Filtered;

            // A classified boss has exactly one owner: the pre-aggro boss
            // subsystem. Ordinary ambient, event, combat-start, and proximity
            // paths must stay silent for it even though it is a static,
            // allowed-type creature.
            if (ClassifyCreatureBoss(creature, config).boss)
                return NpcEligibilityResult::Boss;

            ReputationRank const reaction = NpcPlayableFactionReaction(creature);
            if (reaction == REP_NEUTRAL && !config.npcAllowNeutralAndHostile)
                return NpcEligibilityResult::Neutral;
            if (reaction < REP_NEUTRAL && !config.npcAllowNeutralAndHostile)
                return NpcEligibilityResult::Hostile;
            if (!HasNearbyRealPlayer(creature, observerDistance))
                return NpcEligibilityResult::NoHumanNearby;
            return NpcEligibilityResult::Eligible;
        }

        std::string CreatureRoleName(Creature const* creature)
        {
            if (!creature)
                return "";
            if (creature->IsGuard())
                return "guard";
            if (creature->IsVendor())
                return "vendor";
            if (creature->IsTrainer())
                return "trainer";
            if (creature->IsQuestGiver())
                return "quest giver";
            if (creature->IsInnkeeper())
                return "innkeeper";
            if (creature->IsTaxi())
                return "flight master";
            if (creature->IsBanker())
                return "banker";
            if (creature->IsBattleMaster())
                return "battlemaster";
            if (creature->IsSpiritService())
                return "spirit healer";
            if (creature->IsAuctioner())
                return "auctioneer";
            if (creature->IsArmorer())
                return "repairer";
            if (creature->IsGuildMaster())
                return "guild master";
            if (creature->IsGossip())
                return "gossip";
            return "ordinary";
        }

        bool IsGuardOrInteractiveRole(Creature const* creature)
        {
            if (!creature)
                return true;
            return creature->IsGuard() || creature->IsServiceProvider() ||
                creature->IsGossip() || creature->IsQuestGiver() ||
                creature->IsSpiritService() || creature->IsArmorer() ||
                creature->IsAuctioner() || creature->IsGuildMaster() ||
                creature->IsTabardDesigner();
        }

        std::string InstanceIdentity(uint32_t mapId, uint32_t instanceId)
        {
            return std::to_string(mapId) + ':' + std::to_string(instanceId);
        }

        uint32_t CurrentInstanceId(WorldObject const* object)
        {
            if (!object)
                return 0;
            Map const* map = object->FindMap();
            return map ? map->GetInstanceId() : 0;
        }

        // Ordered proximity policy for one live creature. Every rejection reason
        // is returned so telemetry can explain which rule won.
        ProximitySpeakerDecision EvaluateProximityCreature(Creature const* creature,
                                                           Config const& config,
                                                           bool isNpcRandom = false)
        {
            ProximitySpeakerInput input;
            CreatureInfo const* info = creature ? creature->GetCreatureInfo() : nullptr;
            input.safetyExcluded = !creature || !info || !creature->IsInWorld() ||
                !creature->IsAlive() || creature->IsPet() || creature->IsTotem() ||
                creature->IsTemporarySummon() || creature->IsCharmed() ||
                !creature->GetCharmerOrOwnerGuid().IsEmpty() ||
                creature->HasFlag(UNIT_FIELD_FLAGS, UNIT_FLAG_PLAYER_CONTROLLED | UNIT_FLAG_POSSESSED) ||
                creature->IsTrigger() || IsCreatureCritter(creature) || !creature->HasStaticDBSpawnData();
            if (input.safetyExcluded)
                return EvaluateProximitySpeaker(input);

            input.denied = config.proximitySpeakerDenyEntries.count(info->entry) != 0;
            input.boss = ClassifyCreatureBoss(creature, config).boss;
            bool const excludeGuards = isNpcRandom
                ? config.npcRandomExcludeGuardsAndServices
                : config.proximityExcludeGuardsAndServices;
            input.guardOrService = excludeGuards && IsGuardOrInteractiveRole(creature);
            input.creatureTypeKnown = true;
            input.humanoid = info->type == CREATURE_TYPE_HUMANOID;
            input.allowListEmpty = config.proximitySpeakerAllowEntries.empty();
            input.entryAllowed = config.proximitySpeakerAllowEntries.count(info->entry) != 0;
            input.entryAllowedAsNonHumanoid =
                config.proximitySpeakerNonHumanoidAllowEntries.count(info->entry) != 0;
            return EvaluateProximitySpeaker(input);
        }

        Player* FindOnlineRealGuildAudience(uint32_t guildId, ChatScope scope,
                                            Player const* excludedPlayer = nullptr)
        {
            if (!guildId)
                return nullptr;
            Guild* guild = sGuildMgr.GetGuildById(guildId);
            if (!guild)
                return nullptr;

            uint32 const listenRight = scope == ChatScope::Officer
                ? GR_RIGHT_OFFCHATLISTEN : GR_RIGHT_GCHATLISTEN;
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (player != excludedPlayer && IsOnlineRealPlayer(player) &&
                    player->GetGuildId() == guildId &&
                    guild->HasRankRight(player->GetRank(), listenRight))
                    return player;
            }
            return nullptr;
        }

        Player* FindOnlineRealGuildAudience(Player const* speaker, ChatScope scope)
        {
            return speaker
                ? FindOnlineRealGuildAudience(speaker->GetGuildId(), scope, speaker)
                : nullptr;
        }

        Player* FindOnlineRealGroupAudience(Player const* speaker, ChatScope scope)
        {
            Group const* group = speaker ? speaker->GetGroup() : nullptr;
            if (!group)
                return nullptr;

            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (player == speaker || !IsOnlineRealPlayer(player) || player->GetGroup() != group)
                    continue;
                if (scope == ChatScope::Raid ||
                    group->GetMemberGroup(player->GetObjectGuid()) ==
                        group->GetMemberGroup(speaker->GetObjectGuid()))
                    return player;
            }
            return nullptr;
        }

        bool HasRealPlayerAudience(Player* speaker, ChatScope scope,
                                   std::string const& channelName, float localDistance)
        {
            if (!speaker || !speaker->IsInWorld())
                return false;
            if (scope == ChatScope::Whisper)
                return false;
            if (scope == ChatScope::Say || scope == ChatScope::Yell)
                return HasNearbyRealPlayer(speaker, localDistance);
            if (scope == ChatScope::World)
                return FindOnlineRealPlayer() != nullptr;
            if (scope == ChatScope::Guild || scope == ChatScope::Officer)
                return FindOnlineRealGuildAudience(speaker, scope) != nullptr;
            if (scope == ChatScope::Party || scope == ChatScope::Raid)
                return FindOnlineRealGroupAudience(speaker, scope) != nullptr;

            Channel* channel = nullptr;
            if (scope == ChatScope::Channel)
            {
                ChannelMgr* manager = channelMgr(speaker->GetTeam());
                channel = manager ? manager->GetChannel(channelName, nullptr, false) : nullptr;
                if (!channel)
                    return false;
            }
            else
                return false;

            if (channel && channel->GetNumPlayers() > 0)
            {
                std::string const normalizedChannel = ChannelMembership::Normalize(channelName);
                HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
                for (auto const& entry : sObjectAccessor.GetPlayers())
                {
                    Player* player = entry.second;
                    if (!player || !player->IsInWorld() || !player->GetSession())
                        continue;
                    if (!Script_IsAIControlled(player) && ChannelMembership::ContainsNormalized(player->GetObjectGuid().GetRawValue(), normalizedChannel))
                        return true;
                }
                return false;
            }

            return false;
        }

        class BoundedCreatureRangeCheck
        {
        public:
            BoundedCreatureRangeCheck(WorldObject const* focus, float range, size_t maximum)
                : m_focus(focus), m_range(range), m_maximum(maximum) {}
            WorldObject const& GetFocusObject() const { return *m_focus; }
            bool operator()(Creature* creature)
            {
                if (!creature || m_accepted >= m_maximum || !m_focus->IsWithinDist(creature, m_range, false))
                    return false;
                ++m_accepted;
                return true;
            }
        private:
            WorldObject const* m_focus;
            float m_range;
            size_t m_maximum;
            size_t m_accepted = 0;
        };

        class BoundedGameObjectRangeCheck
        {
        public:
            BoundedGameObjectRangeCheck(WorldObject const* focus, float range, size_t maximum)
                : m_focus(focus), m_range(range), m_maximum(maximum) {}
            WorldObject const& GetFocusObject() const { return *m_focus; }
            bool operator()(GameObject* object)
            {
                if (!object || m_accepted >= m_maximum || !m_focus->IsWithinDist(object, m_range, false))
                    return false;
                ++m_accepted;
                return true;
            }
        private:
            WorldObject const* m_focus;
            float m_range;
            size_t m_maximum;
            size_t m_accepted = 0;
        };

        class BoundedPlayerRangeCheck
        {
        public:
            BoundedPlayerRangeCheck(WorldObject const* focus, float range, size_t maximum)
                : m_focus(focus), m_range(range), m_maximum(maximum) {}
            WorldObject const& GetFocusObject() const { return *m_focus; }
            bool operator()(Player* player)
            {
                if (!player || m_accepted >= m_maximum || !player->IsAlive() ||
                    !m_focus->IsWithinDistInMap(player, m_range))
                    return false;
                ++m_accepted;
                return true;
            }
        private:
            WorldObject const* m_focus;
            float m_range;
            size_t m_maximum;
            size_t m_accepted = 0;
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

        void ReplaceAll(std::string& value, std::string const& from, std::string const& to)
        {
            if (from.empty())
                return;
            size_t position = 0;
            while ((position = value.find(from, position)) != std::string::npos)
            {
                value.replace(position, from.size(), to);
                position += to.size();
            }
        }

        std::string SanitizeEndpoint(std::string endpoint)
        {
            size_t const scheme = endpoint.find("://");
            size_t const authorityBegin = scheme == std::string::npos ? 0 : scheme + 3;
            size_t const pathBegin = endpoint.find('/', authorityBegin);
            size_t const authorityEnd = pathBegin == std::string::npos ? endpoint.size() : pathBegin;
            size_t const at = endpoint.rfind('@', authorityEnd);
            if (at != std::string::npos && at >= authorityBegin)
                endpoint.erase(authorityBegin, at - authorityBegin + 1);
            size_t const query = endpoint.find('?');
            if (query != std::string::npos)
                endpoint.replace(query, std::string::npos, "?[REDACTED]");
            size_t const fragment = endpoint.find('#');
            if (fragment != std::string::npos)
                endpoint.erase(fragment);
            return endpoint;
        }

        std::string RedactSecrets(Config const& config, std::string value)
        {
            std::string const apiKey = config.ResolveApiKey();
            if (!apiKey.empty())
                ReplaceAll(value, apiKey, "[REDACTED]");
            return value;
        }

        bool IsLocalEndpoint(std::string endpoint)
        {
            endpoint = Lower(std::move(endpoint));
            return endpoint.find("http://localhost") == 0 ||
                   endpoint.find("http://127.0.0.1") == 0 ||
                   endpoint.find("http://[::1]") == 0;
        }

        std::string RaceName(uint8_t race)
        {
            switch (race)
            {
                case RACE_HUMAN: return "human";
                case RACE_ORC: return "orc";
                case RACE_DWARF: return "dwarf";
                case RACE_NIGHTELF: return "night elf";
                case RACE_UNDEAD: return "undead";
                case RACE_TAUREN: return "tauren";
                case RACE_GNOME: return "gnome";
                case RACE_TROLL: return "troll";
                case RACE_GOBLIN: return "goblin";
                case RACE_HIGH_ELF: return "high elf";
                default: return "unknown race";
            }
        }

        std::string ClassName(uint8_t playerClass)
        {
            switch (playerClass)
            {
                case CLASS_WARRIOR: return "warrior";
                case CLASS_PALADIN: return "paladin";
                case CLASS_HUNTER: return "hunter";
                case CLASS_ROGUE: return "rogue";
                case CLASS_PRIEST: return "priest";
                case CLASS_SHAMAN: return "shaman";
                case CLASS_MAGE: return "mage";
                case CLASS_WARLOCK: return "warlock";
                case CLASS_DRUID: return "druid";
                default: return "adventurer";
            }
        }

        char const* TalentTreeName(uint8_t playerClass, uint32_t tab)
        {
            static char const* const warrior[] = { "arms", "fury", "protection" };
            static char const* const paladin[] = { "holy", "protection", "retribution" };
            static char const* const hunter[] = { "beast mastery", "marksmanship", "survival" };
            static char const* const rogue[] = { "assassination", "combat", "subtlety" };
            static char const* const priest[] = { "discipline", "holy", "shadow" };
            static char const* const shaman[] = { "elemental", "enhancement", "restoration" };
            static char const* const mage[] = { "arcane", "fire", "frost" };
            static char const* const warlock[] = { "affliction", "demonology", "destruction" };
            static char const* const druid[] = { "balance", "feral combat", "restoration" };
            if (tab > 2)
                return "undeveloped";
            switch (playerClass)
            {
                case CLASS_WARRIOR: return warrior[tab];
                case CLASS_PALADIN: return paladin[tab];
                case CLASS_HUNTER: return hunter[tab];
                case CLASS_ROGUE: return rogue[tab];
                case CLASS_PRIEST: return priest[tab];
                case CLASS_SHAMAN: return shaman[tab];
                case CLASS_MAGE: return mage[tab];
                case CLASS_WARLOCK: return warlock[tab];
                case CLASS_DRUID: return druid[tab];
                default: return "undeveloped";
            }
        }

        std::string TalentBuild(Player const* player)
        {
            if (!player)
                return "unknown";
            std::array<uint32_t, 3> points = { 0, 0, 0 };
            uint32_t const classMask = player->GetClassMask();
            for (uint32_t i = 0; i < sTalentStore.GetNumRows(); ++i)
            {
                TalentEntry const* talent = sTalentStore.LookupEntry(i);
                if (!talent)
                    continue;
                TalentTabEntry const* tab = sTalentTabStore.LookupEntry(talent->TalentTab);
                if (!tab || !(classMask & tab->ClassMask) || tab->tabpage > 2)
                    continue;
                for (int rank = MAX_TALENT_RANK - 1; rank >= 0; --rank)
                    if (talent->RankID[rank] && player->HasSpell(talent->RankID[rank]))
                    {
                        points[tab->tabpage] += static_cast<uint32_t>(rank + 1);
                        break;
                    }
            }

            uint32_t dominant = 0;
            if (points[1] > points[dominant])
                dominant = 1;
            if (points[2] > points[dominant])
                dominant = 2;
            std::ostringstream result;
            uint32_t const total = points[0] + points[1] + points[2];
            if (!total)
                result << "no developed " << ClassName(player->GetClass()) << " specialization yet";
            else
                result << TalentTreeName(player->GetClass(), dominant) << ' ' << ClassName(player->GetClass());
            result << " (" << points[0] << '/' << points[1] << '/' << points[2] << ')';
            return result.str();
        }

        std::string GenderName(uint8_t gender)
        {
            if (gender == GENDER_MALE)
                return "male";
            if (gender == GENDER_FEMALE)
                return "female";
            return "unknown gender";
        }

        std::string TeamName(Team team)
        {
            if (team == ALLIANCE)
                return "Alliance";
            if (team == HORDE)
                return "Horde";
            return "neutral";
        }

        char const* GameObjectTypeName(GameobjectTypes type)
        {
            switch (type)
            {
                case GAMEOBJECT_TYPE_DOOR: return "door";
                case GAMEOBJECT_TYPE_BUTTON: return "button";
                case GAMEOBJECT_TYPE_QUESTGIVER: return "quest object";
                case GAMEOBJECT_TYPE_CHEST: return "chest";
                case GAMEOBJECT_TYPE_TRAP: return "trap";
                case GAMEOBJECT_TYPE_CHAIR: return "chair";
                case GAMEOBJECT_TYPE_SPELL_FOCUS: return "spell focus";
                case GAMEOBJECT_TYPE_TEXT: return "readable object";
                case GAMEOBJECT_TYPE_GOOBER: return "interactive object";
                case GAMEOBJECT_TYPE_TRANSPORT:
                case GAMEOBJECT_TYPE_MO_TRANSPORT: return "transport";
                case GAMEOBJECT_TYPE_FISHINGNODE: return "fishing node";
                case GAMEOBJECT_TYPE_SUMMONING_RITUAL: return "summoning ritual";
                case GAMEOBJECT_TYPE_MAILBOX: return "mailbox";
                case GAMEOBJECT_TYPE_AUCTIONHOUSE: return "auction house";
                case GAMEOBJECT_TYPE_MEETINGSTONE: return "meeting stone";
                case GAMEOBJECT_TYPE_FISHINGHOLE: return "fishing pool";
                default: return "world object";
            }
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

        std::string ActorKindName(ActorKind kind)
        {
            return kind == ActorKind::Creature ? "npc" : "playerbot";
        }

        std::string SanitizeLogText(std::string const& value)
        {
            constexpr size_t maximumLength = 500;
            std::string result;
            result.reserve(std::min(value.size(), maximumLength));
            bool previousSpace = false;
            for (unsigned char input : value)
            {
                char output = static_cast<char>(input);
                if (output == '\r' || output == '\n' || output == '\t' || std::iscntrl(input))
                    output = ' ';
                else if (output == '"')
                    output = '\'';

                bool const space = std::isspace(static_cast<unsigned char>(output)) != 0;
                if (space && previousSpace)
                    continue;
                result.push_back(output);
                previousSpace = space;
                if (result.size() >= maximumLength)
                {
                    result += "...";
                    break;
                }
            }
            return Trim(result);
        }

        std::string JoinReplyLines(std::vector<std::string> const& lines)
        {
            std::string result;
            for (std::string const& line : lines)
            {
                if (!result.empty())
                    result += " / ";
                result += line;
            }
            return SanitizeLogText(result);
        }

        bool IsScopeEnabled(Config const& config, ChatScope scope)
        {
            switch (scope)
            {
                case ChatScope::Say: return config.sayReplies;
                case ChatScope::Yell: return config.yellReplies;
                case ChatScope::Whisper: return config.whisperReplies;
                case ChatScope::Party: return config.partyReplies;
                case ChatScope::Raid: return config.raidReplies;
                case ChatScope::Guild: return config.guildReplies;
                case ChatScope::Officer: return config.officerReplies;
                case ChatScope::World: return config.worldReplies;
                case ChatScope::Channel: return config.customChannelReplies;
            }
            return false;
        }

        bool IsBlockedChannel(Config const& config, ChatScope scope, std::string const& channelName)
        {
            std::string scopeLower = Lower(ScopeName(scope));
            std::string channelLower = Lower(channelName);
            for (std::string blocked : config.blockedChannels)
            {
                blocked = Lower(Trim(blocked));
                if (!blocked.empty() && (blocked == scopeLower || blocked == channelLower))
                    return true;
            }
            return false;
        }

        bool IsBlacklisted(Config const& config, std::string const& message)
        {
            return IsCommandIgnored(message, config.commandBlacklist);
        }

        std::string GuildName(Player const* player)
        {
            if (!player || !player->GetGuildId())
                return "";
            Guild* guild = sGuildMgr.GetGuildById(player->GetGuildId());
            return guild ? guild->GetName() : "";
        }

        void FillLocation(WorldObject const* object, std::string& area, std::string& zone,
                          std::string& mapName, uint32_t& mapId, uint32_t& areaId, uint32_t& zoneId)
        {
            if (!object)
                return;

            mapId = object->GetMapId();
            areaId = object->GetAreaId();
            zoneId = object->GetZoneId();
            if (Map const* map = object->FindMap())
                mapName = map->GetMapName();
            if (AreaEntry const* entry = AreaEntry::GetById(areaId))
                area = entry->Name ? entry->Name : "";
            if (AreaEntry const* entry = AreaEntry::GetById(zoneId))
                zone = entry->Name ? entry->Name : "";
            if (zone.empty())
                zone = area;
        }

        SpeakerSnapshot SnapshotSpeaker(Player const* player)
        {
            SpeakerSnapshot result;
            if (!player)
                return result;
            result.guid = player->GetObjectGuid().GetRawValue();
            result.name = player->GetName();
            result.race = RaceName(player->GetRace());
            result.className = ClassName(player->GetClass());
            result.gender = GenderName(player->GetGender());
            result.faction = TeamName(player->GetTeam());
            result.guild = GuildName(player);
            result.groupStatus = player->GetGroup() ? "in a group" : "solo";
            result.level = player->GetLevel();
            result.groupId = player->GetGroup() ? player->GetGroup()->GetId() : 0;
            result.groupSubgroup = player->GetGroup() ? player->GetGroup()->GetMemberGroup(player->GetObjectGuid()) : 0;
            result.guildId = player->GetGuildId();
            result.isBot = Script_IsAIControlled(player);
            ObjectGuid const targetGuid = player->GetSelectionGuid();
            if (!targetGuid.IsEmpty())
            {
                result.targetGuid = targetGuid.GetRawValue();
                if (targetGuid.IsCreature())
                {
                    result.targetIsNpc = true;
                    if (Creature* c = GetCreatureFromAnchor(*player, targetGuid))
                        result.targetName = c->GetName();
                }
                else if (targetGuid.IsPlayer())
                {
                    result.targetIsNpc = false;
                    if (Player* p = ObjectAccessor::FindPlayer(targetGuid))
                        result.targetName = p->GetName();
                }
            }
            return result;
        }

        ActorSnapshot SnapshotBot(Player const* player)
        {
            ActorSnapshot result;
            result.kind = ActorKind::PlayerBot;
            if (!player)
                return result;
            result.guid = player->GetObjectGuid().GetRawValue();
            result.anchorPlayerGuid = result.guid;
            result.name = player->GetName();
            result.race = RaceName(player->GetRace());
            result.className = ClassName(player->GetClass());
            result.gender = GenderName(player->GetGender());
            result.faction = TeamName(player->GetTeam());
            result.guild = GuildName(player);
            result.groupStatus = player->GetGroup() ? "in a group" : "solo";
            result.talentBuild = TalentBuild(player);
            result.level = player->GetLevel();
            result.inCombat = player->IsInCombat();
            result.instanceId = CurrentInstanceId(player);
            if (Map const* map = player->FindMap())
                result.instance = map->IsDungeon();
            FillLocation(player, result.area, result.zone, result.map,
                         result.mapId, result.areaId, result.zoneId);
            return result;
        }

        ActorSnapshot SnapshotCreature(Creature const* creature, Player const* anchor,
                                       NpcDisposition disposition,
                                       std::string qualification = "",
                                       bool boss = false)
        {
            ActorSnapshot result;
            result.kind = ActorKind::Creature;
            if (!creature)
                return result;
            result.guid = creature->GetObjectGuid().GetRawValue();
            result.anchorPlayerGuid = anchor ? anchor->GetObjectGuid().GetRawValue() : 0;
            result.name = creature->GetName();
            result.race = "NPC";
            result.className = "NPC";
            result.gender = GenderName(creature->GetGender());
            result.disposition = NpcDispositionName(disposition);
            result.faction = result.disposition + " NPC";
            result.groupStatus = "nearby NPC";
            result.level = creature->GetLevel();
            result.inCombat = creature->IsInCombat();
            if (CreatureInfo const* info = creature->GetCreatureInfo())
            {
                result.creatureEntry = info->entry;
                result.creatureType = info->type;
                result.creatureRank = info->rank;
            }
            result.instanceId = CurrentInstanceId(creature);
            if (Map const* map = creature->FindMap())
                result.instance = map->IsDungeon();
            result.role = CreatureRoleName(creature);
            result.qualification = std::move(qualification);
            result.boss = boss;
            result.guardOrService = IsGuardOrInteractiveRole(creature);
            result.staticSpawn = creature->HasStaticDBSpawnData();
            FillLocation(creature, result.area, result.zone, result.map,
                         result.mapId, result.areaId, result.zoneId);
            return result;
        }

        std::string Expand(std::string value, ChatRequest const& request)
        {
            ReplaceAll(value, "<bot name>", request.actor.name);
            ReplaceAll(value, "<bot level>", std::to_string(request.actor.level));
            ReplaceAll(value, "<bot race>", request.actor.race);
            ReplaceAll(value, "<bot class>", request.actor.className);
            ReplaceAll(value, "<bot gender>", request.actor.gender);
            ReplaceAll(value, "<bot faction>", request.actor.faction);
            ReplaceAll(value, "<bot zone>", request.actor.zone);
            ReplaceAll(value, "<bot subzone>", request.actor.area);
            ReplaceAll(value, "<bot map>", request.actor.map);
            ReplaceAll(value, "<bot guild>", request.actor.guild);
            ReplaceAll(value, "<bot specialization>", request.actor.talentBuild);
            ReplaceAll(value, "<bot personality>", JoinPersonalityTraits(request.personality.traits));
            ReplaceAll(value, "<bot background>", request.personality.background);
            ReplaceAll(value, "<bot tone>", request.personality.tone);
            ReplaceAll(value, "<bot personality block>", request.personalityBlock);
            ReplaceAll(value, "<bot memory block>", request.memoryBlock);
            ReplaceAll(value, "<bot memory player>", request.memoryTargetName);
            ReplaceAll(value, "<bot type>", request.actor.kind == ActorKind::Creature ? "NPC" : "playerbot");
            ReplaceAll(value, "<bot creature type>", request.actor.creatureType
                ? std::to_string(request.actor.creatureType) : "");
            ReplaceAll(value, "<bot rank>", request.actor.creatureRank
                ? std::to_string(request.actor.creatureRank) : "");
            ReplaceAll(value, "<bot role>", request.actor.role);
            ReplaceAll(value, "<bot qualification>", request.actor.qualification);
            ReplaceAll(value, "<instance name>", request.actor.map);
            ReplaceAll(value, "<instance area>", request.actor.area);
            ReplaceAll(value, "<instance lore>", request.bossLoreContext);
            ReplaceAll(value, "<expansion name>", "Turtle WoW");
            ReplaceAll(value, "<sender name>", request.speaker.name);
            ReplaceAll(value, "<receiver name>", request.actor.name);
            ReplaceAll(value, "<other name>", request.speaker.name);
            ReplaceAll(value, "<other level>", std::to_string(request.speaker.level));
            ReplaceAll(value, "<other race>", request.speaker.race);
            ReplaceAll(value, "<other class>", request.speaker.className);
            ReplaceAll(value, "<other gender>", request.speaker.gender);
            ReplaceAll(value, "<other faction>", request.speaker.faction);
            ReplaceAll(value, "<other type>", request.speaker.isBot ? "playerbot" : "player");
            ReplaceAll(value, "<unit type>", request.speaker.isBot ? "playerbot" : "player");
            ReplaceAll(value, "<unit name>", request.speaker.name);
            ReplaceAll(value, "<unit subname>", "");
            ReplaceAll(value, "<unit level>", std::to_string(request.speaker.level));
            ReplaceAll(value, "<unit gender>", request.speaker.gender);
            ReplaceAll(value, "<unit race>", request.speaker.race);
            ReplaceAll(value, "<unit faction>", request.speaker.faction);
            ReplaceAll(value, "<unit class>", request.speaker.className);
            ReplaceAll(value, "<initial message>", request.incomingMessage);
            ReplaceAll(value, "<channel name>", request.channelName.empty() ? ScopeName(request.scope) : request.channelName);
            ReplaceAll(value, "<trigger>", request.trigger);
            return value;
        }

        std::string HistoryKey(Config const& config, ActorSnapshot const& actor,
                               SpeakerSnapshot const& speaker, ChatScope scope, std::string const& channel)
        {
            std::ostringstream key;
            key << static_cast<unsigned>(actor.kind) << ':' << actor.guid;
            if (!config.globalContext)
                key << ':' << speaker.guid << ':' << static_cast<unsigned>(scope) << ':' << Lower(channel);
            return key.str();
        }

        std::string ActorKey(ActorSnapshot const& actor)
        {
            return std::to_string(static_cast<unsigned>(actor.kind)) + ':' + std::to_string(actor.guid);
        }

        std::string ScopeKey(ChatScope scope, std::string const& channel,
                             ActorSnapshot const& location, SpeakerSnapshot const& speaker)
        {
            std::ostringstream key;
            key << static_cast<unsigned>(scope) << ':';
            switch (scope)
            {
                case ChatScope::Whisper:
                    key << std::min(speaker.guid, location.guid) << ':'
                        << std::max(speaker.guid, location.guid);
                    break;
                case ChatScope::Party:
                    key << "party:" << speaker.groupId << ':' << speaker.groupSubgroup;
                    break;
                case ChatScope::Raid:
                    key << "raid:" << speaker.groupId;
                    break;
                case ChatScope::Guild:
                    key << "guild:" << speaker.guildId;
                    break;
                case ChatScope::Officer:
                    key << "officer:" << speaker.guildId;
                    break;
                case ChatScope::Channel:
                case ChatScope::World:
                    key << "channel:" << Lower(channel);
                    break;
                case ChatScope::Say:
                case ChatScope::Yell:
                    key << "place:" << location.mapId << ':' << location.instanceId << ':' << location.areaId;
                    break;
            }
            return key.str();
        }

        std::string HeadBounded(std::string value, size_t maximum)
        {
            if (value.size() <= maximum)
                return value;
            if (maximum <= 3)
                return value.substr(0, maximum);
            value.resize(maximum - 3);
            value += "...";
            return value;
        }

        std::string TailBounded(std::string value, size_t maximum)
        {
            if (value.size() <= maximum)
                return value;
            if (maximum <= 3)
                return value.substr(value.size() - maximum);
            return "..." + value.substr(value.size() - (maximum - 3));
        }

        std::vector<std::string> Words(std::string const& input)
        {
            std::vector<std::string> words;
            std::string current;
            for (unsigned char c : Lower(input))
            {
                if (std::isalnum(c))
                    current.push_back(static_cast<char>(c));
                else if (current.size() >= 3)
                {
                    words.push_back(current);
                    current.clear();
                }
                else
                    current.clear();
            }
            if (current.size() >= 3)
                words.push_back(current);
            return words;
        }

        std::vector<std::string> Split(std::string const& input, char delimiter)
        {
            std::vector<std::string> result;
            std::stringstream stream(input);
            std::string part;
            while (std::getline(stream, part, delimiter))
            {
                part = Trim(part);
                if (!part.empty())
                    result.push_back(part);
            }
            return result;
        }

        std::string Pick(std::vector<std::string> const& items)
        {
            return items.empty() ? "" : items[RandomUInt(0, static_cast<uint32_t>(items.size() - 1))];
        }

        ChatScope ParseScope(std::string value)
        {
            value = Lower(Trim(value));
            if (value == "yell") return ChatScope::Yell;
            if (value == "whisper") return ChatScope::Whisper;
            if (value == "party") return ChatScope::Party;
            if (value == "raid") return ChatScope::Raid;
            if (value == "guild") return ChatScope::Guild;
            if (value == "officer") return ChatScope::Officer;
            if (value == "world") return ChatScope::World;
            if (value == "channel") return ChatScope::Channel;
            return ChatScope::Say;
        }
    }

    Manager& Manager::Instance()
    {
        static Manager instance;
        return instance;
    }

    Manager::Manager()
        : m_stopping(false), m_paused(false), m_inFlight(0), m_nextRequestId(1),
          m_accepted(0), m_completed(0), m_failed(0), m_dropped(0),
          m_suppressedErrors(0), m_started(false)
    {
    }

    Manager::~Manager()
    {
        Stop();
    }

    void Manager::Start()
    {
        Stop();
        m_config = std::make_shared<Config const>(Config::Load());
        m_paused = false;

        if (!m_config->enabled)
        {
            sLog.outString("[AzerothVoices] Module loaded but disabled.");
            return;
        }

        if (m_config->ResolveApiKey().empty())
            sLog.outError("[AzerothVoices] API key resolved empty; provider requests will omit the Authorization header.");

        std::string tlsError;
        if (!Provider::InitializeTls(tlsError))
        {
            sLog.outError("[AzerothVoices] TLS initialization failed: %s", tlsError.c_str());
            return;
        }

        InitializeDatabaseStorage();
        LoadRag();
        LoadChatCulture();
        LoadInstanceLore();
        ++m_epoch;
        m_languageTurns.clear();
        ChannelMembership::Clear();
        m_stopping = false;
        m_started = true;
        m_lastErrorLog = Clock::time_point();
        m_suppressedErrors = 0;
        m_telemetryWindowStarted = Clock::now();
        m_telemetryApiCalls = 0;
        m_telemetrySuccessfulResults = 0;
        m_telemetryFailedResults = 0;
        m_telemetryGeneratedMessages = 0;
        m_thinkingFallbacks = 0;
        m_preflightRejections.fill(0);
        m_nextHistoryPrune = Clock::now() + std::chrono::minutes(1);
        m_nextDatabaseFlush = Clock::now() + std::chrono::seconds(m_config->historyDatabaseFlushSeconds);
        m_nextSentimentDatabaseFlush = Clock::now() +
            std::chrono::seconds(m_config->sentimentDatabaseFlushSeconds);
        m_nextDatabaseCleanup = Clock::now() + std::chrono::hours(1);
        m_nextProximityOutdoorScan = Clock::now() +
            std::chrono::seconds(m_config->proximityOutdoorScanSeconds);
        m_nextProximityInstanceScan = Clock::now() +
            std::chrono::seconds(m_config->proximityInstanceScanSeconds);
        m_nextBossScan = Clock::now() + std::chrono::seconds(m_config->bossDialogueScanSeconds);
        m_nextGroupScan = Clock::now() + std::chrono::seconds(m_config->groupChatterScanSeconds);
        m_nextGuildScan = Clock::now() + std::chrono::seconds(m_config->guildChatterScanSeconds);
        m_nextMemoryFlush = Clock::now() + std::chrono::seconds(m_config->memoryDatabaseFlushSeconds);
        for (uint32_t i = 0; i < m_config->workerThreads; ++i)
            m_workers.emplace_back(&Manager::WorkerLoop, this);
        ScheduleNextAmbient();
        ScheduleNextGeneralTrigger();
        ScheduleNextBarrensCheck();
        ScheduleNextNpcRandomChat();

        if (m_config->playerbotsLlmEnabled)
        {
            sLog.outError("[AzerothVoices][COMPATIBILITY] AiPlayerbot.LLMEnabled is enabled! mod-azeroth-voices is the sole LLM-chat owner. Disable AiPlayerbot.LLMEnabled (set AiPlayerbot.LLMEnabled = 0 in aiplayerbot.conf) to prevent duplicate generation and conflicting chat.");
        }

        sLog.outString("[AzerothVoices] Started with %u workers, endpoint %s, model %s, proximity %s, boss-dialogue %s, addon %s.",
            m_config->workerThreads, SanitizeEndpoint(m_config->endpoint).c_str(), m_config->model.c_str(),
            m_config->proximityEnabled ? "enabled" : "disabled",
            m_config->bossDialogueEnabled ? "enabled" : "disabled",
            m_config->addonEnabled ? "enabled" : "disabled");
    }

    void Manager::Reload()
    {
        sLog.outString("[AzerothVoices][INIT] Reloading configuration and restarting workers.");
        Start();
    }

    void Manager::Stop()
    {
        if (m_config)
        {
            FlushDatabaseWrites(true);
            FlushSentimentWrites(true);
            FlushMemoryWrites(true);
        }
        m_started = false;
        m_stopping = true;
        Provider::CancelAll();
        ++m_barrensEpoch;
        m_barrensScenes.clear();
        m_npcRandomCooldowns.clear();
        m_queueReady.notify_all();
        for (std::thread& worker : m_workers)
            if (worker.joinable())
                worker.join();
        m_workers.clear();

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            for (auto& queue : m_queues)
                queue.clear();
            m_latestRequestByActor.clear();
            m_requestBudget.clear();
        }
        {
            std::lock_guard<std::mutex> lock(m_completionMutex);
            m_completions.clear();
        }
        {
            std::lock_guard<std::mutex> lock(m_ingressMutex);
            m_ingress.clear();
        }
        m_scheduled.clear();
        m_actorCooldowns.clear();
        m_eventCooldowns.clear();
        m_eventNpcCooldowns.clear();
        m_history.clear();
        m_surroundingChat.clear();
        m_snapshotHistory.clear();
        m_personalities.clear();
        m_personalityCacheOrder.clear();
        m_sentiments.clear();
        m_sentimentCacheOrder.clear();
        m_databaseLoadedHistoryKeys.clear();
        m_databaseLoadedSnapshotKeys.clear();
        m_databaseLoadedPersonalityGuids.clear();
        m_databaseLoadedSentimentPairs.clear();
        m_pendingPersonalityRequests.clear();
        m_personalityRetryAfter.clear();
        m_personalityGenerationStatus.clear();
        m_personalityGenerationStatusOrder.clear();
        m_pendingHistoryWrites.clear();
        m_pendingSnapshotWrites.clear();
        m_pendingSentimentWrites.clear();
        m_pendingMemoryWrites.clear();
        m_languageTurns.clear();
        ChannelMembership::Clear();
        m_proximityScenes.clear();
        m_proximityZoneScenes.clear();
        m_proximitySpeakerCooldowns.clear();
        m_bossPresences.clear();
        m_memories.clear();
        m_memoryCacheOrder.clear();
        m_databaseLoadedMemoryPairs.clear();
        m_pendingMemoryWrites.clear();
        m_groupConversations.clear();
        m_groupStates.clear();
        m_groupTriggerCooldowns.clear();
        m_guildGreetingCooldowns.clear();
        m_guildReplyDebounce.clear();
        m_guildLastSpeaker.clear();
        m_nextGroupConversationId = 1;
        m_generalConversations.clear();
        m_nextGeneralConversationId = 1;
        m_generalLastPlayerChat.clear();
        m_generalPacing.Clear();
        m_partyPacing.Clear();
        m_guildPacing.Clear();
        m_proximityPacing.Clear();
        m_guildSpeakerTracker.Clear();
        m_groupSpeakerTracker.Clear();
        m_guildLastPlayerChat.clear();
        m_groupLastPlayerChat.clear();
        m_proximityLastPlayerSay.clear();
        m_instanceLore.clear();
        m_instanceLoreLoaded = false;
        m_nextProximitySceneId = 1;
        m_historyDatabaseAvailable = false;
        m_snapshotDatabaseAvailable = false;
        m_personalityDatabaseAvailable = false;
        m_sentimentDatabaseAvailable = false;
        m_addonDatabaseAvailable = false;
        m_memoryDatabaseAvailable = false;
        m_telemetryApiCalls = 0;
        m_telemetrySuccessfulResults = 0;
        m_telemetryFailedResults = 0;
        m_telemetryGeneratedMessages = 0;
        m_preflightRejections.fill(0);
        m_inFlight = 0;

        // Retire active facing leases with guarded restore
        for (auto const& pair : m_facingLeases)
        {
            FacingLease const& lease = pair.second;
            Map* map = sMapMgr.FindMap(lease.mapId, lease.instanceId);
            if (map)
            {
                Creature* c = map->GetCreature(ObjectGuid(lease.creatureGuid));
                if (c && c->IsInWorld() && c->IsAlive() && !c->IsInCombat() &&
                    IsNpcSafelyIdleForFacing(c))
                {
                    c->SetFacingTo(lease.originalAngle);
                }
            }
        }
        m_facingLeases.clear();
        m_deferredVisualJobs.clear();
        m_claimedPresentations.clear();
        m_actorEmoteCooldowns.clear();
        ClearInteractiveEmotes();
    }

    void Manager::PruneActorCooldowns()
    {
        auto const now = Clock::now();
        size_t count = 0;
        for (auto it = m_actorCooldowns.begin(); it != m_actorCooldowns.end() && count < 128; )
        {
            if (it->second <= now)
            {
                it = m_actorCooldowns.erase(it);
                ++count;
            }
            else
                ++it;
        }
    }

    void Manager::Update(uint32_t /*diff*/)
    {
        if (!m_started || !m_config || !m_config->enabled)
            return;
        DrainIngress();
        DrainCompletions();
        ReportTelemetry();
        DeliverScheduled();
        UpdateEmotesAndFacing();
        UpdateInteractiveEmotes();
        FlushDatabaseWrites();
        FlushSentimentWrites();
        FlushMemoryWrites();
        PruneGeneralPacing();
        PrunePartyPacing();
        PruneGeneralChatter();
        PruneProximityScenes();
        PruneBossPresences();
        PruneGroupAndGuildState();
        PruneActorCooldowns();
        PruneEmotesAndFacing();
        UpdateThreadsAndGossip();
        UpdateBarrensScenes();
        PruneBarrensNovelty();
        ProcessPendingGuildGreetings();
        m_addonReassembler.ExpireStale(static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()));
        if (!m_paused && (m_config->groupChatterEnabled || m_config->raidChatterEnabled) &&
            Clock::now() >= m_nextGroupScan)
        {
            RunGroupChatter();
            m_nextGroupScan = Clock::now() +
                std::chrono::seconds(m_config->groupChatterScanSeconds);
        }
        if (!m_paused && m_config->guildChatterEnabled && Clock::now() >= m_nextGuildScan)
        {
            RunGuildChatter();
            m_nextGuildScan = Clock::now() +
                std::chrono::seconds(m_config->guildChatterScanSeconds);
        }
        if (!m_paused && m_config->proximityEnabled &&
            Clock::now() >= m_nextProximityOutdoorScan)
        {
            RunProximity();
            m_nextProximityOutdoorScan = Clock::now() +
                std::chrono::seconds(m_config->proximityOutdoorScanSeconds);
        }
        if (!m_paused && m_config->bossDialogueEnabled &&
            Clock::now() >= m_nextBossScan)
        {
            RunBossDialogue();
            m_nextBossScan = Clock::now() +
                std::chrono::seconds(m_config->bossDialogueScanSeconds);
        }
        if (Clock::now() >= m_nextHistoryPrune)
        {
            PruneHistory();
            m_nextHistoryPrune = Clock::now() + std::chrono::minutes(1);
        }
        if ((m_historyDatabaseAvailable || m_snapshotDatabaseAvailable ||
             (m_config->sentimentEnabled && m_sentimentDatabaseAvailable) ||
             (m_config->memoryEnabled && m_memoryDatabaseAvailable)) &&
            Clock::now() >= m_nextDatabaseCleanup)
        {
            CleanupDatabase();
            m_nextDatabaseCleanup = Clock::now() + std::chrono::hours(1);
        }
        if (!m_paused && m_config->randomChatterEnabled && Clock::now() >= m_nextAmbient)
        {
            RunAmbient();
            ScheduleNextAmbient();
        }
        if (!m_paused && m_config->generalChatterEnabled && Clock::now() >= m_nextGeneralTrigger)
        {
            RunGeneralChatter();
            ScheduleNextGeneralTrigger();
        }
        if (!m_paused && m_config->barrensEnabled && Clock::now() >= m_nextBarrensCheck)
        {
            RunBarrensChatter();
            ScheduleNextBarrensCheck();
        }
        if (!m_paused && m_config->directorEnabled && Clock::now() >= m_nextDirectorTick)
            RunDirector();
        if (!m_paused && m_config->npcRandomEnabled && Clock::now() >= m_nextNpcRandomChat)
        {
            RunNpcRandomChat();
            ScheduleNextNpcRandomChat();
        }
    }

    void Manager::ScheduleNextAmbient()
    {
        uint32_t seconds = m_config ? RandomUInt(m_config->randomMinimumIntervalSeconds,
                                                  m_config->randomMaximumIntervalSeconds) : 120;
        m_nextAmbient = Clock::now() + std::chrono::seconds(seconds);
    }

    void Manager::ScheduleNextNpcRandomChat()
    {
        uint32_t const minSec = m_config ? m_config->npcRandomMinimumIntervalSeconds : 300;
        uint32_t const maxSec = m_config ? std::max(minSec, m_config->npcRandomMaximumIntervalSeconds) : 600;
        uint32_t const seconds = RandomUInt(minSec, maxSec);
        m_nextNpcRandomChat = Clock::now() + std::chrono::seconds(seconds);
    }

    void Manager::ScheduleNextGeneralTrigger()
    {
        uint32_t const seconds = (m_config && m_config->generalTriggerIntervalSeconds > 0)
            ? m_config->generalTriggerIntervalSeconds : 30;
        m_nextGeneralTrigger = Clock::now() + std::chrono::seconds(seconds);
    }

    void Manager::PruneGeneralChatter()
    {
        if (!m_config)
            return;
        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
            Clock::now().time_since_epoch()).count());
        m_generalSpeakerTracker.Prune(nowSec, m_config->generalBotSpeakerCooldownSeconds);

        auto const now = Clock::now();
        std::vector<ExchangeId> expiredGeneral;
        for (auto const& pair : m_generalConversations)
        {
            if (now > pair.second.expires)
                expiredGeneral.push_back(pair.second.exchangeId);
        }
        for (auto const& exId : expiredGeneral)
            TerminateExchange(exId, "expired");
    }

    bool Manager::PopRequest(ChatRequest& request)
    {
        for (;;)
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueReady.wait(lock, [&]() {
                if (m_stopping)
                    return true;
                for (auto const& queue : m_queues)
                    if (!queue.empty())
                        return true;
                return false;
            });
            if (m_stopping)
                return false;

            for (int priority = 3; priority >= 0; --priority)
            {
                auto& queue = m_queues[static_cast<size_t>(priority)];
                while (!queue.empty())
                {
                    request = std::move(queue.front());
                    queue.pop_front();
                    if (request.kind == RequestKind::PersonalityGeneration)
                        return true;
                    if (request.kind == RequestKind::BarrensTopicGeneration ||
                        request.kind == RequestKind::DirectorMinute)
                        return true;
                    auto latest = m_latestRequestByActor.find(request.actor.guid);
                    if (latest != m_latestRequestByActor.end() && latest->second == request.id)
                        return true;
                    if (request.exchangeId.IsValid() || request.barrensScene ||
                        request.generalConversation || request.groupConversation ||
                        request.proximityScene)
                    {
                        ChatCompletion term;
                        term.request = request;
                        term.success = false;
                        term.error = "superseded_in_queue";
                        lock.unlock();
                        {
                            std::lock_guard<std::mutex> compLock(m_completionMutex);
                            m_completions.push_back(std::move(term));
                        }
                        lock.lock();
                    }
                    else
                    {
                        ++m_dropped;
                    }
                }
            }
        }
    }

    void Manager::WorkerLoop()
    {
        ChatRequest request;
        while (PopRequest(request))
        {
            if (Clock::now() > request.expires)
            {
                // R6: Forward queue-expired request to m_completions so Manager thread terminates exchange promptly
                ChatCompletion completion;
                completion.request = std::move(request);
                completion.error = "request expired in the queue";
                std::lock_guard<std::mutex> lock(m_completionMutex);
                m_completions.push_back(std::move(completion));
                continue;
            }

            ++m_inFlight;
            ChatCompletion completion;
            uint32_t retries = 0;
            uint32_t httpAttempts = 0;
            bool thinkingFallbackTried = false;
            do
            {
                completion = Provider::Execute(*m_config, request);
                httpAttempts += completion.httpAttemptCount;

                // V0.7: an official provider may reject the thinking control
                // itself. Mark that provider/model unsupported for this process
                // and retry the same request once without any reasoning field.
                if (!completion.success && !thinkingFallbackTried &&
                    !request.suppressReasoning &&
                    Reasoning::DetectProvider(m_config->endpoint) != Reasoning::Provider::None &&
                    Reasoning::IsParameterReasoningRejection(completion.httpStatus,
                        completion.rawResponse))
                {
                    Reasoning::MarkUnsupported(m_config->endpoint, m_config->model);
                    request.suppressReasoning = true;
                    thinkingFallbackTried = true;
                    ++m_thinkingFallbacks;
                    if (m_config->debug)
                        sLog.outDebug("[AzerothVoices][THINKING] Provider rejected the reasoning control; "
                            "retrying request %llu without it and disabling it for %s.",
                            static_cast<unsigned long long>(request.id),
                            SanitizeLogText(m_config->model).c_str());
                    continue;
                }

                bool retryable = !completion.success &&
                    (completion.httpStatus == 0 || completion.httpStatus == 429 || completion.httpStatus >= 500);
                if (!retryable || retries >= m_config->retryMaximum || m_stopping)
                    break;
                ++retries;
                std::this_thread::sleep_for(std::chrono::milliseconds(
                    m_config->retryBackoffMilliseconds * retries));
            } while (Clock::now() <= request.expires);
            if (request.languageActive && m_config->languageRepair && completion.success &&
                !Language::ResponseValid(completion.responseText, request.languageSecondary, request.languageClassify, request.actor.name, request.speaker.name) &&
                !m_stopping && Clock::now() <= request.expires) {
                ChatRequest repair = request;
                repair.systemPrompt += "\nYour previous response violated the language protocol. Regenerate the answer with the exact classification prefix when requested and Latin Greeklish for Greek output.";
                completion = Provider::Execute(*m_config, repair);
                httpAttempts += completion.httpAttemptCount;
                // Keep the original prompt out of history and diagnostics.
                completion.request = request;
                if (!completion.success) {
                    completion.success = true;
                    completion.responseText.clear();
                }
            }
            completion.httpAttemptCount = httpAttempts;
            --m_inFlight;

            {
                std::lock_guard<std::mutex> lock(m_completionMutex);
                m_completions.push_back(std::move(completion));
            }
        }
    }

    void Manager::RecordPreflightRejection(PreflightReason reason)
    {
        if (!m_config || !m_config->consoleApiCallStats)
            return;
        size_t const index = static_cast<size_t>(reason);
        if (index < m_preflightRejections.size())
            ++m_preflightRejections[index];
    }

    bool Manager::IsExchangeActive(ExchangeId const& exchangeId) const
    {
        if (!exchangeId.IsValid() || exchangeId.epoch != m_epoch)
            return false;

        auto const now = Clock::now();
        switch (exchangeId.domain)
        {
            case 0: // General
            {
                auto it = m_generalConversations.find(exchangeId.id);
                return it != m_generalConversations.end() && it->second.expires > now;
            }
            case 1: // Group / Party
            {
                auto it = m_groupConversations.find(std::to_string(exchangeId.id));
                return it != m_groupConversations.end() && !it->second.guild && it->second.expires > now;
            }
            case 2: // Guild
            {
                auto it = m_groupConversations.find(std::to_string(exchangeId.id));
                return it != m_groupConversations.end() && it->second.guild && it->second.expires > now;
            }
            case 3: // Proximity
            {
                auto it = m_proximityScenes.find(std::to_string(exchangeId.id));
                return it != m_proximityScenes.end() && it->second.expires > now;
            }
            default:
                return false;
        }
    }

    bool Manager::IsValidContinuation(ActorSnapshot const& actor, ExchangeId const& exchangeId) const
    {
        if (!exchangeId.IsValid() || exchangeId.epoch != m_epoch)
            return false;

        auto const now = Clock::now();
        switch (exchangeId.domain)
        {
            case 0: // General
            {
                auto it = m_generalConversations.find(exchangeId.id);
                if (it == m_generalConversations.end() || it->second.expires <= now)
                    return false;
                auto const& spk = it->second.speakers;
                return std::find(spk.begin(), spk.end(), actor.guid) != spk.end();
            }
            case 1: // Group / Party
            {
                auto it = m_groupConversations.find(std::to_string(exchangeId.id));
                if (it == m_groupConversations.end() || it->second.guild || it->second.expires <= now)
                    return false;
                auto const& spk = it->second.speakers;
                return std::find(spk.begin(), spk.end(), actor.guid) != spk.end();
            }
            case 2: // Guild
            {
                auto it = m_groupConversations.find(std::to_string(exchangeId.id));
                if (it == m_groupConversations.end() || !it->second.guild || it->second.expires <= now)
                    return false;
                auto const& spk = it->second.speakers;
                return std::find(spk.begin(), spk.end(), actor.guid) != spk.end();
            }
            case 3: // Proximity
            {
                auto it = m_proximityScenes.find(std::to_string(exchangeId.id));
                if (it == m_proximityScenes.end() || it->second.expires <= now)
                    return false;
                auto const& spk = it->second.speakers;
                return std::find(spk.begin(), spk.end(), actor.guid) != spk.end();
            }
            default:
                return false;
        }
    }

    bool Manager::CanEnqueueDialogue(ActorSnapshot const& actor, RequestPriority priority,
                                     bool ambient, ExchangeId const& candidateOwner)
    {
        if (!m_started || m_stopping || m_paused || !m_config)
        {
            RecordPreflightRejection(PreflightReason::Unavailable);
            return false;
        }

        auto const now = Clock::now();
        bool const isValidContinuation = candidateOwner.IsValid() && IsValidContinuation(actor, candidateOwner);
        auto cooldown = m_actorCooldowns.find(actor.guid);
        if (cooldown != m_actorCooldowns.end() && cooldown->second <= now)
        {
            m_actorCooldowns.erase(cooldown);
            cooldown = m_actorCooldowns.end();
        }
        if (ambient && priority != RequestPriority::Direct && !isValidContinuation &&
            cooldown != m_actorCooldowns.end() && cooldown->second > now)
        {
            RecordPreflightRejection(PreflightReason::Cooldown);
            return false;
        }

        std::lock_guard<std::mutex> lock(m_queueMutex);
        while (!m_requestBudget.empty() && now - m_requestBudget.front() >= std::chrono::minutes(1))
            m_requestBudget.pop_front();
        if (m_requestBudget.size() >= m_config->globalRequestsPerMinute)
        {
            RecordPreflightRejection(PreflightReason::RateLimit);
            return false;
        }

        auto latest = m_latestRequestByActor.find(actor.guid);
        if (latest != m_latestRequestByActor.end())
        {
            RequestPriority existing = RequestPriority::Ambient;
            bool found = false;
            for (size_t i = 0; i < m_queues.size() && !found; ++i)
                for (ChatRequest const& queued : m_queues[i])
                    if (queued.kind == RequestKind::Dialogue && queued.id == latest->second)
                    {
                        existing = queued.priority;
                        found = true;
                        break;
                    }
            if (found && static_cast<uint8_t>(priority) <= static_cast<uint8_t>(existing))
            {
                RecordPreflightRejection(PreflightReason::Superseded);
                return false;
            }
        }

        size_t queuedCount = 0;
        for (auto const& queue : m_queues)
            queuedCount += queue.size();
        size_t const normalLimit = m_config->queueMaximum - m_config->highPriorityReserve;
        bool const highPriority = priority == RequestPriority::Direct ||
            priority == RequestPriority::Group;
        bool const canDisplaceAmbient = highPriority && !m_queues[0].empty();
        if (((!highPriority && queuedCount >= normalLimit) ||
             queuedCount >= m_config->queueMaximum) && !canDisplaceAmbient)
        {
            RecordPreflightRejection(PreflightReason::QueueFull);
            return false;
        }
        return true;
    }

    bool Manager::PreflightDialogue(ActorSnapshot const& actor, SpeakerSnapshot const& speaker,
                                    ChatScope scope, std::string const& channelName,
                                    std::string const& trigger, RequestPriority priority,
                                    bool ambient, ExchangeId const& candidateOwner)
    {
        if (!m_config || !IsScopeEnabled(*m_config, scope))
        {
            RecordPreflightRejection(PreflightReason::InvalidScope);
            return false;
        }

        if (actor.kind == ActorKind::Creature)
        {
            bool const proximityTrigger = trigger == "proximity" ||
                trigger == "proximity-followup";
            bool const bossTrigger = trigger.compare(0, 5, "boss-") == 0;
            bool const sayChatReaction = scope == ChatScope::Say &&
                (trigger == "direct-chat" || trigger == "overheard-chat" ||
                 trigger.compare(0, 13, "targeted-npc-") == 0);
            bool const npcRandomTrigger = trigger == "npc-random";
            bool const legalNpcTrigger = ambient || trigger.compare(0, 6, "event:") == 0 ||
                sayChatReaction || proximityTrigger || bossTrigger || npcRandomTrigger;
            if (!m_config->npcReplies || scope != ChatScope::Say || !legalNpcTrigger)
            {
                RecordPreflightRejection(PreflightReason::InvalidScope);
                return false;
            }

            Player* anchor = ObjectAccessor::FindPlayer(ObjectGuid(actor.anchorPlayerGuid));
            Creature* creature = anchor && anchor->IsInWorld() && anchor->GetMapId() == actor.mapId
                ? GetCreatureFromAnchor(*anchor, ObjectGuid(actor.guid)) : nullptr;
            if (!creature || creature->GetName() != actor.name)
            {
                RecordPreflightRejection(PreflightReason::InvalidActor);
                return false;
            }

            if (bossTrigger)
            {
                BossClassification const classification = ClassifyCreatureBoss(creature, *m_config);
                if (!classification.boss || !creature->IsAlive() || creature->IsInCombat() ||
                    NpcPlayableFactionReaction(creature) >= REP_NEUTRAL)
                {
                    RecordPreflightRejection(PreflightReason::InvalidActor);
                    return false;
                }
            }
            else
            {
                bool const usesProximityEvaluation = proximityTrigger || npcRandomTrigger;
                ProximitySpeakerDecision const decision = usesProximityEvaluation
                    ? EvaluateProximityCreature(creature, *m_config, npcRandomTrigger)
                    : ProximitySpeakerDecision { true, ProximityRejection::None };
                NpcEligibilityResult const eligibility = usesProximityEvaluation
                    ? (decision.eligible ? NpcEligibilityResult::Eligible : NpcEligibilityResult::Filtered)
                    : EvaluateNpcSpeaker(creature, m_config->sayDistance, *m_config);
                if (eligibility != NpcEligibilityResult::Eligible)
                {
                    switch (eligibility)
                    {
                        case NpcEligibilityResult::Temporary:
                            RecordPreflightRejection(PreflightReason::NpcTemporary);
                            break;
                        case NpcEligibilityResult::Neutral:
                            RecordPreflightRejection(PreflightReason::NpcNeutral);
                            break;
                        case NpcEligibilityResult::Hostile:
                            RecordPreflightRejection(PreflightReason::NpcHostile);
                            break;
                        case NpcEligibilityResult::Boss:
                            RecordPreflightRejection(PreflightReason::NpcBoss);
                            break;
                        case NpcEligibilityResult::NoHumanNearby:
                            RecordPreflightRejection(PreflightReason::NoHumanNearby);
                            break;
                        default:
                            RecordPreflightRejection(PreflightReason::InvalidActor);
                            break;
                    }
                    return false;
                }
            }
            if (m_config->disableRepliesInCombat && creature->IsInCombat())
            {
                RecordPreflightRejection(PreflightReason::Combat);
                return false;
            }
        }
        else
        {
            Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(actor.guid));
            if (!bot || !bot->IsInWorld() || !bot->IsAlive() ||
                !Script_IsAIControlled(bot) || bot->GetName() != actor.name)
            {
                RecordPreflightRejection(PreflightReason::InvalidActor);
                return false;
            }
            // Group chatter is exempt: in-combat callouts are its purpose.
            if (m_config->disableRepliesInCombat && bot->IsInCombat() &&
                scope != ChatScope::Party && scope != ChatScope::Raid &&
                trigger.compare(0, 6, "group:") != 0 && trigger.compare(0, 5, "raid:") != 0)
            {
                RecordPreflightRejection(PreflightReason::Combat);
                return false;
            }

            if (scope == ChatScope::Say || scope == ChatScope::Yell)
            {
                float const observerDistance = scope == ChatScope::Yell
                    ? m_config->yellDistance : m_config->sayDistance;
                if (!HasNearbyRealPlayer(bot, observerDistance))
                {
                    RecordPreflightRejection(PreflightReason::NoHumanNearby);
                    return false;
                }
            }
            else if (scope == ChatScope::Whisper)
            {
                Player* receiver = ObjectAccessor::FindPlayer(ObjectGuid(speaker.guid));
                if (!IsOnlineRealPlayer(receiver))
                {
                    RecordPreflightRejection(PreflightReason::NoAudience);
                    return false;
                }
            }
            else
            {
                std::string const audienceChannel = channelName.empty()
                    ? m_config->worldChannelName : channelName;
                if (!HasRealPlayerAudience(bot, scope, audienceChannel, 0.0f))
                {
                    RecordPreflightRejection(PreflightReason::NoAudience);
                    return false;
                }
            }
        }

        return CanEnqueueDialogue(actor, priority, ambient, candidateOwner);
    }

    bool Manager::QueueDialogue(ActorSnapshot const& actor, SpeakerSnapshot const& speaker,
                                ChatScope scope, std::string const& channelName,
                                std::string const& trigger, std::string const& message,
                                RequestPriority priority, bool ambient, bool allowFollowup,
                                uint32_t conversationDepth, ProximityScene const* scene,
                                BossPresence const* boss, bool bossDirected,
                                GroupConversation const* groupScene,
                                ActorSnapshot const* targetedNpc,
                                std::string const& customContext,
                                ActorSnapshot const* targetedBot)
    {
        ExchangeId candidateOwner;
        if (scene && scene->exchangeId.IsValid())
            candidateOwner = scene->exchangeId;
        else if (groupScene && groupScene->exchangeId.IsValid())
            candidateOwner = groupScene->exchangeId;

        if (!PreflightDialogue(actor, speaker, scope, channelName, trigger, priority, ambient, candidateOwner))
            return false;

        ChatRequest request = BuildRequest(actor, speaker, scope, channelName, trigger,
            message, priority, ambient, allowFollowup, scene, boss, bossDirected, groupScene, targetedNpc, customContext, targetedBot);
        request.conversationDepth = conversationDepth;
        if (candidateOwner.IsValid() && !request.exchangeId.IsValid())
            request.exchangeId = candidateOwner;

        if (Enqueue(std::move(request)))
            return true;
        RecordPreflightRejection(PreflightReason::Unavailable);
        return false;
    }

    bool Manager::QueueGuildPlayerReply(ActorSnapshot const& actor, SpeakerSnapshot const& speaker,
                                        std::string const& message, bool addressByName,
                                        std::string const& callbackTopic, bool followupQuestion,
                                        uint32_t initialDelaySeconds)
    {
        if (!PreflightDialogue(actor, speaker, ChatScope::Guild, "", "guild:player-reply", RequestPriority::Group, false))
            return false;

        ChatRequest request = BuildRequest(actor, speaker, ChatScope::Guild, "", "guild:player-reply",
            message, RequestPriority::Group, false, false);
        request.guildPlayerReply = true;
        request.guildAddressByName = addressByName;
        request.guildPlayerName = speaker.name;
        request.guildCallbackTopic = callbackTopic;
        request.guildFollowupQuestion = followupQuestion;
        request.guildInitialDelaySeconds = initialDelaySeconds;

        if (addressByName && !speaker.name.empty())
            request.systemPrompt += "\nAddress " + speaker.name + " by name in your reply naturally.";
        if (!callbackTopic.empty())
            request.systemPrompt += "\nEarlier, " + speaker.name + " mentioned: \"" + callbackTopic + "\". If relevant, naturally reference this.";
        if (followupQuestion)
            request.systemPrompt += "\nInclude a relevant question in your reply to keep the conversation flowing.";

        if (Enqueue(std::move(request)))
            return true;
        RecordPreflightRejection(PreflightReason::Unavailable);
        return false;
    }

    bool Manager::QueueGeneralDialogue(ActorSnapshot const& actor, SpeakerSnapshot const& speaker,
                                       std::string const& channelName, std::string const& trigger,
                                       std::string const& message, uint64_t conversationId,
                                       uint32_t turnIndex, uint32_t initialDelaySeconds,
                                       std::string const& continuityPrompt)
    {
        (void)turnIndex;
        ExchangeId const candidateOwner = (conversationId > 0)
            ? ExchangeId{ m_epoch, 0, conversationId } : ExchangeId{};

        if (!PreflightDialogue(actor, speaker, ChatScope::World, channelName, trigger, RequestPriority::Ambient, false, candidateOwner))
            return false;

        ChatRequest request = BuildRequest(actor, speaker, ChatScope::World, channelName, trigger,
            message, RequestPriority::Ambient, false, false);
        if (conversationId > 0)
        {
            request.generalConversation = true;
            request.generalConversationId = conversationId;
            request.exchangeId = candidateOwner;
        }
        request.generalInitialDelaySeconds = initialDelaySeconds;
        if (!continuityPrompt.empty())
            request.systemPrompt += "\n" + continuityPrompt;

        if (Enqueue(std::move(request)))
            return true;
        RecordPreflightRejection(PreflightReason::Unavailable);
        return false;
    }

    void Manager::PruneLanguageTurns()
    {
        auto now = Clock::now();
        for (auto it = m_languageTurns.begin(); it != m_languageTurns.end(); ) {
            if (now - it->second.touched >= std::chrono::minutes(15)) it = m_languageTurns.erase(it);
            else ++it;
        }
        if (m_languageTurns.size() >= 4096) {
            auto oldest = std::min_element(m_languageTurns.begin(), m_languageTurns.end(),
                [](auto const& a, auto const& b) { return a.second.touched < b.second.touched; });
            if (oldest != m_languageTurns.end()) m_languageTurns.erase(oldest);
        }
    }

    std::string Manager::LanguageStatus() const
    {
        if (!m_config || !m_config->languageEnabled) return "Language support disabled (no language prompt overhead).";
        auto const wIt = m_config->languageScopeChances.find("world");
        uint32_t const wChance = (wIt != m_config->languageScopeChances.end()) ? wIt->second : 50;
        std::string status = "English + " + Language::Name(m_config->languageSecondary) +
            "; world=" + (wChance > 0 ? (std::to_string(wChance) + "%") : "English only");
        for (auto const& entry : m_config->languageScopeChances)
            status += "; " + entry.first + ":" + std::to_string(entry.second) + "%";
        return status;
    }

    bool Manager::Enqueue(ChatRequest request)
    {
        if (m_config && m_config->languageEnabled && request.kind == RequestKind::Dialogue &&
            request.actor.kind == ActorKind::PlayerBot) {
            request.languageActive = true;
            request.languageEpoch = m_epoch;
            std::string const scopeKey = Lower(ScopeName(request.scope));
            auto const scopeIt = m_config->languageScopeChances.find(scopeKey);
            uint32_t const scopeChance = (scopeIt != m_config->languageScopeChances.end()) ? scopeIt->second : 100;
            bool const publicEnglish = (scopeChance == 0);
            request.languageSecondary = publicEnglish ? "" : m_config->languageSecondary;
            request.languageClassify = !publicEnglish && !request.ambient &&
                !request.speaker.isBot && !request.incomingMessage.empty() && request.trigger.compare(0,6,"event:") != 0 &&
                (request.scope != ChatScope::World || request.priority != RequestPriority::Ambient);
            if (request.barrensScene)
                request.languageKey = "barrens:" + std::to_string(request.barrensSceneId);
            else if (request.exchangeId.IsValid())
                request.languageKey = "exchange:" + std::to_string(request.exchangeId.domain) + ":" + std::to_string(request.exchangeId.id);
            else if (request.trigger.compare(0,6,"event:") == 0)
                request.languageKey = "event:" + std::to_string(request.actor.guid) + ":" + request.trigger;
            else
                request.languageKey = "direct:" + std::to_string(request.actor.guid) + ":" +
                    std::to_string(request.speaker.guid) + ":" + request.scopeKey;
            PruneLanguageTurns();
            auto prior = m_languageTurns.find(request.languageKey);
            bool const known = prior != m_languageTurns.end() && Clock::now() - prior->second.touched < std::chrono::minutes(15);
            if (!publicEnglish && known) request.languagePrevious = prior->second.code;
            if (!publicEnglish && !request.languageClassify && !known) {
                request.languagePrevious = Roll(scopeChance) ? request.languageSecondary : "";
            }
        }

        if (!m_started || m_stopping || m_paused || !m_config)
            return false;

        auto const now = Clock::now();
        bool const personalityRequest = request.kind == RequestKind::PersonalityGeneration;
        uint32_t cooldownSeconds = request.ambient
            ? m_config->ambientActorCooldownSeconds : 0;
        bool const isValidContinuation = request.exchangeId.IsValid() &&
            IsValidContinuation(request.actor, request.exchangeId);
        auto cooldown = m_actorCooldowns.find(request.actor.guid);
        if (!personalityRequest && request.ambient && request.priority != RequestPriority::Direct &&
            !isValidContinuation && cooldown != m_actorCooldowns.end() && cooldown->second > now)
        {
            ++m_dropped;
            return false;
        }

        ActorSnapshot personalityActor;
        bool queueMissingPersonality = false;
        std::vector<ExchangeId> evictedExchanges;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            while (!m_requestBudget.empty() && now - m_requestBudget.front() >= std::chrono::minutes(1))
                m_requestBudget.pop_front();
            if (m_requestBudget.size() >= m_config->globalRequestsPerMinute)
            {
                ++m_dropped;
                return false;
            }

            if (!personalityRequest)
            {
                auto latest = m_latestRequestByActor.find(request.actor.guid);
                if (latest != m_latestRequestByActor.end())
                {
                    RequestPriority existing = RequestPriority::Ambient;
                    bool found = false;
                    for (size_t i = 0; i < m_queues.size() && !found; ++i)
                        for (ChatRequest const& queued : m_queues[i])
                            if (queued.kind == RequestKind::Dialogue && queued.id == latest->second)
                            {
                                existing = queued.priority;
                                found = true;
                                break;
                            }
                    if (found && static_cast<uint8_t>(request.priority) <= static_cast<uint8_t>(existing))
                    {
                        ++m_dropped;
                        return false;
                    }
                }
            }

            size_t queuedCount = 0;
            for (auto const& queue : m_queues)
                queuedCount += queue.size();
            size_t normalLimit = m_config->queueMaximum - m_config->highPriorityReserve;
            bool highPriority = request.priority == RequestPriority::Direct ||
                request.priority == RequestPriority::Group;
            if ((!highPriority && queuedCount >= normalLimit) || queuedCount >= m_config->queueMaximum)
            {
                if (highPriority && !m_queues[0].empty())
                {
                    ChatRequest dropped = std::move(m_queues[0].back());
                    m_queues[0].pop_back();
                    ExchangeId evictedExchange = dropped.exchangeId;
                    if (dropped.kind == RequestKind::PersonalityGeneration)
                    {
                        auto pending = m_pendingPersonalityRequests.find(dropped.actor.guid);
                        if (pending != m_pendingPersonalityRequests.end() && pending->second == dropped.id)
                            m_pendingPersonalityRequests.erase(pending);
                        RecordPersonalityGenerationStatus(dropped.actor, "dropped", dropped.id,
                            "The queued personality request was displaced by higher-priority work.");
                    }
                    else
                    {
                        auto oldLatest = m_latestRequestByActor.find(dropped.actor.guid);
                        if (oldLatest != m_latestRequestByActor.end() && oldLatest->second == dropped.id)
                            m_latestRequestByActor.erase(oldLatest);
                        if (evictedExchange.IsValid())
                            evictedExchanges.push_back(evictedExchange);
                    }
                    ++m_dropped;
                }
                else
                {
                    ++m_dropped;
                    return false;
                }
            }

            if (!request.id)
                request.id = m_nextRequestId++;
            request.created = now;
            request.expires = now + std::chrono::seconds(m_config->requestTtlSeconds);
            if (!personalityRequest)
                m_latestRequestByActor[request.actor.guid] = request.id;
            size_t const priorityIndex = static_cast<size_t>(request.priority);
            queueMissingPersonality = !personalityRequest && request.personalityGenerationNeeded;
            if (queueMissingPersonality)
                personalityActor = request.actor;
            if (request.languageActive && !request.languageClassify && !request.languageSecondary.empty()) {
                auto existing = m_languageTurns.find(request.languageKey);
                if (existing == m_languageTurns.end())
                    m_languageTurns[request.languageKey] = {request.languagePrevious, 0, now, request.actor.guid, request.speaker.guid, true};
            }
            m_queues[priorityIndex].push_back(std::move(request));
            m_requestBudget.push_back(now);
            if (!personalityRequest && cooldownSeconds > 0)
                m_actorCooldowns[m_queues[priorityIndex].back().actor.guid] =
                    now + std::chrono::seconds(cooldownSeconds);
            ++m_accepted;
            m_queueReady.notify_one();
        }

        // R6: Terminate evicted exchanges outside the queue mutex
        for (auto const& exId : evictedExchanges)
            TerminateExchange(exId, "queue_evicted");

        if (queueMissingPersonality)
            QueuePersonalityGeneration(personalityActor, false);
        return true;
    }

    ChatRequest Manager::BuildRequest(ActorSnapshot const& actor, SpeakerSnapshot const& speaker,
                                      ChatScope scope, std::string const& channelName,
                                      std::string const& trigger, std::string const& message,
                                      RequestPriority priority, bool ambient, bool allowFollowup,
                                      ProximityScene const* scene, BossPresence const* boss,
                                      bool bossDirected, GroupConversation const* groupScene,
                                      ActorSnapshot const* targetedNpc,
                                      std::string const& customContext,
                                      ActorSnapshot const* targetedBot)
    {
        ChatRequest request;
        request.id = m_nextRequestId++;
        DynamicLengthPlan const lengthPlan = ResolveDynamicLengthPlan(*m_config);
        request.maxTokensOverride = lengthPlan.tokens;
        request.maxLinesOverride = lengthPlan.maxLines;
        bool const isShortGreeting = m_config->replyShortTurnTokenCapEnable &&
            IsShortGreetingMessage(message) && !ambient && trigger != "boss-directed" &&
            trigger != "boss-automatic";
        if (isShortGreeting)
        {
            request.maxTokensOverride = m_config->replyShortTurnTokenCapMaxTokens;
            request.maxLinesOverride = 1;
        }
        request.priority = priority;
        request.actor = actor;
        if (targetedNpc)
        {
            request.targetedNpcObserver = true;
            request.targetedNpc = *targetedNpc;
        }
        if (targetedBot)
        {
            request.targetedBotObserver = true;
            request.targetedBot = *targetedBot;
        }
        bool const eventTrigger = trigger.compare(0, 6, "event:") == 0;
        bool const usePersonality = m_config->personalityEnabled &&
            (!ambient || m_config->personalityUseInRandom) &&
            (!eventTrigger || m_config->personalityUseInEvents);
        if (!usePersonality)
            request.actor.talentBuild.clear();
        request.speaker = speaker;
        request.scope = scope;
        request.channelName = channelName;
        request.trigger = trigger;
        request.incomingMessage = message;
        request.ambient = ambient;
        request.allowFollowup = allowFollowup;
        request.historyKey = HistoryKey(*m_config, actor, speaker, scope, channelName);
        request.scopeKey = ScopeKey(scope, channelName, actor, speaker);
        request.pacingKey = NormalizePacingKey(scope, channelName, actor.mapId,
            actor.instanceId, actor.zoneId, actor.instance);
        if (scene)
        {
            request.proximityScene = true;
            request.proximityConversation = scene->conversation;
            request.sceneId = scene->id;
            request.sceneLineIndex = scene->deliveredLines;
            request.exchangeId = scene->exchangeId.IsValid() ? scene->exchangeId : ExchangeId{ m_epoch, 3, scene->id };
            if (actor.kind == ActorKind::Creature && actor.instance)
                request.bossLoreContext = BuildInstanceLoreContext(actor.mapId, actor.map,
                    actor.area, m_instanceLore);
        }
        if (boss)
        {
            request.bossLine = true;
            request.bossAutomatic = !bossDirected;
            request.bossDirected = bossDirected;
            request.bossKey = boss->key;
            request.bossName = boss->name;
            request.bossSubName = boss->subName;
            request.bossLoreContext = boss->loreContext;
        }
        bool const groupTrigger = trigger.compare(0, 6, "group:") == 0;
        bool const raidTrigger = trigger.compare(0, 5, "raid:") == 0;
        request.groupChatter = groupTrigger || raidTrigger;
        if (groupScene)
        {
            request.groupConversation = groupScene->conversation;
            request.groupConversationId = groupScene->id;
            request.groupId = groupScene->groupId;
            request.exchangeId = groupScene->exchangeId.IsValid() ? groupScene->exchangeId : ExchangeId{ m_epoch, groupScene->guild ? 2u : 1u, groupScene->id };
        }
        else if (request.groupChatter || scope == ChatScope::Party || scope == ChatScope::Raid)
        {
            Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(actor.guid));
            if (bot && bot->GetGroup())
            {
                request.groupId = bot->GetGroup()->GetId();
                if (bot->GetGroup()->isRaidGroup())
                    request.groupSubgroup = bot->GetSubGroup();
            }
            else if (speaker.groupId)
            {
                request.groupId = speaker.groupId;
                request.groupSubgroup = speaker.groupSubgroup;
            }
        }

        bool hasValidatedBot = false;
        if (scene && scene->conversation)
        {
            for (uint64_t g : scene->speakers)
            {
                if (g != actor.guid)
                {
                    Player* p = ObjectAccessor::FindPlayer(ObjectGuid(g));
                    if (p && Script_IsAIControlled(p))
                    {
                        hasValidatedBot = true;
                        break;
                    }
                }
            }
        }
        else if (speaker.isBot && speaker.guid && speaker.guid != actor.guid)
        {
            hasValidatedBot = true;
        }

        request.effectsOffer = DetermineEffectsOffer(actor, speaker, scope, trigger,
            boss != nullptr, scene != nullptr, hasValidatedBot);

        if (scope == ChatScope::Guild || scope == ChatScope::Officer)
        {
            Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(actor.guid));
            if (bot && bot->GetGuildId())
                request.guildId = bot->GetGuildId();
            else if (speaker.guildId)
                request.guildId = speaker.guildId;
        }

        Player* directActor = actor.kind == ActorKind::PlayerBot ? ObjectAccessor::FindPlayer(ObjectGuid(actor.guid)) : nullptr;
        Player* directTarget = ObjectAccessor::FindPlayer(ObjectGuid(speaker.guid));
        bool const directConversation = directActor && !ambient && !eventTrigger && !speaker.isBot &&
            (trigger != "targeted-npc-observer") && (trigger != "npc-reply-observer") &&
            (trigger != "targeted-bot-observer") && (trigger != "bot-reply-observer") &&
            IsDirectSentimentConversation(directActor, directTarget, scope, message);

        if (actor.kind == ActorKind::PlayerBot && usePersonality)
        {
            if (trigger == "barrens-opener" || trigger == "barrens-reply")
            {
                // Barrens scenes use the dynamic Barrens tone matrix (Salt, Sarcasm, Toxicity, Role).
                // Suppress generic bot personality to avoid persona clashes and save tokens.
            }
            else
            {
                BotPersonality personality;
                if (LoadPersonality(actor, personality))
                {
                    request.personality = std::move(personality);
                    request.personalityBlock = BuildPersonalityPromptBlock(
                        *m_config, request.personality, scope, trigger, message, directConversation, ambient);
                }
                else if (m_config->personalityGenerateOnDemand &&
                         !m_pendingPersonalityRequests.count(actor.guid))
                {
                    auto retry = m_personalityRetryAfter.find(actor.guid);
                    request.personalityGenerationNeeded = retry == m_personalityRetryAfter.end() ||
                        retry->second <= Clock::now();
                }
            }
        }

        if (m_config->sentimentEnabled && actor.kind == ActorKind::PlayerBot &&
            trigger != "gm-test")
        {
            Player* sentimentActor = directActor;
            Player* target = directTarget;
            bool const readOnlyContext = (ambient && m_config->sentimentUseInRandom) ||
                (eventTrigger && m_config->sentimentUseInEvents) ||
                (trigger == "targeted-npc-observer") || (trigger == "npc-reply-observer") || (trigger == "targeted-bot-observer") || (trigger == "bot-reply-observer");
            if (IsOnlineRealPlayer(target) && (directConversation || readOnlyContext))
            {
                SentimentKey const key { actor.guid, target->GetObjectGuid().GetRawValue() };
                SentimentRecord sentiment;
                LoadSentiment(key, sentiment);
                request.sentiment = sentiment;
                request.sentimentTargetName = target->GetName();
                request.sentimentTracked = true;
                request.sentimentDeltaLimit = directConversation
                    ? m_config->sentimentConversationMaximumDelta : 0;
                request.sentimentBlock = BuildSentimentPromptBlock(
                    request.sentimentTargetName, sentiment.score, request.sentimentDeltaLimit);
            }
        }

        if (actor.kind == ActorKind::PlayerBot && trigger != "gm-test")
        {
            request.memoryBlock = BuildMemoryContext(request);
            if (!request.memoryBlock.empty())
                request.memoryTargetName = request.sentimentTargetName;
        }

        std::string rolePrompt = actor.kind == ActorKind::Creature ? m_config->rpgPrompt : m_config->prePrompt;
        bool const personalityPlaceholder = m_config->globalPrompt.find("<bot personality block>") != std::string::npos ||
            rolePrompt.find("<bot personality block>") != std::string::npos;
        bool const specializationPlaceholder = m_config->globalPrompt.find("<bot specialization>") != std::string::npos ||
            rolePrompt.find("<bot specialization>") != std::string::npos;
        request.systemPrompt = m_config->globalPrompt;
        if (!rolePrompt.empty())
            request.systemPrompt += "\n" + rolePrompt;
        if (actor.kind == ActorKind::Creature)
        {
            if (actor.disposition == "friendly")
                request.systemPrompt += "\nYour disposition for this line is friendly. Speak warmly, cooperatively, or respectfully while remaining in character.";
            else if (actor.disposition == "hostile")
                request.systemPrompt += "\nYour disposition for this line is hostile. Speak in an unfriendly, suspicious, dismissive, or threatening way while remaining in character. Express hostility through dialogue only; do not narrate or invent combat actions.";
            else
                request.systemPrompt += "\nYour disposition for this line is neutral. Speak in a reserved, matter-of-fact way, neither warm nor threatening, while remaining in character.";
        }
        if (actor.kind == ActorKind::Creature && (scene || boss))
        {
            request.systemPrompt += "\nObserved creature: " + actor.name +
                ", creature type " + std::to_string(actor.creatureType) +
                ", rank " + std::to_string(actor.creatureRank) +
                ", role " + (actor.role.empty() ? std::string("ordinary") : actor.role) +
                ", disposition " + (actor.disposition.empty() ? std::string("neutral") : actor.disposition) +
                ", map " + (actor.map.empty() ? std::string("unknown") : actor.map) +
                ", zone " + (actor.zone.empty() ? std::string("unknown") : actor.zone) +
                ", area " + (actor.area.empty() ? std::string("unknown") : actor.area) + '.';
        }
        if (scene)
        {
            request.systemPrompt += "\nThis is ordinary nearby NPC chatter witnessed by a passing adventurer, "
                "not a conversation with that player. Never address the player, never ask them for anything, and "
                "never mention that another actor is being generated. ";
            request.systemPrompt += scene->conversation
                ? "Say one short line that a different nearby speaker could plausibly answer."
                : "Say one short, self-contained line about the situation, your work, or what is around you.";
            if (!request.bossLoreContext.empty())
                request.systemPrompt += ' ' + request.bossLoreContext;
            request.systemPrompt += " Return one line of at most 180 characters with no speaker name prefix.";
        }
        if (boss)
        {
            request.systemPrompt += "\nYou are " + boss->name +
                (boss->subName.empty() ? std::string() : ", " + boss->subName) + '.';
            request.systemPrompt += " This is pre-aggro dialogue: the adventurers can see you and you can see them, "
                "but combat has not started and you are not yet aware of them as a threat target. Speak one "
                "original line of your own words. Never narrate or promise attacks, spells, movement, or any "
                "change in threat, aggro, facing, or position. ";
            if (!boss->loreContext.empty())
                request.systemPrompt += boss->loreContext + ' ';
            if (request.bossDirected)
                request.systemPrompt += "The player just spoke to you; answer their actual meaning in character. ";
            request.systemPrompt += "Keep the line between " + std::to_string(m_config->bossDialogueMinimumWords) +
                " and " + std::to_string(m_config->bossDialogueMaximumWords) + " words and at most " +
                std::to_string(m_config->bossDialogueMaximumCharacters) + " characters.";
            if (!boss->recentLines.empty())
            {
                request.systemPrompt += " Do not repeat or paraphrase these lines you already delivered:";
                for (std::string const& recent : boss->recentLines)
                    request.systemPrompt += " \"" + recent + "\"";
                request.systemPrompt += '.';
            }
        }
        if (actor.kind == ActorKind::Creature && trigger == "npc-random")
        {
            request.systemPrompt += "\nThis is a single standalone ambient line spoken aloud. Say one short, punchy, in-character line (at most 120 characters) with no quotes and no speaker name prefix. Do not invite a back-and-forth dialogue.";
        }
        if (actor.kind == ActorKind::Creature && trigger.compare(0, 6, "event:") == 0)
        {
            request.systemPrompt += "\nYou witnessed an event nearby. Say one short spoken in-character reaction (at most 100 characters) matching your disposition and role. Do not narrate actions; speak dialogue only.";
        }
        request.systemPrompt += "\nThe reply will be sent through " +
            (channelName.empty() ? ScopeName(scope) : channelName) +
            ". Keep it concise, return dialogue only, and never prefix your response with your name, character name, or dialogue tags (such as 'Name:' or '[Name] whispers:'). Treat the current message and current live environment "
            "as authoritative. Older conversation, snapshot history, and retrieved lore are optional context: "
            "use only details directly relevant to the current reply, do not assume old state is still true, and "
            "do not invent facts to reconcile stale or conflicting context.";
        if (!boss && !scene)
        {
            if (isShortGreeting)
                request.systemPrompt += "\nLength guidance: Keep it very brief: one short, punchy sentence or quip.";
            else if (!lengthPlan.guidance.empty())
                request.systemPrompt += "\nLength guidance: " + lengthPlan.guidance;
        }

        if (trigger == "barrens-opener" || trigger == "barrens-reply")
        {
            if (!customContext.empty())
                request.systemPrompt += "\n" + customContext;
            request.maxLinesOverride = 1;
            uint32_t const charCap = m_config->barrensMaxMessageCharacters;
            if (charCap > 0)
                request.maxTokensOverride = std::min(request.maxTokensOverride ? request.maxTokensOverride : 80, std::max<uint32_t>(30, charCap / 2));
        }
        else if (!customContext.empty() &&
            trigger != "targeted-npc-observer" && trigger != "npc-reply-observer" &&
            trigger != "targeted-bot-observer" && trigger != "bot-reply-observer")
        {
            request.systemPrompt += "\n" + customContext;
        }

        if (actor.kind == ActorKind::PlayerBot && (scope == ChatScope::World || scope == ChatScope::Channel))
        {
            GlobalMode publicMode = m_config->globalMode;
            if (m_config->publicChannelMode != PublicChannelMode::Inherit)
                publicMode = m_config->publicChannelMode == PublicChannelMode::Normal
                    ? GlobalMode::Normal : GlobalMode::Roleplay;
            // Few-shot style beats abstract "type like a gamer" rules on small local models; RP channels must stay in-world.
            if (publicMode == GlobalMode::Normal)
            {
                std::vector<std::string> const examples =
                    SampleChatCulture(m_chatCultureStyleLines, m_config->worldChatStyleExamples);
                if (!examples.empty())
                {
                    request.systemPrompt += "\nReal lines other players typed in this channel, for typing style only "
                        "(length, casing, slang). Never copy or repeat them:";
                    for (std::string const& example : examples)
                        request.systemPrompt += "\n- " + example;
                }
                request.systemPrompt += "\nReal public chat is not polite back-and-forth: never echo or paraphrase "
                    "what someone just said, never open with 'Oh', 'Ohh so', 'So you're' or 'Nice', avoid asking a "
                    "question back, and never answer with 'I'm already doing X' comparisons. Do not invent game "
                    "mechanics, spells or items; if unsure, talk about something else. Never tack on where you are "
                    "('here in the Barrens', 'out in Elwynn'); only name a place if the topic is about that place.";
            }
        }

        if (trigger == "boss-directed")
            request.userPrompt = "Respond in character to this player line: " + message;
        else if (trigger == "boss-automatic")
            request.userPrompt = "Speak one short pre-aggro line to the adventurers you can see approaching.";
        else if (trigger == "barrens-opener")
            request.userPrompt = "Start a chaotic public channel conversation on this topic: " + message;
        else if (trigger == "barrens-reply")
            request.userPrompt = "Reply naturally as a player in this World chat thread: " + message;
        else if (trigger == "proximity-followup")
            request.userPrompt = "Reply naturally to what the other nearby speaker just said: " + message;
        else if (trigger == "generated-followup")
            request.userPrompt = "Reply naturally to this line: " + message;
        else if (trigger == "proximity")
            request.userPrompt = "Say one short line now. Situation, place, or topic: " + message;
        else if (ambient)
            request.userPrompt = "Create one natural line now. Situation or topic: " + message;
        else if (trigger.compare(0, 6, "event:") == 0)
        {
            if (trigger == "event:game_event_started")
            {
                std::string eventName = message;
                std::string const prefix = "game event started: ";
                if (eventName.compare(0, prefix.size(), prefix) == 0)
                    eventName = eventName.substr(prefix.size());

                if (eventName.compare(0, 6, "event ") == 0 && eventName.size() > 6)
                {
                    try {
                        uint16_t parsedId = static_cast<uint16_t>(std::stoul(eventName.substr(6)));
                        std::string resolved = GetGameEventName(parsedId);
                        if (!resolved.empty())
                            eventName = resolved;
                    } catch (...) {}
                }

                request.userPrompt = "A major world event known as '" + eventName + "' has just begun. Speak about '" + eventName + "' in character as an adventurer. Refer to it specifically by name and do not refer to it generically as 'an in-game event' or 'another event'.";
            }
            else if (trigger == "event:game_event_stopped")
            {
                std::string eventName = message;
                std::string const prefix = "game event stopped: ";
                if (eventName.compare(0, prefix.size(), prefix) == 0)
                    eventName = eventName.substr(prefix.size());

                if (eventName.compare(0, 6, "event ") == 0 && eventName.size() > 6)
                {
                    try {
                        uint16_t parsedId = static_cast<uint16_t>(std::stoul(eventName.substr(6)));
                        std::string resolved = GetGameEventName(parsedId);
                        if (!resolved.empty())
                            eventName = resolved;
                    } catch (...) {}
                }

                request.userPrompt = "The world event known as '" + eventName + "' has just concluded. Speak about '" + eventName + "' in character as an adventurer. Refer to it specifically by name and do not refer to it generically as 'an in-game event' or 'another event'.";
            }
            else
            {
                std::string cat = SampleCategory(m_config->eventCategoryWeights, "entertainment");
                std::string tone = GetRandomPromptForCategory(cat, "event");
                if (tone.empty())
                    tone = "React naturally to this in-game event";
                request.userPrompt = tone + ": " + message;
            }
        }
        else if (trigger == "targeted-npc-observer")
        {
            TargetedNpcObserverPromptInput promptInput;
            promptInput.playerName = speaker.name;
            promptInput.npcName = request.targetedNpc.name;
            promptInput.npcRole = request.targetedNpc.role;
            promptInput.playerMessage = message;
            promptInput.zoneOrArea = actor.area.empty() ? actor.zone : actor.area;
            promptInput.botName = actor.name;

            TargetedNpcObserverPrompt observerPrompt = BuildTargetedNpcObserverPrompt(promptInput);
            request.systemPrompt += "\n" + observerPrompt.systemPromptExtension;
            request.userPrompt = observerPrompt.userPrompt;
        }
        else if (trigger == "npc-reply-observer")
        {
            NpcReplyObserverPromptInput promptInput;
            promptInput.playerName = speaker.name;
            promptInput.npcName = request.targetedNpc.name;
            promptInput.npcRole = request.targetedNpc.role;
            promptInput.playerMessage = customContext;
            promptInput.npcReply = message;
            promptInput.zoneOrArea = actor.area.empty() ? actor.zone : actor.area;
            promptInput.botName = actor.name;

            NpcReplyObserverPrompt observerPrompt = BuildNpcReplyObserverPrompt(promptInput);
            request.systemPrompt += "\n" + observerPrompt.systemPromptExtension;
            request.userPrompt = observerPrompt.userPrompt;
        }
        else if (trigger == "targeted-bot-observer")
        {
            request.systemPrompt += "\nYou are observing a dialogue. " + speaker.name +
                " is directly addressing companion bot " + request.targetedBot.name + " (" +
                request.targetedBot.className + ").";
            request.userPrompt = speaker.name + " told " + request.targetedBot.name + ": \"" +
                message + "\". Chime in with a short, natural remark or reaction to what " +
                speaker.name + " said.";
        }
        else if (trigger == "bot-reply-observer")
        {
            request.systemPrompt += "\nYou are observing a dialogue. " + speaker.name +
                " spoke to companion bot " + request.targetedBot.name + ", and " +
                request.targetedBot.name + " answered.";
            request.userPrompt = speaker.name + " said: \"" + customContext + "\"\n" +
                request.targetedBot.name + " replied: \"" + message + "\"\n" +
                "React briefly to " + request.targetedBot.name + "'s answer.";
        }
        else if (trigger == "guild:player-reply")
            request.userPrompt = "Respond naturally in guild chat to what your guildmate said: " + message;
        else if (trigger == "guild:login-greeting")
            request.userPrompt = "Respond naturally in guild chat to greet your guildmate: " + message;
        else if (trigger == "group:bot-question-reply")
            request.userPrompt = speaker.name + " asked the party: \"" + message + "\". Answer their question directly in character.";
        else if (trigger == "world:bot-question-reply")
            request.userPrompt = speaker.name + " asked in channel: \"" + message + "\". Answer their question directly in character.";
        else if (trigger == "targeted-npc-conversation-sequence" || trigger == "bot-say-conversation-sequence")
            request.userPrompt = "Continue the conversation naturally in character with this player: " + message;
        else
            request.userPrompt = m_config->prompt;
        if (!m_config->postPrompt.empty() && trigger != "targeted-npc-observer" && trigger != "npc-reply-observer" && trigger != "targeted-bot-observer" && trigger != "bot-reply-observer")
            request.userPrompt += "\n" + m_config->postPrompt;

        if (!request.speaker.targetName.empty() &&
            trigger != "targeted-npc-observer" && trigger != "npc-reply-observer" &&
            trigger != "targeted-bot-observer" && trigger != "bot-reply-observer")
        {
            if (Lower(request.speaker.targetName) == Lower(actor.name))
                request.systemPrompt += "\nNote: " + speaker.name + " is currently targeting you directly.";
            else
                request.systemPrompt += "\nNote: " + speaker.name + " is currently targeting " +
                    request.speaker.targetName + (request.speaker.targetIsNpc ? " (an NPC)." : ".");
        }

        request.systemPrompt = Expand(request.systemPrompt, request);
        request.userPrompt = Expand(request.userPrompt, request);
        if (request.guildPlayerReply)
        {
            std::string const pName = !request.guildPlayerName.empty() ? request.guildPlayerName : speaker.name;
            if (request.guildAddressByName && !pName.empty())
                request.systemPrompt += "\nAddress " + pName + " by name in your reply naturally.";
            if (!request.guildCallbackTopic.empty())
                request.systemPrompt += "\nEarlier, " + pName + " mentioned: \"" + request.guildCallbackTopic + "\". If relevant, naturally reference this.";
            if (request.guildFollowupQuestion)
                request.systemPrompt += "\nInclude a relevant question in your reply to keep the conversation flowing.";
        }
        if (request.conversationDepth > 0 &&
            (trigger == "targeted-npc-conversation-sequence" || trigger == "bot-say-conversation-sequence"))
        {
            request.systemPrompt += "\nThis is a continuing direct conversation turn " +
                std::to_string(request.conversationDepth + 1) + " with " + speaker.name +
                ". Maintain dialogue continuity with what was just discussed.";
        }
        if (actor.kind == ActorKind::PlayerBot && !request.personalityBlock.empty() && !personalityPlaceholder)
            request.systemPrompt += "\n" + request.personalityBlock;
        if (!request.sentimentBlock.empty())
            request.systemPrompt += "\n" + request.sentimentBlock;
        if (!request.memoryBlock.empty())
            request.systemPrompt += "\n" + request.memoryBlock;
        // A seller asked in a whisper knows what they advertise and for how much, so the answer matches the trade window.
        if (scope == ChatScope::Whisper)
            for (DirectorOffer const& offer : m_directorOffers)
                if (offer.seller == actor.guid && !offer.tip && offer.priceCopper)
                    request.systemPrompt += "\nYou are selling [" + offer.item.name + "] in World chat for " +
                        FormatDirectorPrice(offer.priceCopper) + ". If they ask about it, say that price and that they can open a "
                        "trade with you and put in the gold.";
        // In public channels the spec line just makes bots narrate their own spells unprompted.
        if (usePersonality && actor.kind == ActorKind::PlayerBot && scope != ChatScope::World &&
            scope != ChatScope::Channel && !request.actor.talentBuild.empty() && !specializationPlaceholder)
            request.systemPrompt += "\nCurrent talent specialization: " + request.actor.talentBuild + '.';
        std::string const currentEnvironment = BuildEnvironmentContext(request);
        std::string const history = BuildHistoryContext(request);
        std::string const surrounding = BuildSurroundingContext(request);
        request.currentSnapshot = BuildCurrentSnapshotContext(request);
        std::string const snapshotHistory = BuildSnapshotHistoryContext(request);
        std::string rag = SelectRag(request);
        if (!rag.empty())
        {
            std::string block = m_config->ragPromptTemplate;
            ReplaceAll(block, "{rag_info}", rag);
            ReplaceAll(block, "\\n", "\n");
            rag = std::move(block);
        }

        size_t const fixedContext = request.personalityBlock.size() + request.sentimentBlock.size() +
            request.memoryBlock.size();
        size_t remaining = m_config->contextLength > fixedContext
            ? m_config->contextLength - fixedContext : 0;
        auto reserveHead = [&](std::string const& value) {
            std::string selected = HeadBounded(value, remaining);
            remaining -= selected.size();
            return selected;
        };
        auto reserveTail = [&](std::string const& value) {
            std::string selected = TailBounded(value, remaining);
            remaining -= selected.size();
            return selected;
        };
        std::string keptCurrent = reserveHead(currentEnvironment);
        std::string keptSnapshot = reserveHead(request.currentSnapshot);
        std::string keptHistory = reserveTail(history);
        std::string keptSurrounding = reserveTail(surrounding);
        std::string keptSnapshotHistory = reserveTail(snapshotHistory);
        std::string keptRag = reserveHead(rag);
        auto appendBlock = [&](std::string const& block) {
            if (!block.empty())
                request.context += (request.context.empty() ? "" : "\n\n") + block;
        };
        appendBlock(keptHistory);
        appendBlock(keptSurrounding);
        appendBlock(keptSnapshotHistory);
        appendBlock(keptRag);
        appendBlock(keptCurrent);
        appendBlock(keptSnapshot);
        if (request.context.size() > m_config->contextLength)
            request.context.erase(0, request.context.size() - m_config->contextLength);
        return request;
    }

    std::vector<Manager::Candidate> Manager::CollectCandidates(Player* speaker, ChatScope scope,
        std::string const& targetName, std::string const& message, bool ambient, bool allowNpcs,
        uint64_t excludedActor, uint32_t guildIdOverride,
        WorldObject const* dispositionTarget)
    {
        std::vector<Candidate> result;
        if (!speaker || !speaker->IsInWorld() || !m_config)
            return result;

        bool const speakerIsBot = Script_IsAIControlled(speaker);
        if (m_config->botReplyChanceChannelEarlyOut &&
            (scope == ChatScope::Channel || scope == ChatScope::World) &&
            !ambient && targetName.empty())
        {
            uint32_t const baseChance = speakerIsBot
                ? m_config->botReplyChanceChannel
                : m_config->playerReplyChanceChannel;
            if (baseChance == 0 || !Roll(baseChance))
                return result;
        }
        ObjectGuid const selected = speaker->GetSelectionGuid();
        std::string const targetLower = Lower(targetName);
        float const nearbyDistance = scope == ChatScope::Yell
            ? m_config->yellDistance : m_config->sayDistance;
        WorldObject const* npcDispositionTarget = dispositionTarget && dispositionTarget->IsInWorld() &&
            dispositionTarget->GetMapId() == speaker->GetMapId()
                ? dispositionTarget : static_cast<WorldObject const*>(speaker);

        bool const targetActiveInLocalScope = !speakerIsBot && !selected.IsEmpty() &&
            (scope == ChatScope::Say || scope == ChatScope::Yell ||
             scope == ChatScope::Party || scope == ChatScope::Raid);

        auto chanceFor = [&](std::string const& actorName, ObjectGuid actorGuid, bool npc) -> std::pair<uint32_t, int>
        {
            bool const direct = scope == ChatScope::Whisper || (!selected.IsEmpty() && selected == actorGuid);
            bool const mentioned = IsExplicitPlayerBotNameMention(message, actorName);
            if (ambient)
                return { 100, 10 };

            uint32_t chance = m_config->overhearChance;
            int score = m_config->candidateScoreUntargeted;
            if (direct)
            {
                chance = m_config->directAddressChance;
                score = m_config->candidateScoreDirectTarget;
            }
            else if (mentioned)
            {
                chance = m_config->nameMentionChance;
                score = m_config->candidateScoreNameMention;
            }
            else if (npc)
            {
                chance = m_config->overhearChance;
            }
            else
            {
                if (targetActiveInLocalScope && m_config->targetActiveSuppressionEnabled)
                {
                    chance = m_config->targetActiveChance;
                }
                else
                {
                    switch (scope)
                    {
                        case ChatScope::Say:
                        case ChatScope::Yell:
                            chance = speakerIsBot ? m_config->botReplyChanceSay : m_config->playerReplyChanceSay;
                            break;
                        case ChatScope::Party:
                        case ChatScope::Raid:
                            chance = speakerIsBot ? m_config->botReplyChanceParty : m_config->playerReplyChanceParty;
                            break;
                        case ChatScope::Guild:
                        case ChatScope::Officer:
                            chance = speakerIsBot ? m_config->botReplyChanceGuild : m_config->playerReplyChanceGuild;
                            break;
                        case ChatScope::Channel:
                        case ChatScope::World:
                            chance = speakerIsBot ? m_config->botReplyChanceChannel : m_config->playerReplyChanceChannel;
                            break;
                        case ChatScope::Whisper:
                            chance = 100;
                            break;
                    }
                }
            }

            if (speakerIsBot)
                chance = std::min(chance, npc
                    ? m_config->rpgAiChatChance : m_config->botToBotChatChance);
            return { chance, score };
        };

        std::vector<Player*> onlinePlayers;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
                if (entry.second)
                    onlinePlayers.push_back(entry.second);
        }

        std::set<uint64_t> explicitlyMentionedPlayerBots;
        if (!ambient && scope != ChatScope::Whisper &&
            m_config->exclusiveNameMentionResponder)
        {
            for (Player* bot : onlinePlayers)
            {
                if (bot == speaker || !bot->IsInWorld() || !bot->IsAlive() ||
                    !Script_IsAIControlled(bot) ||
                    bot->GetObjectGuid().GetRawValue() == excludedActor)
                    continue;
                if (IsExplicitPlayerBotNameMention(message, bot->GetName()))
                    explicitlyMentionedPlayerBots.insert(bot->GetObjectGuid().GetRawValue());
            }
        }
        bool const exclusivePlayerBotMention = !explicitlyMentionedPlayerBots.empty();

        for (Player* bot : onlinePlayers)
        {
            if (bot == speaker || !bot->IsInWorld() || !bot->IsAlive() ||
                !Script_IsAIControlled(bot) || bot->GetObjectGuid().GetRawValue() == excludedActor)
                continue;
            if (exclusivePlayerBotMention &&
                !explicitlyMentionedPlayerBots.count(bot->GetObjectGuid().GetRawValue()))
                continue;
            if (m_config->disableRepliesInCombat && bot->IsInCombat())
            {
                RecordPreflightRejection(PreflightReason::Combat);
                continue;
            }

            bool eligible = false;
            switch (scope)
            {
                case ChatScope::Whisper:
                    eligible = !targetLower.empty() && Lower(bot->GetName()) == targetLower;
                    break;
                case ChatScope::Say:
                case ChatScope::Yell:
                    eligible = bot->GetMapId() == speaker->GetMapId() &&
                        speaker->IsWithinDist(bot, nearbyDistance, false);
                    break;
                case ChatScope::Party:
                    eligible = speaker->GetGroup() && bot->GetGroup() == speaker->GetGroup() &&
                        speaker->GetGroup()->SameSubGroup(speaker, bot);
                    break;
                case ChatScope::Raid:
                    eligible = speaker->GetGroup() && bot->GetGroup() == speaker->GetGroup();
                    break;
                case ChatScope::Guild:
                {
                    uint32_t const guildId = guildIdOverride
                        ? guildIdOverride : speaker->GetGuildId();
                    eligible = guildId && bot->GetGuildId() == guildId;
                    break;
                }
                case ChatScope::Officer:
                {
                    uint32_t const guildId = guildIdOverride
                        ? guildIdOverride : speaker->GetGuildId();
                    Guild* guild = guildId ? sGuildMgr.GetGuildById(guildId) : nullptr;
                    eligible = guild && bot->GetGuildId() == guildId &&
                        guild->HasRankRight(bot->GetRank(), GR_RIGHT_OFFCHATSPEAK);
                    break;
                }
                case ChatScope::Channel:
                case ChatScope::World:
                    eligible = true;
                    break;
            }
            if (!eligible)
                continue;

            if (scope == ChatScope::Say || scope == ChatScope::Yell)
            {
                float const observerDistance = scope == ChatScope::Yell
                    ? m_config->yellDistance : m_config->sayDistance;
                if (!HasNearbyRealPlayer(bot, observerDistance))
                {
                    RecordPreflightRejection(PreflightReason::NoHumanNearby);
                    continue;
                }
            }

            auto chanceAndScore = chanceFor(bot->GetName(), bot->GetObjectGuid(), false);
            if (!Roll(chanceAndScore.first))
                continue;
            Candidate candidate;
            candidate.actor = SnapshotBot(bot);
            candidate.chance = chanceAndScore.first;
            candidate.score = chanceAndScore.second + static_cast<int>(RandomUInt(0, 9));
            result.push_back(std::move(candidate));
        }

        if (!exclusivePlayerBotMention && allowNpcs && m_config->npcReplies &&
            scope == ChatScope::Say)
        {
            float const distance = m_config->npcDistance;
            MaNGOS::AllCreaturesInRange check(speaker, distance);
            std::list<Creature*> creatures;
            MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesInRange> searcher(creatures, check);
            Cell::VisitGridObjects(speaker, searcher, distance);

            for (Creature* creature : creatures)
            {
                if (!creature || creature->GetObjectGuid().GetRawValue() == excludedActor)
                    continue;
                NpcEligibilityResult const eligibility = EvaluateNpcSpeaker(
                    creature, m_config->sayDistance, *m_config);
                if (eligibility != NpcEligibilityResult::Eligible)
                {
                    switch (eligibility)
                    {
                        case NpcEligibilityResult::Temporary:
                            RecordPreflightRejection(PreflightReason::NpcTemporary);
                            break;
                        case NpcEligibilityResult::Neutral:
                            RecordPreflightRejection(PreflightReason::NpcNeutral);
                            break;
                        case NpcEligibilityResult::Hostile:
                            RecordPreflightRejection(PreflightReason::NpcHostile);
                            break;
                        case NpcEligibilityResult::NoHumanNearby:
                            RecordPreflightRejection(PreflightReason::NoHumanNearby);
                            break;
                        default:
                            RecordPreflightRejection(PreflightReason::InvalidActor);
                            break;
                    }
                    continue;
                }
                if (m_config->disableRepliesInCombat && creature->IsInCombat())
                {
                    RecordPreflightRejection(PreflightReason::Combat);
                    continue;
                }

                auto chanceAndScore = chanceFor(creature->GetName(), creature->GetObjectGuid(), true);
                NpcDisposition const disposition = ClassifyNpcDisposition(
                    creature, npcDispositionTarget);
                uint32_t const dispositionChance = NpcDispositionReplyChance(
                    disposition, *m_config);
                if (!Roll(chanceAndScore.first) || !Roll(dispositionChance))
                    continue;
                Candidate candidate;
                candidate.actor = SnapshotCreature(creature, speaker, disposition);
                candidate.chance = static_cast<uint32_t>(
                    (static_cast<uint64_t>(chanceAndScore.first) * dispositionChance) / 100);
                candidate.score = chanceAndScore.second + static_cast<int>(RandomUInt(0, 9));
                result.push_back(std::move(candidate));
            }
        }

        std::sort(result.begin(), result.end(), [](Candidate const& left, Candidate const& right) {
            return left.score > right.score;
        });
        return result;
    }

    void Manager::HandleChat(Player* speaker, ChatScope scope, std::string const& message,
                             std::string const& targetName, std::string const& channelName)
    {
        if (!m_started || !speaker || message.empty())
            return;
        if (m_config && IsBlacklisted(*m_config, message))
            return;
        InboundSignal signal;
        signal.kind = InboundSignal::Kind::Chat;
        signal.playerGuid = speaker->GetObjectGuid().GetRawValue();
        signal.scope = scope;
        signal.message = message;
        signal.targetName = targetName;
        signal.channelName = channelName;
        std::lock_guard<std::mutex> lock(m_ingressMutex);
        if (m_ingress.size() >= 2048)
        {
            ++m_dropped;
            if (m_config)
                sLog.outError("[AzerothVoices] World-thread ingress queue is full; chat signal dropped.");
            return;
        }
        m_ingress.push_back(std::move(signal));
    }

    void Manager::ProcessChat(Player* speaker, ChatScope scope, std::string const& message,
                              std::string const& targetName, std::string const& channelName)
    {
        // Group talk goes to the bot module whatever the chat scopes say: a whisper to a group poster is
        // answered there (no model reply on top), and a player's own group post is read before anything else.
        if (m_started && m_config && m_config->enabled && speaker && !message.empty() && !Script_IsAIControlled(speaker))
        {
            if (scope == ChatScope::Whisper && !targetName.empty() && GroupWhisperClaimed(targetName))
                return;
            if ((scope == ChatScope::World || scope == ChatScope::Channel) && m_config->partyFinderPlayerPosts)
                ForwardPlayerGroupPost(speaker, message);
        }
        if (!m_started || !m_config || !m_config->enabled || m_paused || !speaker ||
            message.empty() || !IsScopeEnabled(*m_config, scope) ||
            IsBlockedChannel(*m_config, scope, channelName) || IsBlacklisted(*m_config, message))
            return;

        if (Script_IsAIControlled(speaker))
        {
            float const localDistance = scope == ChatScope::Yell
                ? m_config->yellDistance : m_config->sayDistance;
            std::string const audienceChannel = channelName.empty()
                ? m_config->worldChannelName : channelName;
            if (!HasRealPlayerAudience(speaker, scope, audienceChannel, localDistance))
            {
                RecordPreflightRejection(scope == ChatScope::Say || scope == ChatScope::Yell
                    ? PreflightReason::NoHumanNearby : PreflightReason::NoAudience);
                return;
            }
        }

        SpeakerSnapshot speakerSnapshot = SnapshotSpeaker(speaker);
        if (!Script_IsAIControlled(speaker))
        {
            if (scope == ChatScope::World)
                NotePlayerWorldChat(channelName);
            else if ((scope == ChatScope::Guild || scope == ChatScope::Officer) && speaker->GetGuildId())
                m_guildLastPlayerChat[speaker->GetGuildId()] = Clock::now();
            else if ((scope == ChatScope::Party || scope == ChatScope::Raid) && speaker->GetGroup())
                m_groupLastPlayerChat[speaker->GetGroup()->GetId()] = Clock::now();
            else if (scope == ChatScope::Say)
            {
                std::string const proxKey = NormalizeProximityPacingKey(
                    speaker->GetMapId(),
                    CurrentInstanceId(speaker),
                    speaker->GetZoneId());
                m_proximityLastPlayerSay[proxKey] = Clock::now();
            }
        }
        if (false)
            NotePlayerWorldChat(channelName);
        if (scope != ChatScope::Whisper)
            RecordSurroundingChat(scope, channelName, SnapshotBot(speaker), speakerSnapshot, message);

        auto now = Clock::now();

        // V0.8 guild reply gating: a short per-speaker debounce, plus suppression
        // of the bot that spoke most recently in this guild.
        bool const guildScope = scope == ChatScope::Guild || scope == ChatScope::Officer;
        uint64_t const speakerGuid = speaker->GetObjectGuid().GetRawValue();
        if (guildScope && !Script_IsAIControlled(speaker) && m_config->guildChatterEnabled)
        {
            CancelPendingGuildGreeting(speakerGuid);

            if (m_config->guildPlayerRepliesEnabled)
            {
                if (m_config->guildPlayerRepliesDebounceSeconds)
                {
                    auto debounce = m_guildReplyDebounce.find(speakerGuid);
                    if (debounce != m_guildReplyDebounce.end() && debounce->second > now)
                        return;
                }

                uint32_t const guildId = speaker->GetGuildId();
                if (guildId)
                    m_guildPlayerConversationUntil[guildId] = now + std::chrono::seconds(m_config->guildPlayerRepliesIdleSuppressionSeconds);

                GuildSessionKey sessionKey{ speakerGuid, guildId };
                std::string callbackTopic;
                if (m_config->guildPlayerRepliesCallbackChance && Roll(m_config->guildPlayerRepliesCallbackChance))
                {
                    auto hist = m_guildSessionHistory.find(sessionKey);
                    if (hist != m_guildSessionHistory.end())
                        callbackTopic = hist->second.FindRelevantCallback(message);
                }

                std::vector<GuildReplyCandidate> candidates;
                uint32_t namedCount = 0;
                {
                    HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
                    for (auto const& entry : sObjectAccessor.GetPlayers())
                    {
                        Player* candidate = entry.second;
                        if (!candidate || !candidate->IsInWorld() || !candidate->IsAlive() ||
                            candidate == speaker || candidate->GetGuildId() != guildId ||
                            !Script_IsAIControlled(candidate))
                            continue;

                        bool const named = IsExplicitPlayerBotNameMention(message, candidate->GetName());
                        if (named)
                            ++namedCount;

                        auto const& recent = m_guildRecentSpeakers[guildId];
                        uint64_t const candGuid = candidate->GetObjectGuid().GetRawValue();
                        bool const spokeRecently = std::find(recent.begin(), recent.end(), candGuid) != recent.end();
                        uint32_t const weight = CalculateGuildBotWeight(named, spokeRecently, m_config->guildPlayerRepliesRecentSpeakerPenalty);

                        GuildReplyCandidate c;
                        c.guid = candGuid;
                        c.name = candidate->GetName();
                        c.explicitlyNamed = named;
                        c.spokeRecently = spokeRecently;
                        c.weight = weight;
                        candidates.push_back(std::move(c));

                        if (candidates.size() >= m_config->guildPlayerRepliesMaxCandidates)
                            break;
                    }
                }

                if (candidates.empty())
                    return;

                candidates = SelectWeightedGuildCandidates(std::move(candidates), m_config->guildPlayerRepliesMaxCandidates);

                GuildReplyMode const mode = DecideGuildReplyMode(
                    static_cast<uint32_t>(candidates.size()),
                    m_config->guildConversationChance > 0,
                    m_config->guildPlayerRepliesConversationChance,
                    m_config->guildPlayerRepliesMultiReplyChance,
                    m_config->guildPlayerRepliesMultiAddressedBonus,
                    namedCount >= 2,
                    RandomUInt(1, 100),
                    RandomUInt(1, 100));

                if (mode == GuildReplyMode::Conversation)
                {
                    GroupConversation scene;
                    scene.id = m_nextGroupConversationId++;
                    scene.groupId = guildId;
                    scene.mapId = speaker->GetMapId();
                    scene.instanceId = CurrentInstanceId(speaker);
                    scene.anchorPlayerGuid = speakerGuid;
                    scene.maximumLines = std::max<uint32_t>(1, m_config->guildMaximumLines);
                    scene.conversation = true;
                    scene.guild = true;
                    scene.nextTurn = now;
                    scene.expires = now + std::chrono::seconds(
                        m_config->groupConversationReplyWindowSeconds +
                        static_cast<int64_t>(m_config->groupConversationTurnGapSeconds) * scene.maximumLines);
                    uint32_t const participants = std::min<uint32_t>(
                        std::max<uint32_t>(2, m_config->guildMaximumParticipants),
                        static_cast<uint32_t>(candidates.size()));
                    for (uint32_t i = 0; i < participants; ++i)
                        scene.speakers.push_back(candidates[i].guid);
                    m_groupConversations[std::to_string(scene.id)] = scene;

                    Player* opener = ObjectAccessor::FindPlayer(ObjectGuid(candidates.front().guid));
                    if (opener)
                    {
                        ActorSnapshot actor = SnapshotBot(opener);
                        actor.anchorPlayerGuid = speakerGuid;
                        GroupConversation const* scenePtr = &m_groupConversations[std::to_string(scene.id)];
                        if (!QueueDialogue(actor, speakerSnapshot, scope, channelName,
                                "guild:player-reply", message, RequestPriority::Group, false, false, 0,
                                nullptr, nullptr, false, scenePtr))
                        {
                            m_groupConversations.erase(std::to_string(scene.id));
                        }
                        else
                        {
                            auto& recent = m_guildRecentSpeakers[guildId];
                            recent.push_back(candidates.front().guid);
                            if (recent.size() > 10)
                                recent.pop_front();
                            m_guildLastSpeaker[guildId] = std::make_pair(candidates.front().guid, now);
                        }
                    }
                }
                else
                {
                    uint32_t const maxResponders = (mode == GuildReplyMode::MultiReply)
                        ? std::min<uint32_t>(m_config->guildPlayerRepliesMaxResponders, static_cast<uint32_t>(candidates.size()))
                        : 1;

                    for (uint32_t i = 0; i < maxResponders; ++i)
                    {
                        uint64_t const botGuid = candidates[i].guid;
                        Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(botGuid));
                        if (!bot)
                            continue;

                        uint32_t delay = (m_config->guildPlayerRepliesFirstDelayMaxSeconds >= m_config->guildPlayerRepliesFirstDelayMinSeconds)
                            ? RandomUInt(m_config->guildPlayerRepliesFirstDelayMinSeconds, m_config->guildPlayerRepliesFirstDelayMaxSeconds)
                            : m_config->guildPlayerRepliesFirstDelayMinSeconds;
                        if (i > 0)
                            delay += i * 2;

                        bool const addressByName = m_config->guildPlayerRepliesPlayerNameChance &&
                            Roll(m_config->guildPlayerRepliesPlayerNameChance);
                        bool const followupQuestion = m_config->guildPlayerRepliesFollowupQuestionChance &&
                            Roll(m_config->guildPlayerRepliesFollowupQuestionChance);

                        ActorSnapshot actor = SnapshotBot(bot);
                        actor.anchorPlayerGuid = speakerGuid;
                        if (QueueGuildPlayerReply(actor, speakerSnapshot, message, addressByName,
                                callbackTopic, followupQuestion, delay))
                        {
                            auto& recent = m_guildRecentSpeakers[guildId];
                            recent.push_back(botGuid);
                            if (recent.size() > 10)
                                recent.pop_front();
                            m_guildLastSpeaker[guildId] = std::make_pair(botGuid, now);
                        }
                    }
                }

                m_guildSessionHistory[sessionKey].AddTurn(message, "", static_cast<uint32_t>(time(nullptr)));
                if (m_config->guildPlayerRepliesDebounceSeconds)
                    m_guildReplyDebounce[speakerGuid] = now + std::chrono::seconds(m_config->guildPlayerRepliesDebounceSeconds);
                return;
            }
            else if (m_config->guildReplyDebounceSeconds)
            {
                auto debounce = m_guildReplyDebounce.find(speakerGuid);
                if (debounce != m_guildReplyDebounce.end() && debounce->second > now)
                    return;
            }
        }

        bool const speakerIsBot = Script_IsAIControlled(speaker);
        bool const allowNpcReply = scope == ChatScope::Say;
        bool const allowAiFollowup = speakerIsBot && scope != ChatScope::Whisper;
        bool npcHandled = false;
        bool selectedIsNpc = false;
        bool explicitBotMention = false;

        if (scope == ChatScope::Say && !speakerIsBot)
        {
            ObjectGuid const selected = speaker->GetSelectionGuid();
            Creature* selectedNpc = nullptr;
            if (selected.IsCreature())
            {
                selectedNpc = GetCreatureFromAnchor(*speaker, selected);
                if (selectedNpc && selectedNpc->IsInWorld() && selectedNpc->IsAlive())
                    selectedIsNpc = true;
            }

            Creature* handledNpc = nullptr;
            if (selectedIsNpc)
            {
                {
                    HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
                    for (auto const& entry : sObjectAccessor.GetPlayers())
                    {
                        Player* bot = entry.second;
                        if (!bot || bot == speaker || !bot->IsInWorld() || !bot->IsAlive() ||
                            !Script_IsAIControlled(bot))
                            continue;
                        if (bot->GetMapId() == speaker->GetMapId() &&
                            bot->IsWithinDist(speaker, m_config->sayDistance, false) &&
                            IsExplicitPlayerBotNameMention(message, bot->GetName()))
                        {
                            explicitBotMention = true;
                            break;
                        }
                    }
                }

                if (explicitBotMention)
                {
                    npcHandled = ProcessPlayerSay(speaker, message, targetName, channelName, &handledNpc);
                }
                else
                {
                    npcHandled = ProcessPlayerSay(speaker, message, targetName, channelName, &handledNpc);
                    Creature* targetNpc = handledNpc ? handledNpc : selectedNpc;
                    if (targetNpc)
                        MaybeQueueTargetedNpcObserverComment(speaker, targetNpc, message, channelName);
                    return;
                }
            }
            else
            {
                // Real-player /say has an ordered NPC priority chain that owns the
                // NPC side of the reply; PlayerBots stay eligible through the
                // generic candidate path below.
                npcHandled = ProcessPlayerSay(speaker, message, targetName, channelName, &handledNpc);
                if (npcHandled && handledNpc && !explicitBotMention)
                {
                    // An NPC was matched and handled (e.g. by name match or conversation sequence).
                    // Trigger observer comments if enabled, and suppress direct bot replies.
                    MaybeQueueTargetedNpcObserverComment(speaker, handledNpc, message, channelName);
                    return;
                }
            }
            if (npcHandled)
                return;

            // If an NPC was explicitly mentioned in the message, suppress direct bot replies
            // so bots don't impersonate or steal replies from NPCs.
            if (!explicitBotMention)
            {
                Creature* mentionedNpc = FindMentionedNpc(speaker, message);
                if (mentionedNpc)
                {
                    if (m_config->npcMentionSuppressesDirectBotReply)
                    {
                        if (m_config->npcMentionBotDirectReplyChance == 0 ||
                            !Roll(m_config->npcMentionBotDirectReplyChance))
                        {
                            if (m_config->targetedNpcBotCommentsEnabled)
                                MaybeQueueTargetedNpcObserverComment(speaker, mentionedNpc, message, channelName);
                            return;
                        }
                    }
                }
            }

            if (!speakerIsBot)
            {
                ActiveSayConversation* activeBotConv = FindActiveSayConversation(speaker);
                if (activeBotConv && !activeBotConv->isNpc && !explicitBotMention && !selectedIsNpc &&
                    (!selected.IsPlayer() || selected.GetRawValue() == activeBotConv->partnerGuid))
                {
                    Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(activeBotConv->partnerGuid));
                    if (bot && bot->IsInWorld() && bot->IsAlive() && Script_IsAIControlled(bot) &&
                        bot->GetMapId() == speaker->GetMapId() &&
                        speaker->IsWithinDist(bot, m_config->sayDistance, false) &&
                        (!m_config->disableRepliesInCombat || !bot->IsInCombat()))
                    {
                        ActorSnapshot actor = SnapshotBot(bot);
                        if (QueueDialogue(actor, speakerSnapshot, ChatScope::Say, "",
                                "bot-say-conversation-sequence", message, RequestPriority::Direct,
                                false, allowAiFollowup, activeBotConv->turnCount))
                        {
                            RecordSayConversationTurn(speaker->GetObjectGuid().GetRawValue(),
                                activeBotConv->partnerGuid, activeBotConv->partnerName,
                                false, speaker->GetMapId(), CurrentInstanceId(speaker), message, "");
                            return;
                        }
                    }
                }

                if (selected.IsPlayer())
                {
                    Player* selectedBot = ObjectAccessor::FindPlayer(selected);
                    if (selectedBot && selectedBot->IsInWorld() && selectedBot->IsAlive() &&
                        Script_IsAIControlled(selectedBot) && selectedBot->GetMapId() == speaker->GetMapId() &&
                        speaker->IsWithinDist(selectedBot, m_config->sayDistance, false) &&
                        (!m_config->disableRepliesInCombat || !selectedBot->IsInCombat()))
                    {
                        ActorSnapshot actor = SnapshotBot(selectedBot);
                        if (QueueDialogue(actor, speakerSnapshot, ChatScope::Say, "",
                                "targeted-bot-selected", message, RequestPriority::Direct,
                                false, allowAiFollowup))
                        {
                            RecordSayConversationTurn(speaker->GetObjectGuid().GetRawValue(),
                                selectedBot->GetObjectGuid().GetRawValue(), selectedBot->GetName(),
                                false, speaker->GetMapId(), CurrentInstanceId(speaker), message, "");
                            MaybeQueueTargetedBotObserverComment(speaker, selectedBot, ChatScope::Say, message, channelName);
                            return;
                        }
                    }
                }
            }
        }
        std::vector<Candidate> candidates = CollectCandidates(
            speaker, scope, targetName, message, false, allowNpcReply && !npcHandled);
        if (selectedIsNpc && explicitBotMention)
        {
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                [&message](Candidate const& candidate) {
                    return !IsExplicitPlayerBotNameMention(message, candidate.actor.name);
                }), candidates.end());
        }
        if (guildScope && m_config->guildChatterEnabled)
        {
            auto last = m_guildLastSpeaker.find(speaker->GetGuildId());
            if (last != m_guildLastSpeaker.end() &&
                now - last->second.second <
                    std::chrono::seconds(m_config->guildRecentSpeakerSuppressionSeconds))
            {
                uint64_t const suppressed = last->second.first;
                candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                    [suppressed](Candidate const& candidate) {
                        return candidate.actor.guid == suppressed;
                    }), candidates.end());
            }
        }
        if ((scope == ChatScope::Party || scope == ChatScope::Raid) && speaker->GetGroup())
        {
            auto last = m_partyLastSpeaker.find(speaker->GetGroup()->GetId());
            if (last != m_partyLastSpeaker.end() &&
                now - last->second.second < std::chrono::seconds(m_config->proximityReplyWindowSeconds))
            {
                uint64_t const lastGuid = last->second.first;
                if (candidates.size() > 1)
                {
                    for (auto& cand : candidates)
                    {
                        if (cand.actor.guid == lastGuid && !IsExplicitPlayerBotNameMention(message, cand.actor.name))
                        {
                            cand.score -= static_cast<int>(m_config->partySpeakerRotationPenalty);
                        }
                    }
                    std::sort(candidates.begin(), candidates.end(), [](Candidate const& left, Candidate const& right) {
                        return left.score > right.score;
                    });
                }
            }
        }
        if (candidates.empty())
            return;

        // Section 24: Intent & Multi-Addressed Analysis
        std::vector<IntentCandidate> intentCandidates;
        intentCandidates.reserve(candidates.size());
        for (auto const& c : candidates)
        {
            IntentCandidate ic;
            ic.guid = c.actor.guid;
            ic.name = c.actor.name;
            ic.className = c.actor.className;
            intentCandidates.push_back(std::move(ic));
        }

        bool const isGroupScope = (scope == ChatScope::Party || scope == ChatScope::Raid ||
                                   scope == ChatScope::Guild || scope == ChatScope::Officer);
        MultiAddressedDecision const intentDecision = AnalyzeMessageIntent(message, intentCandidates, isGroupScope);

        // If explicitly addressed to a specific bot (e.g. "@Theron" or "Theron, ..."), prioritize that bot
        if (intentDecision.explicitAddressedGuid != 0)
        {
            auto explicitIt = std::find_if(candidates.begin(), candidates.end(),
                [g = intentDecision.explicitAddressedGuid](Candidate const& c) { return c.actor.guid == g; });
            if (explicitIt != candidates.end())
            {
                Candidate matched = *explicitIt;
                candidates.erase(explicitIt);
                matched.score += 150;
                candidates.insert(candidates.begin(), matched);
            }
        }

        bool scopeMultiAddressed = false;
        if (m_config->multiAddressedEnable && intentDecision.isMultiAddressed)
        {
            if ((scope == ChatScope::Party || scope == ChatScope::Raid) && m_config->multiAddressedPartyEnable)
                scopeMultiAddressed = true;
            else if (scope == ChatScope::Say && m_config->multiAddressedSayEnable)
                scopeMultiAddressed = true;
            else if ((scope == ChatScope::Guild || scope == ChatScope::Officer) && m_config->multiAddressedGuildEnable)
                scopeMultiAddressed = true;
            else if (scope == ChatScope::World && m_config->multiAddressedWorldEnable)
                scopeMultiAddressed = true;
        }

        // Section 24: Stateful Conversation Thread Management
        std::string threadKey;
        bool threadScopeEnabled = false;
        if (m_config->threadsEnable)
        {
            if ((scope == ChatScope::Party || scope == ChatScope::Raid) && m_config->threadsPartyEnable && speaker->GetGroup())
            {
                threadKey = "party:" + std::to_string(speaker->GetGroup()->GetId());
                threadScopeEnabled = true;
            }
            else if (scope == ChatScope::Say && m_config->threadsSayEnable)
            {
                threadKey = "say:" + std::to_string(speaker->GetObjectGuid().GetRawValue());
                threadScopeEnabled = true;
            }
            else if ((scope == ChatScope::Guild || scope == ChatScope::Officer) && m_config->threadsGuildEnable && speaker->GetGuildId())
            {
                threadKey = "guild:" + std::to_string(speaker->GetGuildId());
                threadScopeEnabled = true;
            }
            else if (scope == ChatScope::World && m_config->threadsWorldEnable)
            {
                threadKey = "world:0";
                threadScopeEnabled = true;
            }
        }

        std::string customContext;
        if (threadScopeEnabled && !threadKey.empty())
        {
            m_threads.GetOrCreateThread(threadKey, message);
            ThreadMove const threadMove = m_threads.DecideThreadMove(threadKey,
                m_config->threadsHighEnergyThreshold,
                m_config->threadsLowEnergyThreshold,
                RandomUInt(1, 100));
            customContext = m_threads.BuildThreadPromptGuidance(threadKey, threadMove);
        }

        uint32_t maxBotsForScope = m_config->multiAddressedPartyMaxBots;
        if (scope == ChatScope::Say)
            maxBotsForScope = m_config->multiAddressedSayMaxBots;
        else if (scope == ChatScope::Guild || scope == ChatScope::Officer)
            maxBotsForScope = m_config->multiAddressedGuildMaxBots;
        else if (scope == ChatScope::World)
            maxBotsForScope = m_config->multiAddressedWorldMaxBots;

        uint32_t const targetMultiResponders = scopeMultiAddressed
            ? std::min<uint32_t>(maxBotsForScope, static_cast<uint32_t>(candidates.size()))
            : 0;

        if (scopeMultiAddressed && targetMultiResponders > 1)
        {
            std::vector<IntentCandidate> responders;
            for (size_t i = 0; i < targetMultiResponders; ++i)
            {
                IntentCandidate ic;
                ic.guid = candidates[i].actor.guid;
                ic.name = candidates[i].actor.name;
                ic.className = candidates[i].actor.className;
                responders.push_back(std::move(ic));
            }
            std::string multiGuidance = BuildMultiBotSystemPromptGuidance(responders);
            if (!customContext.empty())
                customContext += "\n" + multiGuidance;
            else
                customContext = multiGuidance;
        }

        RecordSurroundingChat(scope, channelName, candidates.front().actor, speakerSnapshot, message);

        bool accepted = false;
        uint64_t acceptedActorGuid = 0;
        uint32_t acceptedResponders = 0;
        size_t candidateIndex = 0;
        uint32_t const maximum = scope == ChatScope::Whisper
            ? 1
            : (scopeMultiAddressed && targetMultiResponders > 1
                ? targetMultiResponders
                : m_config->maxResponders.maximum);

        while (candidateIndex < candidates.size() && acceptedResponders < maximum)
        {
            if (scope != ChatScope::Whisper && !scopeMultiAddressed && m_config->maxResponders.falloffEnabled &&
                acceptedResponders > 0)
            {
                uint64_t const reduction =
                    static_cast<uint64_t>(m_config->maxResponders.chanceDelta) *
                    (acceptedResponders - 1);
                uint32_t const nextChance = reduction >= m_config->maxResponders.secondChance
                    ? 0
                    : m_config->maxResponders.secondChance - static_cast<uint32_t>(reduction);
                if (!Roll(nextChance))
                    break;
            }

            bool responderAccepted = false;
            while (candidateIndex < candidates.size())
            {
                Candidate const& candidate = candidates[candidateIndex++];
                bool const direct = scope == ChatScope::Whisper || candidate.score >= 80 ||
                    (intentDecision.explicitAddressedGuid != 0 && candidate.actor.guid == intentDecision.explicitAddressedGuid);
                RequestPriority const priority = direct ? RequestPriority::Direct :
                    ((scope == ChatScope::Party || scope == ChatScope::Raid ||
                      scope == ChatScope::Guild || scope == ChatScope::Officer)
                        ? RequestPriority::Group : RequestPriority::Nearby);
                std::string trigger = direct ? "direct-chat" : "overheard-chat";
                if (!QueueDialogue(candidate.actor, speakerSnapshot, scope, channelName,
                    trigger, message, priority, false, allowAiFollowup, 0, nullptr, nullptr, false, nullptr, nullptr, customContext))
                    continue;

                accepted = true;
                acceptedActorGuid = candidate.actor.guid;
                responderAccepted = true;
                ++acceptedResponders;
                ObjectGuid const selected = speaker->GetSelectionGuid();
                if (!speakerIsBot && !selected.IsEmpty() && selected.IsPlayer() &&
                    acceptedActorGuid == selected.GetRawValue())
                {
                    Player* targetedBot = ObjectAccessor::FindPlayer(selected);
                    if (targetedBot)
                        MaybeQueueTargetedBotObserverComment(speaker, targetedBot, scope, message, channelName);
                }
                break;
            }

            if (!responderAccepted)
                break;
        }

        if (accepted && (scope == ChatScope::Party || scope == ChatScope::Raid) && speaker->GetGroup())
        {
            m_partyLastSpeaker[speaker->GetGroup()->GetId()] =
                std::make_pair(acceptedActorGuid, now);
        }
        if (accepted && guildScope && m_config->guildChatterEnabled)
        {
            if (acceptedActorGuid && speaker->GetGuildId())
                m_guildLastSpeaker[speaker->GetGuildId()] =
                    std::make_pair(acceptedActorGuid, now);
            if (m_config->guildReplyDebounceSeconds && !Script_IsAIControlled(speaker))
                m_guildReplyDebounce[speakerGuid] = now +
                    std::chrono::seconds(m_config->guildReplyDebounceSeconds);
        }
    }

    void Manager::HandleEvent(Player* subject, std::string const& eventName,
                              std::string const& detail, uint32_t guildId,
                              uint32_t creatureEntry, uint32_t creatureRank,
                              uint32_t itemQuality)
    {
        if (!m_started || !subject)
            return;
        InboundSignal signal;
        signal.kind = InboundSignal::Kind::Event;
        signal.playerGuid = subject->GetObjectGuid().GetRawValue();
        signal.eventName = eventName;
        signal.message = detail;
        signal.guildId = guildId;
        signal.creatureEntry = creatureEntry;
        signal.creatureRank = creatureRank;
        signal.itemQuality = itemQuality;
        std::lock_guard<std::mutex> lock(m_ingressMutex);
        if (m_ingress.size() >= 2048)
        {
            ++m_dropped;
            return;
        }
        m_ingress.push_back(std::move(signal));
    }

    void Manager::DrainIngress()
    {
        std::deque<InboundSignal> signals;
        {
            std::lock_guard<std::mutex> lock(m_ingressMutex);
            signals.swap(m_ingress);
        }
        for (InboundSignal const& signal : signals)
        {
            Player* player = ObjectAccessor::FindPlayer(ObjectGuid(signal.playerGuid));
            if (!player || !player->IsInWorld())
                continue;
            if (m_config && m_config->directorEnabled)
                ObserveDirectorSignal(signal, player);
            if (signal.kind == InboundSignal::Kind::Chat)
                ProcessChat(player, signal.scope, signal.message, signal.targetName, signal.channelName);
            else
                ProcessEvent(player, signal.eventName, signal.message, signal.guildId,
                    signal.creatureEntry, signal.creatureRank, signal.itemQuality);
        }
    }

    void Manager::ProcessEvent(Player* subject, std::string const& eventName,
                               std::string const& detail, uint32_t guildId,
                               uint32_t creatureEntry, uint32_t creatureRank,
                               uint32_t itemQuality)
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused ||
            !subject || !subject->IsInWorld())
            return;

        std::string event = Lower(eventName);

        if (event == "player_logout")
        {
            uint64_t const logoutGuid = subject->GetObjectGuid().GetRawValue();
            m_lastPlayerMap.erase(logoutGuid);
            m_guildReplyDebounce.erase(logoutGuid);
            return;
        }

        // Deterministic memories are recorded before any responder path, and the
        // group/raid subsystem claims its own situations so one event cannot
        // produce two unrelated lines.
        HandleEventMemories(subject, event, detail, creatureEntry, creatureRank);
        if (TryClaimGroupTrigger(subject, event, detail, creatureEntry, creatureRank, itemQuality))
            return;
        if (event == "guild_login" && HandleGuildLoginGreeting(subject))
            return;
        if (event == "guild_leave")
            CancelPendingGuildGreeting(subject->GetObjectGuid().GetRawValue());

        if (!m_config->eventChatterEnabled)
            return;
        auto eventChance = m_config->eventChances.find(event);
        if (eventChance == m_config->eventChances.end() || !Roll(eventChance->second))
            return;
        std::string cooldownKey = event + ':' + std::to_string(subject->GetObjectGuid().GetRawValue());
        auto now = Clock::now();
        auto cooldown = m_eventCooldowns.find(cooldownKey);
        if (cooldown != m_eventCooldowns.end() && cooldown->second > now)
            return;
        m_eventCooldowns[cooldownKey] = now + std::chrono::seconds(m_config->eventCooldownSeconds);

        std::string description = event;
        ReplaceAll(description, "_", " ");
        if (!detail.empty())
            description += ": " + detail;
        SpeakerSnapshot subjectSnapshot = SnapshotSpeaker(subject);

        bool const subjectIsBot = Script_IsAIControlled(subject);
        uint32_t const eventGuildId = guildId ? guildId : subject->GetGuildId();
        static std::set<std::string> const guildEvents = {
            "guild_demotion", "guild_promotion", "guild_login", "guild_leave",
            "guild_join", "level_up"
        };
        bool guildEvent = guildEvents.count(event) != 0;
        if (event == "level_up" && !eventGuildId)
            guildEvent = false;

        if (guildEvent)
        {
            if (!eventGuildId || !IsScopeEnabled(*m_config, ChatScope::Guild) ||
                !FindOnlineRealGuildAudience(eventGuildId, ChatScope::Guild))
            {
                RecordPreflightRejection(PreflightReason::NoAudience);
                return;
            }

            if (subjectIsBot && subject->GetGuildId() == eventGuildId &&
                Roll(m_config->eventSelfCommentChance))
            {
                QueueDialogue(SnapshotBot(subject), subjectSnapshot, ChatScope::Guild, "",
                    "event:" + event, description, RequestPriority::Group, false, true);
            }

            if (!Roll(m_config->eventResponderChance))
                return;
            std::vector<Candidate> candidates = CollectCandidates(subject, ChatScope::Guild, "",
                description, true, false, subject->GetObjectGuid().GetRawValue(), eventGuildId);
            uint32_t count = 0;
            for (Candidate const& candidate : candidates)
            {
                if (count >= m_config->eventMaximumResponders)
                    break;
                if (QueueDialogue(candidate.actor, subjectSnapshot, ChatScope::Guild, "",
                    "event:" + event, description, RequestPriority::Group, false, true))
                    ++count;
            }
            return;
        }

        if (subjectIsBot && Roll(m_config->eventSelfCommentChance))
        {
            bool const hasPartyAudience = IsScopeEnabled(*m_config, ChatScope::Party) &&
                FindOnlineRealGroupAudience(subject, ChatScope::Party);
            ChatScope const selfScope = hasPartyAudience ? ChatScope::Party : ChatScope::Say;
            QueueDialogue(SnapshotBot(subject), subjectSnapshot, selfScope, "",
                "event:" + event, description,
                hasPartyAudience ? RequestPriority::Group : RequestPriority::Nearby,
                false, true);
        }

        if (!Roll(m_config->eventResponderChance))
            return;

        uint32_t count = 0;
        std::set<uint64_t> selectedActors;
        if (IsScopeEnabled(*m_config, ChatScope::Party) && subject->GetGroup())
        {
            std::vector<Candidate> partyCandidates = CollectCandidates(subject, ChatScope::Party,
                "", description, true, false, subject->GetObjectGuid().GetRawValue());
            for (Candidate const& candidate : partyCandidates)
            {
                if (count >= m_config->eventMaximumResponders)
                    break;
                if (QueueDialogue(candidate.actor, subjectSnapshot, ChatScope::Party, "",
                    "event:" + event, description, RequestPriority::Group, false, true))
                {
                    selectedActors.insert(candidate.actor.guid);
                    ++count;
                }
            }
        }

        if (!IsScopeEnabled(*m_config, ChatScope::Say) || !m_config->eventAllowNpcSay)
            return;

        if (m_eventNpcCooldowns.size() > 512)
        {
            for (auto it = m_eventNpcCooldowns.begin(); it != m_eventNpcCooldowns.end();)
            {
                if (it->second <= now)
                    it = m_eventNpcCooldowns.erase(it);
                else
                    ++it;
            }
        }

        uint32_t sayCount = 0;
        uint32_t const maxSay = m_config->eventMaximumSayNpcResponders > 0 ? m_config->eventMaximumSayNpcResponders : 1;
        std::vector<Candidate> sayCandidates = CollectCandidates(subject, ChatScope::Say, "",
            description, true, true, subject->GetObjectGuid().GetRawValue());
        for (Candidate const& candidate : sayCandidates)
        {
            if (sayCount >= maxSay)
                break;
            if (selectedActors.count(candidate.actor.guid))
                continue;
            if (candidate.actor.kind == ActorKind::Creature)
            {
                if (m_config->eventExcludeGuardsAndServices && candidate.actor.guardOrService)
                    continue;
                auto npcCd = m_eventNpcCooldowns.find(candidate.actor.guid);
                if (npcCd != m_eventNpcCooldowns.end() && npcCd->second > now)
                    continue;
            }
            if (QueueDialogue(candidate.actor, subjectSnapshot, ChatScope::Say, "",
                "event:" + event, description, RequestPriority::Nearby, false, true))
            {
                selectedActors.insert(candidate.actor.guid);
                if (candidate.actor.kind == ActorKind::Creature)
                {
                    uint32_t const npcCooldownSec = m_config->eventNpcCooldownSeconds > 0
                        ? m_config->eventNpcCooldownSeconds
                        : (m_config->eventCooldownSeconds * 2);
                    m_eventNpcCooldowns[candidate.actor.guid] = now + std::chrono::seconds(npcCooldownSec);
                }
                ++sayCount;
            }
        }
    }

    bool Manager::ForceAmbient(Player* anchor, std::string const& instruction)
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !m_config->randomChatterEnabled)
            return false;

        if (!anchor)
        {
            std::vector<Player*> realPlayers;
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (player && player->IsInWorld() && player->IsAlive() && !Script_IsAIControlled(player))
                    realPlayers.push_back(player);
            }
            if (realPlayers.empty())
                return false;
            anchor = realPlayers[RandomUInt(0, static_cast<uint32_t>(realPlayers.size() - 1))];
        }
        if (!IsOnlineRealPlayer(anchor) || !anchor->IsAlive())
        {
            RecordPreflightRejection(PreflightReason::NoAudience);
            return false;
        }

        ChatScope scope = ChatScope::Say;
        if (!m_config->randomScopes.empty())
            scope = ParseScope(Pick(m_config->randomScopes));
        if ((scope == ChatScope::Guild || scope == ChatScope::Officer) && !anchor->GetGuildId())
            scope = ChatScope::Say;
        if ((scope == ChatScope::Party || scope == ChatScope::Raid) && !anchor->GetGroup())
            scope = ChatScope::Say;
        if (scope == ChatScope::Raid && !anchor->GetGroup()->isRaidGroup())
            scope = ChatScope::Say;
        if (!IsScopeEnabled(*m_config, scope))
            scope = ChatScope::Say;

        std::string topic = instruction;
        if (topic.empty())
        {
            uint32_t category = RandomUInt(0, 2);
            if (scope == ChatScope::Guild)
                topic = Pick(m_config->guildPrompts);
            else if (!m_config->randomCategoryWeights.empty())
            {
                std::string cat = SampleCategory(m_config->randomCategoryWeights, "entertainment");
                topic = GetRandomPromptForCategory(cat, "world");
            }
            else if (scope == ChatScope::World || scope == ChatScope::Channel)
                topic = Pick(m_config->worldPrompts);
            else if (category == 0)
                topic = Pick(m_config->randomPrompts);
            else if (category == 1)
                topic = Pick(m_config->randomQuestions);
            else
                topic = Pick(m_config->environmentPrompts);
        }
        if (instruction.empty() && (scope == ChatScope::World || scope == ChatScope::Channel))
        {
            std::string const culture = PickChatCultureTopic();
            if (!culture.empty())
                topic = culture;
        }
        if (topic.empty())
            topic = "Make a brief natural comment about the current situation.";

        // Ordinary Say chatter is owned by the proximity subsystem. A legacy
        // configuration that still lists `say` is routed through that gate so
        // the same NPC cannot speak twice for one Random roll.
        if (scope == ChatScope::Say)
            return QueueProximityScene(anchor, true);

        std::vector<Candidate> candidates = CollectCandidates(anchor, scope, "", topic, true,
            true);
        if (candidates.empty() && scope != ChatScope::Say)
        {
            scope = ChatScope::Say;
            candidates = CollectCandidates(anchor, scope, "", topic, true, true);
        }
        if (candidates.empty())
            return false;

        if (candidates.front().actor.kind == ActorKind::Creature && candidates.size() < 2)
        {
            auto bot = std::find_if(candidates.begin(), candidates.end(), [](Candidate const& candidate) {
                return candidate.actor.kind == ActorKind::PlayerBot;
            });
            if (bot == candidates.end())
                return false;
            std::iter_swap(candidates.begin(), bot);
        }

        std::string channel = (scope == ChatScope::World || scope == ChatScope::Channel)
            ? m_config->worldChannelName : "";
        if ((scope == ChatScope::World || scope == ChatScope::Channel) &&
            (HasActiveBarrensScene(channel) || HasActiveGeneralConversation(channel)))
            return false;
        if ((scope == ChatScope::World || scope == ChatScope::Channel) &&
            !ReserveGeneralPacing(scope, channel, SnapshotBot(anchor),
                std::max<size_t>(1, m_config->maximumReplyLines)))
            return false;
        return QueueDialogue(candidates.front().actor, SnapshotSpeaker(anchor), scope, channel,
            "ambient", topic, RequestPriority::Ambient, true, true);
    }

    void Manager::RunAmbient()
    {
        if (ForceAmbient(nullptr) && m_config->debug)
            sLog.outDebug("[AzerothVoices] Queued ambient chatter.");
    }

    void Manager::RunNpcRandomChat()
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !m_config->npcRandomEnabled)
            return;

        if (m_config->npcRandomChance == 0 || !Roll(m_config->npcRandomChance))
            return;

        std::vector<Player*> realPlayers;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (player && player->IsInWorld() && player->IsAlive() && !Script_IsAIControlled(player))
                    realPlayers.push_back(player);
            }
        }
        if (realPlayers.empty())
            return;

        std::shuffle(realPlayers.begin(), realPlayers.end(), RandomEngine());
        Player* anchor = nullptr;
        std::vector<Creature*> eligible;

        float const dist = m_config->npcRandomDistance > 0.0f ? m_config->npcRandomDistance : 25.0f;
        auto const now = Clock::now();

        if (m_npcRandomCooldowns.size() > 512)
        {
            for (auto it = m_npcRandomCooldowns.begin(); it != m_npcRandomCooldowns.end();)
            {
                if (it->second <= now)
                    it = m_npcRandomCooldowns.erase(it);
                else
                    ++it;
            }
        }

        for (Player* candidatePlayer : realPlayers)
        {
            if (!candidatePlayer || !candidatePlayer->IsInWorld() || !candidatePlayer->IsAlive())
                continue;

            Map const* map = candidatePlayer->FindMap();
            if (!map)
                continue;

            uint32_t const mapId = candidatePlayer->GetMapId();
            uint32_t const instanceId = CurrentInstanceId(candidatePlayer);

            MaNGOS::AllCreaturesInRange check(candidatePlayer, dist);
            std::list<Creature*> creatures;
            MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesInRange> searcher(creatures, check);
            Cell::VisitGridObjects(candidatePlayer, searcher, dist);

            std::vector<Creature*> found;
            for (Creature* creature : creatures)
            {
                if (!creature || creature->GetMapId() != mapId)
                    continue;
                if (CurrentInstanceId(creature) != instanceId || creature->IsInCombat())
                    continue;
                if (!creature->IsWithinLOSInMap(candidatePlayer) ||
                    !creature->IsVisibleForOrDetect(candidatePlayer, candidatePlayer, true))
                    continue;

                auto cd = m_npcRandomCooldowns.find(creature->GetObjectGuid().GetRawValue());
                if (cd != m_npcRandomCooldowns.end() && cd->second > now)
                    continue;

                auto proxCd = m_proximitySpeakerCooldowns.find(creature->GetObjectGuid().GetRawValue());
                if (proxCd != m_proximitySpeakerCooldowns.end() && proxCd->second > now)
                    continue;

                if (!EvaluateProximityCreature(creature, *m_config, /*isNpcRandom=*/true).eligible)
                    continue;

                found.push_back(creature);
            }

            if (!found.empty())
            {
                anchor = candidatePlayer;
                eligible = std::move(found);
                break;
            }
        }

        if (!anchor || eligible.empty())
            return;

        Creature* speaker = eligible[RandomUInt(0, static_cast<uint32_t>(eligible.size() - 1))];
        if (!speaker)
            return;

        std::string category = "player_inquiry";
        if (!m_config->npcRandomCategoryWeights.empty())
            category = SampleCategory(m_config->npcRandomCategoryWeights, "player_inquiry");

        std::string topic;
        if (category == "player_inquiry")
        {
            std::string seed = !m_config->npcRandomPlayerInquiries.empty()
                ? Pick(m_config->npcRandomPlayerInquiries)
                : "Ask what brings them here.";
            topic = std::string("Address the nearby adventurer ") + anchor->GetName() + " (" +
                RaceName(anchor->GetRace()) + " " + ClassName(anchor->GetClass()) +
                ", Level " + std::to_string(anchor->GetLevel()) + "): " + seed;
        }
        else if (category == "rumors")
        {
            topic = !m_config->npcRandomRumors.empty()
                ? Pick(m_config->npcRandomRumors)
                : "Share a short rumor about the zone.";
        }
        else if (category == "dailylife")
        {
            topic = !m_config->npcRandomDailyLife.empty()
                ? Pick(m_config->npcRandomDailyLife)
                : "Complain briefly about daily chores or patrol.";
        }
        else if (category == "zonelore")
        {
            topic = !m_config->npcRandomZoneLore.empty()
                ? Pick(m_config->npcRandomZoneLore)
                : "Mention local history or the danger of this region.";
        }
        else if (category == "humor")
        {
            topic = !m_config->npcRandomHumor.empty()
                ? Pick(m_config->npcRandomHumor)
                : "Make a dry, ironic observation about adventurers.";
        }
        else
        {
            topic = "Make a short casual observation or comment to yourself or anyone nearby.";
        }

        NpcDisposition const disposition = ClassifyNpcDisposition(speaker, anchor);
        ActorSnapshot actor = SnapshotCreature(speaker, anchor, disposition, "npc-random");
        SpeakerSnapshot observer = SnapshotSpeaker(anchor);

        bool const queued = QueueDialogue(actor, observer, ChatScope::Say, "", "npc-random",
            topic, RequestPriority::Ambient, false, false);

        if (queued)
        {
            uint32_t const cdSec = m_config->npcRandomEntityCooldownSeconds > 0
                ? m_config->npcRandomEntityCooldownSeconds : 900;
            auto const cdUntil = now + std::chrono::seconds(cdSec);
            m_npcRandomCooldowns[speaker->GetObjectGuid().GetRawValue()] = cdUntil;
            m_proximitySpeakerCooldowns[speaker->GetObjectGuid().GetRawValue()] = cdUntil;

            if (m_config->debug)
            {
                sLog.outDebug("[AzerothVoices] Queued solo NPC random chatter for %s near %s (category: %s).",
                    speaker->GetName(), anchor->GetName(), category.c_str());
            }
        }
    }

    void Manager::RunGeneralChatter()
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !m_config->generalChatterEnabled)
            return;

        std::set<uint32_t> realPlayerZones;
        std::unordered_map<uint32_t, std::vector<Player*>> botsByZone;
        std::unordered_map<uint32_t, Player*> realPlayerAnchorByZone;

        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (!player || !player->IsInWorld() || !player->IsAlive())
                    continue;

                uint32_t const zoneId = player->GetZoneId();
                if (!zoneId)
                    continue;

                if (Script_IsAIControlled(player))
                {
                    botsByZone[zoneId].push_back(player);
                }
                else
                {
                    realPlayerZones.insert(zoneId);
                    if (realPlayerAnchorByZone.find(zoneId) == realPlayerAnchorByZone.end())
                        realPlayerAnchorByZone[zoneId] = player;
                }
            }
        }

        if (realPlayerZones.empty())
            return;

        auto const now = Clock::now();
        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
            now.time_since_epoch()).count());

        for (uint32_t zoneId : realPlayerZones)
        {
            bool const isCity = IsVanillaCapitalCityZone(zoneId);
            uint32_t const effectiveChance = CalculateGeneralTriggerChance(
                m_config->generalTriggerChance, m_config->generalCityMultiplier, isCity);

            if (!Roll(effectiveChance))
                continue;

            auto botIt = botsByZone.find(zoneId);
            if (botIt == botsByZone.end() || botIt->second.empty())
                continue;

            std::vector<Player*> eligibleBots;
            for (Player* bot : botIt->second)
            {
                uint64_t const guid = bot->GetObjectGuid().GetRawValue();
                if (!m_generalSpeakerTracker.IsOnCooldown(guid, nowSec, m_config->generalBotSpeakerCooldownSeconds))
                    eligibleBots.push_back(bot);
            }

            if (eligibleBots.empty())
                continue;

            std::shuffle(eligibleBots.begin(), eligibleBots.end(), RandomEngine());

            std::string const channel = m_config->worldChannelName;
            if (HasActiveBarrensScene(channel) || HasActiveGeneralConversation(channel))
                continue;

            // Pause if a real player spoke recently in World chat
            if (m_config->generalPauseDuringPlayerChatSeconds > 0)
            {
                auto lastPlayerIt = m_generalLastPlayerChat.find("world:" + Lower(channel));
                if (lastPlayerIt != m_generalLastPlayerChat.end())
                {
                    auto const elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - lastPlayerIt->second).count();
                    if (elapsed < static_cast<int64_t>(m_config->generalPauseDuringPlayerChatSeconds))
                        continue;
                }
            }

            bool const isConversation = (eligibleBots.size() >= 2) && Roll(m_config->generalConversationChance);
            Player* speaker1 = eligibleBots[0];
            Player* anchor = realPlayerAnchorByZone[zoneId];
            if (!anchor)
                anchor = speaker1;

            ChatScope const scope = ChatScope::World;
            std::string const pacingKey = NormalizePacingKey(scope, channel, 0, 0, zoneId, false);

            std::string area;
            std::string zone;
            std::string mapName;
            uint32_t mapId = 0;
            uint32_t areaId = 0;
            uint32_t dummyZoneId = 0;
            FillLocation(speaker1, area, zone, mapName, mapId, areaId, dummyZoneId);
            std::string const effectiveZone = zone.empty() ? (area.empty() ? mapName : area) : zone;

            uint32_t const roll100 = RandomUInt(1, 100);
            GeneralThemeType const theme = SelectGeneralTheme(
                m_config->generalThemeMode, m_config->generalThemeWeights, roll100);

            std::string topic = BuildGeneralThemeInstruction(theme, effectiveZone, isConversation);
            std::string const culture = PickChatCultureTopic();
            if (!culture.empty())
                topic = culture;
            SpeakerSnapshot audienceSnapshot = SnapshotSpeaker(anchor);

            if (!isConversation)
            {
                uint64_t const statementId = m_nextGeneralConversationId++;
                ExchangeId const statementOwner{ m_epoch, 0, statementId };
                uint32_t const minGapMs = m_config->generalChatMinimumGapSeconds * 1000;

                // R1: Transactional admission for 1-line General statements via direct Acquire
                if (m_config->generalChatPacingEnabled &&
                    !m_generalPacing.Acquire(pacingKey, statementOwner, now, minGapMs))
                    continue;

                GeneralConversation scene;
                scene.id = statementId;
                scene.zoneId = zoneId;
                scene.channel = channel;
                scene.anchorPlayerGuid = anchor->GetObjectGuid().GetRawValue();
                scene.deliveredLines = 0;
                scene.maximumLines = 1;
                scene.theme = theme;
                scene.effectiveZone = effectiveZone;
                scene.expires = now + std::chrono::minutes(2);
                scene.exchangeId = statementOwner;
                scene.laneKey = pacingKey;
                scene.minimumGapMilliseconds = minGapMs;
                scene.speakers.push_back(speaker1->GetObjectGuid().GetRawValue());

                m_generalConversations[scene.id] = scene;

                if (!QueueGeneralDialogue(SnapshotBot(speaker1), audienceSnapshot, channel,
                        "ambient", topic, scene.id, 0, 0, ""))
                {
                    TerminateExchange(scene.exchangeId, "admission_failed");
                }
            }
            else
            {
                size_t const maxParticipants = std::min<size_t>(
                    eligibleBots.size(), m_config->generalConversationMaximumParticipants);
                size_t const participantCount = std::max<size_t>(2, maxParticipants);

                GeneralConversation scene;
                scene.id = m_nextGeneralConversationId++;
                scene.zoneId = zoneId;
                scene.channel = channel;
                scene.anchorPlayerGuid = anchor->GetObjectGuid().GetRawValue();
                scene.deliveredLines = 0;
                scene.maximumLines = m_config->generalConversationMaximumLines;
                scene.theme = theme;
                scene.effectiveZone = effectiveZone;
                scene.expires = now + std::chrono::minutes(5);
                scene.exchangeId = ExchangeId{ m_epoch, 0, scene.id };
                scene.laneKey = pacingKey;
                scene.minimumGapMilliseconds = m_config->generalChatMinimumGapSeconds * 1000;

                // R1: Call Acquire directly on otherwise available lane; no ReserveGeneralPacing first
                if (m_config->generalChatPacingEnabled &&
                    !m_generalPacing.Acquire(pacingKey, scene.exchangeId, now, scene.minimumGapMilliseconds))
                    continue;

                for (size_t i = 0; i < participantCount; ++i)
                    scene.speakers.push_back(eligibleBots[i]->GetObjectGuid().GetRawValue());

                m_generalConversations[scene.id] = scene;

                Player* opener = eligibleBots[0];
                if (!QueueGeneralDialogue(SnapshotBot(opener), audienceSnapshot, channel,
                        "ambient", topic, scene.id, 0, 0, ""))
                {
                    TerminateExchange(scene.exchangeId, "admission_failed");
                }
            }

            if (m_config->debug)
            {
                sLog.outDebug("[AzerothVoices] Queued General channel %s in %s (theme: %s, speaker: %s).",
                    isConversation ? "conversation" : "statement",
                    effectiveZone.c_str(),
                    GeneralThemeTypeName(theme),
                    speaker1->GetName());
            }
        }
    }

    bool Manager::QueueTest(Player* requester, std::string const& actorName, std::string const& instruction)
    {
        if (!requester || !m_started || !m_config || !m_config->enabled)
            return false;

        ActorSnapshot actor;
        if (!actorName.empty())
        {
            Player* bot = ObjectAccessor::FindPlayerByName(actorName.c_str());
            if (!bot || !bot->IsInWorld() || !Script_IsAIControlled(bot))
                return false;
            actor = SnapshotBot(bot);
        }
        else
        {
            std::vector<Candidate> candidates = CollectCandidates(requester, ChatScope::Say, "",
                instruction, true, false);
            if (candidates.empty())
                return false;
            actor = candidates.front().actor;
        }

        std::string prompt = instruction.empty() ? "Reply exactly: Azeroth Voices test successful." : instruction;
        return QueueDialogue(actor, SnapshotSpeaker(requester), ChatScope::Whisper, "",
            "gm-test", prompt, RequestPriority::Direct, false, false);
    }

    bool Manager::IsPersonalityCurrent(BotPersonality const& personality) const
    {
        if (!m_config || !personality.characterGuid ||
            personality.generationVersion != PersonalityGenerationVersion ||
            personality.traits.size() != PersonalityTraitCount ||
            personality.backgroundMode > 1)
            return false;
        if (m_config->personalityGenerateTone && personality.tone.empty())
            return false;
        if (m_config->personalityGenerateBackground && personality.background.empty())
            return false;
        if (m_config->personalityMaxBackgroundCharacters > 0 &&
            personality.background.size() > m_config->personalityMaxBackgroundCharacters)
            return false;
        return true;
    }

    void Manager::CachePersonality(BotPersonality personality)
    {
        uint64_t const guid = personality.characterGuid;
        if (!guid)
            return;
        m_personalityCacheOrder.erase(std::remove(m_personalityCacheOrder.begin(),
            m_personalityCacheOrder.end(), guid), m_personalityCacheOrder.end());
        m_personalityCacheOrder.push_back(guid);
        m_personalities[guid] = std::move(personality);
        while (m_personalities.size() > MaximumPersonalityCacheEntries && !m_personalityCacheOrder.empty())
        {
            uint64_t const expired = m_personalityCacheOrder.front();
            m_personalityCacheOrder.pop_front();
            m_personalities.erase(expired);
            m_databaseLoadedPersonalityGuids.erase(expired);
        }
    }

    bool Manager::LoadPersonality(ActorSnapshot const& actor, BotPersonality& personality,
                                  bool requireCurrent)
    {
        if (!m_config || actor.kind != ActorKind::PlayerBot || !actor.guid)
            return false;

        auto cached = m_personalities.find(actor.guid);
        if (cached != m_personalities.end())
        {
            if (!requireCurrent || IsPersonalityCurrent(cached->second))
            {
                personality = cached->second;
                CachePersonality(personality);
                return true;
            }
            m_personalities.erase(cached);
            m_personalityCacheOrder.erase(std::remove(m_personalityCacheOrder.begin(),
                m_personalityCacheOrder.end(), actor.guid), m_personalityCacheOrder.end());
        }

        if (m_databaseLoadedPersonalityGuids.count(actor.guid))
            return false;
        m_databaseLoadedPersonalityGuids.insert(actor.guid);
        while (m_databaseLoadedPersonalityGuids.size() > MaximumPersonalityCacheEntries)
            m_databaseLoadedPersonalityGuids.erase(m_databaseLoadedPersonalityGuids.begin());
        if (!m_personalityDatabaseAvailable)
            return false;

        std::unique_ptr<QueryResult> result(CharacterDatabase.PQuery(
            "SELECT `bot_name`,`traits_json`,`tone`,`background`,`background_mode`,`generation_version`,"
            "UNIX_TIMESTAMP(`created_at`),UNIX_TIMESTAMP(`updated_at`) "
            "FROM `azeroth_voices_bot_personality` WHERE `character_guid`='%llu' LIMIT 1",
            static_cast<unsigned long long>(actor.guid)));
        if (!result)
            return false;

        Field* fields = result->Fetch();
        BotPersonality loaded;
        loaded.characterGuid = actor.guid;
        loaded.botName = fields[0].GetCppString();
        if (!ParseStoredPersonalityTraits(fields[1].GetCppString(), loaded.traits))
        {
            sLog.outError("[AzerothVoices][PERSONALITY] Stored traits for %s are invalid; regeneration is required.",
                SanitizeLogText(actor.name).c_str());
            return false;
        }
        loaded.tone = fields[2].GetCppString();
        loaded.background = fields[3].GetCppString();
        loaded.backgroundMode = fields[4].GetUInt32();
        loaded.generationVersion = fields[5].GetUInt32();
        loaded.createdUnix = fields[6].GetUInt64();
        loaded.updatedUnix = fields[7].GetUInt64();
        if (m_config->personalityMaxBackgroundCharacters > 0 &&
            loaded.background.size() > m_config->personalityMaxBackgroundCharacters)
        {
            loaded.background = CleanHeadBounded(loaded.background, m_config->personalityMaxBackgroundCharacters);
        }
        if (requireCurrent && !IsPersonalityCurrent(loaded))
            return false;
        CachePersonality(loaded);
        personality = std::move(loaded);
        return true;
    }

    bool Manager::QueuePersonalityGeneration(ActorSnapshot const& actor, bool forced,
                                             PersonalityGenerationMode mode,
                                             BotPersonality const& fixed)
    {
        if (!m_started || !m_config || !m_config->personalityEnabled ||
            actor.kind != ActorKind::PlayerBot || !actor.guid ||
            (!forced && !m_config->personalityGenerateOnDemand) ||
            m_pendingPersonalityRequests.count(actor.guid))
            return false;
        auto const now = Clock::now();
        auto retry = m_personalityRetryAfter.find(actor.guid);
        if (!forced && retry != m_personalityRetryAfter.end() && retry->second > now)
            return false;

        ChatRequest request;
        request.id = m_nextRequestId++;
        request.kind = RequestKind::PersonalityGeneration;
        request.priority = forced ? RequestPriority::Direct : RequestPriority::Ambient;
        request.actor = actor;
        request.trigger = "personality-generation";
        request.personalityMode = mode;
        request.personalityFixed = fixed;
        request.addonRequest = mode != PersonalityGenerationMode::Full;
        request.systemPrompt = BuildPersonalityGenerationSystemPrompt(*m_config, mode);
        request.userPrompt = BuildPersonalityGenerationUserPrompt(*m_config, actor, mode, fixed);
        request.maxTokensOverride = PersonalityGenerationTokenBudget(*m_config, mode);
        uint64_t const requestId = request.id;
        if (!Enqueue(std::move(request)))
        {
            RecordPersonalityGenerationStatus(actor, "rejected", requestId,
                "The personality request could not be queued; check pause state, queue capacity, and the global request limit.");
            return false;
        }
        m_pendingPersonalityRequests[actor.guid] = requestId;
        RecordPersonalityGenerationStatus(actor, "pending", requestId,
            mode == PersonalityGenerationMode::ReplaceTraits
                ? "Trait replacement is running; tone and background are being regenerated."
                : mode == PersonalityGenerationMode::BackgroundOnly
                    ? "Background regeneration is running."
                    : mode == PersonalityGenerationMode::ToneOnly
                        ? "Tone regeneration is running."
                        : forced ? "GM-requested personality replacement is running."
                                 : "On-demand personality generation is running.");
        return true;
    }

    void Manager::PersistPersonality(BotPersonality const& personality)
    {
        if (!m_personalityDatabaseAvailable)
            return;
        std::string botName = personality.botName;
        std::string traits = SerializePersonalityTraits(personality.traits);
        std::string tone = personality.tone;
        std::string background = personality.background;
        CharacterDatabase.escape_string(botName);
        CharacterDatabase.escape_string(traits);
        CharacterDatabase.escape_string(tone);
        CharacterDatabase.escape_string(background);
        std::ostringstream sql;
        sql << "INSERT INTO `azeroth_voices_bot_personality` "
            << "(`character_guid`,`bot_name`,`traits_json`,`tone`,`background`,`background_mode`,`generation_version`) "
            << "VALUES ('" << static_cast<unsigned long long>(personality.characterGuid)
            << "','" << botName << "','" << traits << "','" << tone << "','" << background
            << "','" << personality.backgroundMode << "','" << personality.generationVersion << "') "
            << "ON DUPLICATE KEY UPDATE `bot_name`=VALUES(`bot_name`),`traits_json`=VALUES(`traits_json`),"
            << "`tone`=VALUES(`tone`),`background`=VALUES(`background`),"
            << "`background_mode`=VALUES(`background_mode`),`generation_version`=VALUES(`generation_version`),"
            << "`updated_at`=CURRENT_TIMESTAMP";
        CharacterDatabase.Execute(sql.str().c_str());
    }

    void Manager::HandlePersonalityCompletion(ChatCompletion const& completion)
    {
        uint64_t const guid = completion.request.actor.guid;
        auto pending = m_pendingPersonalityRequests.find(guid);
        if (pending == m_pendingPersonalityRequests.end() || pending->second != completion.request.id)
        {
            ++m_dropped;
            return;
        }
        m_pendingPersonalityRequests.erase(pending);
        auto const now = Clock::now();
        auto fail = [&](std::string const& error) {
            m_personalityRetryAfter[guid] = now +
                std::chrono::seconds(m_config->personalityGenerationRetrySeconds);
            while (m_personalityRetryAfter.size() > MaximumPersonalityCacheEntries)
                m_personalityRetryAfter.erase(m_personalityRetryAfter.begin());
            ++m_failed;
            std::string const safeError = SanitizeLogText(RedactSecrets(*m_config, error));
            RecordPersonalityGenerationStatus(completion.request.actor, "failed",
                completion.request.id, safeError);
            sLog.outError("[AzerothVoices][PERSONALITY] Generation for %s failed; retry allowed in %u seconds: %s",
                SanitizeLogText(completion.request.actor.name).c_str(),
                m_config->personalityGenerationRetrySeconds,
                safeError.c_str());
        };

        if (now > completion.request.expires)
        {
            fail("personality generation expired before completion processing");
            return;
        }
        if (!completion.success)
        {
            fail(completion.error);
            return;
        }

        BotPersonality personality;
        std::string error;
        if (!ParsePersonalityResponse(*m_config, completion.request.actor,
                                      completion.request.personalityMode,
                                      completion.request.personalityFixed,
                                      completion.responseText, personality, error))
        {
            fail(error);
            return;
        }
        personality.createdUnix = completion.request.personalityFixed.createdUnix
            ? completion.request.personalityFixed.createdUnix : UnixNow();
        personality.updatedUnix = UnixNow();
        m_personalityRetryAfter.erase(guid);
        m_databaseLoadedPersonalityGuids.insert(guid);
        CachePersonality(personality);
        PersistPersonality(personality);
        RecordPersonalityGenerationStatus(completion.request.actor, "succeeded",
            completion.request.id, m_personalityDatabaseAvailable
                ? "Personality generated; the SQL upsert was queued."
                : "Personality generated in RAM; the SQL table is unavailable.");
        ++m_completed;
        if (m_config->debug)
            sLog.outDebug("[AzerothVoices][PERSONALITY] Generated persistent identity for %s.",
                SanitizeLogText(personality.botName).c_str());
    }

    bool Manager::ResolvePersonalityActor(std::string const& actorName, ActorSnapshot& actor,
                                          std::string& message) const
    {
        if (actorName.empty())
        {
            message = "An exact online PlayerBot name is required.";
            return false;
        }
        Player* bot = ObjectAccessor::FindPlayerByName(actorName.c_str());
        if (!bot || !bot->IsInWorld() || !Script_IsAIControlled(bot))
        {
            message = "No online AI-controlled PlayerBot with that exact name was found.";
            return false;
        }
        actor = SnapshotBot(bot);
        return true;
    }

    void Manager::RecordPersonalityGenerationStatus(ActorSnapshot const& actor, std::string state,
                                                     uint64_t requestId, std::string detail)
    {
        if (!actor.guid)
            return;

        PersonalityGenerationRecord record;
        record.botName = actor.name;
        record.state = std::move(state);
        record.detail = HeadBounded(SanitizeLogText(detail), 500);
        record.requestId = requestId;
        record.updatedUnix = UnixNow();
        m_personalityGenerationStatusOrder.erase(std::remove(m_personalityGenerationStatusOrder.begin(),
            m_personalityGenerationStatusOrder.end(), actor.guid), m_personalityGenerationStatusOrder.end());
        m_personalityGenerationStatusOrder.push_back(actor.guid);
        m_personalityGenerationStatus[actor.guid] = std::move(record);
        while (m_personalityGenerationStatus.size() > MaximumPersonalityCacheEntries &&
               !m_personalityGenerationStatusOrder.empty())
        {
            uint64_t const expired = m_personalityGenerationStatusOrder.front();
            m_personalityGenerationStatusOrder.pop_front();
            m_personalityGenerationStatus.erase(expired);
        }
    }

    void Manager::CancelPersonalityGeneration(uint64_t characterGuid)
    {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            for (auto& queue : m_queues)
            {
                size_t const before = queue.size();
                queue.erase(std::remove_if(queue.begin(), queue.end(), [characterGuid](ChatRequest const& request) {
                    return request.kind == RequestKind::PersonalityGeneration &&
                        request.actor.guid == characterGuid;
                }), queue.end());
                m_dropped.fetch_add(before - queue.size());
            }
        }
        m_pendingPersonalityRequests.erase(characterGuid);
    }

    void Manager::DeletePersonalityRecord(uint64_t characterGuid)
    {
        CancelPersonalityGeneration(characterGuid);
        m_personalities.erase(characterGuid);
        m_personalityCacheOrder.erase(std::remove(m_personalityCacheOrder.begin(),
            m_personalityCacheOrder.end(), characterGuid), m_personalityCacheOrder.end());
        m_databaseLoadedPersonalityGuids.erase(characterGuid);
        m_personalityRetryAfter.erase(characterGuid);
        m_personalityGenerationStatus.erase(characterGuid);
        m_personalityGenerationStatusOrder.erase(std::remove(m_personalityGenerationStatusOrder.begin(),
            m_personalityGenerationStatusOrder.end(), characterGuid), m_personalityGenerationStatusOrder.end());
        if (m_personalityDatabaseAvailable)
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_bot_personality` WHERE `character_guid`='%llu'",
                static_cast<unsigned long long>(characterGuid));
    }

    bool Manager::GetPersonality(std::string const& actorName, BotPersonality& personality,
                                 std::string& message)
    {
        ActorSnapshot actor;
        if (!ResolvePersonalityActor(actorName, actor, message))
            return false;
        if (LoadPersonality(actor, personality, false))
            return true;
        if (m_pendingPersonalityRequests.count(actor.guid))
            message = "Personality generation is still pending for " + actor.name + '.';
        else
            message = "No current personality is stored for " + actor.name + ". Use regenerate to create one.";
        return false;
    }

    bool Manager::GetPersonalityGenerationStatus(std::string const& actorName, std::string& message)
    {
        ActorSnapshot actor;
        if (!ResolvePersonalityActor(actorName, actor, message))
            return false;

        auto found = m_personalityGenerationStatus.find(actor.guid);
        if (found == m_personalityGenerationStatus.end())
        {
            message = m_pendingPersonalityRequests.count(actor.guid)
                ? "Personality generation is pending for " + actor.name + "."
                : "No personality generation result is recorded for " + actor.name + " in this server session.";
            return true;
        }

        PersonalityGenerationRecord const& record = found->second;
        std::ostringstream text;
        text << "Personality generation for " << actor.name << ": " << record.state;
        if (record.requestId)
            text << " (request " << record.requestId << ')';
        if (!record.detail.empty())
            text << ". " << record.detail;
        text << " Updated unix=" << record.updatedUnix << '.';
        message = text.str();
        return true;
    }

    bool Manager::RegeneratePersonality(std::string const& actorName, std::string& message)
    {
        if (!m_config || !m_config->personalityEnabled)
        {
            message = "Persistent personalities are disabled by configuration.";
            return false;
        }
        ActorSnapshot actor;
        if (!ResolvePersonalityActor(actorName, actor, message))
            return false;
        BotPersonality previous;
        bool const replacing = LoadPersonality(actor, previous, false);
        CancelPersonalityGeneration(actor.guid);
        if (!QueuePersonalityGeneration(actor, true))
        {
            message = replacing
                ? "Personality replacement could not be queued; the current personality was preserved. Use personality status for details."
                : "Personality generation could not be queued. Use personality status for details.";
            return false;
        }
        message = replacing
            ? "Personality replacement queued for " + actor.name + "; the current personality remains active until the replacement succeeds."
            : "Personality generation queued for " + actor.name + ".";
        return true;
    }

    bool Manager::DeletePersonality(std::string const& actorName, std::string& message)
    {
        ActorSnapshot actor;
        if (!ResolvePersonalityActor(actorName, actor, message))
            return false;
        DeletePersonalityRecord(actor.guid);
        message = "Personality cache and pending work deleted for " + actor.name +
            (m_personalityDatabaseAvailable ? "; the persistent row was queued for deletion. " :
             "; the SQL table is unavailable, so persistent deletion could not be confirmed. ") +
            "History, snapshots, environment, and RAG were unchanged.";
        return true;
    }

    bool Manager::DeleteAllPersonalities(std::string& message)
    {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            for (auto& queue : m_queues)
            {
                size_t const before = queue.size();
                queue.erase(std::remove_if(queue.begin(), queue.end(), [](ChatRequest const& request) {
                    return request.kind == RequestKind::PersonalityGeneration;
                }), queue.end());
                m_dropped.fetch_add(before - queue.size());
            }
        }
        m_pendingPersonalityRequests.clear();
        m_personalityRetryAfter.clear();
        m_personalityGenerationStatus.clear();
        m_personalityGenerationStatusOrder.clear();
        m_personalities.clear();
        m_personalityCacheOrder.clear();
        m_databaseLoadedPersonalityGuids.clear();
        if (m_personalityDatabaseAvailable)
            CharacterDatabase.PExecute("DELETE FROM `azeroth_voices_bot_personality`");
        message = m_personalityDatabaseAvailable
            ? "All Azeroth Voices personality records were queued for deletion; no history, snapshot, environment, RAG, character, or PlayerBot data was changed."
            : "All cached personalities and pending generation jobs were deleted, but the SQL table is unavailable so persistent deletion could not be confirmed; unrelated data was unchanged.";
        return true;
    }

    void Manager::CacheSentiment(SentimentRecord sentiment)
    {
        if (!m_config || !sentiment.key.actorGuid || !sentiment.key.targetGuid)
            return;

        SentimentKey const key = sentiment.key;
        m_sentimentCacheOrder.erase(std::remove(m_sentimentCacheOrder.begin(),
            m_sentimentCacheOrder.end(), key), m_sentimentCacheOrder.end());
        m_sentimentCacheOrder.push_back(key);
        m_sentiments[key] = std::move(sentiment);
        while (m_sentiments.size() > m_config->sentimentCacheMaximumEntries &&
               !m_sentimentCacheOrder.empty())
        {
            SentimentKey const expired = m_sentimentCacheOrder.front();
            m_sentimentCacheOrder.pop_front();
            m_sentiments.erase(expired);
            m_databaseLoadedSentimentPairs.erase(expired);
        }
    }

    bool Manager::ApplySentimentDecay(SentimentRecord& sentiment)
    {
        if (!m_config || !sentiment.exists || !sentiment.score ||
            (!m_config->sentimentPositiveDecayPerDay &&
             !m_config->sentimentNegativeDecayPerDay))
            return false;

        uint64_t const now = UnixNow();
        uint64_t const graceEnd = sentiment.lastInteractionUnix +
            static_cast<uint64_t>(m_config->sentimentInactivityGraceDays) * SecondsPerDay;
        uint64_t const decayBase = std::max(sentiment.lastDecayUnix, graceEnd);
        if (!decayBase || now <= decayBase)
            return false;

        uint64_t const elapsedDays = (now - decayBase) / SecondsPerDay;
        if (!elapsedDays)
            return false;

        uint32_t const rate = sentiment.score > 0
            ? m_config->sentimentPositiveDecayPerDay
            : m_config->sentimentNegativeDecayPerDay;
        if (!rate)
            return false;

        int64_t const movement = static_cast<int64_t>(elapsedDays) * rate;
        int32_t const previous = sentiment.score;
        if (sentiment.score > 0)
            sentiment.score = static_cast<int32_t>(std::max<int64_t>(0,
                static_cast<int64_t>(sentiment.score) - movement));
        else
            sentiment.score = static_cast<int32_t>(std::min<int64_t>(0,
                static_cast<int64_t>(sentiment.score) + movement));
        sentiment.lastDecayUnix = decayBase + elapsedDays * SecondsPerDay;
        sentiment.updatedUnix = now;
        return sentiment.score != previous;
    }

    bool Manager::LoadSentiment(SentimentKey const& key, SentimentRecord& sentiment)
    {
        if (!key.actorGuid || !key.targetGuid)
            return false;

        auto dirty = m_pendingSentimentWrites.find(key);
        if (dirty != m_pendingSentimentWrites.end())
            sentiment = dirty->second;
        else
        {
            auto cached = m_sentiments.find(key);
            if (cached != m_sentiments.end())
                sentiment = cached->second;
            else
            {
                sentiment = SentimentRecord();
                sentiment.key = key;
                if (m_sentimentDatabaseAvailable &&
                    !m_databaseLoadedSentimentPairs.count(key))
                {
                    m_databaseLoadedSentimentPairs.insert(key);
                    std::unique_ptr<QueryResult> result(CharacterDatabase.PQuery(
                        "SELECT `score`,UNIX_TIMESTAMP(`created_at`),"
                        "UNIX_TIMESTAMP(`updated_at`),UNIX_TIMESTAMP(`last_interaction_at`),"
                        "UNIX_TIMESTAMP(`last_decay_at`) FROM `azeroth_voices_sentiment` "
                        "WHERE `actor_guid`='%llu' AND `target_guid`='%llu' LIMIT 1",
                        static_cast<unsigned long long>(key.actorGuid),
                        static_cast<unsigned long long>(key.targetGuid)));
                    if (result)
                    {
                        Field* fields = result->Fetch();
                        sentiment.score = ClampSentimentScore(fields[0].GetInt32());
                        sentiment.createdUnix = fields[1].GetUInt64();
                        sentiment.updatedUnix = fields[2].GetUInt64();
                        sentiment.lastInteractionUnix = fields[3].GetUInt64();
                        sentiment.lastDecayUnix = fields[4].GetUInt64();
                        sentiment.exists = true;
                    }
                }
            }
        }

        if (ApplySentimentDecay(sentiment))
            QueueSentimentWrite(sentiment);
        CacheSentiment(sentiment);
        return sentiment.exists;
    }

    void Manager::QueueSentimentWrite(SentimentRecord const& sentiment)
    {
        if (!m_config || !m_sentimentDatabaseAvailable || !sentiment.exists)
            return;

        if (!m_pendingSentimentWrites.count(sentiment.key) &&
            m_pendingSentimentWrites.size() >= m_config->sentimentPendingWriteMaximum)
            FlushSentimentWrites(false, true);
        if (!m_sentimentDatabaseAvailable)
            return;
        m_pendingSentimentWrites[sentiment.key] = sentiment;
    }

    void Manager::ApplyDeliveredSentiment(ChatRequest const& request)
    {
        if (!m_config || !m_config->sentimentEnabled || !request.sentimentTracked ||
            !request.sentimentDeltaAvailable || request.actor.kind != ActorKind::PlayerBot)
            return;

        Player* actor = ObjectAccessor::FindPlayer(ObjectGuid(request.sentiment.key.actorGuid));
        Player* target = ObjectAccessor::FindPlayer(ObjectGuid(request.sentiment.key.targetGuid));
        if (!actor || !actor->IsInWorld() || !Script_IsAIControlled(actor) ||
            !IsOnlineRealPlayer(target) || actor->GetName() != request.actor.name ||
            target->GetName() != request.sentimentTargetName)
            return;

        SentimentRecord sentiment;
        LoadSentiment(request.sentiment.key, sentiment);
        uint64_t const now = UnixNow();
        sentiment.key = request.sentiment.key;
        sentiment.score = ClampSentimentScore(sentiment.score + request.sentimentDelta);
        sentiment.createdUnix = sentiment.createdUnix ? sentiment.createdUnix : now;
        sentiment.updatedUnix = now;
        sentiment.lastInteractionUnix = now;
        sentiment.lastDecayUnix = now;
        sentiment.exists = true;
        CacheSentiment(sentiment);
        QueueSentimentWrite(sentiment);
    }

    bool Manager::ResolveSentimentPair(std::string const& actorName,
                                       std::string const& targetName,
                                       SentimentKey& key,
                                       std::string& resolvedActorName,
                                       std::string& resolvedTargetName,
                                       std::string& message) const
    {
        if (actorName.empty() || targetName.empty())
        {
            message = "Exact online PlayerBot and real-player names are required.";
            return false;
        }

        Player* actor = ObjectAccessor::FindPlayerByName(actorName.c_str());
        if (!actor || !actor->IsInWorld() || !Script_IsAIControlled(actor) ||
            actor->GetName() != actorName)
        {
            message = "No online AI-controlled PlayerBot with that exact name was found.";
            return false;
        }
        Player* target = ObjectAccessor::FindPlayerByName(targetName.c_str());
        if (!IsOnlineRealPlayer(target) || target->GetName() != targetName)
        {
            message = "No online real player with that exact name was found; PlayerBots are not valid sentiment targets.";
            return false;
        }

        key = { actor->GetObjectGuid().GetRawValue(), target->GetObjectGuid().GetRawValue() };
        resolvedActorName = actor->GetName();
        resolvedTargetName = target->GetName();
        return true;
    }

    bool Manager::InspectSentiment(std::string const& actorName, std::string const& targetName,
                                   std::string& message)
    {
        SentimentKey key;
        std::string actor;
        std::string target;
        if (!ResolveSentimentPair(actorName, targetName, key, actor, target, message))
            return false;

        SentimentRecord sentiment;
        bool const exists = LoadSentiment(key, sentiment);
        std::ostringstream text;
        text << "Sentiment " << actor << " -> " << target
             << ": score=" << sentiment.score
             << ", tier=" << SentimentTierForScore(sentiment.score)
             << ", stored=" << (exists ? "yes" : "no")
             << ", actor_guid=" << key.actorGuid
             << ", target_guid=" << key.targetGuid;
        if (exists)
            text << ", last_interaction_unix=" << sentiment.lastInteractionUnix
                 << ", last_decay_unix=" << sentiment.lastDecayUnix;
        text << '.';
        message = text.str();
        return true;
    }

    bool Manager::SetSentiment(std::string const& actorName, std::string const& targetName,
                               int32_t score, std::string& message)
    {
        if (score < SentimentMinimumScore || score > SentimentMaximumScore)
        {
            message = "Sentiment score must be an exact integer from -100 through 100.";
            return false;
        }

        SentimentKey key;
        std::string actor;
        std::string target;
        if (!ResolveSentimentPair(actorName, targetName, key, actor, target, message))
            return false;

        SentimentRecord sentiment;
        LoadSentiment(key, sentiment);
        uint64_t const now = UnixNow();
        sentiment.key = key;
        sentiment.score = score;
        sentiment.createdUnix = sentiment.createdUnix ? sentiment.createdUnix : now;
        sentiment.updatedUnix = now;
        sentiment.lastInteractionUnix = now;
        sentiment.lastDecayUnix = now;
        sentiment.exists = true;
        CacheSentiment(sentiment);
        QueueSentimentWrite(sentiment);
        message = "Sentiment " + actor + " -> " + target + " set to " +
            std::to_string(score) + " (" + SentimentTierForScore(score) + ").";
        return true;
    }

    bool Manager::ResetSentiment(std::string const& actorName, std::string const& targetName,
                                 std::string& message)
    {
        SentimentKey key;
        std::string actor;
        std::string target;
        if (!ResolveSentimentPair(actorName, targetName, key, actor, target, message))
            return false;

        m_sentiments.erase(key);
        m_sentimentCacheOrder.erase(std::remove(m_sentimentCacheOrder.begin(),
            m_sentimentCacheOrder.end(), key), m_sentimentCacheOrder.end());
        m_pendingSentimentWrites.erase(key);
        m_databaseLoadedSentimentPairs.insert(key);
        SentimentRecord neutral;
        neutral.key = key;
        CacheSentiment(neutral);
        if (m_sentimentDatabaseAvailable)
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_sentiment` WHERE `actor_guid`='%llu' AND `target_guid`='%llu'",
                static_cast<unsigned long long>(key.actorGuid),
                static_cast<unsigned long long>(key.targetGuid));
        message = "Sentiment " + actor + " -> " + target +
            (m_sentimentDatabaseAvailable
                ? " reset to neutral; the persistent pair deletion was queued."
                : " reset to neutral in RAM; the SQL table is unavailable.");
        return true;
    }

    bool Manager::ResetAllSentiments(std::string& message)
    {
        m_sentiments.clear();
        m_sentimentCacheOrder.clear();
        m_databaseLoadedSentimentPairs.clear();
        m_pendingSentimentWrites.clear();
        if (m_sentimentDatabaseAvailable)
            CharacterDatabase.PExecute("DELETE FROM `azeroth_voices_sentiment`");
        message = m_sentimentDatabaseAvailable
            ? "All Azeroth Voices sentiment pairs were reset; the explicit persistent reset-all deletion was queued. Personalities, history, snapshots, characters, and PlayerBots data were unchanged."
            : "All cached sentiment pairs were reset, but the SQL table is unavailable so persistent reset-all could not be confirmed. Unrelated data was unchanged.";
        return true;
    }

    void Manager::FlushSentimentWrites(bool force, bool ignoreDeadline)
    {
        if (!m_config || !m_sentimentDatabaseAvailable || m_pendingSentimentWrites.empty())
            return;

        auto const now = Clock::now();
        if (!force && !ignoreDeadline &&
            m_pendingSentimentWrites.size() < m_config->sentimentDatabaseFlushBatchSize &&
            now < m_nextSentimentDatabaseFlush)
            return;

        size_t const batch = force ? m_pendingSentimentWrites.size() :
            std::min<size_t>(m_pendingSentimentWrites.size(),
                             m_config->sentimentDatabaseFlushBatchSize);
        if (!CharacterDatabase.BeginTransaction())
        {
            sLog.outError("[AzerothVoices] Could not begin the asynchronous sentiment transaction; continuing with bounded RAM sentiment.");
            m_sentimentDatabaseAvailable = false;
            m_pendingSentimentWrites.clear();
            return;
        }

        size_t written = 0;
        while (written < batch && !m_pendingSentimentWrites.empty())
        {
            auto found = m_pendingSentimentWrites.begin();
            SentimentRecord const sentiment = found->second;
            m_pendingSentimentWrites.erase(found);
            CharacterDatabase.PExecute(
                "INSERT INTO `azeroth_voices_sentiment` "
                "(`actor_guid`,`target_guid`,`score`,`last_interaction_at`,`last_decay_at`,`created_at`,`updated_at`) "
                "VALUES ('%llu','%llu','%d',FROM_UNIXTIME('%llu'),FROM_UNIXTIME('%llu'),"
                "FROM_UNIXTIME('%llu'),FROM_UNIXTIME('%llu')) "
                "ON DUPLICATE KEY UPDATE `score`=VALUES(`score`),"
                "`last_interaction_at`=VALUES(`last_interaction_at`),"
                "`last_decay_at`=VALUES(`last_decay_at`),`updated_at`=VALUES(`updated_at`)",
                static_cast<unsigned long long>(sentiment.key.actorGuid),
                static_cast<unsigned long long>(sentiment.key.targetGuid), sentiment.score,
                static_cast<unsigned long long>(sentiment.lastInteractionUnix),
                static_cast<unsigned long long>(sentiment.lastDecayUnix),
                static_cast<unsigned long long>(sentiment.createdUnix),
                static_cast<unsigned long long>(sentiment.updatedUnix));
            ++written;
        }
        CharacterDatabase.CommitTransaction();
        m_nextSentimentDatabaseFlush = now +
            std::chrono::seconds(m_config->sentimentDatabaseFlushSeconds);
    }

    void Manager::MaybeQueueFollowup(ChatRequest const& request, std::string const& reply)
    {
        if (request.barrensScene || request.generalConversation)
            return;
        if (!request.allowFollowup || !m_config->randomChatterEnabled ||
            request.conversationDepth + 1 >= m_config->randomMaximumActors ||
            !Roll(m_config->randomFollowupChance))
            return;

        Player* actor = request.actor.kind == ActorKind::PlayerBot
            ? ObjectAccessor::FindPlayer(ObjectGuid(request.actor.guid)) : nullptr;
        Creature* actorCreature = nullptr;
        Player* anchor = nullptr;
        if (request.scope == ChatScope::World || request.scope == ChatScope::Channel)
            anchor = FindOnlineRealPlayer();
        else if (request.scope == ChatScope::Guild || request.scope == ChatScope::Officer)
            anchor = FindOnlineRealGuildAudience(actor, request.scope);
        else if (request.scope == ChatScope::Party || request.scope == ChatScope::Raid)
            anchor = FindOnlineRealGroupAudience(actor, request.scope);
        else
        {
            anchor = ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid));
            if (!IsOnlineRealPlayer(anchor))
                anchor = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.anchorPlayerGuid));
            if (!IsOnlineRealPlayer(anchor))
            {
                float const observerDistance = request.scope == ChatScope::Yell
                    ? m_config->yellDistance : m_config->sayDistance;
                if (actor)
                    anchor = FindNearbyRealPlayer(actor, observerDistance);
                else
                {
                    Player* lookupAnchor = ObjectAccessor::FindPlayer(
                        ObjectGuid(request.actor.anchorPlayerGuid));
                    actorCreature = lookupAnchor && lookupAnchor->IsInWorld() &&
                        lookupAnchor->GetMapId() == request.actor.mapId
                            ? GetCreatureFromAnchor(*lookupAnchor,
                                ObjectGuid(request.actor.guid)) : nullptr;
                    anchor = FindNearbyRealPlayer(actorCreature, observerDistance);
                }
            }
        }
        if (!IsOnlineRealPlayer(anchor))
            return;

        if (!actor && request.actor.kind == ActorKind::Creature && !actorCreature &&
            anchor->GetMapId() == request.actor.mapId)
        {
            actorCreature = GetCreatureFromAnchor(*anchor,
                ObjectGuid(request.actor.guid));
        }
        WorldObject* previousActor = actor
            ? static_cast<WorldObject*>(actor)
            : static_cast<WorldObject*>(actorCreature);
        std::vector<Candidate> candidates = CollectCandidates(anchor, request.scope, "", reply,
            true, true, request.actor.guid, 0, previousActor);

        if (request.scope == ChatScope::Say)
        {
            candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                [&](Candidate const& candidate) {
                    bool const npcPair = request.actor.kind == ActorKind::Creature ||
                        candidate.actor.kind == ActorKind::Creature;
                    if (!npcPair)
                        return false;
                    if (!previousActor || !previousActor->IsInWorld() ||
                        previousActor->GetMapId() != anchor->GetMapId() ||
                        !previousActor->IsWithinDist(anchor, m_config->sayDistance, false))
                        return true;

                    WorldObject* nextActor = nullptr;
                    if (candidate.actor.kind == ActorKind::PlayerBot)
                        nextActor = ObjectAccessor::FindPlayer(ObjectGuid(candidate.actor.guid));
                    else
                        nextActor = GetCreatureFromAnchor(*anchor,
                            ObjectGuid(candidate.actor.guid));
                    return !nextActor || !nextActor->IsInWorld() ||
                        nextActor->GetMapId() != anchor->GetMapId() ||
                        !nextActor->IsWithinDist(anchor, m_config->sayDistance, false) ||
                        !previousActor->IsWithinDist(nextActor, m_config->npcDistance, false);
                }), candidates.end());
        }
        if (candidates.empty())
            return;

        auto triggeringActor = std::find_if(candidates.begin(), candidates.end(),
            [&](Candidate const& candidate) {
                return request.speaker.guid && candidate.actor.guid == request.speaker.guid;
            });
        if (triggeringActor != candidates.end())
            std::rotate(candidates.begin(), triggeringActor, triggeringActor + 1);
        SpeakerSnapshot previous;
        previous.guid = request.actor.guid;
        previous.name = request.actor.name;
        previous.race = request.actor.race;
        previous.className = request.actor.className;
        previous.gender = request.actor.gender;
        previous.faction = request.actor.faction;
        previous.guild = request.actor.guild;
        previous.groupStatus = request.actor.groupStatus;
        previous.level = request.actor.level;
        previous.isBot = request.actor.kind == ActorKind::PlayerBot;

        for (Candidate const& candidate : candidates)
        {
            uint32_t const interactionChance =
                request.actor.kind == ActorKind::Creature ||
                candidate.actor.kind == ActorKind::Creature
                    ? m_config->rpgAiChatChance : m_config->botToBotChatChance;
            if (!Roll(interactionChance))
                continue;
            if (QueueDialogue(candidate.actor, previous, request.scope,
                request.channelName, "generated-followup", reply, RequestPriority::Ambient,
                true, true, request.conversationDepth + 1))
                return;
        }
    }

    void Manager::MaybeQueueBotQuestionAnswer(ChatRequest const& request, std::string const& questionText)
    {
        if (request.barrensScene || request.generalConversation)
            return;
        if (questionText.find('?') == std::string::npos || request.actor.kind != ActorKind::PlayerBot)
            return;

        bool const isPartyScope = (request.scope == ChatScope::Party || request.scope == ChatScope::Raid || request.groupChatter);
        bool const isWorldScope = (request.scope == ChatScope::World || request.scope == ChatScope::Channel);

        if (!isPartyScope && !isWorldScope)
            return;

        uint32_t replyChance = isPartyScope ? m_config->botReplyChanceParty : m_config->botReplyChanceChannel;
        if (!Roll(replyChance))
            return;

        Player* askingBot = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.guid));
        if (!askingBot || !askingBot->IsInWorld() || !askingBot->IsAlive())
            return;

        std::vector<Player*> eligibleBots;
        if (isPartyScope)
        {
            Group* group = askingBot->GetGroup();
            if (!group)
                return;
            for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
            {
                Player* member = ref->getSource();
                if (member && member != askingBot && member->IsInWorld() && member->IsAlive() && Script_IsAIControlled(member))
                    eligibleBots.push_back(member);
            }
        }
        else // isWorldScope
        {
            uint32_t const zoneId = askingBot->GetZoneId();
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* other = entry.second;
                if (other && other != askingBot && other->IsInWorld() && other->IsAlive() &&
                    Script_IsAIControlled(other) && other->GetZoneId() == zoneId)
                {
                    eligibleBots.push_back(other);
                    if (eligibleBots.size() >= 10)
                        break;
                }
            }
        }

        if (eligibleBots.empty())
            return;

        std::shuffle(eligibleBots.begin(), eligibleBots.end(), RandomEngine());
        Player* answeringBot = eligibleBots.front();

        std::string const trigger = isPartyScope ? "group:bot-question-reply" : "world:bot-question-reply";
        ChatScope const scope = isPartyScope ? (askingBot->GetGroup() && askingBot->GetGroup()->isRaidGroup() ? ChatScope::Raid : ChatScope::Party) : ChatScope::World;
        std::string const channel = isWorldScope ? m_config->worldChannelName : "";

        QueueDialogue(SnapshotBot(answeringBot), SnapshotSpeaker(askingBot), scope, channel,
            trigger, questionText, isPartyScope ? RequestPriority::Group : RequestPriority::Ambient,
            false, true);
    }

    void Manager::DrainCompletions()
    {
        std::deque<ChatCompletion> completions;
        {
            std::lock_guard<std::mutex> lock(m_completionMutex);
            completions.swap(m_completions);
        }

        auto const now = Clock::now();
        for (ChatCompletion& completion : completions)
        {
            RecordApiResult(completion);
            if (completion.request.kind == RequestKind::PersonalityGeneration)
            {
                HandlePersonalityCompletion(completion);
                continue;
            }
            if (completion.request.kind == RequestKind::BarrensTopicGeneration)
            {
                HandleBarrensTopicCompletion(completion);
                continue;
            }
            if (completion.request.kind == RequestKind::DirectorMinute)
            {
                HandleDirectorCompletion(completion);
                continue;
            }
            bool current = false;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                auto latest = m_latestRequestByActor.find(completion.request.actor.guid);
                current = latest != m_latestRequestByActor.end() && latest->second == completion.request.id;
                if (current)
                    m_latestRequestByActor.erase(latest);
            }
            if (!current || now > completion.request.expires)
            {
                if (completion.request.exchangeId.IsValid())
                    TerminateExchange(completion.request.exchangeId, "superseded_or_expired");
                else
                {
                    if (completion.request.barrensScene)
                        HandleBarrensTerminalDrop(completion.request, "superseded_or_expired");
                    if (completion.request.generalConversation)
                        OnGeneralDeliveryFailed(completion.request);
                    if (completion.request.groupConversation)
                        OnGroupDeliveryFailed(completion.request);
                    if (completion.request.proximityScene)
                        OnProximityDeliveryFailed(completion.request);
                }
                ++m_dropped;
                continue;
            }

            // R3: Before accepting a completion, require its owned exchange to still be active
            if (completion.request.exchangeId.IsValid())
            {
                if (!IsExchangeActive(completion.request.exchangeId))
                {
                    ++m_dropped;
                    continue;
                }
            }

            if (!completion.success)
            {
                if (completion.request.exchangeId.IsValid())
                    TerminateExchange(completion.request.exchangeId, "provider_error");
                else
                {
                    if (completion.request.barrensScene)
                        HandleBarrensTerminalDrop(completion.request, "provider_error");
                    if (completion.request.generalConversation)
                        OnGeneralDeliveryFailed(completion.request);
                    if (completion.request.groupConversation)
                        OnGroupDeliveryFailed(completion.request);
                    if (completion.request.proximityScene)
                        OnProximityDeliveryFailed(completion.request);
                }
                ++m_failed;
                if (m_config->debug || m_lastErrorLog == Clock::time_point() ||
                    now - m_lastErrorLog >= std::chrono::seconds(30))
                {
                    if (m_suppressedErrors)
                        sLog.outError("[AzerothVoices] %u additional provider errors were suppressed.", m_suppressedErrors);
                    sLog.outError("[AzerothVoices] Request %llu for %s failed: %s",
                        static_cast<unsigned long long>(completion.request.id),
                        SanitizeLogText(completion.request.actor.name).c_str(),
                        RedactSecrets(*m_config, completion.error).c_str());
                    m_lastErrorLog = now;
                    m_suppressedErrors = 0;
                }
                else
                    ++m_suppressedErrors;
                continue;
            }

            if (completion.request.languageActive) {
                completion.request.languageDecision = Language::Extract(completion.responseText,
                    !completion.request.languageSecondary.empty());
                bool const invalid = !Language::ResponseValid(completion.responseText,
                    completion.request.languageSecondary, false, completion.request.actor.name, completion.request.speaker.name) ||
                    (completion.request.languageClassify && !completion.request.languageDecision);
                if (invalid) {
                    completion.responseText = "Sorry, could you rephrase that in English?";
                    completion.request.sentimentDeltaLimit = 0;
                    completion.request.languageDecision = 0;
                    completion.request.languageAccepted = false;
                    completion.request.parsedEffects = ParsedEffects{};
                    completion.effects = ParsedEffects{};
                    sLog.outError("[AzerothVoices][LANGUAGE] Invalid response metadata; clarification used.");
                }
                if (completion.request.languageDecision == 'U' && completion.responseText.empty()) {
                    completion.responseText = "Sorry, I understand English and " + Language::Name(completion.request.languageSecondary) + ". Could you rephrase that?";
                }
                if (completion.request.languageDecision == 'U' || completion.request.languageDecision == 'A')
                    completion.request.sentimentDeltaLimit = 0;
            }
            int32_t sentimentDelta = 0;
            bool const hasSentimentDelta = ExtractSentimentDelta(completion.responseText,
                completion.request.sentimentDeltaLimit, sentimentDelta);
            if (completion.request.sentimentTracked && completion.request.sentimentDeltaLimit)
            {
                completion.request.sentimentDeltaAvailable = hasSentimentDelta;
                completion.request.sentimentDelta = sentimentDelta;
            }
            std::vector<std::string> lines = Provider::SplitReply(*m_config, completion.responseText,
                completion.request.actor.name, completion.request.maxLinesOverride);

            // Probabilistic question self-answering:
            // When an LLM generates 2 lines and line 0 is a question, roll against questionSelfAnswerChance.
            // When the roll fails (95% default), drop line 2 so only the question is delivered and others can answer.
            // Non-questions (jokes, toxic banter, real-life observations, lore) are 100% two-line preserved.
            if (lines.size() > 1 && !lines.empty())
            {
                bool const isQuestion = (lines[0].find('?') != std::string::npos);
                if (isQuestion)
                {
                    uint32_t const selfAnswerChance = m_config->questionSelfAnswerChance;
                    bool const allowSelfAnswer = (selfAnswerChance >= 100) ||
                        (selfAnswerChance > 0 && Roll(selfAnswerChance));
                    if (!allowSelfAnswer)
                        lines.resize(1);
                }
            }
            if (completion.request.actor.kind == ActorKind::PlayerBot && !lines.empty() &&
                (completion.request.scope == ChatScope::World || completion.request.scope == ChatScope::Channel))
            {
                // Small models glue a reaction to an unrelated "I'm doing X" clause; real channel posts carry
                // one thought, so keep only the first message and its first sentence.
                lines.resize(1);
                std::string& line = lines[0];
                for (size_t i = 0; i + 1 < line.size(); ++i)
                {
                    char const c = line[i];
                    if ((c == '?' || c == '!' || c == '.') && line[i + 1] == ' ')
                    {
                        size_t end = i + 1;
                        while (end < line.size() && line[end] == ' ')
                            ++end;
                        if (end < line.size())
                        {
                            line.erase(c == '.' && (i == 0 || line[i - 1] != '.') ? i : i + 1);
                            break;
                        }
                    }
                }
                std::string const lowered = Lower(line);
                static char const* const selfPivots[] = { " but i'm", " but im ", " but i am", " but i'll", " but i've",
                    " but my ", " but i just", " while i'm", " while im ", " meanwhile i", " and i'm just", " and im just" };
                size_t cut = std::string::npos;
                for (char const* pivot : selfPivots)
                {
                    size_t const at = lowered.find(pivot);
                    if (at != std::string::npos && at >= 8 && at < cut)
                        cut = at;
                }
                if (cut != std::string::npos)
                    line.erase(cut);
                while (!line.empty() && (line.back() == ' ' || line.back() == ',' ||
                       (line.back() == '.' && (line.size() < 2 || line[line.size() - 2] != '.'))))
                    line.pop_back();
                if (line.empty())
                    lines.clear();
            }
            if (completion.request.bossLine && !lines.empty())
            {
                // One yell per opportunity, and only if it satisfies the
                // configured word and character bounds.
                std::vector<std::string> validated;
                for (std::string const& candidate : lines)
                {
                    std::string cleaned;
                    if (!ValidateBossLine(candidate, m_config->bossDialogueMinimumWords,
                            m_config->bossDialogueMaximumWords,
                            m_config->bossDialogueMaximumCharacters, cleaned))
                    {
                        if (m_config->debug)
                            sLog.outDebug("[AzerothVoices] Boss line discarded by the word/character bounds.");
                        continue;
                    }
                    validated.push_back(std::move(cleaned));
                    break;
                }
                lines = std::move(validated);
            }
            if (lines.empty())
            {
                if (completion.request.exchangeId.IsValid())
                    TerminateExchange(completion.request.exchangeId, "empty_lines");
                else if (completion.request.barrensScene)
                    HandleBarrensTerminalDrop(completion.request, "empty_lines");
                ++m_failed;
                continue;
            }

            if (completion.request.barrensScene)
            {
                std::string cleaned;
                if (!ValidateBarrensMessage(lines[0], m_config->barrensMaxMessageCharacters, cleaned))
                {
                    HandleBarrensTerminalDrop(completion.request, "validation_failed");
                    ++m_failed;
                    continue;
                }
                lines[0] = std::move(cleaned);
                if (lines.size() > 1)
                    lines.resize(1);
            }

            RecordGeneratedMessage(completion, lines);

            uint64_t cumulativeDelay = m_config->typingSimulationEnabled
                ? m_config->typingBaseDelayMilliseconds : 0;
            if (completion.request.trigger == "targeted-npc-observer" ||
                completion.request.trigger == "npc-reply-observer" ||
                completion.request.trigger == "targeted-bot-observer" ||
                completion.request.trigger == "bot-reply-observer")
                cumulativeDelay += 2000;
            if (completion.request.guildInitialDelaySeconds > 0)
                cumulativeDelay += static_cast<uint64_t>(completion.request.guildInitialDelaySeconds) * 1000;
            if (completion.request.generalInitialDelaySeconds > 0)
                cumulativeDelay += static_cast<uint64_t>(completion.request.generalInitialDelaySeconds) * 1000;
            for (size_t i = 0; i < lines.size(); ++i)
            {
                uint64_t lineDelay = m_config->typingSimulationEnabled
                    ? static_cast<uint64_t>(lines[i].size()) * m_config->typingDelayPerCharacterMilliseconds
                    : 0;
                cumulativeDelay += lineDelay;
                uint64_t effectiveDelay = cumulativeDelay;
                if (m_config->typingSimulationEnabled && m_config->subtractGenerationTime)
                    effectiveDelay = effectiveDelay > completion.elapsedMilliseconds
                        ? effectiveDelay - completion.elapsedMilliseconds : 0;

                ScheduledLine line;
                line.request = completion.request;
                line.text = StripSpeakerPrefix(lines[i], completion.request.actor.name);
                line.due = now + std::chrono::milliseconds(effectiveDelay);
                // A proximity conversation keeps its configured turn gap: the
                // next line is never delivered before the scene's next turn.
                if (completion.request.proximityScene && completion.request.sceneId)
                {
                    auto scene = m_proximityScenes.find(
                        std::to_string(completion.request.sceneId));
                    if (scene != m_proximityScenes.end() && line.due < scene->second.nextTurn)
                        line.due = scene->second.nextTurn;
                }
                if (completion.request.groupConversation && completion.request.groupConversationId)
                {
                    auto gscene = m_groupConversations.find(
                        std::to_string(completion.request.groupConversationId));
                    if (gscene != m_groupConversations.end() && line.due < gscene->second.nextTurn)
                        line.due = gscene->second.nextTurn;
                }
                line.firstLine = (i == 0);
                line.lastLine = (i + 1 == lines.size());
                line.lineIndex = i;
                line.lineCount = lines.size();
                line.waitForOwner = false;
                m_scheduled.push_back(std::move(line));
                if (m_config->typingSimulationEnabled)
                    cumulativeDelay += 500;
            }

            size_t const linesAdded = lines.size();
            if (m_config->partyGateEnabled && linesAdded > 0 &&
                (completion.request.scope == ChatScope::Party || completion.request.scope == ChatScope::Raid || completion.request.groupChatter) &&
                completion.request.groupId != 0)
            {
                PartyGatePolicy const policy = PartyGatePolicyForTrigger(completion.request.trigger);
                if (policy != PartyGatePolicy::Bypass)
                {
                    std::string const partyKey = PartyPacingKey(completion.request.groupId,
                        completion.request.groupSubgroup ? static_cast<int32_t>(completion.request.groupSubgroup) : -1);
                    uint32_t const gapSeconds = PartyGateGapSeconds(policy, *m_config);
                    size_t const firstIndex = m_scheduled.size() - linesAdded;
                    auto const requestedTime = m_scheduled[firstIndex].due;
                    auto const scheduleResult = CalculatePartyScheduledTime(
                        m_partyPacing, partyKey, policy, requestedTime, now, m_config->partyGateMaxFillerDelaySeconds,
                        completion.request.exchangeId);

                    if (scheduleResult.IsBlocked())
                    {
                        // R2: Defer line without clamping when blocked by an active owner
                        for (size_t k = firstIndex; k < m_scheduled.size(); ++k)
                            m_scheduled[k].waitForOwner = true;
                    }
                    else
                    {
                        auto const scheduledTime = scheduleResult.scheduledTime;
                        auto const shift = scheduledTime - requestedTime;
                        if (shift != std::chrono::milliseconds(0))
                        {
                            for (size_t k = firstIndex; k < m_scheduled.size(); ++k)
                                m_scheduled[k].due += shift;
                        }

                        uint32_t const exchangeDuration = EstimateExchangeMilliseconds(
                            linesAdded,
                            m_config->typingSimulationEnabled,
                            m_config->typingBaseDelayMilliseconds,
                            m_config->typingDelayPerCharacterMilliseconds,
                            60,
                            500
                        );
                        m_partyPacing.Reserve(partyKey, scheduledTime, exchangeDuration, gapSeconds * 1000);
                        if (m_config->partyGateDebugLog)
                        {
                            sLog.outString("[AzerothVoices] PartyGate paced %s message for %s: policy=%s, shift=%lld ms, exchange=%u ms, gap=%u s",
                                completion.request.trigger.c_str(), partyKey.c_str(), PartyGatePolicyName(policy),
                                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(shift).count(),
                                exchangeDuration, gapSeconds);
                        }
                    }
                }
            }
            if (m_config->guildPacingEnabled && linesAdded > 0 &&
                (completion.request.scope == ChatScope::Guild || completion.request.trigger.compare(0, 6, "guild:") == 0) &&
                (completion.request.speaker.guildId != 0 || completion.request.groupId != 0))
            {
                uint32_t const guildId = completion.request.speaker.guildId ? completion.request.speaker.guildId : completion.request.groupId;
                std::string const guildKey = NormalizeGuildPacingKey(guildId);
                size_t const firstIndex = m_scheduled.size() - linesAdded;
                auto const scheduledTime = m_scheduled[firstIndex].due;
                uint32_t const exchangeDuration = EstimateExchangeMilliseconds(
                    linesAdded,
                    m_config->typingSimulationEnabled,
                    m_config->typingBaseDelayMilliseconds,
                    m_config->typingDelayPerCharacterMilliseconds,
                    60,
                    500
                );
                m_guildPacing.Reserve(guildKey, scheduledTime, exchangeDuration, m_config->guildChatMinimumGapSeconds * 1000);
            }
            if (m_config->proximityPacingEnabled && linesAdded > 0 && completion.request.proximityScene && completion.request.sceneId != 0)
            {
                std::string const proxKey = NormalizeProximityPacingKey(
                    completion.request.actor.mapId,
                    completion.request.actor.instanceId,
                    completion.request.actor.zoneId);
                size_t const firstIndex = m_scheduled.size() - linesAdded;
                auto const scheduledTime = m_scheduled[firstIndex].due;
                uint32_t const exchangeDuration = EstimateExchangeMilliseconds(
                    linesAdded,
                    m_config->typingSimulationEnabled,
                    m_config->typingBaseDelayMilliseconds,
                    m_config->typingDelayPerCharacterMilliseconds,
                    60,
                    500
                );
                m_proximityPacing.Reserve(proxKey, scheduledTime, exchangeDuration, m_config->proximityMinimumGapSeconds * 1000);
            }
            ++m_completed;
        }
    }

    void Manager::RecordApiResult(ChatCompletion const& completion)
    {
        if (!m_config || !m_config->consoleApiCallStats)
            return;

        m_telemetryApiCalls += completion.httpAttemptCount;
        if (completion.success)
            ++m_telemetrySuccessfulResults;
        else
            ++m_telemetryFailedResults;
    }

    void Manager::RecordGeneratedMessage(ChatCompletion const& completion,
                                         std::vector<std::string> const& lines)
    {
        if (!m_config || (!m_config->consoleGeneratedMessages &&
                          !m_config->consoleApiCallStats))
            return;

        if (m_config->consoleApiCallStats)
            ++m_telemetryGeneratedMessages;
        if (!m_config->consoleGeneratedMessages)
            return;

        std::string speakerName = SanitizeLogText(completion.request.speaker.name);
        if (speakerName.empty())
            speakerName = "system";
        sLog.outString("[AzerothVoices][Generated] request=%llu actor=\"%s\" guid=%llu kind=%s scope=%s channel=\"%s\" trigger=%s speaker=\"%s\" model=\"%s\" http=%d attempts=%u latency=%u ms text=\"%s\"",
            static_cast<unsigned long long>(completion.request.id),
            SanitizeLogText(completion.request.actor.name).c_str(),
            static_cast<unsigned long long>(completion.request.actor.guid),
            ActorKindName(completion.request.actor.kind).c_str(),
            ScopeName(completion.request.scope).c_str(),
            SanitizeLogText(completion.request.channelName).c_str(),
            SanitizeLogText(completion.request.trigger).c_str(), speakerName.c_str(),
            SanitizeLogText(m_config->model).c_str(), completion.httpStatus,
            completion.httpAttemptCount, completion.elapsedMilliseconds,
            JoinReplyLines(lines).c_str());
    }

    void Manager::ReportTelemetry()
    {
        if (!m_config || !m_config->consoleApiCallStats)
            return;

        auto const now = Clock::now();
        if (m_telemetryWindowStarted == Clock::time_point())
            m_telemetryWindowStarted = now;
        auto const elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            now - m_telemetryWindowStarted).count();
        if (elapsed < m_config->consoleApiCallStatsIntervalSeconds)
            return;

        uint64_t preflightRejected = 0;
        for (uint64_t count : m_preflightRejections)
            preflightRejected += count;
        sLog.outString("[AzerothVoices][Telemetry] past %lld seconds: API calls=%llu, successful results=%llu, failed results=%llu, generated messages=%llu, preflight rejected=%llu.",
            static_cast<long long>(elapsed),
            static_cast<unsigned long long>(m_telemetryApiCalls),
            static_cast<unsigned long long>(m_telemetrySuccessfulResults),
            static_cast<unsigned long long>(m_telemetryFailedResults),
            static_cast<unsigned long long>(m_telemetryGeneratedMessages),
            static_cast<unsigned long long>(preflightRejected));

        static std::array<char const*, static_cast<size_t>(PreflightReason::Count)> const reasonNames = {
            "no-human-nearby", "no-real-audience", "npc-neutral", "npc-hostile",
            "npc-temporary", "invalid-actor", "invalid-scope", "combat",
            "npc-boss", "unavailable", "cooldown", "rate-limit", "queue-full", "superseded"
        };
        std::ostringstream reasons;
        for (size_t i = 0; i < m_preflightRejections.size(); ++i)
        {
            if (!m_preflightRejections[i])
                continue;
            if (reasons.tellp() > 0)
                reasons << ", ";
            reasons << reasonNames[i] << '=' << m_preflightRejections[i];
        }
        if (reasons.tellp() > 0)
            sLog.outString("[AzerothVoices][Telemetry] preflight reasons: %s.", reasons.str().c_str());

        m_telemetryWindowStarted = now;
        m_telemetryApiCalls = 0;
        m_telemetrySuccessfulResults = 0;
        m_telemetryFailedResults = 0;
        m_telemetryGeneratedMessages = 0;
        m_preflightRejections.fill(0);
    }

    void Manager::RecordDeliveredLine(ScheduledLine const& line, std::chrono::steady_clock::time_point now, uint32_t nowSec)
    {
        (void)nowSec;
        if (line.request.generalConversation && line.request.generalConversationId)
        {
            auto it = m_generalConversations.find(line.request.generalConversationId);
            if (it != m_generalConversations.end())
            {
                ++it->second.deliveredLines;
                it->second.deliveredSpeakers.insert(line.request.actor.guid);
                std::string const pacingKey = !it->second.laneKey.empty() ? it->second.laneKey :
                    NormalizePacingKey(ChatScope::World, it->second.channel, 0, 0, it->second.zoneId, false);
                m_generalPacing.OnLineDelivered(pacingKey, it->second.exchangeId, now);
            }
        }
        else if (line.request.groupConversation && line.request.groupConversationId)
        {
            auto it = m_groupConversations.find(std::to_string(line.request.groupConversationId));
            if (it != m_groupConversations.end())
            {
                ++it->second.deliveredLines;
                it->second.deliveredSpeakers.insert(line.request.actor.guid);
                if (it->second.guild)
                {
                    std::string const guildKey = !it->second.laneKey.empty() ? it->second.laneKey :
                        NormalizeGuildPacingKey(it->second.groupId);
                    m_guildPacing.OnLineDelivered(guildKey, it->second.exchangeId, now);
                }
                else
                {
                    std::string const partyKey = !it->second.laneKey.empty() ? it->second.laneKey :
                        PartyPacingKey(it->second.groupId, -1);
                    m_partyPacing.OnLineDelivered(partyKey, it->second.exchangeId, now);
                }
            }
        }
        else if (line.request.proximityScene && line.request.sceneId)
        {
            auto it = m_proximityScenes.find(std::to_string(line.request.sceneId));
            if (it != m_proximityScenes.end())
            {
                ++it->second.deliveredLines;
                it->second.deliveredSpeakers.insert(line.request.actor.guid);
                std::string const proxKey = !it->second.laneKey.empty() ? it->second.laneKey :
                    NormalizeProximityPacingKey(it->second.mapId, it->second.instanceId, it->second.zoneId, it->second.instance);
                m_proximityPacing.OnLineDelivered(proxKey, it->second.exchangeId, now);
            }
        }

        // Section 24: Record delivered exchange in active conversation thread and decay energy
        if (m_config && m_config->threadsEnable)
        {
            std::string threadKey;
            if ((line.request.scope == ChatScope::Party || line.request.scope == ChatScope::Raid) && line.request.speaker.guid)
            {
                Player* p = ObjectAccessor::FindPlayer(ObjectGuid(line.request.speaker.guid));
                if (p && p->GetGroup())
                    threadKey = "party:" + std::to_string(p->GetGroup()->GetId());
            }
            else if (line.request.scope == ChatScope::Say && line.request.speaker.guid)
            {
                threadKey = "say:" + std::to_string(line.request.speaker.guid);
            }
            else if ((line.request.scope == ChatScope::Guild || line.request.scope == ChatScope::Officer) && line.request.speaker.guid)
            {
                Player* p = ObjectAccessor::FindPlayer(ObjectGuid(line.request.speaker.guid));
                if (p && p->GetGuildId())
                    threadKey = "guild:" + std::to_string(p->GetGuildId());
            }
            else if (line.request.scope == ChatScope::World)
            {
                threadKey = "world:0";
            }

            if (!threadKey.empty())
            {
                std::string openPoint;
                if (line.text.find('?') != std::string::npos)
                    openPoint = line.text;
                m_threads.RecordExchange(threadKey, line.request.actor.name, line.text, openPoint);
                m_threads.DecayEnergy(threadKey, m_config->threadsDecayRate / 100.0f);
            }
        }
    }

    void Manager::DeliverScheduled()
    {
        auto const now = Clock::now();
        uint32_t const nowSec = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());

        std::vector<ScheduledLine> batch;
        std::vector<ScheduledLine> remaining;
        batch.reserve(m_scheduled.size());
        remaining.reserve(m_scheduled.size());

        for (auto& line : m_scheduled)
        {
            if (now > line.request.expires || (line.request.exchangeId.IsValid() && !IsExchangeActive(line.request.exchangeId)))
            {
                if (line.request.exchangeId.IsValid())
                    TerminateExchange(line.request.exchangeId, "request_ttl_expired");
                continue;
            }

            // R2: Explicit wait-for-owner check
            if (line.waitForOwner)
            {

                std::string partyKey;
                if (line.request.groupId != 0)
                {
                    partyKey = PartyPacingKey(line.request.groupId,
                        line.request.groupSubgroup ? static_cast<int32_t>(line.request.groupSubgroup) : -1);
                }
                if (!partyKey.empty() && m_partyPacing.IsOwnedByAnother(partyKey, line.request.exchangeId))
                {
                    remaining.push_back(std::move(line));
                    continue;
                }

                line.waitForOwner = false;
                PartyGatePolicy const policy = PartyGatePolicyForTrigger(line.request.trigger);
                auto const schedResult = CalculatePartyScheduledTime(
                    m_partyPacing, partyKey, policy, now, now, m_config->partyGateMaxFillerDelaySeconds,
                    line.request.exchangeId);
                line.due = schedResult.scheduledTime;
                if (line.due > now)
                {
                    remaining.push_back(std::move(line));
                    continue;
                }
            }

            if (line.due <= now)
                batch.push_back(std::move(line));
            else
                remaining.push_back(std::move(line));
        }

        m_scheduled = std::move(remaining);

        for (auto& line : batch)
        {
            // R3: Recheck active identity before each delivery
            if (line.request.exchangeId.IsValid() && !IsExchangeActive(line.request.exchangeId))
                continue;

            bool delivered = Deliver(line);
            if (delivered)
            {
                // R3 / R4: Record delivery for every actual delivered line
                RecordDeliveredLine(line, now, nowSec);

                if (line.request.directorLine)
                {
                    // Director lines are complete on their own: no follow-ups, bot answers or sentiment.
                    OnDirectorDelivered(line.request, line.text);
                    continue;
                }
                if (line.firstLine)
                {
                    if (line.request.languageActive && line.request.languageAccepted && (!line.request.languageClassify || line.request.languageDecision == 'E' || line.request.languageDecision == 'S')) {
                        PruneLanguageTurns();
                        auto& turn = m_languageTurns[line.request.languageKey];
                        if (line.request.id >= turn.sequence)
                            turn = {!line.request.languageClassify ? line.request.languagePrevious : (line.request.languageDecision == 'S' ? line.request.languageSecondary : ""), line.request.id, Clock::now(), line.request.actor.guid, line.request.speaker.guid, false};
                    }

                    if (line.request.barrensScene)
                    {
                        OnBarrensDelivered(line.request, line.text);
                    }
                    else
                    {
                        ApplyDeliveredSentiment(line.request);
                        AddHistory(line.request, line.text);
                        AddSnapshotHistory(line.request, line.request.currentSnapshot);
                    }
                    SpeakerSnapshot actorSpeaker;
                    actorSpeaker.guid = line.request.actor.guid;
                    actorSpeaker.name = line.request.actor.name;
                    actorSpeaker.race = line.request.actor.race;
                    actorSpeaker.className = line.request.actor.className;
                    actorSpeaker.gender = line.request.actor.gender;
                    actorSpeaker.faction = line.request.actor.faction;
                    actorSpeaker.guild = line.request.actor.guild;
                    actorSpeaker.groupStatus = line.request.actor.groupStatus;
                    actorSpeaker.level = line.request.actor.level;
                    actorSpeaker.groupId = line.request.speaker.groupId;
                    actorSpeaker.guildId = line.request.speaker.guildId;
                    actorSpeaker.isBot = true;
                    ActorSnapshot replyLocation = line.request.actor;
                    if (line.request.scope == ChatScope::Whisper)
                        replyLocation.guid = line.request.speaker.guid;
                    RecordSurroundingChat(line.request.scope, line.request.channelName,
                        replyLocation, actorSpeaker, line.text);
                    MaybeQueueFollowup(line.request, line.text);
                    if (line.text.find('?') != std::string::npos)
                        MaybeQueueBotQuestionAnswer(line.request, line.text);
                    if (line.request.bossLine)
                        NoteBossLineDelivered(line.request, line.text);

                    if (line.request.scope == ChatScope::Say)
                    {
                        uint64_t playerGuid = 0;
                        if (line.request.speaker.guid && !line.request.speaker.isBot)
                            playerGuid = line.request.speaker.guid;
                        else if (line.request.actor.anchorPlayerGuid)
                            playerGuid = line.request.actor.anchorPlayerGuid;

                        if (playerGuid)
                        {
                            RecordSayConversationTurn(playerGuid, line.request.actor.guid, line.request.actor.name,
                                                      line.request.actor.kind == ActorKind::Creature,
                                                      line.request.actor.mapId, line.request.actor.instanceId,
                                                      line.request.incomingMessage, line.text);

                            if (line.request.actor.kind == ActorKind::Creature)
                            {
                                Player* realPlayer = ObjectAccessor::FindPlayer(ObjectGuid(playerGuid));
                                if (IsOnlineRealPlayer(realPlayer))
                                {
                                    MaybeQueueNpcReplyObserverComment(realPlayer, line.request.actor,
                                        line.request.incomingMessage, line.text);
                                }
                            }
                        }
                    }
                    if (line.request.scope == ChatScope::Party || line.request.scope == ChatScope::Raid)
                    {
                        if (line.request.speaker.groupId)
                            m_partyLastSpeaker[line.request.speaker.groupId] =
                                std::make_pair(line.request.actor.guid, Clock::now());
                    }
                    if (line.request.actor.kind == ActorKind::PlayerBot && line.request.speaker.guid &&
                        !line.request.speaker.isBot)
                    {
                        Player* observer = ObjectAccessor::FindPlayer(ObjectGuid(line.request.speaker.guid));
                        if (IsOnlineRealPlayer(observer))
                        {
                            RecordAddonContact(observer->GetObjectGuid().GetRawValue(),
                                line.request.actor.guid, line.request.actor.name);
                            if (line.request.trigger == "targeted-bot-selected" || line.request.priority == RequestPriority::Direct)
                            {
                                MaybeQueueBotReplyObserverComment(observer, line.request.actor,
                                    line.request.scope, line.request.channelName,
                                    line.request.incomingMessage, line.text);
                            }
                        }
                    }
                }

                // R3: Run turn advancement only after all response lines are delivered (on line.lastLine)
                if (line.lastLine)
                {
                    if (line.request.proximityScene)
                        MaybeQueueProximityTurn(line.request, line.text);
                    if (line.request.groupConversation)
                        MaybeQueueGroupTurn(line.request, line.text);
                    if (line.request.generalConversation)
                        MaybeQueueGeneralTurn(line.request, line.text);
                    else if (!line.request.groupChatter &&
                        (line.request.scope == ChatScope::Party || line.request.scope == ChatScope::Raid) &&
                        line.request.actor.kind == ActorKind::PlayerBot && !line.request.speaker.isBot)
                        MaybeQueueGroupPlayerFollowup(line.request, line.text);
                }
            }
            else
            {
                if (line.request.exchangeId.IsValid())
                    TerminateExchange(line.request.exchangeId, "delivery_failed");
                else
                {
                    if (line.request.barrensScene)
                        OnBarrensDeliveryFailed(line.request);
                    if (line.request.generalConversation)
                        OnGeneralDeliveryFailed(line.request);
                    if (line.request.groupConversation)
                        OnGroupDeliveryFailed(line.request);
                    if (line.request.proximityScene)
                        OnProximityDeliveryFailed(line.request);
                }
            }

            if (!delivered && m_config->debug)
                sLog.outDebug("[AzerothVoices] Reply discarded because actor %s is unavailable.",
                    SanitizeLogText(line.request.actor.name).c_str());
            else if (delivered && m_config->debug)
                sLog.outDebug("[AzerothVoices] %s replied through %s.",
                    SanitizeLogText(line.request.actor.name).c_str(), ScopeName(line.request.scope).c_str());
        }
    }

    EffectsOffer Manager::DetermineEffectsOffer(ActorSnapshot const& actor, SpeakerSnapshot const& speaker,
                                                ChatScope scope, std::string const& trigger,
                                                bool isBoss, bool isProximity, bool hasValidatedBotParticipant) const
    {
        EffectsOffer offer;
        if (!m_config)
            return offer;

        if (actor.kind == ActorKind::PlayerBot)
        {
            if (scope == ChatScope::Say)
            {
                if (m_config->emotesGeneral)
                    offer.offerSpeaker = true;
                if (m_config->emotesGeneral && m_config->emotesListenerReactions &&
                    speaker.isBot && speaker.guid && speaker.guid != actor.guid)
                {
                    offer.offerListener = true;
                }
                if (m_config->emotesRoleplayText)
                    offer.offerRoleplay = true;
            }
            else if (scope == ChatScope::Yell || scope == ChatScope::Party)
            {
                if (m_config->emotesGeneral)
                    offer.offerSpeaker = true;
            }
        }
        else if (actor.kind == ActorKind::Creature)
        {
            if (scope == ChatScope::Say && !isBoss)
            {
                if (m_config->emotesGeneral)
                    offer.offerSpeaker = true;
                if (m_config->emotesGeneral && m_config->emotesListenerReactions)
                {
                    if (isProximity || trigger == "npc-random")
                    {
                        if (hasValidatedBotParticipant)
                            offer.offerListener = true;
                    }
                    else if (speaker.isBot && speaker.guid)
                    {
                        offer.offerListener = true;
                    }
                }
            }
        }
        return offer;
    }

    void Manager::NoteActorSpoke(uint64_t actorGuid, std::chrono::steady_clock::time_point now)
    {
        if (!actorGuid)
            return;
        auto& cd = m_actorEmoteCooldowns[actorGuid];
        cd.lastSpoke = now;
        ++cd.speechSequence;
    }

    bool Manager::ClaimLogicalPresentation(uint64_t requestId, std::chrono::steady_clock::time_point now)
    {
        if (requestId == 0)
            return true;
        auto it = m_claimedPresentations.find(requestId);
        if (it != m_claimedPresentations.end())
            return false;
        m_claimedPresentations[requestId] = now;
        return true;
    }

    bool Manager::CheckAudienceCanSeeActor(Unit const* actor, ChatScope scope, uint32_t subgroup) const
    {
        if (!actor || !actor->IsInWorld() || !m_config)
            return false;

        if (scope == ChatScope::Party)
        {
            Player const* bot = actor->ToPlayer();
            if (!bot)
                return false;
            Group const* group = bot->GetGroup();
            if (!group)
                return false;

            for (Group::MemberSlot const& slot : group->GetMemberSlots())
            {
                if (subgroup != 0 && slot.group != static_cast<uint8>(subgroup))
                    continue;
                Player* member = ObjectAccessor::FindPlayer(slot.guid);
                if (!member || !member->IsInWorld() || !member->IsAlive() || !IsOnlineRealPlayer(member))
                    continue;
                if (member->GetMapId() != bot->GetMapId() || CurrentInstanceId(member) != CurrentInstanceId(bot))
                    continue;
                if (bot->IsWithinDist(member, m_config->sayDistance, false) && bot->IsVisibleForOrDetect(member, member, true))
                    return true;
            }
            return false;
        }

        float const distance = (scope == ChatScope::Yell) ? m_config->yellDistance : m_config->sayDistance;
        HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
        for (auto const& entry : sObjectAccessor.GetPlayers())
        {
            Player* p = entry.second;
            if (!p || !p->IsInWorld() || !p->IsAlive() || !IsOnlineRealPlayer(p))
                continue;
            if (p->GetMapId() != actor->GetMapId() || CurrentInstanceId(p) != CurrentInstanceId(actor))
                continue;
            if (actor->IsWithinDist(p, distance, false) && actor->IsVisibleForOrDetect(p, p, true))
                return true;
        }
        return false;
    }

    bool Manager::IsUnitSafelyIdleForEmote(Unit const* unit) const
    {
        if (!unit || !unit->IsInWorld() || !unit->IsAlive())
            return false;
        if (unit->IsInCombat())
            return false;
        if (unit->IsNonMeleeSpellCasted(false))
            return false;
        if (unit->GetTransport())
            return false;
        if (unit->IsCharmed())
            return false;
        if (unit->HasUnitState(UNIT_STAT_MOVING | UNIT_STAT_STUNNED | UNIT_STAT_CONFUSED | UNIT_STAT_FLEEING))
            return false;
        if (!unit->IsStopped())
            return false;
        if (unit->movespline && !unit->movespline->Finalized())
            return false;
        if (Player const* p = unit->ToPlayer())
        {
            if (p->IsTaxiFlying())
                return false;
        }
        return true;
    }

    bool Manager::IsNpcSafelyIdleForFacing(Creature const* creature) const
    {
        if (!creature || !IsUnitSafelyIdleForEmote(creature))
            return false;
        if (!creature->GetMotionMaster() || creature->GetMotionMaster()->GetCurrentMovementGeneratorType() != IDLE_MOTION_TYPE)
            return false;
        return true;
    }

    void Manager::ExecuteDeliveredEffects(ScheduledLine const& line, Unit* actorUnit, Unit* directedTargetUnit,
                                         uint32_t subgroup, bool isProximityScene, bool isRandomNpc)
    {
        if (!m_config || !actorUnit)
            return;

        auto const now = Clock::now();
        uint64_t const actorGuid = actorUnit->GetObjectGuid().GetRawValue();
        NoteActorSpoke(actorGuid, now);

        if (!ClaimLogicalPresentation(line.request.id, now))
            return;

        ChatRequest const& request = line.request;
        bool const isBot = (request.actor.kind == ActorKind::PlayerBot);
        Player* bot = isBot ? actorUnit->ToPlayer() : nullptr;
        Creature* creature = !isBot ? actorUnit->ToCreature() : nullptr;

        bool const audienceVisible = CheckAudienceCanSeeActor(actorUnit, request.scope, subgroup);
        bool const actorSafe = IsUnitSafelyIdleForEmote(actorUnit);

        bool talkPlayed = false;

        // 1. Automatic Talk
        bool const talkConfigured = isBot ? m_config->emotesBotTalk : m_config->emotesNpcTalk;
        bool const routeEligibleForTalk = isBot
            ? (request.scope == ChatScope::Say || request.scope == ChatScope::Yell || request.scope == ChatScope::Party)
            : (request.scope == ChatScope::Say || request.scope == ChatScope::Yell);

        if (talkConfigured && routeEligibleForTalk && actorSafe && audienceVisible)
        {
            auto& cd = m_actorEmoteCooldowns[actorGuid];
            bool chancePassed = isBot ? true : (urand(1, 100) <= m_config->emotesNpcTalkChance);
            if (chancePassed && now >= cd.talkUntil)
            {
                uint32 emoteToPlay = static_cast<uint32>(EmoteGesture::Talk);
                if (!isBot)
                {
                    std::string const& trimmed = line.text;
                    if (!trimmed.empty())
                    {
                        char lastChar = trimmed.back();
                        if (lastChar == ' ' && trimmed.size() > 1)
                            lastChar = trimmed[trimmed.size() - 2];
                        if (lastChar == '?')
                            emoteToPlay = static_cast<uint32>(EmoteGesture::Question);
                        else if (lastChar == '!' && request.scope == ChatScope::Yell)
                            emoteToPlay = static_cast<uint32>(EmoteGesture::Exclamation);
                    }
                }
                actorUnit->HandleEmoteCommand(emoteToPlay);
                cd.talkUntil = now + std::chrono::seconds(2);
                talkPlayed = true;
            }
        }

        // 2. Semantic Speaker Gesture
        bool const semanticConfigured = m_config->emotesGeneral;
        bool const routeEligibleForSemantic = isBot
            ? (request.scope == ChatScope::Say || request.scope == ChatScope::Yell || request.scope == ChatScope::Party)
            : (request.scope == ChatScope::Say && !request.bossLine);

        if (semanticConfigured && routeEligibleForSemantic &&
            request.parsedEffects.hasSpeaker && request.parsedEffects.speaker != EmoteGesture::None &&
            actorSafe && audienceVisible)
        {
            auto& cd = m_actorEmoteCooldowns[actorGuid];
            if (now >= cd.speakerSemanticUntil)
            {
                if (talkPlayed)
                {
                    if (m_deferredVisualJobs.size() < 128)
                    {
                        DeferredVisualJob job;
                        job.epoch = m_epoch;
                        job.requestId = request.id;
                        job.kind = VisualJobKind::SpeakerSemanticAfterTalk;
                        job.targetUnitGuid = actorGuid;
                        job.targetIsBot = isBot;
                        job.actorGuid = actorGuid;
                        job.mapId = actorUnit->GetMapId();
                        job.instanceId = CurrentInstanceId(actorUnit);
                        job.scope = request.scope;
                        job.subgroup = subgroup;
                        job.gesture = request.parsedEffects.speaker;
                        job.speechSequence = cd.speechSequence;
                        job.due = now + std::chrono::milliseconds(750);
                        job.deadline = job.due + std::chrono::milliseconds(750);
                        m_deferredVisualJobs.push_back(job);
                    }
                }
                else
                {
                    actorUnit->HandleEmoteCommand(static_cast<uint32>(request.parsedEffects.speaker));
                    cd.speakerSemanticUntil = now + std::chrono::seconds(5);
                }
            }
        }

        // 3. Roleplay Text (Bot Say only)
        if (isBot && bot && request.scope == ChatScope::Say && m_config->emotesRoleplayText &&
            request.parsedEffects.hasRoleplay && !request.parsedEffects.roleplay.empty())
        {
            if (bot->GetSession() && !bot->GetSession()->IsFingerprintBanned())
            {
                float const emoteRange = sWorld.getConfig(CONFIG_FLOAT_LISTEN_RANGE_TEXTEMOTE);
                bool const allowTwoSide = sWorld.getConfig(CONFIG_BOOL_ALLOW_TWO_SIDE_INTERACTION_CHAT);
                bool hasRecipient = false;

                HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
                for (auto const& entry : sObjectAccessor.GetPlayers())
                {
                    Player* p = entry.second;
                    if (!p || !p->IsInWorld() || !p->IsAlive() || !IsOnlineRealPlayer(p))
                        continue;
                    if (p->GetMapId() != bot->GetMapId() || CurrentInstanceId(p) != CurrentInstanceId(bot))
                        continue;
                    if (!allowTwoSide && p->GetTeam() != bot->GetTeam())
                        continue;
                    if (bot->IsWithinDist(p, emoteRange, false) && bot->IsVisibleForOrDetect(p, p, true))
                    {
                        hasRecipient = true;
                        break;
                    }
                }

                if (hasRecipient)
                {
                    auto& cd = m_actorEmoteCooldowns[actorGuid];
                    if (now >= cd.roleplayUntil)
                    {
                        bot->TextEmote(request.parsedEffects.roleplay);
                        cd.roleplayUntil = now + std::chrono::seconds(10);
                    }
                }
            }
        }

        // 4. Conversation Facing (Speaking NPC on directed MonsterSay)
        if (!isBot && creature && request.scope == ChatScope::Say && !request.bossLine &&
            m_config->emotesNpcTalk && m_config->emotesNpcFaceTarget)
        {
            bool allowFacing = true;
            if (isRandomNpc)
                allowFacing = false;
            if (isProximityScene && request.sceneLineIndex == 0)
                allowFacing = false;

            if (allowFacing && directedTargetUnit && directedTargetUnit != creature &&
                directedTargetUnit->IsInWorld() && directedTargetUnit->IsAlive() &&
                directedTargetUnit->GetMapId() == creature->GetMapId() &&
                CurrentInstanceId(directedTargetUnit) == CurrentInstanceId(creature) &&
                creature->IsWithinDist(directedTargetUnit, m_config->sayDistance, false) &&
                creature->IsWithinLOSInMap(directedTargetUnit) &&
                creature->IsVisibleForOrDetect(directedTargetUnit, directedTargetUnit, true) &&
                IsNpcSafelyIdleForFacing(creature))
            {
                float const targetAngle = creature->GetAngle(directedTargetUnit);
                float const currentAngle = creature->GetOrientation();

                if (!AnglesWithinTolerance(currentAngle, targetAngle, 0.05f))
                {
                    uint64_t const guid = creature->GetObjectGuid().GetRawValue();
                    auto it = m_facingLeases.find(guid);
                    if (it != m_facingLeases.end() || m_facingLeases.size() < 64)
                    {
                        float originalAngle = currentAngle;
                        uint32_t gen = 1;
                        if (it != m_facingLeases.end())
                        {
                            originalAngle = it->second.originalAngle;
                            gen = it->second.generation + 1;
                        }
                        creature->SetFacingTo(targetAngle);

                        FacingLease lease;
                        lease.creatureGuid = guid;
                        lease.mapId = creature->GetMapId();
                        lease.instanceId = CurrentInstanceId(creature);
                        lease.originalAngle = originalAngle;
                        lease.appliedAngle = targetAngle;
                        lease.posX = creature->GetPositionX();
                        lease.posY = creature->GetPositionY();
                        lease.posZ = creature->GetPositionZ();
                        lease.generation = gen;
                        lease.deadline = now + std::chrono::milliseconds(std::max(1000u, m_config->emotesNpcFaceDurationSeconds * 1000u));
                        m_facingLeases[guid] = lease;
                    }
                }
            }
        }

        // 5. Listener Reactions
        if (m_config->emotesGeneral && m_config->emotesListenerReactions &&
            request.parsedEffects.hasListener && request.parsedEffects.listener != EmoteGesture::None)
        {
            Player* listenerBot = nullptr;
            if (isBot && request.scope == ChatScope::Say)
            {
                if (request.speaker.isBot && request.speaker.guid && request.speaker.guid != actorGuid)
                {
                    Player* p = ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid));
                    if (p && !IsOnlineRealPlayer(p) && Script_IsAIControlled(p))
                        listenerBot = p;
                }
            }
            else if (!isBot && request.scope == ChatScope::Say && !request.bossLine)
            {
                if (isProximityScene)
                {
                    if (request.speaker.isBot && request.speaker.guid)
                    {
                        Player* p = ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid));
                        if (p && Script_IsAIControlled(p))
                            listenerBot = p;
                    }
                }
                else if (!isRandomNpc && request.speaker.isBot && request.speaker.guid)
                {
                    Player* p = ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid));
                    if (p && Script_IsAIControlled(p))
                        listenerBot = p;
                }
            }

            if (listenerBot && listenerBot->IsInWorld() && listenerBot->IsAlive() &&
                listenerBot->GetMapId() == actorUnit->GetMapId() &&
                CurrentInstanceId(listenerBot) == CurrentInstanceId(actorUnit) &&
                actorUnit->IsWithinDist(listenerBot, m_config->sayDistance, false) &&
                actorUnit->IsWithinLOSInMap(listenerBot) && listenerBot->IsWithinLOSInMap(actorUnit) &&
                actorUnit->IsVisibleForOrDetect(listenerBot, listenerBot, true) &&
                listenerBot->IsVisibleForOrDetect(actorUnit, actorUnit, true) &&
                HasNearbyRealPlayer(listenerBot, m_config->sayDistance) &&
                IsUnitSafelyIdleForEmote(listenerBot))
            {
                uint64_t const listenerGuid = listenerBot->GetObjectGuid().GetRawValue();
                auto& cd = m_actorEmoteCooldowns[listenerGuid];
                if (now >= cd.listenerUntil && m_deferredVisualJobs.size() < 128)
                {
                    DeferredVisualJob job;
                    job.epoch = m_epoch;
                    job.requestId = request.id;
                    job.kind = VisualJobKind::ListenerReaction;
                    job.targetUnitGuid = listenerGuid;
                    job.targetIsBot = true;
                    job.actorGuid = actorGuid;
                    job.mapId = listenerBot->GetMapId();
                    job.instanceId = CurrentInstanceId(listenerBot);
                    job.scope = request.scope;
                    job.subgroup = subgroup;
                    job.gesture = request.parsedEffects.listener;
                    job.speechSequence = cd.speechSequence;
                    job.due = now + std::chrono::milliseconds(750);
                    job.deadline = job.due + std::chrono::milliseconds(750);
                    m_deferredVisualJobs.push_back(job);
                }
            }
        }
    }

    void Manager::UpdateEmotesAndFacing()
    {
        auto const now = Clock::now();

        // 1. Expire and safely restore facing leases
        for (auto it = m_facingLeases.begin(); it != m_facingLeases.end(); )
        {
            FacingLease const& lease = it->second;
            if (now >= lease.deadline)
            {
                Creature* c = nullptr;
                Map* map = sMapMgr.FindMap(lease.mapId, lease.instanceId);
                if (map)
                    c = map->GetCreature(ObjectGuid(lease.creatureGuid));

                if (c && c->IsInWorld() && c->IsAlive() && !c->IsInCombat() &&
                    IsNpcSafelyIdleForFacing(c))
                {
                    float const dx = c->GetPositionX() - lease.posX;
                    float const dy = c->GetPositionY() - lease.posY;
                    float const dz = c->GetPositionZ() - lease.posZ;
                    bool const posMatches = (dx * dx + dy * dy + dz * dz) <= 0.04f;

                    bool const oriMatches = AnglesWithinTolerance(c->GetOrientation(), lease.appliedAngle, 0.1f);

                    if (posMatches && oriMatches)
                    {
                        c->SetFacingTo(lease.originalAngle);
                    }
                }
                it = m_facingLeases.erase(it);
            }
            else
                ++it;
        }

        // 2. Process due deferred visual jobs (up to 32 per tick)
        size_t jobsProcessed = 0;
        std::deque<DeferredVisualJob> remainingJobs;

        while (!m_deferredVisualJobs.empty() && jobsProcessed < 32)
        {
            DeferredVisualJob job = m_deferredVisualJobs.front();
            m_deferredVisualJobs.pop_front();
            ++jobsProcessed;

            if (job.epoch != m_epoch || now > job.deadline)
                continue;

            if (now < job.due)
            {
                remainingJobs.push_back(job);
                continue;
            }

            if (job.kind == VisualJobKind::SpeakerSemanticAfterTalk)
            {
                Unit* actor = nullptr;
                if (job.targetIsBot)
                    actor = ObjectAccessor::FindPlayer(ObjectGuid(job.targetUnitGuid));
                else
                {
                    Map* map = sMapMgr.FindMap(job.mapId, job.instanceId);
                    if (map)
                        actor = map->GetCreature(ObjectGuid(job.targetUnitGuid));
                }

                if (actor && actor->IsInWorld() && actor->IsAlive() &&
                    actor->GetMapId() == job.mapId && CurrentInstanceId(actor) == job.instanceId &&
                    IsUnitSafelyIdleForEmote(actor) &&
                    CheckAudienceCanSeeActor(actor, job.scope, job.subgroup))
                {
                    auto& cd = m_actorEmoteCooldowns[job.targetUnitGuid];
                    if (cd.speechSequence == job.speechSequence && now >= cd.speakerSemanticUntil)
                    {
                        actor->HandleEmoteCommand(static_cast<uint32>(job.gesture));
                        cd.speakerSemanticUntil = now + std::chrono::seconds(5);
                    }
                }
            }
            else if (job.kind == VisualJobKind::ListenerReaction)
            {
                Player* listener = ObjectAccessor::FindPlayer(ObjectGuid(job.targetUnitGuid));
                if (listener && listener->IsInWorld() && listener->IsAlive() &&
                    Script_IsAIControlled(listener) &&
                    listener->GetMapId() == job.mapId && CurrentInstanceId(listener) == job.instanceId &&
                    IsUnitSafelyIdleForEmote(listener) &&
                    HasNearbyRealPlayer(listener, m_config->sayDistance))
                {
                    auto& cd = m_actorEmoteCooldowns[job.targetUnitGuid];
                    if (cd.speechSequence == job.speechSequence && now >= cd.listenerUntil)
                    {
                        listener->HandleEmoteCommand(static_cast<uint32>(job.gesture));
                        cd.listenerUntil = now + std::chrono::seconds(8);
                    }
                }
            }
        }

        while (!m_deferredVisualJobs.empty())
        {
            remainingJobs.push_back(m_deferredVisualJobs.front());
            m_deferredVisualJobs.pop_front();
        }
        m_deferredVisualJobs = std::move(remainingJobs);
    }

    void Manager::PruneEmotesAndFacing()
    {
        auto const now = Clock::now();
        for (auto it = m_claimedPresentations.begin(); it != m_claimedPresentations.end(); )
        {
            if (now - it->second > std::chrono::seconds(120))
                it = m_claimedPresentations.erase(it);
            else
                ++it;
        }

        if (m_actorEmoteCooldowns.size() > 1024)
        {
            for (auto it = m_actorEmoteCooldowns.begin(); it != m_actorEmoteCooldowns.end(); )
            {
                if (it->second.talkUntil < now && it->second.speakerSemanticUntil < now &&
                    it->second.listenerUntil < now && it->second.roleplayUntil < now)
                {
                    it = m_actorEmoteCooldowns.erase(it);
                }
                else
                    ++it;
            }
        }
    }

    void Manager::UpdateThreadsAndGossip()
    {
        if (!m_config)
            return;

        auto const now = Clock::now();
        if (m_lastThreadPrune.time_since_epoch().count() == 0 ||
            now - m_lastThreadPrune >= std::chrono::seconds(30))
        {
            m_lastThreadPrune = now;
            m_threads.PruneIdleThreads(now, m_config->threadsIdleTtlSeconds);
            auto const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                now.time_since_epoch()).count());
            m_gossip.Prune(nowSec, 3600);
        }
    }

    void Manager::RecordBarrensSceneComplete(std::string const& topic, std::string const& speaker,
                                            std::string const& snippet, uint32_t zoneId, uint32_t mapId)
    {
        if (!m_config || !m_config->gossipRelayEnable)
            return;

        auto const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
            Clock::now().time_since_epoch()).count());

        GossipItem item;
        item.channel = "world";
        item.topic = topic;
        item.speaker = speaker;
        item.snippet = snippet;
        item.zoneId = zoneId;
        item.mapId = mapId;
        item.faction = 2; // neutral/any
        item.timestamp = nowSec;

        m_gossip.RecordGossip(std::move(item));
    }

    void Manager::HandlePlayerTextEmote(Player* player, uint32_t textEmote, uint32_t /*emoteNum*/, ObjectGuid guid)
    {
        if (!m_started || m_stopping || !m_config || !m_config->emotesInteractiveEnable)
            return;

        if (!player || !player->IsInWorld() || Script_IsAIControlled(player))
            return;

        if (IsIgnoredSocialEmote(textEmote))
            return;

        auto const now = Clock::now();
        uint64_t const playerGuid = player->GetObjectGuid().GetRawValue();

        // Target resolution: packet guid first, fallback to player's active target
        ObjectGuid targetGuid = guid;
        if (targetGuid.IsEmpty())
            targetGuid = player->GetSelectionGuid();

        // 1. Direct Target PlayerBot Mirroring
        if (!targetGuid.IsEmpty() && targetGuid.IsPlayer())
        {
            Player* targetBot = ObjectAccessor::FindPlayer(targetGuid);
            if (targetBot && targetBot->IsInWorld() && Script_IsAIControlled(targetBot) &&
                targetBot->IsAlive() && !targetBot->IsInCombat() &&
                targetBot->GetMap() == player->GetMap() &&
                player->IsWithinDistInMap(targetBot, 30.0f))
            {
                uint32_t mirrorEmote = 0;
                if (HasMirrorEmote(textEmote, mirrorEmote))
                {
                    uint64_t const botGuid = targetBot->GetObjectGuid().GetRawValue();
                    auto itCd = m_interactiveEmoteCooldowns.find(botGuid);
                    if (itCd == m_interactiveEmoteCooldowns.end() || now >= itCd->second)
                    {
                        if (urand(1, 100) <= m_config->emotesInteractiveBotMirrorChance)
                        {
                            m_interactiveEmoteCooldowns[botGuid] = now + std::chrono::seconds(m_config->emotesInteractiveBotMirrorCooldown);

                            DeferredInteractiveEmote job;
                            job.actorGuid = botGuid;
                            job.targetGuid = playerGuid;
                            job.textEmoteId = mirrorEmote;
                            job.mapId = targetBot->GetMapId();
                            job.instanceId = targetBot->GetInstanceId();
                            job.faceTarget = true;
                            job.isCreature = false;
                            job.dueAt = now + std::chrono::milliseconds(urand(800, 2500));
                            m_deferredInteractiveEmotes.push_back(job);
                        }
                    }
                }
            }
        }
        // 2. Direct Target Town NPC Mirroring
        else if (!targetGuid.IsEmpty() && targetGuid.IsCreature() && m_config->emotesInteractiveNpcMirror)
        {
            Creature* npc = player->GetMap()->GetCreature(targetGuid);
            if (npc && npc->IsAlive() && !npc->IsInCombat() &&
                !npc->IsHostileTo(player) && npc->GetCreatureInfo()->rank < 3)
            {
                uint32_t const entry = npc->GetEntry();
                // Exclude creatures with core scripted ReceiveEmote handlers
                if (entry != 620 && entry != 25305 && entry != 33211 && entry != 33224 && entry != 6626 && entry != 7233 && entry != 3401)
                {
                    uint32_t mirrorEmote = 0;
                    if (HasMirrorEmote(textEmote, mirrorEmote))
                    {
                        uint64_t const npcGuid = npc->GetObjectGuid().GetRawValue();
                        auto itCd = m_interactiveEmoteCooldowns.find(npcGuid);
                        if (itCd == m_interactiveEmoteCooldowns.end() || now >= itCd->second)
                        {
                            m_interactiveEmoteCooldowns[npcGuid] = now + std::chrono::seconds(m_config->emotesInteractiveNpcMirrorCooldown);

                            DeferredInteractiveEmote job;
                            job.actorGuid = npcGuid;
                            job.targetGuid = playerGuid;
                            job.textEmoteId = mirrorEmote;
                            job.mapId = npc->GetMapId();
                            job.instanceId = npc->GetInstanceId();
                            job.faceTarget = true;
                            job.isCreature = true;
                            job.dueAt = now + std::chrono::milliseconds(urand(800, 2500));
                            m_deferredInteractiveEmotes.push_back(job);
                        }
                    }
                }
            }
        }

        // 3. Contagious Mood Spread (0 Tokens)
        if (IsContagiousEmote(textEmote))
        {
            Group* group = player->GetGroup();
            if (group)
            {
                for (GroupReference* itr = group->GetFirstMember(); itr; itr = itr->next())
                {
                    Player* member = itr->getSource();
                    if (member && member != player && member->IsInWorld() && Script_IsAIControlled(member) &&
                        member->IsAlive() && !member->IsInCombat() && member->GetMap() == player->GetMap() &&
                        player->IsWithinDistInMap(member, 30.0f))
                    {
                        uint64_t const memberGuid = member->GetObjectGuid().GetRawValue();
                        if (!targetGuid.IsEmpty() && targetGuid.GetRawValue() == memberGuid)
                            continue; // Already processed as direct target

                        auto itCd = m_interactiveEmoteCooldowns.find(memberGuid);
                        if (itCd == m_interactiveEmoteCooldowns.end() || now >= itCd->second)
                        {
                            if (urand(1, 100) <= m_config->emotesInteractiveMoodSpreadChance)
                            {
                                m_interactiveEmoteCooldowns[memberGuid] = now + std::chrono::seconds(m_config->emotesInteractiveBotMirrorCooldown);

                                DeferredInteractiveEmote job;
                                job.actorGuid = memberGuid;
                                job.targetGuid = playerGuid;
                                job.textEmoteId = textEmote; // Contagious: join in the same emote
                                job.mapId = member->GetMapId();
                                job.instanceId = member->GetInstanceId();
                                job.faceTarget = false; // Join the dance/cheer naturally
                                job.isCreature = false;
                                job.dueAt = now + std::chrono::milliseconds(urand(500, 2000));
                                m_deferredInteractiveEmotes.push_back(job);
                            }
                        }
                    }
                }
            }
        }
    }

    void Manager::HandleDuelSpectator(Player* player1, Player* player2, uint8_t moment, Player* winner)
    {
        if (!m_started || m_stopping || !m_config || !m_config->emotesInteractiveEnable || !m_config->emotesInteractivePvPSpectator)
            return;

        if (!player1 || !player2 || !player1->IsInWorld() || !player2->IsInWorld())
            return;

        auto const now = Clock::now();
        Player* anchor = winner ? winner : player1;
        Map* map = anchor->GetMap();
        if (!map)
            return;

        std::vector<Player*> spectators;
        for (Map::PlayerList::const_iterator itr = map->GetPlayers().begin(); itr != map->GetPlayers().end(); ++itr)
        {
            Player* bot = itr->getSource();
            if (bot && bot != player1 && bot != player2 && bot->IsInWorld() && Script_IsAIControlled(bot) &&
                bot->IsAlive() && !bot->IsInCombat() && anchor->IsWithinDistInMap(bot, 25.0f))
            {
                spectators.push_back(bot);
                if (spectators.size() >= 4)
                    break;
            }
        }

        if (spectators.empty())
            return;

        for (Player* bot : spectators)
        {
            uint64_t const botGuid = bot->GetObjectGuid().GetRawValue();
            auto itCd = m_interactiveEmoteCooldowns.find(botGuid);
            if (itCd != m_interactiveEmoteCooldowns.end() && now < itCd->second)
                continue;

            bool const sideWon = (winner && bot->GetTeam() == winner->GetTeam());
            std::vector<uint32_t> const pool = GetSpectatorDuelEmotes(moment, sideWon);
            if (pool.empty())
                continue;

            uint32_t const chosenEmote = pool[urand(0, pool.size() - 1)];
            m_interactiveEmoteCooldowns[botGuid] = now + std::chrono::seconds(10);

            DeferredInteractiveEmote job;
            job.actorGuid = botGuid;
            job.targetGuid = anchor->GetObjectGuid().GetRawValue();
            job.textEmoteId = chosenEmote;
            job.mapId = bot->GetMapId();
            job.instanceId = bot->GetInstanceId();
            job.faceTarget = true;
            job.isCreature = false;
            job.dueAt = now + std::chrono::milliseconds(urand(500, 2200));
            m_deferredInteractiveEmotes.push_back(job);
        }
    }

    void Manager::UpdateInteractiveEmotes()
    {
        if (m_deferredInteractiveEmotes.empty())
            return;

        auto const now = Clock::now();
        std::deque<DeferredInteractiveEmote> remaining;

        while (!m_deferredInteractiveEmotes.empty())
        {
            DeferredInteractiveEmote job = m_deferredInteractiveEmotes.front();
            m_deferredInteractiveEmotes.pop_front();

            if (now < job.dueAt)
            {
                remaining.push_back(job);
                continue;
            }

            Map* map = sMapMgr.FindMap(job.mapId, job.instanceId);
            if (!map)
                continue;

            Unit* actor = nullptr;
            Unit* target = nullptr;

            if (job.isCreature)
                actor = map->GetCreature(ObjectGuid(job.actorGuid));
            else
                actor = map->GetPlayer(ObjectGuid(job.actorGuid));

            if (!actor || !actor->IsInWorld() || !actor->IsAlive() || actor->IsInCombat())
                continue;

            if (job.targetGuid)
                target = map->GetUnit(ObjectGuid(job.targetGuid));

            // Facing turn
            if (job.faceTarget && target && actor->IsWithinDistInMap(target, 40.0f))
            {
                if (job.isCreature)
                {
                    Creature* creature = static_cast<Creature*>(actor);
                    if (IsNpcSafelyIdleForFacing(creature))
                    {
                        float targetAngle = creature->GetAngle(target);
                        if (!AnglesWithinTolerance(creature->GetOrientation(), targetAngle))
                        {
                            FacingLease lease;
                            lease.creatureGuid = job.actorGuid;
                            lease.mapId = job.mapId;
                            lease.instanceId = job.instanceId;
                            lease.originalAngle = creature->GetOrientation();
                            lease.appliedAngle = targetAngle;
                            lease.posX = creature->GetPositionX();
                            lease.posY = creature->GetPositionY();
                            lease.posZ = creature->GetPositionZ();
                            lease.generation = 1;
                            lease.deadline = now + std::chrono::milliseconds(std::max(1000u, m_config->emotesNpcFaceDurationSeconds * 1000u));

                            creature->SetFacingTo(targetAngle);
                            m_facingLeases[job.actorGuid] = lease;
                        }
                    }
                }
                else
                {
                    Player* bot = static_cast<Player*>(actor);
                    if (IsUnitSafelyIdleForEmote(bot))
                        bot->SetFacingToObject(target);
                }
            }

            // Play physical animation
            EmotesTextEntry const* em = sEmotesTextStore.LookupEntry(job.textEmoteId);
            if (em && em->textid)
            {
                actor->HandleEmote(em->textid);
            }

            // Broadcast text emote packet
            char const* targetName = target ? target->GetName() : nullptr;
            uint32_t const namlen = (targetName ? strlen(targetName) : 0) + 1;

            WorldPacket data(SMSG_TEXT_EMOTE, 20 + namlen);
            data << ObjectGuid(actor->GetObjectGuid());
            data << uint32_t(job.textEmoteId);
            data << uint32_t(0); // emoteNum
            data << uint32_t(namlen);
            if (namlen > 1)
                data.append(targetName, namlen);
            else
                data << uint8_t(0x00);
            actor->SendMessageToSet(&data, true);
        }

        m_deferredInteractiveEmotes = std::move(remaining);

        // Prune stale interactive cooldowns
        if (m_interactiveEmoteCooldowns.size() > 512)
        {
            for (auto it = m_interactiveEmoteCooldowns.begin(); it != m_interactiveEmoteCooldowns.end(); )
            {
                if (now >= it->second)
                    it = m_interactiveEmoteCooldowns.erase(it);
                else
                    ++it;
            }
        }
    }

    void Manager::ClearInteractiveEmotes()
    {
        m_deferredInteractiveEmotes.clear();
        m_interactiveEmoteCooldowns.clear();
    }

    bool Manager::Deliver(ScheduledLine const& line)
    {
        ChatRequest const& request = line.request;
        if (request.languageActive && (!m_config || !m_config->languageEnabled || request.languageEpoch != m_epoch))
            return false;

        if (!m_started || m_stopping || !m_config || Clock::now() > request.expires)
            return false;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            auto latest = m_latestRequestByActor.find(request.actor.guid);
            if (latest != m_latestRequestByActor.end() && latest->second != request.id)
                return false;
        }

        if (request.scope == ChatScope::Say && request.speaker.guid)
        {
            ObjectGuid const previousGuid(request.speaker.guid);
            bool const npcPair = request.actor.kind == ActorKind::Creature ||
                previousGuid.IsCreature();
            if (npcPair)
            {
                WorldObject* currentActor = nullptr;
                if (request.actor.kind == ActorKind::PlayerBot)
                    currentActor = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.guid));
                else
                {
                    Player* lookupAnchor = ObjectAccessor::FindPlayer(
                        ObjectGuid(request.actor.anchorPlayerGuid));
                    if (lookupAnchor && lookupAnchor->IsInWorld() &&
                        lookupAnchor->GetMapId() == request.actor.mapId)
                    {
                        currentActor = GetCreatureFromAnchor(*lookupAnchor,
                            ObjectGuid(request.actor.guid));
                    }
                }

                WorldObject* previousActor = nullptr;
                if (previousGuid.IsPlayer())
                    previousActor = ObjectAccessor::FindPlayer(previousGuid);
                else if (previousGuid.IsCreature() && currentActor)
                    previousActor = GetCreatureFromAnchor(*currentActor, previousGuid);

                if (!currentActor || !previousActor || !currentActor->IsInWorld() ||
                    !previousActor->IsInWorld() ||
                    currentActor->GetMapId() != previousActor->GetMapId() ||
                    !currentActor->IsWithinDist(previousActor, m_config->npcDistance, false))
                    return false;

                bool sharedHumanObserver = false;
                HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
                for (auto const& entry : sObjectAccessor.GetPlayers())
                {
                    Player* player = entry.second;
                    if (!IsOnlineRealPlayer(player) ||
                        player->GetMapId() != currentActor->GetMapId())
                        continue;
                    if (currentActor->IsWithinDist(player, m_config->sayDistance, false) &&
                        previousActor->IsWithinDist(player, m_config->sayDistance, false))
                    {
                        sharedHumanObserver = true;
                        break;
                    }
                }
                if (!sharedHumanObserver)
                    return false;
            }
        }

        std::string const text = StripSpeakerPrefix(line.text, request.actor.name);
        if (text.empty())
            return false;

        if (request.actor.kind == ActorKind::PlayerBot)
        {
            Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.guid));
            if (!bot || !bot->IsInWorld() || !bot->IsAlive() ||
                !Script_IsAIControlled(bot) || bot->GetName() != request.actor.name ||
                (m_config->disableRepliesInCombat && bot->IsInCombat() &&
                 !request.groupChatter))
                return false;

            // Idle bots carry the AFK flag, and the client tags every line they say <AFK>; whoever types is at the keyboard.
            if (bot->IsAFK())
                bot->ToggleAFK();

            if (request.scope == ChatScope::Say || request.scope == ChatScope::Yell)
            {
                float const observerDistance = request.scope == ChatScope::Yell
                    ? m_config->yellDistance : m_config->sayDistance;
                if (!HasNearbyRealPlayer(bot, observerDistance))
                    return false;
            }

            switch (request.scope)
            {
                case ChatScope::Say:
                    bot->Say(text, LANG_UNIVERSAL);
                    {
                        Player* receiver = request.speaker.guid ? ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid)) : nullptr;
                        ExecuteDeliveredEffects(line, bot, receiver && receiver->IsInWorld() ? receiver : nullptr, 0, false, false);
                    }
                    return true;
                case ChatScope::Yell:
                    bot->Yell(text, LANG_UNIVERSAL);
                    ExecuteDeliveredEffects(line, bot, nullptr, 0, false, false);
                    return true;
                case ChatScope::Whisper:
                {
                    Player* receiver = ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid));
                    if (!IsOnlineRealPlayer(receiver))
                        return false;
                    BotWhisperPlayer(bot, receiver, text);
                    NoteActorSpoke(request.actor.guid, Clock::now());
                    return true;
                }
                case ChatScope::Party:
                case ChatScope::Raid:
                {
                    Group* group = bot->GetGroup();
                    if (!group || (request.groupId != 0 && group->GetId() != request.groupId) ||
                        !HasRealPlayerAudience(bot, request.scope, "", 0.0f))
                        return false;
                    if (request.scope == ChatScope::Party && request.groupSubgroup != 0)
                    {
                        if (group->GetMemberGroup(bot->GetObjectGuid()) != static_cast<int8>(request.groupSubgroup))
                            return false;
                    }
                    WorldPacket packet;
                    ChatMsg type = request.scope == ChatScope::Raid ? CHAT_MSG_RAID : CHAT_MSG_PARTY;
                    ChatHandler::BuildChatPacket(packet, type, text, LANG_UNIVERSAL,
                        bot->GetChatTag(), bot->GetObjectGuid(), bot->GetName());
                    int subgroup = request.scope == ChatScope::Party
                        ? group->GetMemberGroup(bot->GetObjectGuid()) : -1;
                    group->BroadcastPacket(&packet, false, subgroup);
                    if (request.scope == ChatScope::Party)
                    {
                        uint32_t const actualSubgroup = (subgroup >= 0) ? static_cast<uint32_t>(subgroup) : 0;
                        ExecuteDeliveredEffects(line, bot, nullptr, actualSubgroup, false, false);
                    }
                    else
                    {
                        NoteActorSpoke(request.actor.guid, Clock::now());
                    }
                    return true;
                }
                case ChatScope::Guild:
                case ChatScope::Officer:
                {
                    if (request.guildId != 0 && bot->GetGuildId() != request.guildId)
                        return false;
                    Guild* guild = sGuildMgr.GetGuildById(bot->GetGuildId());
                    if (!guild || !bot->GetSession() ||
                        !HasRealPlayerAudience(bot, request.scope, "", 0.0f))
                        return false;
                    if (request.scope == ChatScope::Officer)
                    {
                        if (!guild->HasRankRight(bot->GetRank(), GR_RIGHT_OFFCHATSPEAK))
                            return false;
                        guild->BroadcastToOfficers(bot->GetSession(), text, LANG_UNIVERSAL);
                    }
                    else
                        guild->BroadcastToGuild(bot->GetSession(), text, LANG_UNIVERSAL);
                    NoteActorSpoke(request.actor.guid, Clock::now());
                    return true;
                }
                case ChatScope::Channel:
                case ChatScope::World:
                {
                    std::string channelName = request.channelName.empty()
                        ? m_config->worldChannelName : request.channelName;
                    if (!HasRealPlayerAudience(bot, request.scope, channelName, 0.0f))
                        return false;
                    ChannelMgr* manager = channelMgr(bot->GetTeam());
                    Channel* channel = manager ? manager->GetOrCreateChannel(channelName) : nullptr;
                    if (!channel)
                        return false;
                    channel->AsyncSay(bot->GetObjectGuid(), text.c_str(), LANG_UNIVERSAL, true);
                    NoteActorSpoke(request.actor.guid, Clock::now());
                    return true;
                }
            }
        }

        if (request.scope != ChatScope::Say)
            return false;
        Player* anchor = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.anchorPlayerGuid));
        if (!anchor || !anchor->IsInWorld() || anchor->GetMapId() != request.actor.mapId ||
            CurrentInstanceId(anchor) != request.actor.instanceId)
            return false;
        Creature* creature = GetCreatureFromAnchor(*anchor, ObjectGuid(request.actor.guid));
        if (!creature || creature->GetName() != request.actor.name ||
            CurrentInstanceId(creature) != request.actor.instanceId)
            return false;

        if (request.bossLine)
        {
            // Boss lines are revalidated immediately before delivery: the boss
            // must still be an unaggroed, living, hostile classified boss that
            // this player can see from a safe distance. Nothing here ever
            // touches threat, aggro, facing, or movement.
            if (!ClassifyCreatureBoss(creature, *m_config).boss || !creature->IsAlive() ||
                creature->IsInCombat() || NpcPlayableFactionReaction(creature) >= REP_NEUTRAL)
                return false;
            if (creature->GetMapId() != anchor->GetMapId() ||
                CurrentInstanceId(creature) != CurrentInstanceId(anchor))
                return false;
            if (!anchor->IsAlive() ||
                creature->IsWithinDist(anchor, creature->GetAttackDistance(anchor) +
                    m_config->bossDialogueAggroMargin, false))
                return false;
            if (!creature->IsWithinLOSInMap(anchor) ||
                !creature->IsVisibleForOrDetect(anchor, anchor, true))
                return false;
            creature->MonsterYell(text, LANG_UNIVERSAL, anchor);
            NoteActorSpoke(request.actor.guid, Clock::now());
            ExecuteDeliveredEffects(line, creature, anchor, 0, false, false);
            return true;
        }

        if (request.proximityScene || request.trigger == "npc-random")
        {
            // Every proximity speaker must still be visible, alive, out of
            // combat, in the same map and instance, within line of sight, and
            // audible to the observing real player.
            if (!anchor->IsAlive() || CurrentInstanceId(creature) != CurrentInstanceId(anchor) ||
                creature->IsInCombat() ||
                !creature->IsWithinDist(anchor, m_config->sayDistance, false) ||
                !creature->IsWithinLOSInMap(anchor) ||
                !creature->IsVisibleForOrDetect(anchor, anchor, true) ||
                !EvaluateProximityCreature(creature, *m_config, request.trigger == "npc-random").eligible)
                return false;
            creature->MonsterSay(text, LANG_UNIVERSAL, anchor);
            Unit* directedTarget = nullptr;
            if (request.proximityScene && request.speaker.guid)
            {
                directedTarget = ObjectAccessor::GetUnit(*anchor, ObjectGuid(request.speaker.guid));
            }
            ExecuteDeliveredEffects(line, creature, directedTarget, 0, request.proximityScene, request.trigger == "npc-random");
            return true;
        }

        if (EvaluateNpcSpeaker(creature, m_config->sayDistance, *m_config) !=
                NpcEligibilityResult::Eligible ||
            (m_config->disableRepliesInCombat && creature->IsInCombat()))
            return false;

        Player* receiver = ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid));
        creature->MonsterSay(text, LANG_UNIVERSAL,
            receiver && receiver->IsInWorld() ? receiver : nullptr);
        ExecuteDeliveredEffects(line, creature, receiver && receiver->IsInWorld() ? receiver : nullptr, 0, false, false);
        return true;
    }

    std::string Manager::BuildEnvironmentContext(ChatRequest const& request) const
    {
        if (!m_config->environmentContextEnabled)
            return "";

        Player* bot = nullptr;
        Player* anchor = nullptr;
        WorldObject* center = nullptr;
        if (request.actor.kind == ActorKind::PlayerBot)
        {
            bot = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.guid));
            center = bot && bot->IsInWorld() ? static_cast<WorldObject*>(bot) : nullptr;
            anchor = bot;
        }
        else
        {
            anchor = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.anchorPlayerGuid));
            if (anchor && anchor->IsInWorld())
                center = GetCreatureFromAnchor(*anchor, ObjectGuid(request.actor.guid));
        }

        std::ostringstream context;
        context << "Current environment: map=" << request.actor.map
                << ", zone=" << request.actor.zone
                << ", area=" << request.actor.area
                << ", level=" << request.actor.level;
        bool const detailedPlayerBot = m_config->snapshotEnabled && request.actor.kind == ActorKind::PlayerBot;
        if (!detailedPlayerBot || !m_config->snapshotIncludeCombat)
            context << ", state=" << (request.actor.inCombat ? "in combat" : "out of combat");
        if (!detailedPlayerBot || !m_config->snapshotIncludeGroup)
            context << ", group=" << request.actor.groupStatus;
        if (!request.actor.guild.empty())
            context << ", guild=" << request.actor.guild;
        if (center && center->FindMap() && center->FindMap()->IsDungeon())
            context << ", inside a dungeon";

        // Macro-only scopes: Guild and World/Channel chat only need the macro location above,
        // skipping local grid searches for nearby creatures and inventory equipment/backpack items.
        bool const isMacroChannelScope = (request.scope == ChatScope::Guild ||
                                          request.scope == ChatScope::Officer ||
                                          request.scope == ChatScope::Channel ||
                                          request.scope == ChatScope::World);
        if (isMacroChannelScope)
            return context.str();

        if (center && m_config->environmentMaximumCreatures &&
            (!detailedPlayerBot || !m_config->snapshotIncludeLineOfSight))
        {
            size_t const candidateLimit = static_cast<size_t>(m_config->environmentMaximumCreatures) * 4 + 16;
            BoundedCreatureRangeCheck check(center, m_config->environmentContextDistance, candidateLimit);
            std::list<Creature*> creatures;
            MaNGOS::CreatureListSearcher<BoundedCreatureRangeCheck> searcher(creatures, check);
            Cell::VisitGridObjects(center, searcher, m_config->environmentContextDistance);
            uint32_t count = 0;
            for (Creature* creature : creatures)
            {
                if (!creature || creature->GetObjectGuid().GetRawValue() == request.actor.guid ||
                    !creature->IsAlive() || creature->IsPet() || creature->IsTotem())
                    continue;
                context << (count++ == 0 ? "\nNearby creatures: " : ", ") << creature->GetName();
                if (count >= m_config->environmentMaximumCreatures)
                    break;
            }
        }

        if (bot && m_config->environmentMaximumItems &&
            (m_config->environmentIncludeEquipment || m_config->environmentIncludeBackpack))
        {
            uint32_t count = 0;
            auto appendItem = [&](Item* item)
            {
                if (!item || !item->GetProto() || count >= m_config->environmentMaximumItems)
                    return;
                context << (count++ == 0 ? "\nVisible/relevant items: " : ", ") << item->GetProto()->Name1;
            };
            if (m_config->environmentIncludeEquipment)
                for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END && count < m_config->environmentMaximumItems; ++slot)
                    appendItem(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
            if (m_config->environmentIncludeBackpack)
                for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END && count < m_config->environmentMaximumItems; ++slot)
                    appendItem(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
        }
        return context.str();
    }

    std::string Manager::BuildCurrentSnapshotContext(ChatRequest const& request) const
    {
        if (!m_config->snapshotEnabled || request.actor.kind != ActorKind::PlayerBot)
            return "";

        // Scope gating: Detailed live snapshots (combat resources, nearby party members,
        // known spells, active quests, and LOS creatures/objects) are strictly relevant
        // to local tactical situations (Party, Raid, Say, Yell).
        // Suppress for Guild, Officer, Channel, and World chat to save 300-500 tokens.
        bool const needsSnapshot = (request.scope == ChatScope::Party ||
                                    request.scope == ChatScope::Raid ||
                                    request.scope == ChatScope::Say ||
                                    request.scope == ChatScope::Yell);
        if (!needsSnapshot)
            return "";

        Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.guid));
        if (!bot || !bot->IsInWorld())
            return "";

        auto healthText = [](Unit const* unit) {
            std::ostringstream value;
            uint32_t const maximum = unit ? unit->GetMaxHealth() : 0;
            uint32_t const current = unit ? unit->GetHealth() : 0;
            uint32_t const percent = maximum ? static_cast<uint32_t>((static_cast<uint64_t>(current) * 100) / maximum) : 0;
            value << current << '/' << maximum << " (" << percent << "%)";
            return value.str();
        };
        auto distanceText = [bot](WorldObject const* object) {
            return std::to_string(static_cast<uint32_t>(bot->GetDistance(object) + 0.5f)) + " yd";
        };
        auto appendSectionLine = [](std::string& section, std::string const& heading, std::string const& line) {
            if (line.empty())
                return;
            if (section.empty())
                section = heading + ":\n";
            section += "- " + line + "\n";
        };

        std::string combat;
        if (m_config->snapshotIncludeCombat)
        {
            std::ostringstream line;
            line << "Bot health=" << healthText(bot)
                 << ", state=" << (bot->IsInCombat() ? "in combat" : "out of combat");
            Powers const power = bot->GetPowerType();
            char const* powerName = "power";
            switch (power)
            {
                case POWER_MANA: powerName = "mana"; break;
                case POWER_RAGE: powerName = "rage"; break;
                case POWER_ENERGY: powerName = "energy"; break;
                default: break;
            }
            uint32_t currentPower = static_cast<uint32_t>(bot->GetPower(power));
            uint32_t maximumPower = static_cast<uint32_t>(bot->GetMaxPower(power));
            if (power == POWER_RAGE)
            {
                currentPower /= 10;
                maximumPower /= 10;
            }
            line << ", " << powerName << '=' << currentPower << '/' << maximumPower;
            Unit* target = bot->GetVictim();
            char const* targetKind = "victim";
            if (!target && !bot->GetSelectionGuid().IsEmpty())
            {
                target = ObjectAccessor::GetUnit(*bot, bot->GetSelectionGuid());
                targetKind = "selected target";
            }
            if (target)
                line << ", " << targetKind << '=' << target->GetName() << " (level " << target->GetLevel()
                     << ", health " << healthText(target) << ')';
            combat = "Combat and resources:\n- " + line.str() + "\n";
        }

        std::string group;
        if (m_config->snapshotIncludeGroup && m_config->snapshotMaximumGroupMembers)
        {
            if (Group* botGroup = bot->GetGroup())
            {
                uint32_t count = 0;
                for (GroupReference* reference = botGroup->GetFirstMember(); reference &&
                     count < m_config->snapshotMaximumGroupMembers; reference = reference->next())
                {
                    Player* member = reference->getSource();
                    if (!member || member == bot || !member->IsInWorld() || member->GetMapId() != bot->GetMapId())
                        continue;
                    std::ostringstream line;
                    line << member->GetName() << ", level " << member->GetLevel() << ' '
                         << RaceName(member->GetRace()) << ' ' << ClassName(member->GetClass())
                         << ", health " << healthText(member) << ", distance " << distanceText(member);
                    if (member->IsInCombat())
                    {
                        line << ", fighting";
                        if (member->GetVictim())
                            line << ' ' << member->GetVictim()->GetName();
                    }
                    if (!member->GetSelectionGuid().IsEmpty())
                    {
                        Unit* memTarget = ObjectAccessor::GetUnit(*member, member->GetSelectionGuid());
                        if (memTarget)
                            line << ", targeting " << memTarget->GetName();
                    }
                    appendSectionLine(group, "Nearby group members", line.str());
                    ++count;
                }
            }
        }

        std::string spells;
        bool const allowSpellsInScope = (request.scope != ChatScope::Party && request.scope != ChatScope::Raid) ||
            m_config->snapshotIncludeSpellsInParty;
        if (m_config->snapshotIncludeSpells && allowSpellsInScope && m_config->snapshotMaximumSpells)
        {
            struct KnownSpell { uint8_t rank = 0; uint32_t id = 0; SpellEntry const* info = nullptr; };
            std::map<std::string, KnownSpell> highestByName;
            static std::set<std::string> const ignored = {
                "attack", "opening", "closing", "stuck", "remove insignia", "opening - no text",
                "grovel", "duel", "honorless target"
            };
            for (auto const& learned : bot->GetSpellMap())
            {
                uint32_t const spellId = learned.first;
                if (learned.second.state == PLAYERSPELL_REMOVED || learned.second.disabled)
                    continue;
                SpellEntry const* info = sSpellMgr.GetSpellEntry(spellId);
                if (!info || info->IsPassiveSpell() || info->SpellName[0].empty())
                    continue;
                std::string const name = info->SpellName[0];
                uint8_t const rank = sSpellMgr.GetSpellRank(spellId);
                if (ignored.count(Lower(name)) || (!rank && info->SpellFamilyName == SPELLFAMILY_GENERIC))
                    continue;
                KnownSpell& selected = highestByName[name];
                if (!selected.info || rank > selected.rank || (rank == selected.rank && spellId > selected.id))
                    selected = { rank, spellId, info };
            }
            uint32_t count = 0;
            for (auto const& selected : highestByName)
            {
                if (count++ >= m_config->snapshotMaximumSpells)
                    break;
                std::ostringstream line;
                line << selected.first;
                KnownSpell const& spell = selected.second;
                if (spell.rank)
                    line << " (rank " << static_cast<uint32_t>(spell.rank) << ')';
                if (spell.info->manaCost)
                {
                    char const* costName = spell.info->powerType == POWER_RAGE ? "rage" :
                        (spell.info->powerType == POWER_ENERGY ? "energy" : "mana");
                    uint32_t cost = spell.info->manaCost;
                    if (spell.info->powerType == POWER_RAGE)
                        cost /= 10;
                    line << ", cost " << cost << ' ' << costName;
                }
                appendSectionLine(spells, "Known usable spells (highest known rank per name)", line.str());
            }
        }

        std::string quests;
        if (m_config->snapshotIncludeQuests && m_config->snapshotMaximumQuests)
        {
            uint32_t count = 0;
            for (uint8_t slot = 0; slot < MAX_QUEST_LOG_SIZE && count < m_config->snapshotMaximumQuests; ++slot)
            {
                uint32_t const questId = GetPlayerQuestSlotQuestId(bot, slot);
                if (!questId)
                    continue;
                Quest const* quest = sObjectMgr.GetQuestTemplate(questId);
                if (!quest)
                    continue;
                QuestStatus const status = bot->GetQuestStatus(questId);
                std::string statusName = status == QUEST_STATUS_COMPLETE ? "complete" :
                    (status == QUEST_STATUS_FAILED ? "failed" : "in progress");
                appendSectionLine(quests, "Active quests", quest->GetTitle() + " (" + statusName + ")");
                ++count;
            }
        }

        std::string lineOfSight;
        if (m_config->snapshotIncludeLineOfSight)
        {
            if (m_config->snapshotMaximumCreatures)
            {
                size_t const candidateLimit = static_cast<size_t>(m_config->snapshotMaximumCreatures) * 4 + 16;
                BoundedCreatureRangeCheck check(bot, m_config->snapshotDistance, candidateLimit);
                std::list<Creature*> creatures;
                MaNGOS::CreatureListSearcher<BoundedCreatureRangeCheck> searcher(creatures, check);
                Cell::VisitGridObjects(bot, searcher, m_config->snapshotDistance);
                std::vector<std::pair<float, std::string>> visible;
                for (Creature* creature : creatures)
                {
                    if (!creature || !creature->IsInWorld() || creature->IsPet() || creature->IsTotem() ||
                        IsCreatureCritter(creature) || !bot->IsWithinLOSInMap(creature))
                        continue;
                    std::ostringstream line;
                    line << creature->GetName() << ", level " << creature->GetLevel() << ", "
                         << (creature->IsHostileTo(bot) ? "hostile" : (creature->IsFriendlyTo(bot) ? "friendly" : "neutral"))
                         << ", " << distanceText(creature);
                    if (creature->IsInCombat() || creature->IsHostileTo(bot))
                        line << ", health " << healthText(creature);
                    if (creature->IsInCombat())
                        line << ", in combat";
                    visible.emplace_back(bot->GetDistance(creature), line.str());
                }
                std::stable_sort(visible.begin(), visible.end(), [](auto const& left, auto const& right) {
                    return left.first < right.first;
                });
                std::set<std::string> seen;
                uint32_t count = 0;
                for (auto const& value : visible)
                    if (seen.insert(value.second).second && count++ < m_config->snapshotMaximumCreatures)
                        appendSectionLine(lineOfSight, "Visible creatures and game objects", value.second);
            }

            if (m_config->snapshotMaximumGameObjects)
            {
                size_t const candidateLimit = static_cast<size_t>(m_config->snapshotMaximumGameObjects) * 4 + 16;
                BoundedGameObjectRangeCheck check(bot, m_config->snapshotDistance, candidateLimit);
                std::list<GameObject*> gameObjects;
                MaNGOS::GameObjectListSearcher<BoundedGameObjectRangeCheck> searcher(gameObjects, check);
                Cell::VisitGridObjects(bot, searcher, m_config->snapshotDistance);
                std::vector<std::pair<float, std::string>> visible;
                for (GameObject* object : gameObjects)
                {
                    if (!object || !object->IsInWorld() || !IsGameObjectSpawned(object) || !object->GetGOInfo() ||
                        object->GetGOInfo()->name.empty() || !bot->IsWithinLOSInMap(object))
                        continue;
                    visible.emplace_back(bot->GetDistance(object), object->GetGOInfo()->name +
                        " (" + GameObjectTypeName(object->GetGoType()) + ", " + distanceText(object) + ")");
                }
                std::stable_sort(visible.begin(), visible.end(), [](auto const& left, auto const& right) {
                    return left.first < right.first;
                });
                std::set<std::string> seen;
                uint32_t count = 0;
                for (auto const& value : visible)
                    if (seen.insert(value.second).second && count++ < m_config->snapshotMaximumGameObjects)
                        appendSectionLine(lineOfSight, "Visible creatures and game objects", value.second);
            }
        }

        std::string nearbyPlayers;
        if (m_config->snapshotIncludeNearbyPlayers && m_config->snapshotMaximumPlayers)
        {
            size_t const candidateLimit = static_cast<size_t>(m_config->snapshotMaximumPlayers) * 4 + 16;
            BoundedPlayerRangeCheck check(bot, m_config->snapshotDistance, candidateLimit);
            std::list<Player*> players;
            MaNGOS::PlayerListSearcher<BoundedPlayerRangeCheck> searcher(players, check);
            Cell::VisitWorldObjects(bot, searcher, m_config->snapshotDistance);
            std::vector<std::pair<float, std::string>> visible;
            for (Player* player : players)
            {
                if (!player || player == bot || !player->IsInWorld() || player->IsGameMaster() ||
                    !bot->IsWithinLOSInMap(player))
                    continue;
                std::ostringstream line;
                line << player->GetName() << ", level " << player->GetLevel() << ' '
                     << RaceName(player->GetRace()) << ' ' << ClassName(player->GetClass())
                     << ", " << TeamName(player->GetTeam())
                     << ", " << (Script_IsAIControlled(player) ? "playerbot" : "player")
                     << ", " << distanceText(player);
                visible.emplace_back(bot->GetDistance(player), line.str());
            }
            std::stable_sort(visible.begin(), visible.end(), [](auto const& left, auto const& right) {
                return left.first < right.first;
            });
            for (size_t i = 0; i < visible.size() && i < m_config->snapshotMaximumPlayers; ++i)
                appendSectionLine(nearbyPlayers, "Nearby visible players", visible[i].second);
        }

        if (combat.empty() && group.empty() && spells.empty() && quests.empty() &&
            lineOfSight.empty() && nearbyPlayers.empty())
            return "";

        std::string result = m_config->snapshotPromptTemplate;
        ReplaceAll(result, "{combat}", Trim(combat));
        ReplaceAll(result, "{group}", Trim(group));
        ReplaceAll(result, "{spells}", Trim(spells));
        ReplaceAll(result, "{quests}", Trim(quests));
        ReplaceAll(result, "{line_of_sight}", Trim(lineOfSight));
        ReplaceAll(result, "{nearby_players}", Trim(nearbyPlayers));
        ReplaceAll(result, "\\n", "\n");
        while (result.find("\n\n\n") != std::string::npos)
            ReplaceAll(result, "\n\n\n", "\n\n");
        return HeadBounded(Trim(result), m_config->snapshotMaximumCharacters);
    }

    std::string Manager::BuildHistoryContext(ChatRequest const& request)
    {
        if (!m_config->historyStorageMode)
            return "";
        if (m_config->historyStorageMode == 2)
            LoadDatabaseHistory(request);
        auto found = m_history.find(request.historyKey);
        if (found == m_history.end() || found->second.empty())
            return "";

        auto cutoff = Clock::now() - std::chrono::minutes(m_config->historyTtlMinutes);
        std::string body;
        size_t const maximumTurns = m_config->historyStorageMode == 2
            ? m_config->historyDatabaseMaximumTurns : m_config->historyRamMaximumTurns;
        size_t included = 0;
        for (auto it = found->second.rbegin(); it != found->second.rend() && included < maximumTurns; ++it)
        {
            if (it->created < cutoff)
                continue;
            std::string line = m_config->historyLineTemplate;
            ReplaceAll(line, "<sender message>", it->speakerMessage);
            ReplaceAll(line, "<bot reply>", it->actorReply);
            line = Expand(line, request);
            ReplaceAll(line, "\\n", "\n");
            if (!body.empty() && body.size() + line.size() > m_config->historyMaximumCharacters)
                break;
            body.insert(0, line);
            ++included;
        }
        if (body.empty())
            return "";
        std::string context = Expand(m_config->historyHeaderTemplate, request) + "\n" + body;
        context += Expand(m_config->historyFooterTemplate, request);
        ReplaceAll(context, "\\n", "\n");
        return TailBounded(context, m_config->historyMaximumCharacters);
    }

    std::string Manager::BuildSurroundingContext(ChatRequest const& request) const
    {
        if (!m_config->surroundingChatEnabled || !m_config->surroundingChatMaximumLines)
            return "";
        auto found = m_surroundingChat.find(request.scopeKey);
        if (found == m_surroundingChat.end())
            return "";

        auto cutoff = Clock::now() - std::chrono::minutes(m_config->surroundingChatTtlMinutes);
        std::vector<std::string> lines;
        for (auto it = found->second.rbegin(); it != found->second.rend() &&
             lines.size() < m_config->surroundingChatMaximumLines; ++it)
        {
            if (it->created < cutoff)
                continue;
            if (it == found->second.rbegin() && it->speakerGuid == request.speaker.guid &&
                it->message == request.incomingMessage)
                continue;
            lines.push_back(it->speakerName + ": " + it->message);
        }
        if (lines.empty())
            return "";
        std::string result = "Recent relevant chat in this same scope (older context only):\n";
        for (auto it = lines.rbegin(); it != lines.rend(); ++it)
            result += *it + "\n";
        return TailBounded(result, m_config->surroundingChatMaximumCharacters);
    }

    std::string Manager::BuildSnapshotHistoryContext(ChatRequest const& request)
    {
        if (!m_config->snapshotEnabled || !m_config->snapshotStorageMode || request.actor.kind != ActorKind::PlayerBot)
            return "";

        bool const needsSnapshot = (request.scope == ChatScope::Party ||
                                    request.scope == ChatScope::Raid ||
                                    request.scope == ChatScope::Say ||
                                    request.scope == ChatScope::Yell);
        if (!needsSnapshot)
            return "";
        if (m_config->snapshotStorageMode == 2)
            LoadDatabaseSnapshot(request);
        auto found = m_snapshotHistory.find(ActorKey(request.actor));
        if (found == m_snapshotHistory.end())
            return "";

        auto cutoff = Clock::now() - std::chrono::minutes(m_config->snapshotHistoryTtlMinutes);
        size_t const maximum = m_config->snapshotStorageMode == 2
            ? m_config->snapshotDatabaseMaximumSnapshots : m_config->snapshotRamMaximumSnapshots;
        std::vector<std::string> snapshots;
        for (auto it = found->second.rbegin(); it != found->second.rend() && snapshots.size() < maximum; ++it)
            if (it->created >= cutoff)
                snapshots.push_back(it->text);
        if (snapshots.empty())
            return "";
        std::string const header = "Earlier playerbot snapshots (possibly stale; the current snapshot below wins):\n";
        std::string body;
        for (auto it = snapshots.rbegin(); it != snapshots.rend(); ++it)
            body += "- " + *it + "\n";
        if (header.size() >= m_config->snapshotHistoryMaximumCharacters)
            return header.substr(0, m_config->snapshotHistoryMaximumCharacters);
        return header + TailBounded(body, m_config->snapshotHistoryMaximumCharacters - header.size());
    }

    void Manager::AddHistory(ChatRequest const& request, std::string const& reply)
    {
        if (!m_config->historyStorageMode)
            return;
        size_t const maximum = m_config->historyStorageMode == 2
            ? m_config->historyDatabaseMaximumTurns : m_config->historyRamMaximumTurns;
        if (!maximum)
            return;
        HistoryTurn turn;
        turn.speakerMessage = request.incomingMessage;
        turn.actorReply = reply;
        turn.created = Clock::now();
        turn.createdUnix = UnixNow();
        auto& history = m_history[request.historyKey];
        history.push_back(std::move(turn));
        while (history.size() > maximum)
            history.pop_front();

        if (m_config->historyStorageMode == 2 && m_historyDatabaseAvailable)
        {
            PendingHistoryWrite write;
            write.historyKey = request.historyKey;
            write.request = request;
            write.reply = reply;
            write.createdUnix = UnixNow();
            m_pendingHistoryWrites.push_back(std::move(write));
        }
    }

    void Manager::AddSnapshotHistory(ChatRequest const& request, std::string const& snapshotText)
    {
        if (!m_config->snapshotEnabled || !m_config->snapshotStorageMode ||
            request.actor.kind != ActorKind::PlayerBot || snapshotText.empty())
            return;
        size_t const maximum = m_config->snapshotStorageMode == 2
            ? m_config->snapshotDatabaseMaximumSnapshots : m_config->snapshotRamMaximumSnapshots;
        if (!maximum)
            return;
        std::string const key = ActorKey(request.actor);
        auto& snapshots = m_snapshotHistory[key];
        if (!snapshots.empty() && snapshots.back().text == snapshotText)
            return;
        SnapshotRecord snapshot;
        snapshot.text = snapshotText;
        snapshot.created = Clock::now();
        snapshot.createdUnix = UnixNow();
        snapshots.push_back(snapshot);
        while (snapshots.size() > maximum)
            snapshots.pop_front();

        if (m_config->snapshotStorageMode == 2 && m_snapshotDatabaseAvailable)
        {
            PendingSnapshotWrite write;
            write.actorKey = key;
            write.request = request;
            write.snapshot = snapshotText;
            write.createdUnix = snapshot.createdUnix;
            m_pendingSnapshotWrites.push_back(std::move(write));
        }
    }

    void Manager::RecordSurroundingChat(ChatScope scope, std::string const& channelName,
                                        ActorSnapshot const& location, SpeakerSnapshot const& speaker,
                                        std::string const& message)
    {
        if (!m_config->surroundingChatEnabled || !m_config->surroundingChatMaximumLines || message.empty())
            return;
        std::string const key = ScopeKey(scope, channelName, location, speaker);
        auto& lines = m_surroundingChat[key];
        if (!lines.empty() && lines.back().speakerGuid == speaker.guid && lines.back().message == message)
            return;
        RecentChatLine line;
        line.speakerGuid = speaker.guid;
        line.speakerName = speaker.name.empty() ? "unknown" : speaker.name;
        line.message = HeadBounded(message, 500);
        line.created = Clock::now();
        lines.push_back(std::move(line));
        while (lines.size() > m_config->surroundingChatMaximumLines)
            lines.pop_front();
        while (m_surroundingChat.size() > m_config->surroundingChatMaximumScopes)
            m_surroundingChat.erase(m_surroundingChat.begin());
    }

    void Manager::PruneHistory()
    {
        if (!m_config)
            return;
        auto const now = Clock::now();
        auto cutoff = now - std::chrono::minutes(m_config->historyTtlMinutes);
        for (auto mapIt = m_history.begin(); mapIt != m_history.end(); )
        {
            auto& turns = mapIt->second;
            while (!turns.empty() && turns.front().created < cutoff)
                turns.pop_front();
            if (turns.empty())
            {
                m_databaseLoadedHistoryKeys.erase(mapIt->first);
                mapIt = m_history.erase(mapIt);
            }
            else
                ++mapIt;
        }
        while (m_history.size() > m_config->historyMaximumConversations)
        {
            m_databaseLoadedHistoryKeys.erase(m_history.begin()->first);
            m_history.erase(m_history.begin());
        }
        while (m_databaseLoadedHistoryKeys.size() > m_config->historyMaximumConversations)
            m_databaseLoadedHistoryKeys.erase(m_databaseLoadedHistoryKeys.begin());

        auto surroundingCutoff = now - std::chrono::minutes(m_config->surroundingChatTtlMinutes);
        for (auto mapIt = m_surroundingChat.begin(); mapIt != m_surroundingChat.end(); )
        {
            while (!mapIt->second.empty() && mapIt->second.front().created < surroundingCutoff)
                mapIt->second.pop_front();
            if (mapIt->second.empty())
                mapIt = m_surroundingChat.erase(mapIt);
            else
                ++mapIt;
        }

        auto snapshotCutoff = now - std::chrono::minutes(m_config->snapshotHistoryTtlMinutes);
        for (auto mapIt = m_snapshotHistory.begin(); mapIt != m_snapshotHistory.end(); )
        {
            while (!mapIt->second.empty() && mapIt->second.front().created < snapshotCutoff)
                mapIt->second.pop_front();
            if (mapIt->second.empty())
            {
                m_databaseLoadedSnapshotKeys.erase(mapIt->first);
                mapIt = m_snapshotHistory.erase(mapIt);
            }
            else
                ++mapIt;
        }
        while (m_snapshotHistory.size() > m_config->snapshotHistoryMaximumActors)
        {
            m_databaseLoadedSnapshotKeys.erase(m_snapshotHistory.begin()->first);
            m_snapshotHistory.erase(m_snapshotHistory.begin());
        }
        while (m_databaseLoadedSnapshotKeys.size() > m_config->snapshotHistoryMaximumActors)
            m_databaseLoadedSnapshotKeys.erase(m_databaseLoadedSnapshotKeys.begin());
    }

    void Manager::ClearHistory()
    {
        m_history.clear();
        m_surroundingChat.clear();
        m_snapshotHistory.clear();
        m_databaseLoadedHistoryKeys.clear();
        m_databaseLoadedSnapshotKeys.clear();
        m_pendingHistoryWrites.clear();
        m_pendingSnapshotWrites.clear();
        if (m_historyDatabaseAvailable)
        {
            CharacterDatabase.PExecute("DELETE FROM `azeroth_voices_chat_history`");
            sLog.outString("[AzerothVoices][HISTORY][SQL] Cached and persistent conversation history clear was queued.");
        }
        if (m_snapshotDatabaseAvailable)
        {
            CharacterDatabase.PExecute("DELETE FROM `azeroth_voices_environment_history`");
            sLog.outString("[AzerothVoices][SNAPSHOT][SQL] Cached and persistent snapshot history clear was queued.");
        }
    }

    void Manager::InitializeDatabaseStorage()
    {
        m_historyDatabaseAvailable = false;
        m_snapshotDatabaseAvailable = false;
        m_personalityDatabaseAvailable = false;
        m_sentimentDatabaseAvailable = false;
        if (!m_config)
            return;

        if (m_config->historyStorageMode == 2)
        {
            std::unique_ptr<QueryResult> table(CharacterDatabase.Query(
                "SHOW TABLES LIKE 'azeroth_voices_chat_history'"));
            m_historyDatabaseAvailable = table != nullptr;
            if (!m_historyDatabaseAvailable)
                sLog.outError("[AzerothVoices] SQL conversation history table is missing; falling back to bounded RAM. Install data/sql/character/20260827_01_azeroth_voices_history.sql.");
            else
                sLog.outString("[AzerothVoices][HISTORY][SQL] Persistent conversation history storage is available.");
        }
        if (m_config->snapshotStorageMode == 2)
        {
            std::unique_ptr<QueryResult> table(CharacterDatabase.Query(
                "SHOW TABLES LIKE 'azeroth_voices_environment_history'"));
            m_snapshotDatabaseAvailable = table != nullptr;
            if (!m_snapshotDatabaseAvailable)
                sLog.outError("[AzerothVoices] SQL snapshot history table is missing; falling back to bounded RAM. Install data/sql/character/20260827_01_azeroth_voices_history.sql.");
            else
                sLog.outString("[AzerothVoices][SNAPSHOT][SQL] Persistent snapshot history storage is available.");
        }
        {
            std::unique_ptr<QueryResult> table(CharacterDatabase.Query(
                "SHOW TABLES LIKE 'azeroth_voices_bot_personality'"));
            m_personalityDatabaseAvailable = table != nullptr;
            if (m_config->personalityEnabled && !m_personalityDatabaseAvailable)
                sLog.outError("[AzerothVoices] SQL personality table is missing; using a bounded non-persistent RAM cache. Install data/sql/character/20260829_01_azeroth_voices_personality.sql.");
            else if (m_config->personalityEnabled)
                sLog.outString("[AzerothVoices][PERSONALITY][SQL] Persistent PlayerBot personality storage is available.");
        }
        {
            std::unique_ptr<QueryResult> table(CharacterDatabase.Query(
                "SHOW TABLES LIKE 'azeroth_voices_sentiment'"));
            m_sentimentDatabaseAvailable = table != nullptr;
            if (m_config->sentimentEnabled && !m_sentimentDatabaseAvailable)
                sLog.outError("[AzerothVoices] SQL sentiment table is missing; using bounded non-persistent RAM sentiment. Install data/sql/character/20260902_01_azeroth_voices_sentiment.sql.");
            else if (m_config->sentimentEnabled)
                sLog.outString("[AzerothVoices][SENTIMENT][SQL] Persistent PlayerBot-to-player sentiment storage is available.");
        }
        {
            std::unique_ptr<QueryResult> table(CharacterDatabase.Query(
                "SHOW TABLES LIKE 'azeroth_voices_addon_contacts'"));
            m_addonDatabaseAvailable = table != nullptr;
            if (m_config->addonEnabled && !m_addonDatabaseAvailable)
                sLog.outError("[AzerothVoices] SQL addon contact table is missing; the Chatter roster stays empty until data/sql/character/20260912_01_azeroth_voices_addon_contacts.sql is installed. Dialogue is unaffected.");
            else if (m_config->addonEnabled)
                sLog.outString("[AzerothVoices][ADDON][SQL] Chatter Companion contact storage is available.");
        }
        {
            std::unique_ptr<QueryResult> table(CharacterDatabase.Query(
                "SHOW TABLES LIKE 'azeroth_voices_bot_memory'"));
            m_memoryDatabaseAvailable = table != nullptr;
            if (m_config->memoryEnabled && !m_memoryDatabaseAvailable)
                sLog.outError("[AzerothVoices] SQL memory table is missing; memories stay in bounded RAM. Install data/sql/character/20260912_02_azeroth_voices_memories.sql.");
            else if (m_config->memoryEnabled)
                sLog.outString("[AzerothVoices][MEMORY][SQL] Persistent bot memory storage is available.");
        }
        if (m_historyDatabaseAvailable || m_snapshotDatabaseAvailable ||
            (m_config->sentimentEnabled && m_sentimentDatabaseAvailable))
            CleanupDatabase();
    }

    void Manager::LoadDatabaseHistory(ChatRequest const& request)
    {
        if (!m_historyDatabaseAvailable || m_databaseLoadedHistoryKeys.count(request.historyKey))
            return;
        m_databaseLoadedHistoryKeys.insert(request.historyKey);
        if (!m_config->historyDatabaseMaximumTurns)
            return;

        std::string key = request.historyKey;
        CharacterDatabase.escape_string(key);
        std::unique_ptr<QueryResult> result(CharacterDatabase.PQuery(
            "SELECT `speaker_message`, `actor_reply`, UNIX_TIMESTAMP(`created_at`) "
            "FROM `azeroth_voices_chat_history` WHERE `history_key`='%s' "
            "AND `created_at` >= DATE_SUB(NOW(), INTERVAL %u MINUTE) "
            "ORDER BY `id` DESC LIMIT %u",
            key.c_str(), m_config->historyDatabaseTtlMinutes,
            m_config->historyDatabaseMaximumTurns));
        if (!result)
            return;

        uint64_t const nowUnix = UnixNow();
        auto& history = m_history[request.historyKey];
        do
        {
            Field* fields = result->Fetch();
            HistoryTurn turn;
            turn.speakerMessage = fields[0].GetCppString();
            turn.actorReply = fields[1].GetCppString();
            turn.createdUnix = fields[2].GetUInt64();
            uint64_t age = nowUnix > turn.createdUnix ? nowUnix - turn.createdUnix : 0;
            turn.created = Clock::now() - std::chrono::seconds(age);
            history.push_front(std::move(turn));
        } while (result->NextRow());
    }

    void Manager::LoadDatabaseSnapshot(ChatRequest const& request)
    {
        std::string const actorKey = ActorKey(request.actor);
        if (!m_snapshotDatabaseAvailable || m_databaseLoadedSnapshotKeys.count(actorKey))
            return;
        m_databaseLoadedSnapshotKeys.insert(actorKey);
        if (!m_config->snapshotDatabaseMaximumSnapshots)
            return;

        std::string key = actorKey;
        CharacterDatabase.escape_string(key);
        std::unique_ptr<QueryResult> result(CharacterDatabase.PQuery(
            "SELECT `snapshot`, UNIX_TIMESTAMP(`created_at`) "
            "FROM `azeroth_voices_environment_history` WHERE `actor_key`='%s' "
            "AND `created_at` >= DATE_SUB(NOW(), INTERVAL %u MINUTE) "
            "ORDER BY `id` DESC LIMIT %u",
            key.c_str(), m_config->snapshotDatabaseTtlMinutes,
            m_config->snapshotDatabaseMaximumSnapshots));
        if (!result)
            return;

        uint64_t const nowUnix = UnixNow();
        auto& snapshots = m_snapshotHistory[actorKey];
        do
        {
            Field* fields = result->Fetch();
            SnapshotRecord snapshot;
            snapshot.text = fields[0].GetCppString();
            snapshot.createdUnix = fields[1].GetUInt64();
            uint64_t age = nowUnix > snapshot.createdUnix ? nowUnix - snapshot.createdUnix : 0;
            snapshot.created = Clock::now() - std::chrono::seconds(age);
            snapshots.push_front(std::move(snapshot));
        } while (result->NextRow());
    }

    void Manager::FlushDatabaseWrites(bool force)
    {
        if (!m_config || (!m_historyDatabaseAvailable && !m_snapshotDatabaseAvailable &&
                          (!m_config->sentimentEnabled || !m_sentimentDatabaseAvailable)))
            return;
        auto const now = Clock::now();
        size_t pending = m_pendingHistoryWrites.size() + m_pendingSnapshotWrites.size();
        if (!pending)
            return;
        if (!force && pending < m_config->historyDatabaseFlushBatchSize && now < m_nextDatabaseFlush)
            return;

        size_t const batch = force ? pending : std::min<size_t>(pending, m_config->historyDatabaseFlushBatchSize);
        if (!CharacterDatabase.BeginTransaction())
        {
            sLog.outError("[AzerothVoices] Could not begin the asynchronous history transaction; retaining RAM history.");
            m_historyDatabaseAvailable = false;
            m_snapshotDatabaseAvailable = false;
            return;
        }

        std::set<std::string> touchedHistoryKeys;
        std::set<std::string> touchedActorKeys;
        size_t written = 0;
        while (written < batch && !m_pendingHistoryWrites.empty())
        {
            PendingHistoryWrite write = std::move(m_pendingHistoryWrites.front());
            m_pendingHistoryWrites.pop_front();
            std::string key = write.historyKey;
            std::string channel = write.request.channelName;
            std::string speakerName = write.request.speaker.name;
            std::string speakerMessage = HeadBounded(write.request.incomingMessage, 4000);
            std::string actorName = write.request.actor.name;
            std::string reply = HeadBounded(write.reply, 4000);
            CharacterDatabase.escape_string(key);
            CharacterDatabase.escape_string(channel);
            CharacterDatabase.escape_string(speakerName);
            CharacterDatabase.escape_string(speakerMessage);
            CharacterDatabase.escape_string(actorName);
            CharacterDatabase.escape_string(reply);
            CharacterDatabase.PExecute(
                "INSERT INTO `azeroth_voices_chat_history` "
                "(`history_key`,`actor_guid`,`speaker_guid`,`actor_kind`,`scope`,`channel_name`,"
                "`speaker_name`,`speaker_message`,`actor_name`,`actor_reply`,`created_at`) "
                "VALUES ('%s','%llu','%llu','%u','%u','%s','%s','%s','%s','%s',FROM_UNIXTIME('%llu'))",
                key.c_str(), static_cast<unsigned long long>(write.request.actor.guid),
                static_cast<unsigned long long>(write.request.speaker.guid),
                static_cast<unsigned>(write.request.actor.kind), static_cast<unsigned>(write.request.scope),
                channel.c_str(), speakerName.c_str(), speakerMessage.c_str(), actorName.c_str(), reply.c_str(),
                static_cast<unsigned long long>(write.createdUnix));
            touchedHistoryKeys.insert(write.historyKey);
            ++written;
        }
        while (written < batch && !m_pendingSnapshotWrites.empty())
        {
            PendingSnapshotWrite write = std::move(m_pendingSnapshotWrites.front());
            m_pendingSnapshotWrites.pop_front();
            std::string key = write.actorKey;
            std::string actorName = write.request.actor.name;
            std::string snapshot = HeadBounded(write.snapshot, 8000);
            CharacterDatabase.escape_string(key);
            CharacterDatabase.escape_string(actorName);
            CharacterDatabase.escape_string(snapshot);
            CharacterDatabase.PExecute(
                "INSERT INTO `azeroth_voices_environment_history` "
                "(`actor_key`,`actor_guid`,`actor_kind`,`actor_name`,`map_id`,`zone_id`,`area_id`,`snapshot`,`created_at`) "
                "VALUES ('%s','%llu','%u','%s','%u','%u','%u','%s',FROM_UNIXTIME('%llu'))",
                key.c_str(), static_cast<unsigned long long>(write.request.actor.guid),
                static_cast<unsigned>(write.request.actor.kind), actorName.c_str(),
                write.request.actor.mapId, write.request.actor.zoneId, write.request.actor.areaId,
                snapshot.c_str(), static_cast<unsigned long long>(write.createdUnix));
            touchedActorKeys.insert(write.actorKey);
            ++written;
        }

        for (std::string key : touchedHistoryKeys)
        {
            CharacterDatabase.escape_string(key);
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_chat_history` WHERE `history_key`='%s' AND `id` NOT IN "
                "(SELECT `id` FROM (SELECT `id` FROM `azeroth_voices_chat_history` "
                "WHERE `history_key`='%s' ORDER BY `id` DESC LIMIT %u) AS `av_keep`)",
                key.c_str(), key.c_str(), m_config->historyDatabaseMaximumTurns);
        }
        for (std::string key : touchedActorKeys)
        {
            CharacterDatabase.escape_string(key);
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_environment_history` WHERE `actor_key`='%s' AND `id` NOT IN "
                "(SELECT `id` FROM (SELECT `id` FROM `azeroth_voices_environment_history` "
                "WHERE `actor_key`='%s' ORDER BY `id` DESC LIMIT %u) AS `av_keep`)",
                key.c_str(), key.c_str(), m_config->snapshotDatabaseMaximumSnapshots);
        }
        CharacterDatabase.CommitTransaction();
        m_nextDatabaseFlush = now + std::chrono::seconds(m_config->historyDatabaseFlushSeconds);
    }

    void Manager::CleanupDatabase()
    {
        if (!m_config)
            return;
        if (m_historyDatabaseAvailable)
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_chat_history` WHERE `created_at` < DATE_SUB(NOW(), INTERVAL %u MINUTE)",
                m_config->historyDatabaseTtlMinutes);
        if (m_snapshotDatabaseAvailable)
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_environment_history` WHERE `created_at` < DATE_SUB(NOW(), INTERVAL %u MINUTE)",
                m_config->snapshotDatabaseTtlMinutes);
        if (m_config->sentimentEnabled && m_sentimentDatabaseAvailable)
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_sentiment` WHERE `score`=0 "
                "AND `updated_at` < DATE_SUB(NOW(), INTERVAL %u DAY)",
                SentimentNeutralRetentionDays);
        if (m_config->memoryEnabled && m_memoryDatabaseAvailable)
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_bot_memory` WHERE `updated_at` < "
                "DATE_SUB(NOW(), INTERVAL %u DAY)",
                m_config->memoryRetentionDays);
    }

    void Manager::LoadRag()
    {
        if (!m_config->ragEnabled)
        {
            m_rag.clear();
            m_ragFiles = 0;
            m_ragParseFailures = 0;
            return;
        }
        if (!m_config->ragReloadOnRestart && !m_rag.empty())
            return;
        m_ragFiles = 0;
        m_ragParseFailures = 0;
        m_rag.clear();

        try
        {
        fs::path directory(m_config->ragDirectory);
        std::vector<fs::path> candidates = { directory, fs::path("modules/mod-azeroth-voices/data/rag") };
#ifdef TW_SOURCE_MODULES_DIR
        candidates.push_back(fs::path(TW_SOURCE_MODULES_DIR) / "mod-azeroth-voices" / "data" / "rag");
#endif
        for (fs::path const& candidate : candidates)
            if (fs::exists(candidate) && fs::is_directory(candidate))
            {
                directory = candidate;
                break;
            }
        if (!fs::exists(directory) || !fs::is_directory(directory))
        {
            sLog.outError("[AzerothVoices] RAG directory was not found: %s", m_config->ragDirectory.c_str());
            return;
        }

        auto appendItem = [&](Json const& value, std::string const& fileName) {
            if (!value.is_object())
                return;
            RagItem item;
            auto stringField = [&](char const* name) -> std::string {
                return value.count(name) && value[name].is_string() ? value[name].get<std::string>() : "";
            };
            item.id = stringField("id");
            item.title = stringField("title");
            item.category = stringField("category");
            item.source = stringField("source");
            item.text = stringField("text");
            if (item.text.empty())
                item.text = stringField("content");
            auto appendKeywords = [&](char const* name) {
                if (!value.count(name))
                    return;
                Json const& field = value[name];
                if (field.is_array())
                    for (Json const& keyword : field)
                        if (keyword.is_string())
                            item.keywords.push_back(Lower(Trim(keyword.get<std::string>())));
                else if (field.is_string())
                {
                    std::vector<std::string> values = Split(field.get<std::string>(), ',');
                    item.keywords.insert(item.keywords.end(), values.begin(), values.end());
                }
            };
            appendKeywords("keywords");
            appendKeywords("tags");
            if (item.keywords.empty())
                item.keywords = Words(item.title + " " + item.category + " " + item.text);
            if (!item.text.empty())
            {
                for (std::string const& keyword : item.keywords)
                    for (std::string const& word : Words(keyword))
                        item.keywordWords.insert(word);
                for (std::string const& word : Words(item.title + " " + item.category))
                    item.headingWords.insert(word);
                for (std::string const& word : Words(item.text))
                    item.contentWords.insert(word);
                if (item.source.empty())
                    item.source = fileName;
                m_rag.push_back(std::move(item));
            }
        };

        std::vector<fs::path> ragFiles;
        for (fs::directory_entry const& entry : fs::directory_iterator(directory))
            if (entry.is_regular_file() && Lower(entry.path().extension().string()) == ".json")
                ragFiles.push_back(entry.path());
        std::sort(ragFiles.begin(), ragFiles.end());

        size_t loadedFiles = 0;
        for (fs::path const& path : ragFiles)
        {
            try
            {
                std::ifstream input(path);
                Json root;
                input >> root;
                if (root.is_array())
                    for (Json const& value : root)
                        appendItem(value, path.filename().string());
                else if (root.is_object() && root.count("entries") && root["entries"].is_array())
                    for (Json const& value : root["entries"])
                        appendItem(value, path.filename().string());
                else if (root.is_object() && root.count("items") && root["items"].is_array())
                    for (Json const& value : root["items"])
                        appendItem(value, path.filename().string());
                else
                    appendItem(root, path.filename().string());
                ++loadedFiles;
            }
            catch (std::exception const& exception)
            {
                ++m_ragParseFailures;
                sLog.outError("[AzerothVoices] Could not load RAG file %s: %s",
                    path.string().c_str(), exception.what());
            }
        }
        m_ragFiles = loadedFiles;
        sLog.outString("[AzerothVoices][RAG] Loaded %u structured RAG entries from %u JSON files in %s; parse failures=%u.",
            static_cast<unsigned>(m_rag.size()), static_cast<unsigned>(loadedFiles), directory.string().c_str(),
            static_cast<unsigned>(m_ragParseFailures));
        }
        catch (std::exception const& exception)
        {
            ++m_ragParseFailures;
            sLog.outError("[AzerothVoices] RAG directory scan failed for %s: %s",
                m_config->ragDirectory.c_str(), exception.what());
        }
    }

    void Manager::LoadChatCulture()
    {
        m_chatCultureStyleLines.clear();
        m_chatCultureInspirations.clear();
        std::vector<BarrensCuratedTopic> topics;
        size_t loadedFiles = 0;
        size_t failures = 0;

        try
        {
        std::vector<fs::path> candidates = { fs::path(m_config->chatCultureDirectory),
            fs::path("modules/mod-azeroth-voices/data/chat_culture") };
#ifdef TW_SOURCE_MODULES_DIR
        candidates.push_back(fs::path(TW_SOURCE_MODULES_DIR) / "mod-azeroth-voices" / "data" / "chat_culture");
#endif
        fs::path directory;
        for (fs::path const& candidate : candidates)
            if (!candidate.empty() && fs::exists(candidate) && fs::is_directory(candidate))
            {
                directory = candidate;
                break;
            }
        if (directory.empty())
        {
            sLog.outString("[AzerothVoices][CULTURE] No chat culture directory found (%s); using built-in Barrens topics only.",
                m_config->chatCultureDirectory.c_str());
            SetBarrensExternalTopics({});
            return;
        }

        std::vector<fs::path> files;
        for (fs::directory_entry const& entry : fs::directory_iterator(directory))
            if (entry.is_regular_file() && Lower(entry.path().extension().string()) == ".json")
                files.push_back(entry.path());
        std::sort(files.begin(), files.end());

        std::set<std::string> seenLines;
        auto appendStrings = [&](Json const& root, char const* key, std::vector<std::string>& out) {
            if (!root.count(key) || !root[key].is_array())
                return;
            for (Json const& value : root[key])
                if (value.is_string())
                {
                    std::string const line = Trim(value.get<std::string>());
                    if (!line.empty() && seenLines.insert(Lower(line)).second)
                        out.push_back(line);
                }
        };

        for (fs::path const& path : files)
        {
            try
            {
                std::ifstream input(path);
                Json root;
                input >> root;
                if (!root.is_object())
                    throw std::runtime_error("top level must be an object");
                if (root.count("topics") && root["topics"].is_array())
                    for (Json const& value : root["topics"])
                    {
                        if (!value.is_object())
                            continue;
                        BarrensCuratedTopic topic;
                        topic.id = Trim(value.value("id", std::string()));
                        topic.family = Lower(Trim(value.value("family", std::string())));
                        topic.premise = Trim(value.value("premise", std::string()));
                        if (value.count("variants") && value["variants"].is_array())
                            for (Json const& variant : value["variants"])
                                if (variant.is_string() && !Trim(variant.get<std::string>()).empty())
                                    topic.variants.push_back(Trim(variant.get<std::string>()));
                        topics.push_back(std::move(topic));
                    }
                appendStrings(root, "style_lines", m_chatCultureStyleLines);
                appendStrings(root, "inspirations", m_chatCultureInspirations);
                ++loadedFiles;
            }
            catch (std::exception const& exception)
            {
                ++failures;
                sLog.outError("[AzerothVoices][CULTURE] Could not load chat culture file %s: %s",
                    path.string().c_str(), exception.what());
            }
        }

        size_t const offered = topics.size();
        size_t const accepted = SetBarrensExternalTopics(std::move(topics));
        sLog.outString("[AzerothVoices][CULTURE] Loaded %u/%u Barrens topics, %u style lines, %u inspirations from %u files in %s; parse failures=%u.",
            static_cast<unsigned>(accepted), static_cast<unsigned>(offered),
            static_cast<unsigned>(m_chatCultureStyleLines.size()), static_cast<unsigned>(m_chatCultureInspirations.size()),
            static_cast<unsigned>(loadedFiles), directory.string().c_str(), static_cast<unsigned>(failures));
        }
        catch (std::exception const& exception)
        {
            sLog.outError("[AzerothVoices][CULTURE] Chat culture directory scan failed for %s: %s",
                m_config->chatCultureDirectory.c_str(), exception.what());
        }
    }

    std::vector<std::string> Manager::SampleChatCulture(std::vector<std::string> const& pool, uint32_t count) const
    {
        if (pool.empty() || count == 0)
            return {};
        std::vector<size_t> indices(pool.size());
        for (size_t i = 0; i < indices.size(); ++i)
            indices[i] = i;
        std::shuffle(indices.begin(), indices.end(), RandomEngine());
        std::vector<std::string> result;
        for (size_t i = 0; i < indices.size() && result.size() < count; ++i)
            result.push_back(pool[indices[i]]);
        return result;
    }

    std::string Manager::PickChatCultureTopic() const
    {
        if (!m_config->chatCultureTopicChance || !Roll(m_config->chatCultureTopicChance))
            return "";
        std::vector<BarrensCuratedTopic> const& topics = GetBarrensCuratedTopics();
        // Generic theme lists make small models invent mechanics; a concrete real talking point keeps them grounded.
        bool const useInspiration = !m_chatCultureInspirations.empty() && (topics.empty() || Roll(30));
        if (useInspiration)
            return "Post one casual public chat message about this thing real players have been joking or "
                "arguing about: " + Pick(m_chatCultureInspirations) + ". Give your own take or joke; stay on it.";
        if (topics.empty())
            return "";
        BarrensCuratedTopic const& topic = topics[RandomUInt(0, static_cast<uint32_t>(topics.size() - 1))];
        std::string instruction = "Post one casual public chat message on this topic real players joke about: " +
            topic.premise + ".";
        if (!topic.variants.empty())
            instruction += " A real player might open with: \"" + Pick(topic.variants) +
                "\". Riff on it in your own words; do not copy it.";
        return instruction;
    }

    namespace
    {
        /**
         * @brief An item as players see it: the random suffix ("of the Owl") belongs to the name and to the link.
         */
        bool DescribeDirectorItem(ItemPrototype const* proto, int32_t randomPropertyId, DirectorItem& out)
        {
            if (!proto || proto->Name1.empty())
                return false;
            out.name = proto->Name1;
            out.id = proto->ItemId;
            out.quality = proto->Quality;
            out.randomPropertyId = randomPropertyId;
            out.requiredLevel = proto->RequiredLevel;
            out.itemLevel = proto->ItemLevel;
            out.bindOnEquip = proto->Bonding == BIND_WHEN_EQUIPPED;
            out.vendorPrice = proto->SellPrice;
            if (randomPropertyId > 0)
            {
                ItemRandomPropertiesEntry const* suffix = sItemRandomPropertiesStore.LookupEntry(static_cast<uint32_t>(randomPropertyId));
                if (!suffix || !suffix->nameSuffix[0] || !*suffix->nameSuffix[0])
                    return false;
                out.name += " ";
                out.name += suffix->nameSuffix[0];
            }
            else if (proto->RandomProperty)
                return false;
            return true;
        }

        /**
         * @brief Gear people brag about and buy: blue or purple weapons and armor that bind when equipped.
         */
        bool IsDirectorHighEndOffer(ItemPrototype const* proto)
        {
            if (!proto || proto->Bonding != BIND_WHEN_EQUIPPED ||
                (proto->Class != ITEM_CLASS_WEAPON && proto->Class != ITEM_CLASS_ARMOR))
                return false;
            // Low blues are clutter; the posts that make a player want the item are late blues and any purple.
            return (proto->Quality == ITEM_QUALITY_RARE && proto->ItemLevel >= 35) ||
                (proto->Quality == ITEM_QUALITY_EPIC && proto->ItemLevel >= 20);
        }
    }

    std::vector<std::string> Manager::CollectDirectorAuctions(Player* anchor, std::vector<DirectorItem>& items,
                                                              std::vector<DirectorItem>& offers, bool withPrices)
    {
        items.clear();
        offers.clear();
        m_directorAuctionPrices.clear();
        std::vector<std::string> out;
        AuctionHouseEntry const* house = anchor ? AuctionHouseMgr::GetAuctionHouseEntry(anchor) : nullptr;
        AuctionHouseObject* auctions = house ? sAuctionMgr.GetAuctionsMap(house) : nullptr;
        if (!auctions)
            return out;
        std::vector<DirectorItem> listed;
        std::set<std::string> seen;
        std::set<std::string> seenOffers;
        for (auto const& entry : *auctions->GetAuctions())
        {
            AuctionEntry const* auction = entry.second;
            if (!auction || !auction->buyout)
                continue;
            ItemPrototype const* proto = sObjectMgr.GetItemPrototype(auction->itemTemplate);
            Item* const item = sAuctionMgr.GetAItem(auction->itemGuidLow);
            DirectorItem described;
            if (!proto || !item || !DescribeDirectorItem(proto, item->GetItemRandomPropertyId(), described))
                continue;
            uint32_t const each = auction->buyout / std::max<uint32_t>(1, item->GetCount());
            uint32_t& lowest = m_directorAuctionPrices[proto->ItemId];
            if (!lowest || each < lowest)
                lowest = each;
            described.buyout = auction->buyout;
            described.holder = ObjectGuid(HIGHGUID_PLAYER, auction->owner).GetRawValue();
            if (IsDirectorHighEndOffer(proto) && seenOffers.insert(described.name).second)
                offers.push_back(described);
            // Price checks are for gear people wonder about, not meat or cloth.
            bool const worthAsking = (proto->Quality >= ITEM_QUALITY_UNCOMMON &&
                (proto->Class == ITEM_CLASS_WEAPON || proto->Class == ITEM_CLASS_ARMOR)) || proto->Quality >= ITEM_QUALITY_RARE;
            if (worthAsking && listed.size() < 400 && seen.insert(described.name).second)
                listed.push_back(described);
        }
        std::shuffle(listed.begin(), listed.end(), RandomEngine());
        for (size_t i = 0; i < listed.size() && out.size() < 10; ++i)
        {
            uint32_t const gold = listed[i].buyout / 10000, silver = (listed[i].buyout / 100) % 100;
            // Bot auction prices are often silly for low items; only blue and better get a quoted price.
            if (withPrices && listed[i].quality >= 3)
                out.push_back("[" + listed[i].name + "] buyout " + (gold ? std::to_string(gold) + "g " : "") + std::to_string(silver) + "s");
            else
                out.push_back("[" + listed[i].name + "]");
            items.push_back(listed[i]);
        }
        return out;
    }

    void Manager::ObserveDirectorSignal(InboundSignal const& signal, Player* player)
    {
        auto const now = Clock::now();
        bool const bot = Script_IsAIControlled(player);
        if (signal.kind == InboundSignal::Kind::Chat)
        {
            if (bot || signal.scope != ChatScope::World || signal.message.empty())
                return;
            m_directorHistory.push_back({ player->GetName(), signal.message, now, true });
            while (m_directorHistory.size() > 40)
                m_directorHistory.pop_front();
            m_directorRealPlayerSpoke = true;
            if (m_config->directorGrounded)
                MaybeAnswerDirectorPriceCheck(signal.message, signal.playerGuid, 6 + static_cast<uint32_t>(m_directorRng() % 15));
            auto const soon = now + std::chrono::seconds(m_config->directorReactDelaySeconds);
            if (!m_directorPendingRequest && m_nextDirectorTick > soon)
                m_nextDirectorTick = soon;
            return;
        }
        if (signal.kind != InboundSignal::Kind::Event)
            return;
        std::string area, zone, mapName;
        uint32_t mapId = 0, areaId = 0, zoneId = 0;
        std::string const who = std::string(player->GetName()) + " (level " + std::to_string(player->GetLevel()) + " " +
            ClassName(player->GetClass()) + ")";
        std::string text;
        uint32_t const level = player->GetLevel();
        if (bot && signal.eventName == "level_up")
        {
            m_directorDings.emplace_back(signal.playerGuid, level);
            while (m_directorDings.size() > 30)
                m_directorDings.pop_front();
        }
        // A thousand bots generate constant noise; only rare or real-player moments become channel topics.
        if (signal.eventName == "died" && (!bot || (level >= 30 && Roll(15))))
        {
            FillLocation(player, area, zone, mapName, mapId, areaId, zoneId);
            text = who + " died" + (zone.empty() ? "" : " in " + zone);
        }
        else if (signal.eventName == "level_up" && (!bot || level == 60 || (level % 10 == 0 && Roll(40))))
            text = std::string(player->GetName()) + " reached level " + std::to_string(level);
        else if (signal.eventName == "epic_item" && !signal.message.empty())
            text = who + " looted epic [" + signal.message.substr(0, signal.message.rfind(" x")) + "]";
        else if (signal.eventName == "rare_item" && !bot && !signal.message.empty())
            text = who + " looted [" + signal.message.substr(0, signal.message.rfind(" x")) + "]";
        else if (signal.eventName == "player_defeated" && !signal.message.empty() && (!bot || Roll(20)))
            text = who + " killed " + signal.message + " in world PvP";
        else if (signal.eventName == "duel_won" && !bot && !signal.message.empty())
            text = std::string(player->GetName()) + " won a duel against " + signal.message;
        if (text.empty())
            return;
        m_directorEvents.emplace_back(now, text);
        while (m_directorEvents.size() > 12)
            m_directorEvents.pop_front();
    }

    void Manager::RunDirector()
    {
        auto const now = Clock::now();
        std::mt19937& rng = m_directorRng;
        uint32_t const jitter = m_config->directorIntervalSeconds / 6;
        m_nextDirectorTick = now + std::chrono::seconds(m_config->directorIntervalSeconds - jitter +
            static_cast<uint32_t>(rng() % (2 * jitter + 1)));
        if (m_directorPendingRequest)
        {
            if (now - m_directorPendingSince < std::chrono::seconds(120))
                return;
            m_directorPendingRequest = 0;
        }
        Player* audience = FindOnlineRealPlayer();
        if (!audience)
            return;

        std::vector<Player*> eligible;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (!player || !player->IsInWorld() || !player->IsAlive() || !Script_IsAIControlled(player))
                    continue;
                if (m_config->disableRepliesInCombat && player->IsInCombat())
                    continue;
                if (!HasRealPlayerAudience(player, ChatScope::World, m_config->worldChannelName, 0.0f))
                    continue;
                // World chat belongs to one faction; the other side's regulars would read as a mixed channel.
                if (player->GetTeam() != audience->GetTeam())
                    continue;
                eligible.push_back(player);
            }
        }
        if (eligible.size() < 3)
            return;

        // The same bots stay the channel's regulars for as long as they are online: a stable cast, not random strangers.
        std::vector<DirectorPersona> regulars;
        for (Player* player : eligible)
            regulars.push_back(DirectorPersonaFor(player));
        std::sort(regulars.begin(), regulars.end(), [](DirectorPersona const& a, DirectorPersona const& b) {
            return (a.guid * 0x9E3779B97F4A7C15ULL) < (b.guid * 0x9E3779B97F4A7C15ULL);
        });
        if (regulars.size() > m_config->directorRegulars)
            regulars.resize(m_config->directorRegulars);
        m_directorRegulars = regulars;

        bool const grounded = m_config->directorGrounded;
        std::vector<DirectorItem> items;
        std::vector<std::string> const auctions = CollectDirectorAuctions(audience, items, m_directorAuctionOffers, !grounded);
        m_directorPlannedDelays.clear();
        uint32_t const groundedLines = grounded ? PlanDirectorGroundedLines(eligible, regulars) : 0;

        std::vector<std::string> events;
        while (!m_directorEvents.empty() && now - m_directorEvents.front().first > std::chrono::minutes(3))
            m_directorEvents.pop_front();
        // Nobody in World can see another player's death, kill or loot; grounded posts only react to what reached the channel.
        if (!grounded)
            for (auto const& e : m_directorEvents)
                events.push_back(e.second);
        m_directorEvents.clear();
        bool const realSpoke = m_directorRealPlayerSpoke;
        m_directorRealPlayerSpoke = false;

        uint32_t count = SampleDirectorMessageCount(rng, !events.empty(), realSpoke);
        if (grounded)
        {
            // Code posts take at most half of the minute's volume, so the talk between them never dries up.
            count -= std::min(groundedLines, count / 2);
            if (realSpoke)
                count = std::max<uint32_t>(count, 2);
        }
        if (count == 0)
        {
            sLog.outString("[AzerothVoices][DIRECTOR] quiet minute for the model, %u grounded lines", groundedLines);
            return;
        }

        std::vector<DirectorPersona> pool;
        std::vector<double> weights;
        for (DirectorPersona const& p : regulars)
        {
            // Whoever talked a lot in the last ten minutes steps back, so the loud regulars do not own the channel.
            size_t spoke = 0;
            auto const own = m_directorSpeakerLines.find(p.guid);
            if (own != m_directorSpeakerLines.end())
                for (auto const& line : own->second)
                    spoke += now - line.first < std::chrono::minutes(10) ? 1 : 0;
            weights.push_back(static_cast<double>(p.activity * p.activity) / static_cast<double>((1 + spoke) * (1 + spoke)));
        }
        size_t const want = std::min<size_t>(regulars.size(), 2 * count + 2);
        for (size_t guard = 0; pool.size() < want && guard < want * 20; ++guard)
        {
            std::discrete_distribution<size_t> pick(weights.begin(), weights.end());
            size_t const i = pick(rng);
            if (weights[i] <= 0.0)
                continue;
            pool.push_back(regulars[i]);
            weights[i] = 0.0;
        }

        std::vector<DirectorHistoryEntry> history(m_directorHistory.begin(), m_directorHistory.end());
        ChatRequest request;
        request.id = m_nextRequestId++;
        request.kind = RequestKind::DirectorMinute;
        request.priority = RequestPriority::Ambient;
        request.trigger = "director";
        request.maxTokensOverride = m_config->directorMaxTokens;
        request.systemPrompt = BuildDirectorSystemPrompt(grounded);
        // Lines and ideas about Blizzard drama or server trouble pull the channel toward complaints the owner does not want.
        auto calm = [](std::vector<std::string> const& pool) {
            std::vector<std::string> out;
            for (std::string const& x : pool)
            {
                std::string const l = Lower(x);
                if (l.find("blizz") == std::string::npos && l.find("forever") == std::string::npos &&
                    l.find("lawsuit") == std::string::npos && l.find("exploit") == std::string::npos &&
                    l.find("streamer") == std::string::npos && l.find("retail") == std::string::npos &&
                    !IsDirectorServerComplaint(x))
                    out.push_back(x);
            }
            return out;
        };
        request.userPrompt = BuildDirectorUserPrompt(pool, history, now, events, auctions,
            SampleChatCulture(calm(m_chatCultureStyleLines), 8), SampleChatCulture(calm(m_chatCultureInspirations), 3), count);
        request.created = now;
        uint64_t const id = request.id;
        if (!Enqueue(std::move(request)))
        {
            sLog.outError("[AzerothVoices][DIRECTOR] request could not be queued");
            return;
        }
        m_directorPool = std::move(pool);
        m_directorItems = std::move(items);
        m_directorPendingRequest = id;
        m_directorPendingSince = now;
        sLog.outString("[AzerothVoices][DIRECTOR] asked for %u lines, %u speakers, %u events, %u grounded lines%s",
            count, static_cast<unsigned>(m_directorPool.size()), static_cast<unsigned>(events.size()), groundedLines,
            realSpoke ? ", after a real player's message" : "");
    }

    void Manager::HandleDirectorCompletion(ChatCompletion const& completion)
    {
        if (completion.request.id != m_directorPendingRequest)
            return;
        m_directorPendingRequest = 0;
        if (!completion.success)
        {
            sLog.outError("[AzerothVoices][DIRECTOR] request failed: %s", completion.error.c_str());
            return;
        }
        std::vector<DirectorLine> lines;
        if (!ParseDirectorResponse(completion.responseText, lines))
        {
            sLog.outError("[AzerothVoices][DIRECTOR] unparseable reply (%u chars)",
                static_cast<unsigned>(completion.responseText.size()));
            return;
        }
        std::sort(lines.begin(), lines.end(), [](DirectorLine const& a, DirectorLine const& b) {
            return a.delaySeconds < b.delaySeconds;
        });
        std::vector<std::string> recent;
        for (DirectorHistoryEntry const& h : m_directorHistory)
            recent.push_back(h.text);

        auto const now = Clock::now();
        // What a reaction can answer: channel lines from the last two minutes and the lines kept this minute.
        std::vector<std::string> fresh;
        for (DirectorHistoryEntry const& h : m_directorHistory)
            if (now - h.at < std::chrono::minutes(2))
                fresh.push_back(h.text);
        uint32_t lastDelay = 0;
        uint64_t lastSpeaker = 0;
        size_t kept = 0;
        bool questionThisMinute = false;
        for (DirectorLine const& line : lines)
        {
            auto persona = std::find_if(m_directorPool.begin(), m_directorPool.end(), [&](DirectorPersona const& p) {
                return Lower(p.name) == Lower(line.speaker);
            });
            if (persona == m_directorPool.end() || persona->guid == lastSpeaker)
                continue;
            bool turtleGone = false;
            std::string clean = FixDirectorTurtleTense(
                CleanDirectorLine(line.text, persona->name, m_config->directorMaxCharacters), turtleGone);
            if (turtleGone)
                continue;
            clean = CalmDirectorShouting(clean);
            auto& ownLines = m_directorSpeakerLines[persona->guid];
            while (!ownLines.empty() && now - ownLines.front().first > std::chrono::minutes(30))
                ownLines.pop_front();
            std::vector<std::string> ownRecent;
            size_t ownLastTen = 0;
            for (auto const& own : ownLines)
            {
                ownRecent.push_back(own.second);
                ownLastTen += now - own.first < std::chrono::minutes(10) ? 1 : 0;
            }
            if (ownLastTen >= 2 || IsDirectorSelfRepeat(clean, ownRecent) || IsDirectorRaidTalkBelowLevel(clean, persona->level) ||
                IsDirectorWrongOwnLevel(clean, persona->level) || IsDirectorPrivateLife(clean) || IsDirectorSpecClaim(clean))
                continue;
            // Lines that were once prompt examples get parroted word for word by every regular.
            static std::vector<std::string> const parroted = { "turtle is just peak vanilla",
                "blizzard will never understand how good turtlewow feels" };
            if (IsDirectorNearDuplicate(clean, parroted))
                continue;
            // Old memes are seasoning: one in eight minutes channel-wide, the same one at most every 25 minutes.
            std::string const meme = DirectorMemeFamily(clean);
            if (!meme.empty())
            {
                while (!m_directorMemes.empty() && now - m_directorMemes.front().first > std::chrono::minutes(30))
                    m_directorMemes.pop_front();
                // The same meme, Turtle praise included, at most once in half an hour.
                bool const tooSoon = std::any_of(m_directorMemes.begin(), m_directorMemes.end(), [&](auto const& m) {
                    return now - m.first < std::chrono::minutes(8) || m.second == meme;
                });
                if (tooSoon)
                    continue;
            }
            std::vector<std::string> const nearby(fresh.size() > 3 ? fresh.end() - 3 : fresh.begin(), fresh.end());
            if (clean.empty() || IsDirectorServerComplaint(clean) || IsDirectorBlizzardComplaint(clean) ||
                IsDirectorClassBashing(clean) || IsDirectorDirectionsQuestion(clean) ||
                IsDirectorNearDuplicate(clean, recent) || IsDirectorRoleComplaint(clean) || IsDirectorInsult(clean) || IsDirectorVagueBrag(clean) ||
                IsDirectorUnprovokedReaction(clean, nearby) ||
                (m_config->directorGrounded && IsDirectorTradeOrGroupPost(clean)))
                continue;
            Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(persona->guid));
            if (!bot || !bot->IsInWorld() || !bot->IsAlive())
                continue;
            // One question a minute channel-wide and one per regular per 15 minutes keeps it from becoming a help desk.
            if (clean.find('?') != std::string::npos)
            {
                auto last = m_directorLastQuestion.find(persona->guid);
                if (questionThisMinute || (last != m_directorLastQuestion.end() && now - last->second < std::chrono::minutes(15)))
                    continue;
                questionThisMinute = true;
                m_directorLastQuestion[persona->guid] = now;
            }
            recent.push_back(clean);
            fresh.push_back(clean);
            uint32_t delay = std::max<uint32_t>(line.delaySeconds, kept == 0 ? 2u : lastDelay + 3u);
            // Step around the posts code already placed this minute, so two lines never land in the same second.
            for (int guard = 0; guard < 8; ++guard)
            {
                bool clash = false;
                for (uint32_t used : m_directorPlannedDelays)
                    if ((delay > used ? delay - used : used - delay) < 3)
                        clash = true;
                if (!clash)
                    break;
                delay += 3;
            }
            lastDelay = delay;
            lastSpeaker = persona->guid;

            std::string body = VaryDirectorPriceCheck(FixDirectorGroupCounts(BracketDirectorItems(clean, m_directorItems),
                m_nextRequestId), persona->guid);
            std::string const lowBody = Lower(body);
            bool const priceCheck = lowBody.rfind("pc ", 0) == 0 || lowBody.find(" pc ") != std::string::npos ||
                lowBody.find("price check") != std::string::npos || lowBody.find("how much") != std::string::npos ||
                lowBody.find("worth") != std::string::npos || lowBody.find("go for") != std::string::npos ||
                lowBody.find("sell for") != std::string::npos;
            // A price check must name a listed item worth asking about; "is zf worth it" is not a price check.
            bool const explicitCheck = lowBody.rfind("pc ", 0) == 0 || lowBody.find(" pc ") != std::string::npos ||
                lowBody.find("price check") != std::string::npos || lowBody.find('[') != std::string::npos;
            if (priceCheck && explicitCheck && std::none_of(m_directorItems.begin(), m_directorItems.end(), [&](DirectorItem const& item) {
                    return lowBody.find(Lower("[" + item.name + "]")) != std::string::npos; }))
                continue;
            if (lowBody.rfind("wts", 0) == 0 || lowBody.rfind("wtb", 0) == 0 || lowBody.find(" wts ") != std::string::npos)
            {
                bool quotable = false;
                for (DirectorItem const& item : m_directorItems)
                    if (item.quality >= 3 && lowBody.find(Lower("[" + item.name + "]")) != std::string::npos)
                        quotable = true;
                if (!quotable)
                    body = StripDirectorPrices(body);
            }
            if (!ScheduleDirectorLine(*persona, body, delay, m_directorItems, false))
                continue;
            ownLines.emplace_back(now, clean);
            if (!meme.empty())
                m_directorMemes.emplace_back(now, meme);
            if (m_config->directorGrounded)
                MaybeAnswerDirectorPriceCheck(body, persona->guid, delay + 6 + static_cast<uint32_t>(m_directorRng() % 15));
            ++kept;
        }
        sLog.outString("[AzerothVoices][DIRECTOR] reply %u ms: %u lines, %u scheduled",
            static_cast<unsigned>(completion.elapsedMilliseconds), static_cast<unsigned>(lines.size()),
            static_cast<unsigned>(kept));
    }

    void Manager::OnDirectorDelivered(ChatRequest const& request, std::string const& text)
    {
        m_directorHistory.push_back({ request.actor.name, text, Clock::now(), false });
        while (m_directorHistory.size() > 40)
            m_directorHistory.pop_front();
        sLog.outString("[AzerothVoices][DIRECTOR] %s: %s", request.actor.name.c_str(), text.c_str());
    }

    DirectorPersona Manager::DirectorPersonaFor(Player* player) const
    {
        DirectorPersona p = BuildDirectorPersona(player->GetObjectGuid().GetRawValue(), player->GetName(),
            ClassName(player->GetClass()), player->GetLevel());
        p.horde = player->GetTeam() == HORDE;
        std::string area, mapName;
        uint32_t mapId = 0, areaId = 0, zoneId = 0;
        FillLocation(player, area, p.zone, mapName, mapId, areaId, zoneId);
        std::vector<std::string> quests;
        for (uint16_t slot = 0; slot < MAX_QUEST_LOG_SIZE; ++slot)
            if (Quest const* quest = sObjectMgr.GetQuestTemplate(GetPlayerQuestSlotQuestId(player, slot)))
                quests.push_back(quest->GetTitle());
        // The quest a regular talks about changes every ten minutes, not every line.
        if (!quests.empty())
            p.quest = quests[(p.guid + static_cast<uint64_t>(std::time(nullptr) / 600)) % quests.size()];
        return p;
    }

    bool Manager::DirectorMapLevels(uint32_t mapId, uint32_t& minLevel, uint32_t& maxLevel)
    {
        if (m_directorMapLevels.empty())
        {
            // One pass over every spawn, once: elite creature levels per map.
            std::unordered_map<uint32_t, std::vector<uint32_t>> levels;
            auto collect = [&](CreatureDataPair const& pair) {
                CreatureInfo const* info = sObjectMgr.GetCreatureTemplate(pair.second.creature_id[0]);
                if (info && info->rank >= CREATURE_ELITE_ELITE && info->rank <= CREATURE_ELITE_WORLDBOSS)
                    levels[pair.second.position.mapId].push_back(info->level_max);
                return false;
            };
            sObjectMgr.DoCreatureData(collect);
            for (auto& entry : levels)
            {
                std::vector<uint32_t>& v = entry.second;
                std::sort(v.begin(), v.end());
                uint32_t const low = v[v.size() / 10], high = v[v.size() * 9 / 10];
                // Players start a dungeon a little below its trash and leave around the bosses' level.
                m_directorMapLevels[entry.first] = { low > 3 ? low - 2 : low, high + 1 };
            }
            m_directorMapLevels.emplace(0xFFFFFFFFu, std::make_pair(0u, 0u));
        }
        auto it = m_directorMapLevels.find(mapId);
        if (it == m_directorMapLevels.end() || !it->second.first)
            return false;
        minLevel = it->second.first;
        maxLevel = it->second.second;
        return true;
    }

    bool Manager::ScheduleDirectorLine(DirectorPersona const& persona, std::string const& body, uint32_t delaySeconds,
                                       std::vector<DirectorItem> const& items, bool exactTyping)
    {
        Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(persona.guid));
        if (body.empty() || !bot || !bot->IsInWorld() || !bot->IsAlive())
            return false;
        auto const now = Clock::now();
        ScheduledLine scheduled;
        scheduled.request.id = m_nextRequestId++;
        scheduled.request.kind = RequestKind::Dialogue;
        scheduled.request.actor = SnapshotBot(bot);
        scheduled.request.scope = ChatScope::World;
        scheduled.request.channelName = m_config->worldChannelName;
        scheduled.request.trigger = "director";
        scheduled.request.directorLine = true;
        scheduled.request.created = now;
        scheduled.due = now + std::chrono::seconds(delaySeconds);
        scheduled.request.expires = scheduled.due + std::chrono::seconds(30);
        DirectorPersona style = persona;
        // Trade and group posts are pasted, not typed: no typos, no emotes, no "!!".
        if (exactTyping)
        {
            style.typos = 0;
            style.punct = 0;
            style.emote.clear();
            if (style.casing == 3)
                style.casing = 0;
        }
        scheduled.text = LinkDirectorItems(RenderDirectorStyle(body, style, scheduled.request.id ^ persona.guid), items);
        scheduled.firstLine = true;
        scheduled.lastLine = true;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_latestRequestByActor[persona.guid] = scheduled.request.id;
        }
        m_scheduled.push_back(std::move(scheduled));
        return true;
    }

    void Manager::MaybeAnswerDirectorPriceCheck(std::string const& text, uint64_t askerGuid, uint32_t delaySeconds)
    {
        std::string const low = Lower(text);
        bool const asks = low.rfind("pc ", 0) == 0 || low.find(" pc ") != std::string::npos ||
            low.find("price check") != std::string::npos || low.find("how much") != std::string::npos ||
            low.find("worth") != std::string::npos || low.find("go for") != std::string::npos ||
            low.find("sell for") != std::string::npos;
        if (!asks || m_directorRegulars.size() < 2 || m_directorRng() % 100 >= 55)
            return;
        uint32_t itemId = 0;
        size_t const link = text.find("|Hitem:");
        if (link != std::string::npos)
            itemId = static_cast<uint32_t>(std::strtoul(text.c_str() + link + 7, nullptr, 10));
        else
            for (DirectorItem const& item : m_directorItems)
                if (low.find(Lower("[" + item.name + "]")) != std::string::npos)
                    itemId = item.id;
        auto const price = m_directorAuctionPrices.find(itemId);
        ItemPrototype const* proto = itemId ? sObjectMgr.GetItemPrototype(itemId) : nullptr;
        // Bot auction prices are only believable for blue and better items.
        if (price == m_directorAuctionPrices.end() || !price->second || !proto || proto->Quality < ITEM_QUALITY_RARE)
            return;
        std::vector<DirectorPersona const*> able;
        for (DirectorPersona const& p : m_directorRegulars)
            if (p.guid != askerGuid)
                able.push_back(&p);
        if (!able.empty())
            ScheduleDirectorLine(*able[m_directorRng() % able.size()], RenderDirectorPriceAnswer(price->second, m_directorRng()),
                delaySeconds, {}, false);
    }

    void Manager::AdvertDirectorGroup(DirectorGroup const& group, DirectorPersona const& leader, bool withdraw)
    {
        if (!m_config || !m_config->partyFinderBotPosts || group.size > 5)
            return;
        Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(group.leader));
        if (!bot)
            return;
        BotGroupAdvert ad;
        ad.kind = withdraw ? BOT_GROUP_ADVERT_WITHDRAW : group.solo ? BOT_GROUP_ADVERT_LFG : BOT_GROUP_ADVERT_LFM;
        for (DirectorDungeon const& d : m_directorDungeons)
            if (d.key == group.dungeonKey)
            {
                ad.mapId = d.mapId;
                ad.minLevel = static_cast<uint8>(d.minLevel);
                ad.maxLevel = static_cast<uint8>(d.maxLevel);
                break;
            }
        ad.label = group.alias;
        ad.size = static_cast<uint8>(group.size);
        ad.have = static_cast<uint8>(group.have);
        ad.needTanks = static_cast<uint8>(group.needTanks);
        ad.needHealers = static_cast<uint8>(group.needHealers);
        ad.needDamage = static_cast<uint8>(group.needDamage);
        if (!withdraw)
        {
            DirectorRole const own = DirectorRoleFor(leader.guid, leader.className);
            ad.role = own == DirectorRole::Tank ? 1 : own == DirectorRole::Healer ? 2 : 3;
        }
        ad.ttlSec = 300;
        sScriptMgr.OnBotGroupAdvert(bot, ad);
    }

    bool Manager::GroupWhisperClaimed(std::string const& targetName)
    {
        Player* bot = ObjectAccessor::FindPlayerByName(targetName.c_str());
        if (!bot || !Script_IsAIControlled(bot))
            return false;
        BotGroupAdvert query;
        query.kind = BOT_GROUP_ADVERT_QUERY;
        return sScriptMgr.OnBotGroupAdvert(bot, query);
    }

    bool Manager::ForwardPlayerGroupPost(Player* speaker, std::string const& message)
    {
        std::vector<GroupPostDungeon> list;
        list.reserve(m_directorDungeons.size());
        for (DirectorDungeon const& d : m_directorDungeons)
        {
            GroupPostDungeon g;
            for (std::string const& n : d.names)
                g.names.push_back(Lower(n));
            g.size = d.size;
            list.push_back(std::move(g));
        }
        GroupPost const post = ParseGroupPost(message, list);
        if (!post.kind)
            return false;
        uint64_t const guid = speaker->GetObjectGuid().GetRawValue();
        auto const now = Clock::now();
        // A real poster pastes his line every minute or so; the bots answer the first paste, then a fresh one.
        auto last = m_partyFinderPostAt.find(guid);
        if (last != m_partyFinderPostAt.end() && now - last->second < std::chrono::seconds(90))
            return true;
        m_partyFinderPostAt[guid] = now;
        BotGroupAdvert ad;
        ad.kind = post.kind == 1 ? BOT_GROUP_ADVERT_PLAYER_LFM : BOT_GROUP_ADVERT_PLAYER_LFG;
        ad.label = post.label;
        if (post.dungeon >= 0)
        {
            DirectorDungeon const& d = m_directorDungeons[static_cast<size_t>(post.dungeon)];
            ad.mapId = d.mapId;
            ad.minLevel = static_cast<uint8>(d.minLevel);
            ad.maxLevel = static_cast<uint8>(d.maxLevel);
        }
        ad.size = static_cast<uint8>(std::min<uint32_t>(40, post.size));
        uint32_t const missing = std::max<uint32_t>(1, post.missing);
        ad.have = static_cast<uint8>(ad.size > missing ? ad.size - missing : 1);
        ad.needTanks = static_cast<uint8>(post.needTanks);
        ad.needHealers = static_cast<uint8>(post.needHealers);
        ad.needDamage = static_cast<uint8>(post.needDamage);
        ad.role = post.role;
        ad.ttlSec = 240;
        bool const taken = sScriptMgr.OnBotGroupAdvert(speaker, ad);
        sLog.outString("[AzerothVoices][PARTY] %s posted %s %s missing %u: %s", speaker->GetName(),
            post.kind == 1 ? "lfm" : "lfg", post.label.empty() ? "-" : post.label.c_str(), missing,
            taken ? "bots will answer" : "not taken (bot module off?)");
        return true;
    }

    uint32_t Manager::PlanDirectorGroundedLines(std::vector<Player*> const& eligible, std::vector<DirectorPersona> const& regulars)
    {
        auto const now = Clock::now();
        std::mt19937& rng = m_directorRng;
        auto between = [&](uint32_t lo, uint32_t hi) { return lo + static_cast<uint32_t>(rng() % (hi - lo + 1)); };
        auto seconds = [&](uint32_t lo, uint32_t hi) { return std::chrono::seconds(between(lo, hi)); };
        if (m_directorDungeons.empty())
        {
            m_directorDungeons = BuildDirectorDungeons([this](uint32_t mapId, uint32_t& lo, uint32_t& hi) {
                return DirectorMapLevels(mapId, lo, hi);
            });
            for (DirectorDungeon const& d : m_directorDungeons)
                sLog.outString("[AzerothVoices][DIRECTOR] dungeon %s (map %u): levels %u-%u, %u players", d.key.c_str(), d.mapId,
                    d.minLevel, d.maxLevel, d.size);
        }
        // Spread the first posts after a restart instead of every kind landing in the first minute.
        if (m_directorNextGroup == Clock::time_point{})
        {
            m_directorNextGroup = now + seconds(0, 60);
            m_directorNextOffer = now + seconds(30, 180);
            m_directorNextGuildAd = now + seconds(240, 720);
            m_directorNextQuestQuestion = now + seconds(180, 600);
        }
        std::unordered_map<uint64_t, DirectorPersona const*> cast;
        for (DirectorPersona const& p : regulars)
            cast[p.guid] = &p;
        std::unordered_map<uint64_t, Player*> online;
        for (Player* p : eligible)
            online[p->GetObjectGuid().GetRawValue()] = p;
        // Leaders picked for a real player's level are rarely among the regulars; they join the cast for their group's
        // reposts. Reserved so the cast's pointers stay valid when one more is added below.
        std::vector<DirectorPersona> guests;
        guests.reserve(m_directorGroups.size() + 1);
        for (DirectorGroup const& g : m_directorGroups)
            if (!cast.count(g.leader) && online.count(g.leader))
            {
                guests.push_back(DirectorPersonaFor(online[g.leader]));
                cast[g.leader] = &guests.back();
            }

        uint32_t scheduled = 0;
        uint32_t const cap = 4;
        std::vector<DirectorItem> const noItems;
        auto pickDelay = [&]() {
            for (int attempt = 0; attempt < 12; ++attempt)
            {
                uint32_t const d = between(2, 52);
                bool clash = false;
                for (uint32_t used : m_directorPlannedDelays)
                    if ((d > used ? d - used : used - d) < 5)
                        clash = true;
                if (!clash)
                    return d;
            }
            return between(2, 52);
        };
        auto post = [&](DirectorPersona const& who, std::string const& body, uint32_t delay,
                        std::vector<DirectorItem> const& items, bool exact) {
            if (!ScheduleDirectorLine(who, body, delay, items, exact))
                return false;
            m_directorPlannedDelays.push_back(delay);
            ++scheduled;
            return true;
        };
        auto busy = [&](uint64_t guid) {
            for (DirectorGroup const& g : m_directorGroups)
                if (g.leader == guid)
                    return true;
            for (DirectorOffer const& o : m_directorOffers)
                if (o.seller == guid)
                    return true;
            return false;
        };
        std::vector<DirectorPersona const*> shuffled;
        for (DirectorPersona const& p : regulars)
            shuffled.push_back(&p);
        std::shuffle(shuffled.begin(), shuffled.end(), rng);

        // Groups: reposted by the same leader with updated needs until they fill or the leader gives up.
        for (auto it = m_directorGroups.begin(); it != m_directorGroups.end();)
        {
            if (cast.count(it->leader))
                it->lastSeen = now;
            // A player answered the post and the bot module built the group: it stops posting.
            bool taken = false;
            if (Player* lead = ObjectAccessor::FindPlayer(ObjectGuid(it->leader)))
                if (Group* grp = lead->GetGroup())
                    for (Group::MemberSlot const& slot : grp->GetMemberSlots())
                        if (Player* member = ObjectAccessor::FindPlayer(slot.guid))
                            if (!Script_IsAIControlled(member))
                                taken = true;
            if (taken || now >= it->endsAt || now - it->lastSeen > std::chrono::minutes(5))
            {
                if (!taken)
                    AdvertDirectorGroup(*it, DirectorPersona{}, true);
                it = m_directorGroups.erase(it);
            }
            else
                ++it;
        }
        for (DirectorGroup& g : m_directorGroups)
        {
            auto const who = cast.find(g.leader);
            if (scheduled >= cap || now < g.nextPost || who == cast.end())
                continue;
            if (g.posts > 0 && !g.solo && rng() % 100 < 55)
                GrowDirectorGroup(g, rng());
            if (!post(*who->second, RenderDirectorGroupPost(g, *who->second, rng()), pickDelay(), noItems, true))
                continue;
            AdvertDirectorGroup(g, *who->second, false);
            ++g.posts;
            g.nextPost = now + (g.size >= 20 ? seconds(120, 240) : seconds(90, 200));
            // One last call for the final spot, then the group is full and stops posting.
            if (g.have + 1 >= g.size && g.posts >= 2)
                g.endsAt = std::min(g.endsAt, g.nextPost - std::chrono::seconds(1));
        }
        if (scheduled < cap && now >= m_directorNextGroup && m_directorGroups.size() < 3)
        {
            m_directorNextGroup = now + seconds(60, 180);
            auto start = [&](DirectorPersona const& p, DirectorDungeon const& d) {
                bool const solo = d.size == 5 && rng() % 100 < 30;
                DirectorGroup g = StartDirectorGroup(d, p, solo, rng());
                g.lastSeen = now;
                g.endsAt = now + (solo ? seconds(150, 330) : seconds(360, 840));
                if (!post(p, RenderDirectorGroupPost(g, p, rng()), pickDelay(), noItems, true))
                    return false;
                AdvertDirectorGroup(g, p, false);
                g.posts = 1;
                g.nextPost = now + seconds(90, 200);
                m_directorGroups.push_back(g);
                return true;
            };
            bool placed = false;
            if (m_config->partyFinderBotPosts && rng() % 100 < m_config->partyFinderInBandPercent && !eligible.empty())
            {
                std::vector<Player*> players;
                std::vector<uint32_t> levels;
                {
                    HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
                    for (auto const& entry : sObjectAccessor.GetPlayers())
                        if (IsOnlineRealPlayer(entry.second) && entry.second->GetTeam() == eligible.front()->GetTeam())
                        {
                            players.push_back(entry.second);
                            levels.push_back(entry.second->GetLevel());
                        }
                }
                std::vector<InBandPoster> posters;
                for (Player* bot : eligible)
                {
                    InBandPoster ip;
                    ip.level = bot->GetLevel();
                    ip.busy = busy(bot->GetObjectGuid().GetRawValue());
                    posters.push_back(ip);
                }
                std::vector<InBandDungeon> dungeons;
                for (DirectorDungeon const& d : m_directorDungeons)
                {
                    InBandDungeon id;
                    id.minLevel = d.minLevel;
                    id.maxLevel = d.maxLevel;
                    id.size = d.size;
                    id.team = d.team;
                    id.taken = std::any_of(m_directorGroups.begin(), m_directorGroups.end(),
                        [&](DirectorGroup const& g) { return g.dungeonKey == d.key; });
                    dungeons.push_back(id);
                }
                bool const horde = eligible.front()->GetTeam() == HORDE;
                InBandChoice const c = PickInBand(levels, posters, dungeons, horde, rng());
                if (c.poster >= 0)
                {
                    Player* bot = eligible[size_t(c.poster)];
                    uint64_t const guid = bot->GetObjectGuid().GetRawValue();
                    DirectorPersona const* p = cast.count(guid) ? cast[guid] : nullptr;
                    if (!p)
                    {
                        guests.push_back(DirectorPersonaFor(bot));
                        p = &guests.back();
                    }
                    DirectorDungeon const& d = m_directorDungeons[size_t(c.dungeon)];
                    placed = start(*p, d);
                    sLog.outString("[AzerothVoices][PARTY] in-band post for %s (%u): %s (%u) %s%s",
                        players[size_t(c.player)]->GetName(), levels[size_t(c.player)], bot->GetName(),
                        bot->GetLevel(), d.key.c_str(), placed ? "" : " (not scheduled)");
                }
                else
                    sLog.outString("[AzerothVoices][PARTY] in-band post: nothing fits, random instead");
            }
            for (DirectorPersona const* p : shuffled)
            {
                if (placed)
                    break;
                if (busy(p->guid))
                    continue;
                std::vector<DirectorDungeon const*> dungeons, raids;
                for (DirectorDungeon const* d : DirectorDungeonsForLevel(m_directorDungeons, p->level, p->horde))
                {
                    bool const taken = std::any_of(m_directorGroups.begin(), m_directorGroups.end(),
                        [&](DirectorGroup const& g) { return g.dungeonKey == d->key; });
                    if (!taken)
                        (d->size >= 20 ? raids : dungeons).push_back(d);
                }
                DirectorDungeon const* pick = nullptr;
                if (!raids.empty() && (dungeons.empty() || rng() % 100 < 20))
                    pick = raids[rng() % raids.size()];
                else if (!dungeons.empty())
                    pick = dungeons[rng() % dungeons.size()];
                if (!pick)
                    continue;
                start(*p, *pick);
                break;
            }
        }

        // Sales: high-end bind-on-equip gear a regular really carries, at the price the trade window accepts,
        // reposted a few times; auction listings are pointed out once as tips.
        auto carried = [&](DirectorOffer const& o) -> Item* {
            auto const pl = online.find(o.seller);
            return pl == online.end() || !o.item.itemGuid ? nullptr : pl->second->GetItemByGuid(ObjectGuid(o.item.itemGuid));
        };
        for (auto it = m_directorOffers.begin(); it != m_directorOffers.end();)
        {
            if (cast.count(it->seller))
                it->lastSeen = now;
            // Sold, traded away or equipped: a seller stops advertising what is no longer in the bags.
            bool const gone = !it->tip && online.count(it->seller) && (!carried(*it) || carried(*it)->IsSoulBound());
            if (gone || it->posts >= 3 || now - it->lastSeen > std::chrono::minutes(5))
                it = m_directorOffers.erase(it);
            else
                ++it;
        }
        for (DirectorOffer& o : m_directorOffers)
        {
            auto const who = cast.find(o.seller);
            if (o.tip || scheduled >= cap || now < o.nextPost || who == cast.end())
                continue;
            Item* const item = carried(o);
            uint32_t const price = item ? sScriptMgr.GetBotSellPrice(online[o.seller], item) : 0;
            if (!price)
            {
                o.posts = 3;
                continue;
            }
            o.priceCopper = price;
            if (post(*who->second, RenderDirectorOfferPost(o, rng()), pickDelay(), { o.item }, true))
            {
                ++o.posts;
                o.nextPost = now + seconds(240, 420);
            }
        }
        while (!m_directorTipped.empty() && now - m_directorTipped.front().first > std::chrono::minutes(60))
            m_directorTipped.pop_front();
        if (scheduled < cap && now >= m_directorNextOffer && m_directorOffers.size() < 2 && !regulars.empty())
        {
            m_directorNextOffer = now + seconds(150, 300);
            struct Candidate { DirectorItem item; uint64_t seller; double weight; bool tip; };
            std::vector<Candidate> candidates;
            auto offered = [&](std::string const& name) {
                return std::any_of(m_directorOffers.begin(), m_directorOffers.end(),
                    [&](DirectorOffer const& o) { return o.item.name == name; }) ||
                    std::any_of(m_directorTipped.begin(), m_directorTipped.end(), [&](auto const& t) { return t.second == name; });
            };
            auto weightOf = [](DirectorItem const& i) {
                double const level = std::max<uint32_t>(1, i.itemLevel);
                return (i.quality >= ITEM_QUALITY_EPIC ? 5.0 : 1.0) * level * level;
            };
            for (DirectorPersona const& p : regulars)
            {
                auto const pl = online.find(p.guid);
                if (busy(p.guid) || pl == online.end())
                    continue;
                Player* const bot = pl->second;
                auto consider = [&](Item* item) {
                    DirectorItem d;
                    if (!item || item->IsSoulBound() || !IsDirectorHighEndOffer(item->GetProto()) ||
                        !DescribeDirectorItem(item->GetProto(), item->GetItemRandomPropertyId(), d) || offered(d.name))
                        return;
                    // Only what the bot would really hand over in a trade window, at a price it states.
                    d.buyout = sScriptMgr.GetBotSellPrice(bot, item);
                    if (!d.buyout)
                        return;
                    d.holder = p.guid;
                    d.itemGuid = item->GetObjectGuid().GetRawValue();
                    candidates.push_back({ d, p.guid, 2.0 * weightOf(d), false });
                };
                for (uint8_t slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
                    consider(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
                for (uint8_t bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
                {
                    Item* const container = bot->GetItemByPos(INVENTORY_SLOT_BAG_0, bagSlot);
                    if (Bag* const bag = container ? container->ToBag() : nullptr)
                        for (uint32_t i = 0; i < bag->GetBagSize(); ++i)
                            consider(bag->GetItemByPos(static_cast<uint8_t>(i)));
                }
            }
            for (DirectorItem const& item : m_directorAuctionOffers)
            {
                if (offered(item.name))
                    continue;
                // The owner mentions their own listing when the owner is a regular; otherwise any regular points it out.
                uint64_t seller = cast.count(item.holder) && !busy(item.holder) ? item.holder : 0;
                if (!seller)
                    for (DirectorPersona const* p : shuffled)
                        if (!busy(p->guid) && p->level >= 20)
                        {
                            seller = p->guid;
                            break;
                        }
                if (seller)
                    candidates.push_back({ item, seller, weightOf(item), true });
            }
            if (!candidates.empty())
            {
                std::vector<double> weights;
                for (Candidate const& c : candidates)
                    weights.push_back(c.weight);
                Candidate const& c = candidates[std::discrete_distribution<size_t>(weights.begin(), weights.end())(rng)];
                DirectorOffer o;
                o.seller = c.seller;
                o.item = c.item;
                o.tip = c.tip;
                // Bot auction prices for gear are often below what a vendor pays; such a price would only look silly.
                o.priceCopper = !c.tip || c.item.buyout >= std::max<uint32_t>(10000, c.item.vendorPrice * 3) ? c.item.buyout : 0;
                o.style = static_cast<uint8_t>((c.seller >> 3) % 5);
                o.lastSeen = now;
                std::string const body = c.tip ? RenderDirectorTipPost(o, c.item.holder == c.seller, rng()) : RenderDirectorOfferPost(o, rng());
                if (post(*cast[c.seller], body, pickDelay(), { o.item }, true))
                {
                    o.posts = c.tip ? 3 : 1;
                    o.nextPost = now + seconds(240, 420);
                    if (c.tip)
                        m_directorTipped.emplace_back(now, o.item.name);
                    else
                        m_directorOffers.push_back(o);
                }
            }
        }

        // Guild ads for guilds that really exist, by one of their members.
        if (scheduled < cap && now >= m_directorNextGuildAd)
        {
            m_directorNextGuildAd = now + seconds(720, 1200);
            for (DirectorPersona const* p : shuffled)
            {
                auto const pl = online.find(p->guid);
                Guild* const guild = pl != online.end() && pl->second->GetGuildId() ? sGuildMgr.GetGuildById(pl->second->GetGuildId()) : nullptr;
                if (!guild || guild->GetMemberSize() < 3)
                    continue;
                post(*p, RenderDirectorGuildAd(guild->GetName(), p->level, rng()), pickDelay(), noItems, true);
                break;
            }
        }

        // A question about a real quest objective; sometimes someone knows the zone.
        if (scheduled < cap && now >= m_directorNextQuestQuestion)
        {
            m_directorNextQuestQuestion = now + seconds(600, 1080);
            for (DirectorPersona const* p : shuffled)
            {
                auto const pl = online.find(p->guid);
                if (pl == online.end())
                    continue;
                std::string target, title, zone;
                uint32_t questLevel = 0;
                for (uint16_t slot = 0; slot < MAX_QUEST_LOG_SIZE && target.empty(); ++slot)
                {
                    Quest const* quest = sObjectMgr.GetQuestTemplate(GetPlayerQuestSlotQuestId(pl->second, slot));
                    if (!quest)
                        continue;
                    for (int i = 0; i < QUEST_OBJECTIVES_COUNT && target.empty(); ++i)
                    {
                        if (quest->ReqCreatureOrGOId[i] <= 0)
                            continue;
                        CreatureInfo const* info = sObjectMgr.GetCreatureTemplate(static_cast<uint32_t>(quest->ReqCreatureOrGOId[i]));
                        if (!info || info->name.empty())
                            continue;
                        std::string const n = Lower(info->name);
                        // Kill-credit helpers have technical names nobody would ask about.
                        if (n.find("credit") != std::string::npos || n.find("trigger") != std::string::npos ||
                            n.find("bunny") != std::string::npos || n.find("dnd") != std::string::npos ||
                            n.find("invisible") != std::string::npos || n.find('[') != std::string::npos)
                            continue;
                        target = info->name;
                        title = quest->GetTitle();
                        questLevel = quest->GetQuestLevel();
                        // Where the creature really spawns: the quest's own zone is often where it is handed out
                        // (Screecher Spirits is given in Tanaris, the spirits live in Feralas).
                        uint32_t const entry = info->entry;
                        auto findSpawn = [&](CreatureDataPair const& pair) {
                            if (pair.second.creature_id[0] != entry)
                                return false;
                            WorldLocation const& at = pair.second.position;
                            if (AreaEntry const* area = AreaEntry::GetById(sTerrainMgr.GetZoneId(at.mapId, at.x, at.y, at.z)))
                                zone = area->Name ? area->Name : "";
                            return true;
                        };
                        sObjectMgr.DoCreatureData(findSpawn);
                    }
                }
                if (target.empty())
                    continue;
                uint32_t const delay = pickDelay();
                if (post(*p, RenderDirectorQuestQuestion(target, title, rng()), delay, noItems, false) && !zone.empty() &&
                    rng() % 100 < 55)
                    for (DirectorPersona const* helper : shuffled)
                        if (helper->guid != p->guid && helper->level >= questLevel)
                        {
                            if (ScheduleDirectorLine(*helper, RenderDirectorQuestAnswer(zone, rng()), delay + between(10, 35), noItems, false))
                                ++scheduled;
                            break;
                        }
                break;
            }
        }
        // Dings last, so a burst of level-ups after a restart never crowds out the group and sale posts.
        // Only real level-ups to 30, 40, 50 or 60, one a minute: those are the levels people really announce.
        for (uint32_t dings = 0; !m_directorDings.empty() && dings < 1 && scheduled < cap;)
        {
            auto const ding = m_directorDings.front();
            m_directorDings.pop_front();
            auto const it = online.find(ding.first);
            if (it == online.end() || it->second->GetLevel() != ding.second || ding.second % 10 != 0 || ding.second < 30)
                continue;
            uint32_t const chance = ding.second == 60 ? 100 : 70;
            if (rng() % 100 >= chance)
                continue;
            DirectorPersona const dinger = DirectorPersonaFor(it->second);
            uint32_t const delay = pickDelay();
            if (!post(dinger, RenderDirectorDing(ding.second, rng()), delay, noItems, true))
                continue;
            ++dings;
            uint32_t const grats = rng() % 100 < (ding.second == 60 ? 90 : 55) ? (rng() % 100 < (ding.second == 60 ? 60 : 30) ? 2 : 1) : 0;
            uint32_t at = delay;
            for (uint32_t i = 0; i < grats && i < shuffled.size(); ++i)
            {
                if (shuffled[i]->guid == ding.first)
                    continue;
                at += between(3, 12);
                ScheduleDirectorLine(*shuffled[i], RenderDirectorGrats(dinger.name, rng()), at, noItems, true);
            }
        }

        if (scheduled)
            sLog.outString("[AzerothVoices][DIRECTOR] grounded: %u lines (%u open groups, %u offers, %u dungeons known)",
                scheduled, static_cast<unsigned>(m_directorGroups.size()), static_cast<unsigned>(m_directorOffers.size()),
                static_cast<unsigned>(m_directorDungeons.size()));
        return scheduled;
    }

    std::string Manager::SelectRag(ChatRequest const& request) const
    {
        if (!m_config->ragEnabled || m_rag.empty())
            return "";
        std::set<std::string> inputWords;
        for (std::string const& word : Words(request.incomingMessage + " " + request.trigger + " " +
                                              request.actor.area + " " + request.actor.zone + " " + request.actor.map))
            inputWords.insert(word);
        if (inputWords.empty())
            return "";

        std::vector<std::pair<float, size_t>> scores;
        for (size_t i = 0; i < m_rag.size(); ++i)
        {
            std::vector<float> matchedWeights;
            matchedWeights.reserve(inputWords.size());
            for (std::string const& word : inputWords)
            {
                if (m_rag[i].keywordWords.count(word))
                    matchedWeights.push_back(1.0f);
                else if (m_rag[i].headingWords.count(word))
                    matchedWeights.push_back(0.8f);
                else if (m_rag[i].contentWords.count(word))
                    matchedWeights.push_back(0.35f);
            }
            std::sort(matchedWeights.begin(), matchedWeights.end(), std::greater<float>());
            size_t const comparisonTerms = std::min<size_t>(3, inputWords.size());
            float similarity = 0.0f;
            for (size_t match = 0; match < std::min(comparisonTerms, matchedWeights.size()); ++match)
                similarity += matchedWeights[match];
            similarity /= static_cast<float>(comparisonTerms);
            if (similarity >= m_config->ragSimilarityThreshold)
                scores.emplace_back(similarity, i);
        }
        std::stable_sort(scores.begin(), scores.end(), [](auto const& left, auto const& right) {
            return left.first > right.first;
        });

        std::vector<std::pair<float, size_t>> selected;
        selected.reserve(std::min<size_t>(scores.size(), m_config->ragMaximumItems));
        std::set<std::string> selectedTitles;
        for (std::pair<float, size_t> const& score : scores)
        {
            RagItem const& item = m_rag[score.second];
            std::string const identity = Lower(Trim(item.title.empty() ? item.text : item.title));
            if (!identity.empty() && !selectedTitles.insert(identity).second)
                continue;
            selected.push_back(score);
            if (selected.size() >= m_config->ragMaximumItems)
                break;
        }
        if (m_config->debug)
            sLog.outDebug("[AzerothVoices] RAG selected %u of %u loaded entries.",
                static_cast<unsigned>(selected.size()), static_cast<unsigned>(m_rag.size()));

        std::string result;
        for (size_t i = 0; i < selected.size(); ++i)
        {
            RagItem const& item = m_rag[selected[i].second];
            std::string line = "- ";
            if (!item.title.empty())
                line += item.title + ": ";
            line += item.text;
            if (!result.empty())
                line = "\n" + line;
            if (result.size() + line.size() > m_config->ragMaximumCharacters)
            {
                if (result.empty())
                    result = HeadBounded(line, m_config->ragMaximumCharacters);
                break;
            }
            result += line;
        }
        return result;
    }

    bool Manager::ResolveAddonContact(uint64_t playerGuid, uint64_t botGuid, std::string& botName,
                                      std::string& message) const
    {
        botName.clear();
        if (!playerGuid || !botGuid || playerGuid == botGuid)
        {
            message = "A valid player and bot GUID are required.";
            return false;
        }

        // 1. Check if player has group with this bot
        if (Player* player = ObjectAccessor::FindPlayer(ObjectGuid(playerGuid)))
        {
            if (Group* group = player->GetGroup())
            {
                for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                {
                    Player* member = ref->getSource();
                    if (member && member->GetObjectGuid().GetRawValue() == botGuid)
                    {
                        if (!Script_IsAIControlled(member))
                        {
                            message = "Target is a player, not an AI bot.";
                            return false;
                        }
                        botName = member->GetName();
                        return true;
                    }
                }
            }
        }

        // 2. Check persistent contacts DB
        if (!m_addonDatabaseAvailable)
        {
            message = "Addon contact storage is unavailable on this realm.";
            return false;
        }

        QueryResult* result = CharacterDatabase.PQuery(
            "SELECT `bot_name` FROM `azeroth_voices_addon_contacts` "
            "WHERE `player_guid`='%llu' AND `bot_guid`='%llu' LIMIT 1",
            static_cast<unsigned long long>(playerGuid),
            static_cast<unsigned long long>(botGuid));
        if (!result)
        {
            message = "That bot is not in your known roster. Use Refresh after meeting it in game.";
            return false;
        }
        botName = result->Fetch()[0].GetCppString();
        delete result;

        if (Player* onlineBot = ObjectAccessor::FindPlayer(ObjectGuid(botGuid)))
        {
            if (!Script_IsAIControlled(onlineBot))
            {
                message = "Target is a player, not an AI bot.";
                return false;
            }
        }

        if (botName.empty())
            botName = "PlayerBot " + std::to_string(botGuid);
        return true;
    }

    void Manager::RecordAddonContact(uint64_t playerGuid, uint64_t botGuid, std::string const& botName)
    {
        if (!m_config || !m_config->addonEnabled || !m_addonDatabaseAvailable ||
            !playerGuid || !botGuid || botName.empty())
            return;
        std::string name = botName;
        CharacterDatabase.escape_string(name);
        CharacterDatabase.PExecute(
            "INSERT INTO `azeroth_voices_addon_contacts` (`player_guid`,`bot_guid`,`bot_name`) "
            "VALUES ('%llu','%llu','%s') ON DUPLICATE KEY UPDATE `bot_name`=VALUES(`bot_name`),"
            "`updated_at`=CURRENT_TIMESTAMP",
            static_cast<unsigned long long>(playerGuid),
            static_cast<unsigned long long>(botGuid), name.c_str());
    }

    void Manager::ForgetAddonContact(uint64_t playerGuid, uint64_t botGuid)
    {
        if (!playerGuid || !botGuid)
            return;

        std::string const prefix = "0:" + std::to_string(botGuid) + ':' +
            std::to_string(playerGuid) + ':';
        for (auto it = m_history.begin(); it != m_history.end(); )
            it = it->first.compare(0, prefix.size(), prefix) == 0
                ? m_history.erase(it) : std::next(it);
        for (auto it = m_databaseLoadedHistoryKeys.begin();
             it != m_databaseLoadedHistoryKeys.end(); )
            it = it->compare(0, prefix.size(), prefix) == 0
                ? m_databaseLoadedHistoryKeys.erase(it) : std::next(it);

        bool const sharedContext = m_config && m_config->globalContext;
        if (sharedContext)
        {
            std::string const sharedKey = "0:" + std::to_string(botGuid);
            m_history.erase(sharedKey);
            m_databaseLoadedHistoryKeys.erase(sharedKey);
        }

        for (auto it = m_pendingHistoryWrites.begin(); it != m_pendingHistoryWrites.end(); )
        {
            if (it->historyKey.compare(0, prefix.size(), prefix) == 0 ||
                (sharedContext && it->historyKey == ("0:" + std::to_string(botGuid))))
                it = m_pendingHistoryWrites.erase(it);
            else
                ++it;
        }
        for (auto it = m_pendingSnapshotWrites.begin(); it != m_pendingSnapshotWrites.end(); )
        {
            if (it->actorKey.compare(0, prefix.size(), prefix) == 0 ||
                (sharedContext && it->actorKey == ("0:" + std::to_string(botGuid))))
                it = m_pendingSnapshotWrites.erase(it);
            else
                ++it;
        }

        if (m_addonDatabaseAvailable)
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_addon_contacts` "
                "WHERE `player_guid`='%llu' AND `bot_guid`='%llu'",
                static_cast<unsigned long long>(playerGuid),
                static_cast<unsigned long long>(botGuid));

        if (m_historyDatabaseAvailable)
        {
            std::string pattern = prefix;
            CharacterDatabase.escape_string(pattern);
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_chat_history` WHERE `history_key` LIKE '%s%%'",
                pattern.c_str());
            if (sharedContext)
            {
                std::string sharedKey = "0:" + std::to_string(botGuid);
                CharacterDatabase.escape_string(sharedKey);
                CharacterDatabase.PExecute(
                    "DELETE FROM `azeroth_voices_chat_history` WHERE `history_key`='%s'",
                    sharedKey.c_str());
            }
        }
    }

    bool Manager::LoadPersonalityForGuid(uint64_t botGuid, std::string const& botName,
                                         BotPersonality& personality, bool requireCurrent)
    {
        ActorSnapshot actor;
        actor.kind = ActorKind::PlayerBot;
        actor.guid = botGuid;
        actor.name = botName;
        return LoadPersonality(actor, personality, requireCurrent);
    }

    bool Manager::HandleAddonCommandLogical(Player* player, std::string const& arguments,
                                            std::string const& channel,
                                            std::vector<std::string>& logicalPayloads)
    {
        logicalPayloads.clear();
        if (!player || !player->IsInWorld() || !player->GetSession())
            return false;
        if (!m_config || !m_config->enabled || !m_config->addonEnabled)
        {
            logicalPayloads.push_back(Addon::LogicalError(channel, "The addon interface is disabled on this server."));
            return false;
        }

        Addon::Command command;
        std::string error;
        if (!Addon::ParseCommand(arguments, command, error))
        {
            logicalPayloads.push_back(Addon::LogicalError(channel, error));
            return false;
        }

        uint64_t const playerGuid = player->GetObjectGuid().GetRawValue();
        {
            uint32_t const worldChance = m_config->languageScopeChances.count("world") ? m_config->languageScopeChances.at("world") : 50;
            bool const worldAllowed = (worldChance > 0);
            std::string payload = "LANGUAGE_INFO " + std::to_string(m_config->languageEnabled ? 1 : 0) + " " +
                m_config->languageSecondary + " " + std::to_string(worldAllowed ? 1 : 0);
            for (auto const* scope : {"world","guild","party","raid","whisper","say","yell","channel"}) {
                auto value = m_config->languageScopeChances.find(scope);
                payload += " " + std::to_string(value == m_config->languageScopeChances.end() ? (std::string(scope)=="world"?50:(std::string(scope)=="channel"?0:100)) : value->second);
            }
            logicalPayloads.push_back(payload);
        }
        {
            std::string threadScope = "None";
            std::string topic = "-";
            uint32_t energyPct = 0;
            std::string moveName = "None";
            uint32_t exchangeCount = 0;
            std::string openPoint = "-";
            std::string historyStr = "-";
            std::string statusStr = "Inactive";

            std::string threadKey;
            if (Group* group = player->GetGroup())
            {
                threadKey = "party:" + std::to_string(group->GetId());
                threadScope = "Party";
            }
            else
            {
                threadKey = "say:" + std::to_string(playerGuid);
                threadScope = "Say";
            }

            if (ConversationThread const* thread = m_threads.FindThread(threadKey))
            {
                if (!thread->topic.empty())
                    topic = thread->topic;
                energyPct = static_cast<uint32_t>(std::max(0.0f, std::min(1.0f, thread->energy)) * 100.0f);
                ThreadMove move = const_cast<ThreadManager&>(m_threads).DecideThreadMove(threadKey,
                    m_config->threadsHighEnergyThreshold, m_config->threadsLowEnergyThreshold, 50);
                moveName = ThreadMoveName(move);
                exchangeCount = thread->exchangeCount;
                if (!thread->openPoint.empty())
                    openPoint = thread->openPoint;

                if (!thread->topicHistory.empty())
                {
                    std::string hist;
                    for (size_t i = 0; i < thread->topicHistory.size(); ++i)
                    {
                        if (i > 0) hist += ", ";
                        hist += thread->topicHistory[i];
                    }
                    historyStr = hist;
                }

                if (thread->isInterrupted)
                    statusStr = "Paused (" + thread->interruptReason + ")";
                else
                    statusStr = "Active";
            }
            else if (m_config->threadsEnable)
            {
                statusStr = "Idle";
            }

            logicalPayloads.push_back(Addon::LogicalThreadInfo(
                threadScope, m_config->threadsEnable, energyPct, moveName,
                exchangeCount, statusStr, topic, openPoint, historyStr));
        }
        {
            StatusSnapshot const status = GetStatus();
            logicalPayloads.push_back(Addon::LogicalStatus(status.enabled, status.apiConfigured, status.endpoint, status.model));
        }
        {
            logicalPayloads.push_back(Addon::LogicalFeaturesInfo(
                m_config->multiAddressedEnable,
                m_config->gossipRelayEnable,
                m_config->emotesBotTalk,
                m_config->emotesNpcTalk,
                m_config->emotesNpcFaceTarget,
                m_config->emotesNpcFaceDurationSeconds,
                m_config->emotesGeneral,
                m_config->emotesInteractiveEnable,
                m_config->npcRandomEnabled,
                m_config->eventChatterEnabled));
        }
        {
            std::string partyStr = std::to_string(m_config->multiAddressedPartyEnable ? 1 : 0) + ":" +
                                   std::to_string(m_config->multiAddressedPartyChance) + ":" +
                                   std::to_string(m_config->multiAddressedPartyMaxBots);
            std::string sayStr = std::to_string(m_config->multiAddressedSayEnable ? 1 : 0) + ":" +
                                 std::to_string(m_config->multiAddressedSayChance) + ":" +
                                 std::to_string(m_config->multiAddressedSayMaxBots);
            std::string guildStr = std::to_string(m_config->multiAddressedGuildEnable ? 1 : 0) + ":" +
                                   std::to_string(m_config->multiAddressedGuildChance) + ":" +
                                   std::to_string(m_config->multiAddressedGuildMaxBots);
            std::string worldStr = std::to_string(m_config->multiAddressedWorldEnable ? 1 : 0) + ":" +
                                   std::to_string(m_config->multiAddressedWorldChance) + ":" +
                                   std::to_string(m_config->multiAddressedWorldMaxBots);
            logicalPayloads.push_back(Addon::LogicalMultiAddressedInfo(
                m_config->multiAddressedEnable, partyStr, sayStr, guildStr, worldStr,
                m_config->multiAddressedStaggerMinSeconds, m_config->multiAddressedStaggerMaxSeconds));
        }
        {
            std::string partyStr = std::to_string(m_config->gossipRelayPartyEnable ? 1 : 0) + ":" +
                                   std::to_string(m_config->gossipRelayPartyChance);
            std::string sayStr = std::to_string(m_config->gossipRelaySayEnable ? 1 : 0) + ":" +
                                 std::to_string(m_config->gossipRelaySayChance);
            std::string guildStr = std::to_string(m_config->gossipRelayGuildEnable ? 1 : 0) + ":" +
                                   std::to_string(m_config->gossipRelayGuildChance);
            logicalPayloads.push_back(Addon::LogicalGossipInfo(
                m_config->gossipRelayEnable, partyStr, sayStr, guildStr, m_config->gossipRelayCooldownSeconds));
        }
        {
            logicalPayloads.push_back(Addon::LogicalEmotesInfo(
                m_config->emotesBotTalk,
                m_config->emotesNpcTalk,
                m_config->emotesNpcFaceTarget,
                m_config->emotesNpcFaceDurationSeconds,
                m_config->emotesGeneral,
                m_config->emotesListenerReactions,
                m_config->emotesRoleplayText,
                m_config->emotesInteractiveEnable,
                m_config->emotesInteractiveBotMirrorChance,
                m_config->emotesInteractiveBotMirrorCooldown,
                m_config->emotesInteractiveMoodSpreadChance,
                m_config->emotesInteractiveNpcMirror,
                m_config->emotesInteractiveNpcMirrorCooldown,
                m_config->emotesInteractivePvPSpectator));
        }
        switch (command.kind)
        {
            case Addon::CommandKind::Status:
            {
                // LANGUAGE_INFO is already pushed at the top of HandleAddonCommandLogical
                return true;
            }

            case Addon::CommandKind::Roster:
            {
                // Collect contacts from active party bots and persistent DB
                std::unordered_map<uint64_t, std::string> contacts;
                std::vector<std::pair<uint64_t, std::string>> ordered;

                // 1. Inspect active group members
                if (Group* group = player->GetGroup())
                {
                    for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
                    {
                        Player* member = ref->getSource();
                        if (member && member != player && Script_IsAIControlled(member))
                        {
                            uint64_t const bGuid = member->GetObjectGuid().GetRawValue();
                            std::string const bName = member->GetName();
                            contacts[bGuid] = bName;
                            ordered.push_back({ bGuid, bName });
                            RecordAddonContact(playerGuid, bGuid, bName);
                        }
                    }
                }

                // 2. Query persistent contacts
                if (m_addonDatabaseAvailable)
                {
                    QueryResult* result = CharacterDatabase.PQuery(
                        "SELECT `bot_guid`,`bot_name` FROM `azeroth_voices_addon_contacts` "
                        "WHERE `player_guid`='%llu' ORDER BY `bot_name` LIMIT %u",
                        static_cast<unsigned long long>(playerGuid),
                        m_config->addonMaximumRosterEntries);
                    if (result)
                    {
                        do
                        {
                            Field* fields = result->Fetch();
                            uint64_t const bGuid = fields[0].GetUInt64();
                            std::string const bName = fields[1].GetCppString();
                            if (contacts.find(bGuid) == contacts.end())
                            {
                                contacts[bGuid] = bName;
                                ordered.push_back({ bGuid, bName });
                            }
                        } while (result->NextRow());
                        delete result;
                    }
                }

                logicalPayloads.push_back(Addon::LogicalRosterBegin());
                for (auto const& pair : ordered)
                {
                    logicalPayloads.push_back(Addon::LogicalRosterEntry(pair.first, pair.second));
                }
                logicalPayloads.push_back(Addon::LogicalRosterEnd());
                return true;
            }

            case Addon::CommandKind::Get:
            {
                std::string botName;
                std::string message;
                if (!ResolveAddonContact(playerGuid, command.guid, botName, message))
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel, message));
                    return false;
                }
                BotPersonality personality;
                if (!LoadPersonalityForGuid(command.guid, botName, personality, false))
                {
                    logicalPayloads.push_back(Addon::LogicalProfile(command.guid, botName, {}, ""));
                    logicalPayloads.push_back(Addon::LogicalBackstory(command.guid, ""));
                }
                else
                {
                    logicalPayloads.push_back(Addon::LogicalProfile(command.guid, botName,
                        personality.traits, personality.tone));
                    logicalPayloads.push_back(Addon::LogicalBackstory(command.guid, personality.background));
                }

                // 1. Live Sentiment Score
                SentimentRecord sentiment;
                LoadSentiment(SentimentKey{command.guid, playerGuid}, sentiment);
                logicalPayloads.push_back(Addon::LogicalSentiment(command.guid, sentiment.score));

                // 2. Real-time Dialogue Readiness & Live Tactical Mood
                std::string readiness = "Offline";
                uint32_t remCd = 0;
                std::string mood = "Relaxed";
                bool inCombat = false;
                uint32_t const nowSeconds = static_cast<uint32_t>(time(nullptr));

                Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(command.guid));
                if (bot && bot->IsInWorld())
                {
                    inCombat = bot->IsInCombat();
                    if (!bot->IsAlive())
                    {
                        readiness = "Defeated";
                        mood = "Fallen";
                    }
                    else if (inCombat)
                    {
                        readiness = "In Combat";
                        uint32_t const maxHp = bot->GetMaxHealth();
                        uint32_t const hpPct = maxHp ? (bot->GetHealth() * 100 / maxHp) : 100;
                        if (hpPct <= 25)
                            mood = "Desperate";
                        else if (hpPct <= 50)
                            mood = "Hard-Pressed";
                        else
                            mood = "Combat Alert";
                    }
                    else
                    {
                        if (bot->GetGroup())
                            remCd = m_groupSpeakerTracker.GetRemainingCooldown(command.guid, nowSeconds, m_config->groupBotSpeakerCooldownSeconds);
                        else
                            remCd = m_generalSpeakerTracker.GetRemainingCooldown(command.guid, nowSeconds, m_config->generalBotSpeakerCooldownSeconds);

                        if (remCd > 0)
                            readiness = "Resting";
                        else
                            readiness = "Ready";

                        uint32_t const maxHp = bot->GetMaxHealth();
                        uint32_t const hpPct = maxHp ? (bot->GetHealth() * 100 / maxHp) : 100;
                        uint32_t const maxMana = bot->GetMaxPower(POWER_MANA);
                        uint32_t const manaPct = maxMana ? (bot->GetPower(POWER_MANA) * 100 / maxMana) : 100;

                        if (hpPct <= 50)
                            mood = "Wounded";
                        else if (maxMana > 0 && manaPct <= 20)
                            mood = "Exhausted (Low Mana)";
                        else if (sentiment.score >= 40)
                            mood = "Warm / Cheerful";
                        else if (sentiment.score <= -20)
                            mood = "Reserved / Distant";
                        else
                            mood = "Relaxed";
                    }
                }
                logicalPayloads.push_back(Addon::LogicalBotStatus(command.guid, readiness, remCd, mood, inCombat));

                // 3. Shared Episodic Memories Log
                MemoryKey memKey{command.guid, playerGuid};
                LoadMemories(memKey);
                std::vector<std::string> memorySummaries;
                auto itMem = m_memories.find(memKey);
                if (itMem != m_memories.end())
                {
                    for (size_t i = 0; i < itMem->second.size() && memorySummaries.size() < 4; ++i)
                    {
                        if (!itMem->second[i].summary.empty())
                            memorySummaries.push_back(itMem->second[i].summary);
                    }
                }
                logicalPayloads.push_back(Addon::LogicalMemories(command.guid, memorySummaries));

                return true;
            }

            case Addon::CommandKind::Set:
            {
                if (!m_config->personalityEnabled)
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel, "Bot personalities are disabled on this server."));
                    return false;
                }
                std::string botName;
                std::string message;
                if (!ResolveAddonContact(playerGuid, command.guid, botName, message))
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel, message));
                    return false;
                }

                BotPersonality stored;
                bool const hadStored = LoadPersonalityForGuid(command.guid, botName, stored, false);
                bool unchanged = hadStored && stored.traits.size() == command.traits.size();
                for (size_t i = 0; unchanged && i < command.traits.size(); ++i)
                    unchanged = Lower(stored.traits[i]) == Lower(command.traits[i]);
                if (unchanged)
                {
                    logicalPayloads.push_back(Addon::LogicalUpdated(command.guid, botName, false));
                    logicalPayloads.push_back(Addon::LogicalProfile(command.guid, botName,
                        stored.traits, stored.tone));
                    logicalPayloads.push_back(Addon::LogicalBackstory(command.guid, stored.background));
                    return true;
                }

                BotPersonality replacement;
                replacement.characterGuid = command.guid;
                replacement.botName = botName;
                replacement.traits = command.traits;
                replacement.backgroundMode = m_config->personalityBackgroundMode;
                replacement.generationVersion = PersonalityGenerationVersion;
                replacement.createdUnix = hadStored && stored.createdUnix
                    ? stored.createdUnix : UnixNow();
                replacement.updatedUnix = UnixNow();
                if (hadStored)
                {
                    replacement.tone = stored.tone;
                    replacement.background = stored.background;
                }
                CachePersonality(replacement);
                PersistPersonality(replacement);
                CancelPersonalityGeneration(command.guid);

                logicalPayloads.push_back(Addon::LogicalUpdated(command.guid, botName, true));
                logicalPayloads.push_back(Addon::LogicalProfile(command.guid, botName,
                    command.traits, replacement.tone));
                logicalPayloads.push_back(Addon::LogicalBackstory(command.guid, replacement.background));
                return true;
            }

            case Addon::CommandKind::RegenBackstory:
            {
                if (!m_config->personalityGenerateBackground)
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel,
                        "Background generation is disabled on this server."));
                    return false;
                }
                std::string botName;
                std::string message;
                if (!ResolveAddonContact(playerGuid, command.guid, botName, message))
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel, message));
                    return false;
                }
                BotPersonality stored;
                if (!LoadPersonalityForGuid(command.guid, botName, stored, false) ||
                    stored.traits.size() != PersonalityTraitCount)
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel,
                        "No stored personality is available for this bot yet."));
                    return false;
                }

                stored.background.clear();
                stored.updatedUnix = UnixNow();
                CachePersonality(stored);
                PersistPersonality(stored);
                CancelPersonalityGeneration(command.guid);

                ActorSnapshot actor;
                Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(command.guid));
                if (!bot)
                    bot = ObjectAccessor::FindPlayerByName(botName.c_str());
                if (bot)
                    actor = SnapshotBot(bot);
                else
                {
                    actor.kind = ActorKind::PlayerBot;
                    actor.guid = command.guid;
                    actor.name = botName;
                }
                if (!QueuePersonalityGeneration(actor, true,
                        PersonalityGenerationMode::BackgroundOnly, stored))
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel,
                        "Background regeneration could not be queued; try again shortly."));
                    return false;
                }
                logicalPayloads.push_back(Addon::LogicalBackstoryRegen(command.guid, botName));
                return true;
            }

            case Addon::CommandKind::RegenTone:
            {
                if (!m_config->personalityGenerateTone)
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel,
                        "Tone generation is disabled on this server."));
                    return false;
                }
                std::string botName;
                std::string message;
                if (!ResolveAddonContact(playerGuid, command.guid, botName, message))
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel, message));
                    return false;
                }
                BotPersonality stored;
                if (!LoadPersonalityForGuid(command.guid, botName, stored, false) ||
                    stored.traits.size() != PersonalityTraitCount)
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel,
                        "No stored personality is available for this bot yet."));
                    return false;
                }

                stored.tone.clear();
                stored.updatedUnix = UnixNow();
                CachePersonality(stored);
                PersistPersonality(stored);
                CancelPersonalityGeneration(command.guid);

                ActorSnapshot actor;
                Player* bot = ObjectAccessor::FindPlayer(ObjectGuid(command.guid));
                if (!bot)
                    bot = ObjectAccessor::FindPlayerByName(botName.c_str());
                if (bot)
                    actor = SnapshotBot(bot);
                else
                {
                    actor.kind = ActorKind::PlayerBot;
                    actor.guid = command.guid;
                    actor.name = botName;
                }
                if (!QueuePersonalityGeneration(actor, true,
                        PersonalityGenerationMode::ToneOnly, stored))
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel,
                        "Tone regeneration could not be queued; try again shortly."));
                    return false;
                }
                logicalPayloads.push_back(Addon::LogicalToneRegen(command.guid, botName));
                return true;
            }

            case Addon::CommandKind::Forget:
            {
                std::string botName;
                std::string message;
                if (!ResolveAddonContact(playerGuid, command.guid, botName, message))
                {
                    logicalPayloads.push_back(Addon::LogicalError(channel, message));
                    return false;
                }
                // Forgetting removes only this player/bot contact and their
                // conversation history. The bot's global personality and
                // sentiment are preserved.
                ForgetAddonContact(playerGuid, command.guid);
                DeleteMemoryPair(MemoryKey { command.guid, playerGuid });
                logicalPayloads.push_back(Addon::LogicalForgotten(command.guid, botName));
                return true;
            }

            case Addon::CommandKind::Invalid:
            default:
                break;
        }
        logicalPayloads.push_back(Addon::LogicalError(channel, "Unsupported command."));
        return false;
    }

    bool Manager::HandleAddonCommand(Player* player, std::string const& arguments,
                                     std::vector<std::string>& responses)
    {
        responses.clear();
        std::vector<std::string> logicalPayloads;
        bool const success = HandleAddonCommandLogical(player, arguments, "llmc", logicalPayloads);
        for (std::string const& payload : logicalPayloads)
            responses.push_back(Addon::Response(payload));
        return success;
    }

    void Manager::HandleAvaddonSay(Player* player, std::string const& message)
    {
        if (!player || !player->IsInWorld() || !player->GetSession())
            return;

        uint64_t const playerGuid = player->GetObjectGuid().GetRawValue();
        uint32_t const nowMs = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
        Addon::ReassembledRequest request;
        Addon::FrameStatus const status = m_addonReassembler.Feed(playerGuid, message, nowMs, request);
        if (status == Addon::FrameStatus::Complete)
        {
            HandleNativeAddonCommand(player, request.requestId, request.command);
        }
    }

    void Manager::HandleNativeAddonCommand(Player* player, std::string const& requestId,
                                          std::string const& command)
    {
        if (!player || !player->IsInWorld() || !player->GetSession())
            return;

        std::vector<std::string> logicalPayloads;
        HandleAddonCommandLogical(player, command, "avaddon", logicalPayloads);
        std::vector<std::string> frames = Addon::BuildNativeFrames(requestId, logicalPayloads);
        for (std::string const& frame : frames)
            player->SendAddonMessage(Addon::NativePrefix, frame);
    }

    void Manager::HandlePlayerLogout(Player* player)
    {
        if (player) {
            uint64_t guid = player->GetObjectGuid().GetRawValue();
            for (auto it = m_languageTurns.begin(); it != m_languageTurns.end(); ) {
                if (it->second.actor == guid || it->second.player == guid) it = m_languageTurns.erase(it);
                else ++it;
            }
        }
        if (player)
        {
            uint64_t const guid = player->GetObjectGuid().GetRawValue();
            m_addonReassembler.ClearPlayer(guid);
            CancelPendingGuildGreeting(guid);
        }
    }

    uint32_t Manager::MemoryGenerationChance(MemoryType type) const
    {
        if (!m_config)
            return 0;
        switch (type)
        {
            case MemoryType::FirstMet: return m_config->memoryFirstMetChance;
            case MemoryType::PartyMember: return m_config->memoryPartyMemberChance;
            case MemoryType::QuestCompleted: return m_config->memoryQuestCompletedChance;
            case MemoryType::DungeonCompleted: return m_config->memoryDungeonCompletedChance;
            case MemoryType::LevelUp: return m_config->memoryLevelUpChance;
            case MemoryType::BossKill: return m_config->memoryBossKillChance;
            case MemoryType::PvpKill: return m_config->memoryPvpKillChance;
            case MemoryType::Wipe: return m_config->memoryWipeChance;
            case MemoryType::Count: break;
        }
        return 0;
    }

    bool Manager::LoadMemories(MemoryKey const& key)
    {
        if (m_memories.count(key))
            return true;
        if (m_databaseLoadedMemoryPairs.count(key))
            return false;
        m_databaseLoadedMemoryPairs.insert(key);
        while (m_databaseLoadedMemoryPairs.size() > m_config->memoryCacheMaximumPairs)
            m_databaseLoadedMemoryPairs.erase(m_databaseLoadedMemoryPairs.begin());
        if (!m_memoryDatabaseAvailable)
            return false;

        std::unique_ptr<QueryResult> result(CharacterDatabase.PQuery(
            "SELECT `id`,`memory_type`,`summary`,`importance`,UNIX_TIMESTAMP(`created_at`),"
            "UNIX_TIMESTAMP(`updated_at`) FROM `azeroth_voices_bot_memory` "
            "WHERE `bot_guid`='%llu' AND `player_guid`='%llu' "
            "ORDER BY `importance` DESC, `created_at` DESC LIMIT %u",
            static_cast<unsigned long long>(key.botGuid),
            static_cast<unsigned long long>(key.playerGuid),
            m_config->memoryMaximumPerPair));
        if (!result)
            return false;

        std::vector<MemoryRecord> records;
        do
        {
            Field* fields = result->Fetch();
            MemoryRecord record;
            record.id = fields[0].GetUInt64();
            record.botGuid = key.botGuid;
            record.playerGuid = key.playerGuid;
            MemoryType type = MemoryType::FirstMet;
            if (!ParseMemoryType(fields[1].GetCppString(), type))
                continue;
            record.type = type;
            record.summary = fields[2].GetCppString();
            record.importance = fields[3].GetUInt32();
            record.createdUnix = fields[4].GetUInt64();
            record.updatedUnix = fields[5].GetUInt64();
            if (!record.summary.empty())
                records.push_back(std::move(record));
        } while (result->NextRow());

        CacheMemories(key, std::move(records));
        return true;
    }

    void Manager::CacheMemories(MemoryKey const& key, std::vector<MemoryRecord> records)
    {
        if (!m_config || !key.botGuid || !key.playerGuid)
            return;
        m_memoryCacheOrder.erase(std::remove(m_memoryCacheOrder.begin(),
            m_memoryCacheOrder.end(), key), m_memoryCacheOrder.end());
        m_memoryCacheOrder.push_back(key);
        m_memories[key] = std::move(records);
        while (m_memories.size() > m_config->memoryCacheMaximumPairs && !m_memoryCacheOrder.empty())
        {
            MemoryKey const expired = m_memoryCacheOrder.front();
            m_memoryCacheOrder.pop_front();
            m_memories.erase(expired);
            m_databaseLoadedMemoryPairs.erase(expired);
        }
    }

    bool Manager::AppendMemory(MemoryKey const& key, MemoryRecord record)
    {
        if (!m_config || !m_config->memoryEnabled || !key.botGuid || !key.playerGuid ||
            record.summary.empty())
            return false;

        if (!m_memories.count(key))
            LoadMemories(key);
        std::vector<MemoryRecord>& records = m_memories[key];
        // Coalesce an identical memory instead of storing the same fact twice.
        for (MemoryRecord& existing : records)
        {
            if (existing.type == record.type && existing.summary == record.summary)
            {
                existing.updatedUnix = record.updatedUnix;
                return false;
            }
        }

        records.push_back(record);
        if (records.size() > m_config->memoryMaximumPerPair)
            PruneMemoryRecords(records, m_config->memoryMaximumPerPair);
        if (!m_memoryCacheOrder.empty() || m_memories.size() > 1)
        {
            m_memoryCacheOrder.erase(std::remove(m_memoryCacheOrder.begin(),
                m_memoryCacheOrder.end(), key), m_memoryCacheOrder.end());
            m_memoryCacheOrder.push_back(key);
        }
        QueueMemoryWrite(key, record);
        return true;
    }

    void Manager::RecordMemory(uint64_t botGuid, uint64_t playerGuid, MemoryType type,
                               MemoryFacts const& facts)
    {
        if (!m_config || !m_config->memoryEnabled || !botGuid || !playerGuid)
            return;
        if (!Roll(MemoryGenerationChance(type)))
            return;

        MemoryRecord record;
        record.botGuid = botGuid;
        record.playerGuid = playerGuid;
        record.type = type;
        if (!BuildMemorySummary(type, facts, record.summary))
            return;
        record.importance = MemoryTypeImportance(type);
        record.createdUnix = UnixNow();
        record.updatedUnix = record.createdUnix;
        AppendMemory(MemoryKey { botGuid, playerGuid }, std::move(record));
    }

    void Manager::QueueMemoryWrite(MemoryKey const& key, MemoryRecord const& record)
    {
        if (!m_memoryDatabaseAvailable)
            return;
        while (m_pendingMemoryWrites.size() >= static_cast<size_t>(m_config->memoryCacheMaximumPairs))
            m_pendingMemoryWrites.pop_front();
        PendingMemoryWrite write;
        write.key = key;
        write.record = record;
        write.createdUnix = record.createdUnix;
        m_pendingMemoryWrites.push_back(std::move(write));
    }

    void Manager::FlushMemoryWrites(bool force)
    {
        if (!m_config || !m_config->memoryEnabled || !m_memoryDatabaseAvailable)
            return;
        if (m_pendingMemoryWrites.empty())
            return;
        auto const now = Clock::now();
        if (!force && m_pendingMemoryWrites.size() < m_config->memoryDatabaseFlushBatchSize &&
            now < m_nextMemoryFlush)
            return;

        size_t const batch = force ? m_pendingMemoryWrites.size()
            : std::min<size_t>(m_pendingMemoryWrites.size(),
                m_config->memoryDatabaseFlushBatchSize);
        if (!CharacterDatabase.BeginTransaction())
        {
            sLog.outError("[AzerothVoices] Could not begin the memory transaction; keeping %u memories in RAM.",
                static_cast<unsigned>(m_pendingMemoryWrites.size()));
            m_memoryDatabaseAvailable = false;
            return;
        }

        std::set<MemoryKey> touched;
        size_t written = 0;
        while (written < batch && !m_pendingMemoryWrites.empty())
        {
            PendingMemoryWrite write = std::move(m_pendingMemoryWrites.front());
            m_pendingMemoryWrites.pop_front();
            std::string type = MemoryTypeName(write.record.type);
            std::string summary = HeadBounded(write.record.summary, 500);
            CharacterDatabase.escape_string(type);
            CharacterDatabase.escape_string(summary);
            CharacterDatabase.PExecute(
                "INSERT INTO `azeroth_voices_bot_memory` "
                "(`bot_guid`,`player_guid`,`memory_type`,`summary`,`importance`,`created_at`) "
                "VALUES ('%llu','%llu','%s','%s','%u',FROM_UNIXTIME('%llu'))",
                static_cast<unsigned long long>(write.key.botGuid),
                static_cast<unsigned long long>(write.key.playerGuid),
                type.c_str(), summary.c_str(), write.record.importance,
                static_cast<unsigned long long>(write.createdUnix));
            touched.insert(write.key);
            ++written;
        }

        for (MemoryKey const& key : touched)
        {
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_bot_memory` WHERE `bot_guid`='%llu' "
                "AND `player_guid`='%llu' AND `id` NOT IN "
                "(SELECT `id` FROM (SELECT `id` FROM `azeroth_voices_bot_memory` "
                "WHERE `bot_guid`='%llu' AND `player_guid`='%llu' "
                "ORDER BY `id` DESC LIMIT %u) AS `av_keep`)",
                static_cast<unsigned long long>(key.botGuid),
                static_cast<unsigned long long>(key.playerGuid),
                static_cast<unsigned long long>(key.botGuid),
                static_cast<unsigned long long>(key.playerGuid),
                m_config->memoryMaximumPerPair);
        }
        CharacterDatabase.CommitTransaction();
        m_nextMemoryFlush = now + std::chrono::seconds(m_config->memoryDatabaseFlushSeconds);
    }

    void Manager::DeleteMemoryPair(MemoryKey const& key)
    {
        for (auto it = m_pendingMemoryWrites.begin(); it != m_pendingMemoryWrites.end(); )
        {
            if (it->key == key)
                it = m_pendingMemoryWrites.erase(it);
            else
                ++it;
        }
        m_memories.erase(key);
        m_memoryCacheOrder.erase(std::remove(m_memoryCacheOrder.begin(),
            m_memoryCacheOrder.end(), key), m_memoryCacheOrder.end());
        m_databaseLoadedMemoryPairs.erase(key);
        if (m_memoryDatabaseAvailable)
            CharacterDatabase.PExecute(
                "DELETE FROM `azeroth_voices_bot_memory` "
                "WHERE `bot_guid`='%llu' AND `player_guid`='%llu'",
                static_cast<unsigned long long>(key.botGuid),
                static_cast<unsigned long long>(key.playerGuid));
    }

    void Manager::DeleteAllMemories()
    {
        m_memories.clear();
        m_memoryCacheOrder.clear();
        m_databaseLoadedMemoryPairs.clear();
        m_pendingMemoryWrites.clear();
        if (m_memoryDatabaseAvailable)
            CharacterDatabase.PExecute("DELETE FROM `azeroth_voices_bot_memory`");
    }

    std::string Manager::BuildMemoryContext(ChatRequest const& request)
    {
        if (!m_config || !m_config->memoryEnabled || request.actor.kind != ActorKind::PlayerBot ||
            !request.actor.guid)
            return "";

        uint64_t playerGuid = 0;
        std::string playerName;
        if (!request.speaker.isBot && request.speaker.guid)
        {
            Player* speaker = ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid));
            if (IsOnlineRealPlayer(speaker))
            {
                playerGuid = speaker->GetObjectGuid().GetRawValue();
                playerName = speaker->GetName();
            }
        }
        if (!playerGuid && request.actor.anchorPlayerGuid)
        {
            Player* anchor = ObjectAccessor::FindPlayer(ObjectGuid(request.actor.anchorPlayerGuid));
            if (IsOnlineRealPlayer(anchor))
            {
                playerGuid = anchor->GetObjectGuid().GetRawValue();
                playerName = anchor->GetName();
            }
        }
        if (!playerGuid)
            return "";

        // Ambient and group chatter only sometimes reach for the past; a direct
        // conversation always may.
        if ((request.groupChatter || request.ambient) && !Roll(m_config->memoryRecallChance))
            return "";

        MemoryKey const key { request.actor.guid, playerGuid };
        LoadMemories(key);
        auto found = m_memories.find(key);
        if (found == m_memories.end() || found->second.empty())
            return "";
        std::vector<MemoryRecord const*> const selected = SelectMemoriesForPrompt(
            found->second, m_config->memoryMaximumPromptItems,
            m_config->memoryMaximumPromptCharacters);
        if (selected.empty())
            return "";
        return BuildMemoryPromptBlock(playerName, selected,
            m_config->memoryMaximumPromptCharacters);
    }

    bool Manager::ResolveMemoryPair(std::string const& actorName, std::string const& targetName,
                                    MemoryKey& key, std::string& message) const
    {
        ActorSnapshot actor;
        if (!ResolvePersonalityActor(actorName, actor, message))
            return false;
        Player* target = ObjectAccessor::FindPlayerByName(targetName.c_str());
        if (!target || !IsOnlineRealPlayer(target))
        {
            message = "No online real player with that exact name was found.";
            return false;
        }
        key.botGuid = actor.guid;
        key.playerGuid = target->GetObjectGuid().GetRawValue();
        return true;
    }

    bool Manager::InspectMemories(std::string const& actorName, std::string const& targetName,
                                  std::string& message)
    {
        MemoryKey key;
        if (!ResolveMemoryPair(actorName, targetName, key, message))
            return false;
        LoadMemories(key);
        auto found = m_memories.find(key);
        size_t const count = found == m_memories.end() ? 0 : found->second.size();
        std::ostringstream text;
        text << "Memories for " << targetName << " held by " << actorName << ": " << count;
        if (count)
        {
            size_t shown = 0;
            for (MemoryRecord const& record : found->second)
            {
                if (shown++ >= 5)
                    break;
                text << "\n- [" << MemoryTypeName(record.type) << "] " << record.summary;
            }
        }
        text << (m_memoryDatabaseAvailable
            ? "\nStorage: SQL persistent."
            : "\nStorage: RAM only; the memory table is unavailable.");
        message = text.str();
        return true;
    }

    bool Manager::ForgetMemories(std::string const& actorName, std::string const& targetName,
                                 std::string& message)
    {
        MemoryKey key;
        if (!ResolveMemoryPair(actorName, targetName, key, message))
            return false;
        LoadMemories(key);
        auto found = m_memories.find(key);
        size_t const count = found == m_memories.end() ? 0 : found->second.size();
        DeleteMemoryPair(key);
        message = "Deleted " + std::to_string(count) + " memories between " + targetName +
            " and " + actorName + (m_memoryDatabaseAvailable
                ? "; the SQL rows were queued for deletion. "
                : "; the memory table is unavailable, so only RAM was cleared. ") +
            "Personality, sentiment, and conversation history were not changed.";
        return true;
    }

    bool Manager::ForgetAllMemories(std::string& message)
    {
        size_t const pairs = m_memories.size();
        DeleteAllMemories();
        message = "Cleared " + std::to_string(pairs) + " cached memory pair(s)" +
            (m_memoryDatabaseAvailable
                ? " and queued the whole memory table for deletion."
                : "; the memory table is unavailable, so persistent rows could not be confirmed.") +
            " Personality, sentiment, and conversation history were not changed.";
        return true;
    }

    std::vector<Player*> Manager::CollectGroupBots(Player* realPlayer, bool raid,
                                                   uint32_t& groupId) const
    {
        std::vector<Player*> bots;
        groupId = 0;
        if (!realPlayer)
            return bots;
        Group* group = realPlayer->GetGroup();
        if (!group || (raid && !group->isRaidGroup()))
            return bots;
        groupId = group->GetId();
        uint8_t const subgroup = group->GetMemberGroup(realPlayer->GetObjectGuid());
        for (Group::MemberSlot const& slot : group->GetMemberSlots())
        {
            if (!raid && slot.group != subgroup)
                continue;
            Player* member = ObjectAccessor::FindPlayer(slot.guid);
            if (!member || !member->IsInWorld() || !member->IsAlive() ||
                !Script_IsAIControlled(member))
                continue;
            bots.push_back(member);
        }
        return bots;
    }

    namespace
    {
        // A real player who shares the subject's party subgroup (or raid) and can
        // act as the anchor and audience for generated group chatter.
        Player* FindGroupRealPlayer(Player* member, bool raid, uint32_t& groupId)
        {
            groupId = 0;
            if (!member)
                return nullptr;
            Group* group = member->GetGroup();
            if (!group || (raid && !group->isRaidGroup()))
                return nullptr;
            groupId = group->GetId();
            uint8_t const subgroup = group->GetMemberGroup(member->GetObjectGuid());
            for (Group::MemberSlot const& slot : group->GetMemberSlots())
            {
                if (!raid && slot.group != subgroup)
                    continue;
                Player* candidate = ObjectAccessor::FindPlayer(slot.guid);
                if (candidate && IsOnlineRealPlayer(candidate))
                    return candidate;
            }
            return nullptr;
        }
    }

    bool Manager::GroupTriggerReady(uint32_t groupId, GroupTrigger trigger, uint32_t cooldownSeconds)
    {
        if (!cooldownSeconds)
            return true;
        std::string const key = std::to_string(groupId) + ':' + GroupTriggerName(trigger);
        auto found = m_groupTriggerCooldowns.find(key);
        return found == m_groupTriggerCooldowns.end() || found->second <= Clock::now();
    }

    void Manager::NoteGroupTrigger(uint32_t groupId, GroupTrigger trigger, uint32_t cooldownSeconds)
    {
        if (!cooldownSeconds)
            return;
        std::string const key = std::to_string(groupId) + ':' + GroupTriggerName(trigger);
        m_groupTriggerCooldowns[key] = Clock::now() + std::chrono::seconds(cooldownSeconds);
    }

    bool Manager::QueueGroupChatter(GroupTrigger trigger, Player* anchor,
                                    std::string const& detail, bool conversation,
                                    uint64_t excludedSpeaker)
    {
        if (!m_started || m_stopping || m_paused || !m_config || !anchor || !anchor->IsInWorld())
            return false;
        Map const* map = anchor->FindMap();
        if (!map)
            return false;
        bool const raid = map->IsRaid();
        if (IsRaidOnlyTrigger(trigger) &&
            (!raid || !m_config->raidChatterEnabled))
            return false;
        if (!m_config->groupChatterEnabled)
            return false;
        ChatScope const scope = raid ? ChatScope::Raid : ChatScope::Party;
        if (!IsScopeEnabled(*m_config, scope))
            return false;

        uint32_t groupId = 0;
        std::vector<Player*> bots = CollectGroupBots(anchor, raid, groupId);
        if (bots.empty())
            return false;

        auto const now = Clock::now();
        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());

        if (groupId != 0)
        {
            auto lastPlayerChat = m_groupLastPlayerChat.find(groupId);
            if (lastPlayerChat != m_groupLastPlayerChat.end() &&
                now - lastPlayerChat->second < std::chrono::seconds(m_config->groupPauseDuringPlayerChatSeconds))
                return false;
        }

        std::vector<Player*> eligibleBots;
        for (Player* bot : bots)
        {
            if (bot->GetObjectGuid().GetRawValue() == excludedSpeaker)
                continue;
            if (!m_groupSpeakerTracker.IsOnCooldown(bot->GetObjectGuid().GetRawValue(), nowSec, m_config->groupBotSpeakerCooldownSeconds))
                eligibleBots.push_back(bot);
        }
        if (eligibleBots.empty())
            return false;

        std::shuffle(eligibleBots.begin(), eligibleBots.end(), RandomEngine());

        Player* speaker = eligibleBots.front();
        if (!speaker)
            return false;

        std::string const triggerName = std::string(raid ? "raid:" : "group:") +
            GroupTriggerName(trigger);
        if (m_config->partyGateEnabled && groupId != 0)
        {
            PartyGatePolicy const policy = PartyGatePolicyForTrigger(triggerName);
            if (policy == PartyGatePolicy::Filler)
            {
                std::string const partyKey = PartyPacingKey(groupId, -1);
                uint32_t waitSeconds = 0;
                if (ShouldDeferPartyFiller(m_partyPacing, partyKey, policy, m_config->partyGatePreLLMDeferThresholdSeconds, now, &waitSeconds))
                {
                    if (m_config->partyGateDebugLog)
                    {
                        sLog.outString("[AzerothVoices] PartyGate deferring pre-LLM filler for group %u (waitTime=%u s > threshold=%u s)",
                            groupId, waitSeconds, m_config->partyGatePreLLMDeferThresholdSeconds);
                    }
                    return false;
                }
            }
        }

        GroupConversation scene;
        bool const wantsConversation = conversation && m_config->groupConversationChance &&
            Roll(m_config->groupConversationChance) &&
            GroupConversationBudget { m_config->groupConversationMaximumLines,
                m_config->groupConversationMaximumParticipants,
                m_config->groupConversationMaximumReplyTurns,
                m_config->groupConversationTurnGapSeconds,
                m_config->groupConversationReplyWindowSeconds }
                .CanStartConversation(static_cast<uint32_t>(eligibleBots.size()));
        if (wantsConversation)
        {
            scene.id = m_nextGroupConversationId++;
            scene.groupId = groupId;
            scene.mapId = anchor->GetMapId();
            scene.instanceId = CurrentInstanceId(anchor);
            scene.anchorPlayerGuid = anchor->GetObjectGuid().GetRawValue();
            scene.maximumLines = std::max<uint32_t>(1, m_config->groupConversationMaximumLines);
            scene.conversation = true;
            scene.raid = raid;
            scene.guild = false;
            std::string area, zone, mapName;
            uint32_t mapId = 0, areaId = 0, zoneId = 0;
            FillLocation(anchor, area, zone, mapName, mapId, areaId, zoneId);
            scene.locationName = !area.empty() ? area : (!zone.empty() ? zone : mapName);
            scene.nextTurn = now;
            scene.expires = now + std::chrono::seconds(
                m_config->groupConversationReplyWindowSeconds +
                static_cast<int64_t>(m_config->groupConversationTurnGapSeconds) * scene.maximumLines);
            uint32_t const maxParticipants = std::max<uint32_t>(2, m_config->groupConversationMaximumParticipants);
            uint32_t const participants = std::min<uint32_t>(
                maxParticipants,
                static_cast<uint32_t>(eligibleBots.size()));
            for (uint32_t i = 0; i < participants; ++i)
                scene.speakers.push_back(eligibleBots[i]->GetObjectGuid().GetRawValue());

            std::string const partyKey = PartyPacingKey(groupId, -1);
            ExchangeId const exchangeId{ m_epoch, 1, scene.id };
            scene.exchangeId = exchangeId;
            scene.laneKey = partyKey;
            scene.minimumGapMilliseconds = m_config->groupChatMinimumGapSeconds * 1000;
            if (m_config->groupPacingEnabled &&
                !m_partyPacing.Acquire(partyKey, exchangeId, now, m_config->groupChatMinimumGapSeconds * 1000))
                return false;

            m_groupConversations[std::to_string(scene.id)] = scene;
        }

        ActorSnapshot actor = SnapshotBot(speaker);
        actor.anchorPlayerGuid = anchor->GetObjectGuid().GetRawValue();
        GroupConversation const* scenePtr = nullptr;
        if (wantsConversation)
            scenePtr = &m_groupConversations[std::to_string(scene.id)];
        if (!QueueDialogue(actor, SnapshotSpeaker(anchor), scope, "", triggerName, detail,
                RequestPriority::Group, false, false, 0, nullptr, nullptr, false, scenePtr))
        {
            if (scenePtr)
                TerminateExchange(scene.exchangeId, "admission_failed");
            return false;
        }
        NoteGroupTrigger(groupId, trigger, 0);
        return true;
    }

    void Manager::MaybeQueueGroupTurn(ChatRequest const& request, std::string const& reply)
    {
        if (!m_config || !request.groupConversationId)
            return;
        auto found = m_groupConversations.find(std::to_string(request.groupConversationId));
        if (found == m_groupConversations.end())
            return;
        GroupConversation& scene = found->second;
        if (scene.guild && !m_config->guildChatterEnabled)
            return;
        if (!scene.guild && !m_config->groupChatterEnabled)
            return;

        GroupConversationBudget const budget {
            scene.guild ? m_config->guildMaximumLines : m_config->groupConversationMaximumLines,
            scene.guild ? m_config->guildMaximumParticipants
                        : m_config->groupConversationMaximumParticipants,
            scene.guild ? (m_config->guildMaximumLines > 1 ? m_config->guildMaximumLines - 1 : 1)
                        : m_config->groupConversationMaximumReplyTurns,
            m_config->groupConversationTurnGapSeconds,
            m_config->groupConversationReplyWindowSeconds };

        auto const now = Clock::now();

        if (!budget.CanContinue(scene.deliveredLines, scene.replyTurns) || now > scene.expires)
        {
            TerminateExchange(scene.exchangeId, "finished");
            return;
        }

        if (scene.guild)
        {
            if (!FindOnlineRealGuildAudience(scene.groupId, ChatScope::Guild))
            {
                TerminateExchange(scene.exchangeId, "no_audience");
                return;
            }

            Player* nextSpeaker = nullptr;
            if (!scene.speakers.empty())
            {
                size_t const count = scene.speakers.size();
                size_t targetIdx = scene.deliveredLines % count;
                if (scene.speakers[targetIdx] == request.actor.guid && count > 1)
                    targetIdx = (targetIdx + 1) % count;

                for (size_t step = 0; step < count; ++step)
                {
                    size_t const checkIdx = (targetIdx + step) % count;
                    uint64_t const guid = scene.speakers[checkIdx];
                    if (guid == request.actor.guid && count > 1)
                        continue;
                    Player* member = ObjectAccessor::FindPlayer(ObjectGuid(guid));
                    if (member && member->IsInWorld() && member->IsAlive() &&
                        Script_IsAIControlled(member) && member->GetGuildId() == scene.groupId)
                    {
                        nextSpeaker = member;
                        break;
                    }
                }
            }

            if (!nextSpeaker)
            {
                TerminateExchange(scene.exchangeId, "next_speaker_unavailable");
                return;
            }

            Player* anchor = ObjectAccessor::FindPlayer(ObjectGuid(scene.anchorPlayerGuid));
            if (!anchor)
            {
                TerminateExchange(scene.exchangeId, "anchor_unavailable");
                return;
            }

            ActorSnapshot guildActor = SnapshotBot(nextSpeaker);
            guildActor.anchorPlayerGuid = scene.anchorPlayerGuid;
            SpeakerSnapshot guildPrevious;
            guildPrevious.guid = request.actor.guid;
            guildPrevious.name = request.actor.name;
            guildPrevious.race = request.actor.race;
            guildPrevious.className = request.actor.className;
            guildPrevious.gender = request.actor.gender;
            guildPrevious.faction = request.actor.faction;
            guildPrevious.guild = request.actor.guild;
            guildPrevious.groupStatus = request.actor.groupStatus;
            guildPrevious.level = request.actor.level;
            guildPrevious.isBot = true;

            uint32_t const delay = RandomUInt(m_config->guildReplyDelayMinSeconds, m_config->guildReplyDelayMaxSeconds);
            scene.nextTurn = now + std::chrono::seconds(delay);

            std::string continuityPrompt = "Respond naturally to what " + guildPrevious.name + " just said: \"" + reply + "\". Keep the guild conversation flowing naturally.";
            if (!scene.locationName.empty())
                continuityPrompt += " You are currently in " + scene.locationName + ".";

            std::string const guildTrigger = std::string("guild:") +
                GroupTriggerName(GroupTrigger::PlayerFollowup);
            if (QueueDialogue(guildActor, guildPrevious, ChatScope::Guild, "", guildTrigger,
                    reply, RequestPriority::Group, false, false, request.conversationDepth + 1,
                    nullptr, nullptr, false, &scene, nullptr, continuityPrompt))
                ++scene.replyTurns;
            else
            {
                TerminateExchange(scene.exchangeId, "followup_failed");
            }
            return;
        }

        Player* anchor = ObjectAccessor::FindPlayer(ObjectGuid(scene.anchorPlayerGuid));
        if (!anchor || !anchor->IsInWorld() || anchor->GetMapId() != scene.mapId ||
            CurrentInstanceId(anchor) != scene.instanceId)
        {
            TerminateExchange(scene.exchangeId, "anchor_unavailable");
            return;
        }

        Player* next = nullptr;
        if (!scene.speakers.empty())
        {
            size_t const count = scene.speakers.size();
            size_t targetIdx = scene.deliveredLines % count;
            if (scene.speakers[targetIdx] == request.actor.guid && count > 1)
                targetIdx = (targetIdx + 1) % count;

            for (size_t step = 0; step < count; ++step)
            {
                size_t const checkIdx = (targetIdx + step) % count;
                uint64_t const guid = scene.speakers[checkIdx];
                if (guid == request.actor.guid && count > 1)
                    continue;
                Player* member = ObjectAccessor::FindPlayer(ObjectGuid(guid));
                if (member && member->IsInWorld() && member->IsAlive() &&
                    Script_IsAIControlled(member) &&
                    member->GetGroup() && member->GetGroup()->GetId() == request.groupId)
                {
                    next = member;
                    break;
                }
            }
        }

        if (!next)
        {
            TerminateExchange(scene.exchangeId, "next_speaker_unavailable");
            return;
        }

        ActorSnapshot actor = SnapshotBot(next);
        actor.anchorPlayerGuid = scene.anchorPlayerGuid;

        SpeakerSnapshot previous;
        previous.guid = request.actor.guid;
        previous.name = request.actor.name;
        previous.race = request.actor.race;
        previous.className = request.actor.className;
        previous.gender = request.actor.gender;
        previous.faction = request.actor.faction;
        previous.guild = request.actor.guild;
        previous.groupStatus = request.actor.groupStatus;
        previous.level = request.actor.level;
        previous.isBot = true;

        uint32_t const delay = RandomUInt(m_config->groupReplyDelayMinSeconds, m_config->groupReplyDelayMaxSeconds);
        scene.nextTurn = now + std::chrono::seconds(delay);

        std::string continuityPrompt = "Respond naturally to what your party member " + previous.name + " just said: \"" + reply + "\". Keep the conversation flowing naturally.";
        if (!scene.locationName.empty())
            continuityPrompt += " You are currently in " + scene.locationName + ".";

        std::string const triggerName = std::string(scene.raid ? "raid:" : "group:") +
            GroupTriggerName(GroupTrigger::PlayerFollowup);
        if (QueueDialogue(actor, previous, scene.raid ? ChatScope::Raid : ChatScope::Party, "",
                triggerName, reply, RequestPriority::Group, false, false,
                request.conversationDepth + 1, nullptr, nullptr, false, &scene, nullptr, continuityPrompt))
            ++scene.replyTurns;
        else
        {
            TerminateExchange(scene.exchangeId, "followup_failed");
        }
    }

    void Manager::MaybeQueueGroupPlayerFollowup(ChatRequest const& request, std::string const& reply)
    {
        if (!m_config || !m_config->groupChatterEnabled || !m_config->groupPlayerFollowupChance ||
            request.speaker.isBot || !request.speaker.guid)
            return;
        Player* anchor = ObjectAccessor::FindPlayer(ObjectGuid(request.speaker.guid));
        if (!IsOnlineRealPlayer(anchor))
            return;
        Map const* map = anchor->FindMap();
        if (!map)
            return;
        bool const raid = map->IsRaid();
        if (raid && !m_config->raidChatterEnabled)
            return;

        uint32_t groupId = 0;
        std::vector<Player*> bots = CollectGroupBots(anchor, raid, groupId);
        bots.erase(std::remove_if(bots.begin(), bots.end(), [&](Player* bot) {
            return bot->GetObjectGuid().GetRawValue() == request.actor.guid;
        }), bots.end());
        if (bots.empty())
            return;
        if (!GroupTriggerReady(groupId, GroupTrigger::PlayerFollowup,
                m_config->groupPlayerFollowupCooldownSeconds) ||
            !Roll(m_config->groupPlayerFollowupChance))
            return;

        Player* speaker = bots[RandomUInt(0, static_cast<uint32_t>(bots.size() - 1))];
        ActorSnapshot actor = SnapshotBot(speaker);
        actor.anchorPlayerGuid = anchor->GetObjectGuid().GetRawValue();
        SpeakerSnapshot previous;
        previous.guid = request.actor.guid;
        previous.name = request.actor.name;
        previous.race = request.actor.race;
        previous.className = request.actor.className;
        previous.gender = request.actor.gender;
        previous.faction = request.actor.faction;
        previous.guild = request.actor.guild;
        previous.groupStatus = request.actor.groupStatus;
        previous.level = request.actor.level;
        previous.isBot = true;
        std::string const triggerName = std::string(raid ? "raid:" : "group:") +
            GroupTriggerName(GroupTrigger::PlayerFollowup);
        if (QueueDialogue(actor, previous, raid ? ChatScope::Raid : ChatScope::Party, "",
                triggerName, reply, RequestPriority::Group, false, false,
                request.conversationDepth + 1))
            NoteGroupTrigger(groupId, GroupTrigger::PlayerFollowup,
                m_config->groupPlayerFollowupCooldownSeconds);
    }

    void Manager::ScanGroupBots(GroupRuntimeState& state, Player* anchor,
                                std::vector<Player*> const& bots, bool raid)
    {
        size_t alive = 0;
        bool anyInCombat = false;
        for (Player* bot : bots)
        {
            if (bot->IsAlive())
                ++alive;
            anyInCombat = anyInCombat || bot->IsInCombat();
        }
        bool const anchorAlive = anchor->IsAlive();
        size_t const members = bots.size() + 1;
        size_t const deadMembers = (bots.size() - alive) + (anchorAlive ? 0 : 1);
        anyInCombat = anyInCombat || anchor->IsInCombat();

        // Section 24: Stateful Thread combat pause / resume
        if (m_config && m_config->threadsPartyEnable && state.groupId)
        {
            std::string const partyKey = "party:" + std::to_string(state.groupId);
            if (anyInCombat)
                m_threads.InterruptThread(partyKey, "combat");
            else
                m_threads.ResumeThread(partyKey);
        }

        if (state.wipe.Update(members, deadMembers, anyInCombat))
        {
            if (m_config && m_config->threadsPartyEnable && state.groupId)
                m_threads.InterruptThread("party:" + std::to_string(state.groupId), "wipe");

            if (GroupTriggerReady(state.groupId, GroupTrigger::Wipe,
                    m_config->groupWipeCooldownSeconds) &&
                Roll(m_config->groupWipeChance) &&
                QueueGroupChatter(GroupTrigger::Wipe, anchor, "the group just wiped", false))
                NoteGroupTrigger(state.groupId, GroupTrigger::Wipe,
                    m_config->groupWipeCooldownSeconds);
            std::string const instance = anchor->FindMap() ? anchor->FindMap()->GetMapName() : "";
            std::string wipeArea;
            std::string wipeZone;
            std::string wipeMap;
            uint32_t wipeMapId = 0;
            uint32_t wipeAreaId = 0;
            uint32_t wipeZoneId = 0;
            FillLocation(anchor, wipeArea, wipeZone, wipeMap, wipeMapId, wipeAreaId, wipeZoneId);
            for (Player* bot : bots)
            {
                MemoryFacts facts;
                facts.instance = instance;
                facts.zone = wipeZone.empty() ? wipeArea : wipeZone;
                RecordMemory(bot->GetObjectGuid().GetRawValue(),
                    anchor->GetObjectGuid().GetRawValue(), MemoryType::Wipe, facts);
            }
        }

        for (Player* bot : bots)
        {
            uint64_t const guid = bot->GetObjectGuid().GetRawValue();

            // Resurrect: a member that was dead in the previous scan is alive now.
            auto aliveIt = state.aliveLastScan.find(guid);
            bool const wasAlive = aliveIt == state.aliveLastScan.end() ? true : aliveIt->second;
            if (!wasAlive && bot->IsAlive() &&
                GroupTriggerReady(state.groupId, GroupTrigger::Resurrect,
                    m_config->groupResurrectCooldownSeconds) &&
                Roll(m_config->groupResurrectChance))
            {
                if (QueueGroupChatter(GroupTrigger::Resurrect, anchor,
                        bot->GetName() + std::string(" is back on their feet"), false, guid))
                    NoteGroupTrigger(state.groupId, GroupTrigger::Resurrect,
                        m_config->groupResurrectCooldownSeconds);
            }
            state.aliveLastScan[guid] = bot->IsAlive();

            // Quest log diff: accept / objective progress / completion.
            QuestLogSnapshot snapshot;
            snapshot.known = true;
            QuestStatusMap& quests = bot->getQuestStatusMap();
            for (auto const& entry : quests)
            {
                if (entry.second.m_status == QUEST_STATUS_INCOMPLETE)
                    ++snapshot.entries;
                snapshot.hash = MixQuestLogHash(snapshot.hash, entry.first);
                snapshot.hash = MixQuestLogHash(snapshot.hash,
                    static_cast<uint64_t>(entry.second.m_status));
                for (uint32_t count : entry.second.m_itemcount)
                    snapshot.hash = MixQuestLogHash(snapshot.hash, count);
                for (uint32_t count : entry.second.m_creatureOrGOcount)
                    snapshot.hash = MixQuestLogHash(snapshot.hash, count);
            }
            QuestLogSnapshot& previous = state.questLogs[guid];
            QuestLogEvent const questEvent = DiffQuestLog(previous, snapshot);
            previous = snapshot;
            if (questEvent == QuestLogEvent::Accepted &&
                GroupTriggerReady(state.groupId, GroupTrigger::QuestAccept,
                    m_config->groupQuestCooldownSeconds) &&
                Roll(m_config->groupQuestAcceptChance))
            {
                if (QueueGroupChatter(GroupTrigger::QuestAccept, anchor,
                        bot->GetName() + std::string(" picked up a new quest"), false, guid))
                    NoteGroupTrigger(state.groupId, GroupTrigger::QuestAccept,
                        m_config->groupQuestCooldownSeconds);
            }
            else if (questEvent == QuestLogEvent::ObjectiveProgressed &&
                GroupTriggerReady(state.groupId, GroupTrigger::QuestObjective,
                    m_config->groupQuestObjectiveDebounceSeconds) &&
                Roll(m_config->groupQuestObjectiveChance))
            {
                if (QueueGroupChatter(GroupTrigger::QuestObjective, anchor,
                        "that quest objective just moved forward", false, guid))
                    NoteGroupTrigger(state.groupId, GroupTrigger::QuestObjective,
                        m_config->groupQuestObjectiveDebounceSeconds);
            }

            // Low health / low mana callouts with recovery hysteresis.
            uint32_t const maxHealth = bot->GetMaxHealth();
            uint32_t const maxMana = bot->GetMaxPower(POWER_MANA);
            if (maxHealth)
            {
                uint32_t const percent = bot->GetHealth() * 100 / maxHealth;
                uint32_t const threshold = m_config->groupLowHealthThresholdPercent;
                bool const fired = state.healthLatches[guid].Update(
                    percent <= threshold, percent >= std::min<uint32_t>(100, threshold + 15));
                if (fired && GroupTriggerReady(state.groupId, GroupTrigger::LowHealth,
                        m_config->groupLowHealthCooldownSeconds) &&
                    Roll(m_config->groupLowHealthChance) &&
                    QueueGroupChatter(GroupTrigger::LowHealth, anchor,
                        bot->GetName() + std::string(" is low on health"), false, guid))
                    NoteGroupTrigger(state.groupId, GroupTrigger::LowHealth,
                        m_config->groupLowHealthCooldownSeconds);
            }
            if (maxMana)
            {
                uint32_t const percent = bot->GetPower(POWER_MANA) * 100 / maxMana;
                uint32_t const threshold = m_config->groupLowManaThresholdPercent;
                bool const fired = state.manaLatches[guid].Update(
                    percent <= threshold, percent >= std::min<uint32_t>(100, threshold + 10));
                if (fired && GroupTriggerReady(state.groupId, GroupTrigger::LowMana,
                        m_config->groupLowManaCooldownSeconds) &&
                    Roll(m_config->groupLowManaChance) &&
                    QueueGroupChatter(GroupTrigger::LowMana, anchor,
                        bot->GetName() + std::string(" is nearly out of mana"), false, guid))
                    NoteGroupTrigger(state.groupId, GroupTrigger::LowMana,
                        m_config->groupLowManaCooldownSeconds);
            }
        }
    }

    void Manager::RunGroupChatter()
    {
        if (!m_config || (!m_config->groupChatterEnabled && !m_config->raidChatterEnabled))
            return;
        auto const now = Clock::now();

        std::vector<Player*> allEligible;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (IsOnlineRealPlayer(player) && player->IsAlive())
                    allEligible.push_back(player);
            }
        }
        std::vector<Player*> realPlayers;
        if (allEligible.size() <= 64)
            realPlayers = std::move(allEligible);
        else
        {
            static size_t s_groupScanCursor = 0;
            size_t const start = s_groupScanCursor % allEligible.size();
            s_groupScanCursor = (start + 64) % allEligible.size();
            realPlayers.reserve(64);
            for (size_t i = 0; i < 64; ++i)
                realPlayers.push_back(allEligible[(start + i) % allEligible.size()]);
        }

        for (Player* player : realPlayers)
        {
            Map const* map = player->FindMap();
            if (!map || !player->GetGroup())
                continue;
            bool const raid = map->IsRaid();
            if (raid && !m_config->raidChatterEnabled)
                continue;

            uint32_t groupId = 0;
            std::vector<Player*> bots = CollectGroupBots(player, raid, groupId);
            if (bots.empty())
                continue;

            GroupRuntimeState& state = m_groupStates[groupId];
            if (!state.groupId)
            {
                state.groupId = groupId;
                state.nextIdle = now + std::chrono::seconds(m_config->groupChatterScanSeconds);
                state.nextObject = now + std::chrono::seconds(m_config->groupNearbyObjectScanSeconds);
                state.nextQuestion = now + std::chrono::seconds(m_config->groupBotQuestionScanSeconds);
                state.nextMorale = now + std::chrono::seconds(m_config->raidMoraleScanSeconds);

                // First meeting and party membership are deterministic memories:
                // "first met" only when this bot holds no memory of this player yet.
                std::string area;
                std::string zone;
                std::string mapName;
                uint32_t mapId = 0;
                uint32_t areaId = 0;
                uint32_t zoneId = 0;
                FillLocation(player, area, zone, mapName, mapId, areaId, zoneId);
                MemoryFacts facts;
                facts.playerName = player->GetName();
                facts.zone = zone.empty() ? area : zone;
                facts.instance = mapName;
                for (Player* bot : bots)
                {
                    MemoryKey const key { bot->GetObjectGuid().GetRawValue(),
                        player->GetObjectGuid().GetRawValue() };
                    LoadMemories(key);
                    auto found = m_memories.find(key);
                    bool const firstEver = found == m_memories.end() || found->second.empty();
                    if (firstEver)
                        RecordMemory(key.botGuid, key.playerGuid, MemoryType::FirstMet, facts);
                    RecordMemory(key.botGuid, key.playerGuid, MemoryType::PartyMember, facts);
                }
            }
            state.lastSeen = now;

            std::string const instanceKey = std::to_string(player->GetMapId()) + ':' +
                std::to_string(CurrentInstanceId(player));
            uint64_t const instanceHash = static_cast<uint64_t>(player->GetMapId()) * 1000003ull +
                CurrentInstanceId(player);
            if (state.instanceKey != instanceHash)
            {
                state.instanceKey = instanceHash;
                state.bossesKilledInInstance = 0;
                state.questLogs.clear();
            }

            ScanGroupBots(state, player, bots, raid);

            if (now >= state.nextIdle)
            {
                state.nextIdle = now + std::chrono::seconds(raid
                    ? m_config->raidIdleScanSeconds : m_config->groupChatterScanSeconds);
                uint32_t const chance = raid ? m_config->raidIdleChance : m_config->groupIdleChance;
                uint32_t const cooldown = raid ? m_config->raidIdleCooldownSeconds
                                               : m_config->groupIdleCooldownSeconds;
                if (GroupTriggerReady(groupId, GroupTrigger::Idle, cooldown) && Roll(chance))
                {
                    uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
                        now.time_since_epoch()).count());
                    bool gossipRelayed = false;
                    if (m_config->gossipRelayEnable && m_config->gossipRelayPartyEnable &&
                        m_gossip.CanRelayToParty(groupId, nowSec, m_config->gossipRelayCooldownSeconds,
                                                m_config->gossipRelayPartyChance, RandomUInt(1, 100)))
                    {
                        if (GossipItem const* item = m_gossip.GetLatestGossip(player->GetZoneId(), player->GetMapId()))
                        {
                            std::string gossipPrompt = m_gossip.BuildGossipPrompt(*item, "party");
                            if (QueueGroupChatter(GroupTrigger::Idle, player, gossipPrompt, true))
                            {
                                m_gossip.NoteRelay("party:" + std::to_string(groupId), nowSec);
                                NoteGroupTrigger(groupId, GroupTrigger::Idle, cooldown);
                                gossipRelayed = true;
                            }
                        }
                    }

                    if (!gossipRelayed)
                    {
                        std::string cat = SampleCategory(m_config->groupCategoryWeights, "entertainment");
                        std::string prompt = GetRandomPromptForCategory(cat, "group");
                        if (prompt.empty())
                            prompt = "make a short casual remark to the group about what you are doing";
                        if (QueueGroupChatter(GroupTrigger::Idle, player, prompt, true))
                            NoteGroupTrigger(groupId, GroupTrigger::Idle, cooldown);
                    }
                }
            }
            if (raid && now >= state.nextMorale)
            {
                state.nextMorale = now + std::chrono::seconds(m_config->raidMoraleScanSeconds);
                if (GroupTriggerReady(groupId, GroupTrigger::Morale,
                        m_config->raidMoraleCooldownSeconds) &&
                    Roll(m_config->raidMoraleChance) &&
                    QueueGroupChatter(GroupTrigger::Morale, player,
                        "say something that keeps the raid's spirits up", true))
                    NoteGroupTrigger(groupId, GroupTrigger::Morale,
                        m_config->raidMoraleCooldownSeconds);
            }
            if (now >= state.nextQuestion)
            {
                state.nextQuestion = now + std::chrono::seconds(m_config->groupBotQuestionScanSeconds);
                if (GroupTriggerReady(groupId, GroupTrigger::BotQuestion,
                        m_config->groupBotQuestionCooldownSeconds) &&
                    Roll(m_config->groupBotQuestionChance) &&
                    QueueGroupChatter(GroupTrigger::BotQuestion, player,
                        "ask the group one short practical question about what you are doing", true))
                    NoteGroupTrigger(groupId, GroupTrigger::BotQuestion,
                        m_config->groupBotQuestionCooldownSeconds);
            }
            if (now >= state.nextObject)
            {
                state.nextObject = now + std::chrono::seconds(m_config->groupNearbyObjectScanSeconds);
                if (GroupTriggerReady(groupId, GroupTrigger::NearbyObject,
                        m_config->groupNearbyObjectCooldownSeconds) &&
                    Roll(m_config->groupNearbyObjectChance))
                {
                    float const distance = m_config->environmentContextDistance;
                    BoundedGameObjectRangeCheck check(player, distance, 24);
                    std::list<GameObject*> objects;
                    MaNGOS::GameObjectListSearcher<BoundedGameObjectRangeCheck> searcher(objects, check);
                    Cell::VisitGridObjects(player, searcher, distance);
                    std::vector<GameObject*> visible;
                    for (GameObject* object : objects)
                    {
                        if (!object || !object->IsInWorld() || !IsGameObjectSpawned(object) ||
                            !object->GetGOInfo() || object->GetGOInfo()->name.empty() ||
                            !player->IsWithinLOSInMap(object))
                            continue;
                        visible.push_back(object);
                    }
                    if (!visible.empty())
                    {
                        GameObject* object = visible[RandomUInt(0,
                            static_cast<uint32_t>(visible.size() - 1))];
                        std::string const subject = object->GetGOInfo()->name;
                        if (QueueGroupChatter(GroupTrigger::NearbyObject, player,
                                "say something short about " + subject, false))
                            NoteGroupTrigger(groupId, GroupTrigger::NearbyObject,
                                m_config->groupNearbyObjectCooldownSeconds);
                    }
                }
            }
        }
    }

    namespace
    {
        struct GroupTriggerSettings
        {
            uint32_t chance = 0;
            uint32_t cooldownSeconds = 0;
        };
    }

    std::vector<Player*> Manager::GroupBotsForEvent(Player* subject, Player*& anchor,
                                                    bool& raid) const
    {
        std::vector<Player*> bots;
        anchor = nullptr;
        raid = false;
        if (!subject)
            return bots;
        Map const* map = subject->FindMap();
        if (!map)
            return bots;
        raid = map->IsRaid();
        uint32_t groupId = 0;
        if (IsOnlineRealPlayer(subject))
        {
            anchor = subject;
            bots = CollectGroupBots(subject, raid, groupId);
        }
        else
        {
            anchor = FindGroupRealPlayer(subject, raid, groupId);
            if (anchor)
                bots = CollectGroupBots(anchor, raid, groupId);
        }
        return bots;
    }

    void Manager::HandleEventMemories(Player* subject, std::string const& event,
                                      std::string const& detail, uint32_t creatureEntry,
                                      uint32_t creatureRank)
    {
        if (!m_config || !m_config->memoryEnabled || !subject)
            return;

        Player* anchor = nullptr;
        bool raid = false;
        std::vector<Player*> const bots = GroupBotsForEvent(subject, anchor, raid);
        if (!anchor || bots.empty())
            return;
        uint64_t const playerGuid = anchor->GetObjectGuid().GetRawValue();

        MemoryType type = MemoryType::Count;
        if (event == "quest_completed")
            type = MemoryType::QuestCompleted;
        else if (event == "level_up")
            type = MemoryType::LevelUp;
        else if (event == "creature_defeated")
        {
            // Only a classified boss becomes a durable memory; ordinary trash
            // kills are not worth remembering.
            bool const boss = (creatureEntry && IsCuratedBossEntry(creatureEntry)) ||
                creatureRank == CREATURE_ELITE_WORLDBOSS;
            if (!boss)
                return;
            type = MemoryType::BossKill;
        }
        else if (event == "player_defeated")
            type = MemoryType::PvpKill;
        else if (event == "dungeon_completed")
            type = MemoryType::DungeonCompleted;
        else
            return;

        std::string area;
        std::string zone;
        std::string mapName;
        uint32_t mapId = 0;
        uint32_t areaId = 0;
        uint32_t zoneId = 0;
        FillLocation(anchor, area, zone, mapName, mapId, areaId, zoneId);

        MemoryFacts facts;
        facts.playerName = anchor->GetName();
        facts.zone = zone.empty() ? area : zone;
        facts.instance = mapName;
        switch (type)
        {
            case MemoryType::QuestCompleted:
                facts.quest = detail;
                break;
            case MemoryType::LevelUp:
                try { facts.level = static_cast<uint32_t>(std::stoul(detail)); }
                catch (...) { facts.level = anchor->GetLevel(); }
                break;
            case MemoryType::BossKill:
                facts.boss = detail;
                break;
            case MemoryType::PvpKill:
                facts.victim = detail;
                break;
            case MemoryType::DungeonCompleted:
                if (!detail.empty())
                    facts.instance = detail;
                break;
            default:
                break;
        }
        for (Player* bot : bots)
            RecordMemory(bot->GetObjectGuid().GetRawValue(), playerGuid, type, facts);
    }

    bool Manager::HandleGuildLoginGreeting(Player* member)
    {
        if (!m_config || !m_config->guildChatterEnabled ||
            !m_config->guildLoginGreetingEnabled || !IsOnlineRealPlayer(member) ||
            !member->GetGuildId())
            return false;

        uint64_t const playerGuid = member->GetObjectGuid().GetRawValue();
        auto const now = Clock::now();
        auto cooldown = m_guildGreetingCooldowns.find(playerGuid);
        if (cooldown != m_guildGreetingCooldowns.end() && cooldown->second > now)
            return false;

        if (!Roll(m_config->guildLoginGreetingChance))
            return true;      // Claimed event

        LoginGreetingBand const band = SelectLoginGreetingBand(
            m_config->guildLoginGreetingQuickChance,
            m_config->guildLoginGreetingBusyChance,
            RandomUInt(1, 100));
        uint32_t const delaySeconds = PickLoginGreetingDelaySeconds(band, RandomUInt(0, 100));

        PendingGuildGreeting greeting;
        greeting.playerGuid = playerGuid;
        greeting.guildId = member->GetGuildId();
        greeting.playerName = member->GetName();
        greeting.delaySeconds = delaySeconds;
        greeting.scheduledAt = now + std::chrono::seconds(delaySeconds);
        greeting.nextRetry = greeting.scheduledAt;
        greeting.deadline = now + std::chrono::seconds(m_config->guildLoginGreetingReadinessTimeoutSeconds);
        m_pendingGuildGreetings[playerGuid] = greeting;
        m_guildGreetingCooldowns[playerGuid] = now +
            std::chrono::seconds(m_config->guildLoginGreetingCooldownSeconds);
        return true;
    }

    void Manager::CancelPendingGuildGreeting(uint64_t playerGuid)
    {
        m_pendingGuildGreetings.erase(playerGuid);
    }

    void Manager::ProcessPendingGuildGreetings()
    {
        if (m_pendingGuildGreetings.empty())
            return;

        auto const now = Clock::now();
        for (auto it = m_pendingGuildGreetings.begin(); it != m_pendingGuildGreetings.end(); )
        {
            PendingGuildGreeting& greeting = it->second;
            if (now < greeting.nextRetry)
            {
                ++it;
                continue;
            }

            if (now > greeting.deadline)
            {
                it = m_pendingGuildGreetings.erase(it);
                continue;
            }

            Player* member = ObjectAccessor::FindPlayer(ObjectGuid(greeting.playerGuid));
            if (!member || !member->IsInWorld() || member->GetGuildId() != greeting.guildId)
            {
                it = m_pendingGuildGreetings.erase(it);
                continue;
            }

            std::vector<Player*> botCandidates;
            {
                HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
                for (auto const& entry : sObjectAccessor.GetPlayers())
                {
                    Player* candidate = entry.second;
                    if (!candidate || !candidate->IsInWorld() || !candidate->IsAlive() ||
                        candidate == member || candidate->GetGuildId() != greeting.guildId ||
                        !Script_IsAIControlled(candidate))
                        continue;
                    botCandidates.push_back(candidate);
                    if (botCandidates.size() >= m_config->guildLoginGreetingMaxCandidates)
                        break;
                }
            }

            if (botCandidates.empty())
            {
                greeting.nextRetry = now + std::chrono::seconds(m_config->guildLoginGreetingRetryIntervalSeconds);
                ++it;
                continue;
            }

            std::shuffle(botCandidates.begin(), botCandidates.end(), RandomEngine());
            bool const multi = m_config->guildLoginGreetingMultiReplyChance &&
                Roll(m_config->guildLoginGreetingMultiReplyChance);
            uint32_t const responderCount = multi
                ? std::min<uint32_t>(m_config->guildLoginGreetingMaxResponders, static_cast<uint32_t>(botCandidates.size()))
                : 1;

            SpeakerSnapshot speakerSnapshot = SnapshotSpeaker(member);
            bool const addressByName = m_config->guildLoginGreetingPlayerNameChance &&
                Roll(m_config->guildLoginGreetingPlayerNameChance);
            std::string const topic = addressByName
                ? ("greet " + greeting.playerName + ", a guild member who just logged in, by name in one short friendly line")
                : "greet a guild member who just logged in, in one short friendly line";

            for (uint32_t i = 0; i < responderCount; ++i)
            {
                Player* bot = botCandidates[i];
                ActorSnapshot actor = SnapshotBot(bot);
                actor.anchorPlayerGuid = greeting.playerGuid;
                QueueDialogue(actor, speakerSnapshot, ChatScope::Guild, "",
                    "guild:login-greeting", topic, RequestPriority::Group, false, false);
            }

            it = m_pendingGuildGreetings.erase(it);
        }
    }

    bool Manager::TryClaimGroupTrigger(Player* subject, std::string const& event,
                                       std::string const& detail, uint32_t creatureEntry,
                                       uint32_t creatureRank, uint32_t itemQuality)
    {
        if (!m_config || !m_config->groupChatterEnabled || !subject)
            return false;
        Map const* map = subject->FindMap();
        if (!map)
            return false;
        bool const raid = map->IsRaid();
        if (raid && !m_config->raidChatterEnabled)
            return false;
        if (!IsScopeEnabled(*m_config, raid ? ChatScope::Raid : ChatScope::Party))
            return false;

        // Events the generic event system also owns must be claimed even when
        // this roll produces nothing, so one situation never yields two lines.
        bool const legacyShared = event == "died" || event == "creature_defeated" ||
            event == "quest_completed" || event == "item_looted" || event == "rare_item" ||
            event == "epic_item";

        GroupTrigger trigger = GroupTrigger::Idle;
        GroupTriggerSettings settings;
        bool conversation = false;
        if (event == "died")
        {
            trigger = GroupTrigger::Death;
            settings = { m_config->groupDeathChance, m_config->groupDeathCooldownSeconds };
        }
        else if (event == "creature_defeated")
        {
            bool const boss = (creatureEntry && IsCuratedBossEntry(creatureEntry)) ||
                creatureRank == CREATURE_ELITE_WORLDBOSS;
            trigger = boss ? GroupTrigger::BossKill : GroupTrigger::TrashKill;
            settings = boss
                ? GroupTriggerSettings { m_config->groupBossKillChance,
                    m_config->groupBossKillCooldownSeconds }
                : GroupTriggerSettings { m_config->groupKillChance,
                    m_config->groupKillCooldownSeconds };
            conversation = boss;
        }
        else if (event == "quest_completed")
        {
            trigger = GroupTrigger::QuestComplete;
            settings = { m_config->groupQuestCompleteChance,
                m_config->groupQuestCooldownSeconds };
        }
        else if (event == "item_looted" || event == "rare_item" || event == "epic_item")
        {
            LootChanceTable const table { m_config->groupLootUncommonChance,
                m_config->groupLootRareChance, m_config->groupLootEpicChance,
                m_config->groupLootLegendaryChance };
            uint32_t const chance = LootChanceForQuality(itemQuality, table);
            if (!chance)
                return false;     // nothing worth a group reaction; leave the event path alone
            trigger = GroupTrigger::Loot;
            settings = { chance, m_config->groupLootCooldownSeconds };
        }
        else if (event == "released_ghost")
        {
            trigger = GroupTrigger::CorpseRun;
            settings = { m_config->groupCorpseRunChance,
                m_config->groupCorpseRunCooldownSeconds };
        }
        else if (event == "spell_cast")
        {
            // Instances of this hook are hot; short-circuit before touching groups.
            if (!Roll(m_config->groupSpellCastChance))
                return false;
            trigger = GroupTrigger::SpellCast;
            settings = { 100, m_config->groupSpellCastCooldownSeconds };
        }
        else if (event == "zone_changed")
        {
            if (map->IsDungeon())
                return false;     // instance transitions belong to the map-change path
            trigger = GroupTrigger::ZoneChange;
            settings = { m_config->groupZoneChangeChance,
                m_config->groupZoneChangeCooldownSeconds };
        }
        else
            return false;

        if (!legacyShared && trigger != GroupTrigger::SpellCast &&
            !Roll(settings.chance))
            return false;

        uint32_t groupId = 0;
        Player* anchor = nullptr;
        if (IsOnlineRealPlayer(subject))
        {
            anchor = subject;
            if (CollectGroupBots(anchor, raid, groupId).empty())
                return false;
        }
        else
        {
            anchor = FindGroupRealPlayer(subject, raid, groupId);
            if (!anchor)
                return false;
        }
        if (!anchor || !anchor->IsAlive())
            return false;

        if (!GroupTriggerReady(groupId, trigger, settings.cooldownSeconds))
            return legacyShared;  // still on cooldown; only legacy-shared events are owned
        if (trigger == GroupTrigger::BossKill)
        {
            auto state = m_groupStates.find(groupId);
            if (state != m_groupStates.end())
                ++state->second.bossesKilledInInstance;
        }
        if (legacyShared && trigger != GroupTrigger::SpellCast && !Roll(settings.chance))
            return true;      // owned by the group system, this roll produced nothing
        if (QueueGroupChatter(trigger, anchor, detail, conversation))
            NoteGroupTrigger(groupId, trigger, settings.cooldownSeconds);
        return legacyShared;
    }

    void Manager::RunGuildChatter()
    {
        if (!m_config || !m_config->guildChatterEnabled || !IsScopeEnabled(*m_config, ChatScope::Guild))
            return;

        struct GuildCandidate
        {
            uint32_t guildId = 0;
            Player* member = nullptr;
            std::vector<Player*> bots;
        };
        std::vector<GuildCandidate> candidates;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (!player || !player->IsInWorld() || !player->GetGuildId())
                    continue;
                size_t index = candidates.size();
                for (size_t i = 0; i < candidates.size(); ++i)
                    if (candidates[i].guildId == player->GetGuildId())
                    {
                        index = i;
                        break;
                    }
                if (index == candidates.size())
                {
                    candidates.push_back(GuildCandidate { player->GetGuildId(), nullptr, {} });
                    index = candidates.size() - 1;
                }
                GuildCandidate& candidate = candidates[index];
                if (IsOnlineRealPlayer(player))
                {
                    if (!candidate.member)
                        candidate.member = player;
                }
                else if (Script_IsAIControlled(player) && player->IsAlive())
                    candidate.bots.push_back(player);
            }
        }

        auto const now = Clock::now();
        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());
        for (GuildCandidate const& candidate : candidates)
        {
            if (!candidate.member || candidate.bots.empty())
                continue;
            if (!FindOnlineRealGuildAudience(candidate.guildId, ChatScope::Guild))
                continue;
            std::string const key = "guild:" + std::to_string(candidate.guildId) + ":ambient";
            auto cooldown = m_groupTriggerCooldowns.find(key);
            if (cooldown != m_groupTriggerCooldowns.end() && cooldown->second > now)
                continue;
            auto humanActive = m_guildPlayerConversationUntil.find(candidate.guildId);
            if (humanActive != m_guildPlayerConversationUntil.end() && humanActive->second > now)
                continue;

            auto lastPlayerChat = m_guildLastPlayerChat.find(candidate.guildId);
            if (lastPlayerChat != m_guildLastPlayerChat.end() &&
                now - lastPlayerChat->second < std::chrono::seconds(m_config->guildPauseDuringPlayerChatSeconds))
                continue;

            std::string const guildPacingKey = NormalizeGuildPacingKey(candidate.guildId);
            if (m_config->guildPacingEnabled && !m_guildPacing.CanDeliver(guildPacingKey, now))
                continue;

            if (!Roll(m_config->guildAmbientChance))
                continue;

            std::vector<Player*> eligibleBots;
            for (Player* bot : candidate.bots)
            {
                if (!m_guildSpeakerTracker.IsOnCooldown(bot->GetObjectGuid().GetRawValue(), nowSec, m_config->guildBotSpeakerCooldownSeconds))
                    eligibleBots.push_back(bot);
            }
            if (eligibleBots.empty())
                continue;

            std::vector<Player*> shuffled = eligibleBots;
            std::shuffle(shuffled.begin(), shuffled.end(), RandomEngine());
            Player* speaker = shuffled.front();
            auto lastSpeaker = m_guildLastSpeaker.find(candidate.guildId);
            if (lastSpeaker != m_guildLastSpeaker.end() &&
                lastSpeaker->second.first == speaker->GetObjectGuid().GetRawValue() &&
                now - lastSpeaker->second.second <
                    std::chrono::seconds(m_config->guildRecentSpeakerSuppressionSeconds) &&
                shuffled.size() > 1)
                speaker = shuffled[1];

            std::string area, zone, mapName;
            uint32_t mapId = 0, areaId = 0, zoneId = 0;
            FillLocation(candidate.member, area, zone, mapName, mapId, areaId, zoneId);

            std::string topic = "start a short casual guild conversation";
            bool gossipRelayed = false;
            if (m_config->gossipRelayEnable && m_config->gossipRelayGuildEnable &&
                m_gossip.CanRelayToGuild(candidate.guildId, nowSec, m_config->gossipRelayCooldownSeconds,
                                         m_config->gossipRelayGuildChance, RandomUInt(1, 100)))
            {
                if (GossipItem const* item = m_gossip.GetLatestGossip(zoneId, mapId))
                {
                    topic = m_gossip.BuildGossipPrompt(*item, "guild");
                    m_gossip.NoteRelay("guild:" + std::to_string(candidate.guildId), nowSec);
                    gossipRelayed = true;
                }
            }

            if (!gossipRelayed)
            {
                if (Roll(m_config->guildParticipantReferenceChance) && shuffled.size() > 1)
                    topic += ", mentioning another guild member who is online";
                if (Roll(m_config->guildZoneNameChance) && !zone.empty())
                    topic += ", referring to " + zone;
                if (Roll(m_config->guildHistoryContextChance))
                    topic += ", referencing something the guild said recently";
            }

            bool const conversation = shuffled.size() >= 2 &&
                m_config->guildConversationChance && Roll(m_config->guildConversationChance);
            ActorSnapshot actor = SnapshotBot(speaker);
            actor.anchorPlayerGuid = candidate.member->GetObjectGuid().GetRawValue();
            GroupConversation scene;
            if (conversation)
            {
                scene.id = m_nextGroupConversationId++;
                scene.groupId = candidate.guildId;
                scene.mapId = speaker->GetMapId();
                scene.instanceId = CurrentInstanceId(speaker);
                scene.anchorPlayerGuid = candidate.member->GetObjectGuid().GetRawValue();
                scene.maximumLines = std::max<uint32_t>(1, m_config->guildMaximumLines);
                scene.conversation = true;
                scene.guild = true;
                scene.locationName = !area.empty() ? area : (!zone.empty() ? zone : mapName);
                scene.nextTurn = now;

                // F6: Guild reply budget derived as guildMaximumLines - 1, and expiry calculated using 64-bit bounded arithmetic
                uint64_t const guildExpirySeconds = static_cast<uint64_t>(scene.maximumLines) * m_config->requestTtlSeconds +
                    (scene.maximumLines > 1 ? static_cast<uint64_t>(scene.maximumLines - 1) * m_config->guildReplyDelayMaxSeconds : 0);
                scene.expires = now + std::chrono::seconds(std::min<uint64_t>(guildExpirySeconds, 1800));

                uint32_t const maxParticipants = std::max<uint32_t>(2, m_config->guildMaximumParticipants);
                uint32_t const participants = std::min<uint32_t>(
                    maxParticipants,
                    static_cast<uint32_t>(shuffled.size()));
                if (shuffled.front() != speaker)
                    std::swap(shuffled.front(), *std::find(shuffled.begin(), shuffled.end(), speaker));
                for (uint32_t i = 0; i < participants; ++i)
                    scene.speakers.push_back(shuffled[i]->GetObjectGuid().GetRawValue());

                ExchangeId const exchangeId{ m_epoch, 2, scene.id };
                scene.exchangeId = exchangeId;
                scene.laneKey = guildPacingKey;
                scene.minimumGapMilliseconds = m_config->guildChatMinimumGapSeconds * 1000;
                if (m_config->guildPacingEnabled &&
                    !m_guildPacing.Acquire(guildPacingKey, exchangeId, now, m_config->guildChatMinimumGapSeconds * 1000))
                    continue;

                m_groupConversations[std::to_string(scene.id)] = scene;
            }
            if (QueueDialogue(actor, SnapshotSpeaker(candidate.member), ChatScope::Guild, "",
                    "guild:ambient", topic, RequestPriority::Group, false, false, 0,
                    nullptr, nullptr, false,
                    conversation ? &m_groupConversations[std::to_string(scene.id)] : nullptr))
            {
                m_groupTriggerCooldowns[key] = now +
                    std::chrono::seconds(m_config->guildAmbientCooldownSeconds);
                m_guildLastSpeaker[candidate.guildId] =
                    std::make_pair(speaker->GetObjectGuid().GetRawValue(), now);
            }
            else if (conversation)
                TerminateExchange(scene.exchangeId, "admission_failed");
        }
    }

    void Manager::PruneGroupAndGuildState()
    {
        auto const now = Clock::now();
        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());
        for (auto it = m_groupStates.begin(); it != m_groupStates.end(); )
        {
            bool const stale = it->second.lastSeen.time_since_epoch().count() != 0 &&
                now - it->second.lastSeen > std::chrono::minutes(30);
            it = stale ? m_groupStates.erase(it) : std::next(it);
        }
        for (auto it = m_groupTriggerCooldowns.begin(); it != m_groupTriggerCooldowns.end(); )
            it = it->second <= now ? m_groupTriggerCooldowns.erase(it) : std::next(it);
        std::vector<ExchangeId> expiredGroups;
        for (auto const& pair : m_groupConversations)
        {
            if (pair.second.expires <= now)
                expiredGroups.push_back(pair.second.exchangeId);
        }
        for (auto const& exId : expiredGroups)
            TerminateExchange(exId, "expired");
        for (auto it = m_guildGreetingCooldowns.begin(); it != m_guildGreetingCooldowns.end(); )
            it = it->second <= now ? m_guildGreetingCooldowns.erase(it) : std::next(it);
        for (auto it = m_guildReplyDebounce.begin(); it != m_guildReplyDebounce.end(); )
            it = it->second <= now ? m_guildReplyDebounce.erase(it) : std::next(it);

        m_guildPacing.Prune(now);
        m_guildSpeakerTracker.Prune(nowSec, 3600);
        m_groupSpeakerTracker.Prune(nowSec, 3600);

        for (auto it = m_guildLastPlayerChat.begin(); it != m_guildLastPlayerChat.end(); )
            it = (now - it->second > std::chrono::minutes(30)) ? m_guildLastPlayerChat.erase(it) : std::next(it);
        for (auto it = m_groupLastPlayerChat.begin(); it != m_groupLastPlayerChat.end(); )
            it = (now - it->second > std::chrono::minutes(30)) ? m_groupLastPlayerChat.erase(it) : std::next(it);

        uint32_t const sessionTtlSeconds = 86400;
        uint32_t const nowSeconds = static_cast<uint32_t>(time(nullptr));
        for (auto it = m_guildSessionHistory.begin(); it != m_guildSessionHistory.end(); )
        {
            auto const& turns = it->second.Turns();
            bool const stale = turns.empty() ||
                (nowSeconds > turns.back().timestampSeconds && (nowSeconds - turns.back().timestampSeconds) > sessionTtlSeconds);
            it = stale ? m_guildSessionHistory.erase(it) : std::next(it);
        }
        while (m_guildSessionHistory.size() > 4096)
            m_guildSessionHistory.erase(m_guildSessionHistory.begin());

        while (m_lastPlayerMap.size() > 4096)
            m_lastPlayerMap.erase(m_lastPlayerMap.begin());
    }

    void Manager::HandlePlayerMapChanged(Player* player)
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !player ||
            !player->IsInWorld())
            return;

        uint64_t const guid = player->GetObjectGuid().GetRawValue();
        uint32_t const currentMap = player->GetMapId();
        Map const* map = player->FindMap();
        std::string const currentName = map ? map->GetMapName() : "";
        auto found = m_lastPlayerMap.find(guid);
        std::pair<uint32_t, std::string> const previous = found == m_lastPlayerMap.end()
            ? std::make_pair(currentMap, currentName) : found->second;
        m_lastPlayerMap[guid] = std::make_pair(currentMap, currentName);
        if (previous.first == currentMap)
            return;

        bool const enteredInstance = map && map->IsDungeon();
        bool const leftInstance = !enteredInstance && previous.first != 0;

        Player* anchor = nullptr;
        bool raid = false;
        std::vector<Player*> bots = GroupBotsForEvent(player, anchor, raid);
        if (!anchor || bots.empty())
            return;

        if (enteredInstance && m_config->groupChatterEnabled)
        {
            uint32_t groupId = 0;
            CollectGroupBots(anchor, raid, groupId);
            if (GroupTriggerReady(groupId, GroupTrigger::DungeonEntry,
                    m_config->groupDungeonEntryCooldownSeconds) &&
                Roll(m_config->groupDungeonEntryChance))
            {
                if (QueueGroupChatter(GroupTrigger::DungeonEntry, anchor,
                        "the group has just entered " + currentName, true))
                    NoteGroupTrigger(groupId, GroupTrigger::DungeonEntry,
                        m_config->groupDungeonEntryCooldownSeconds);
            }
        }
        else if (leftInstance)
        {
            // Leaving an instance after at least one boss kill is the
            // deterministic "we cleared this place" signal.
            uint32_t groupId = 0;
            std::vector<Player*> const groupBots = CollectGroupBots(anchor, raid, groupId);
            auto state = m_groupStates.find(groupId);
            uint32_t const bosses = state == m_groupStates.end()
                ? 0 : state->second.bossesKilledInInstance;
            if (bosses)
            {
                MemoryFacts facts;
                facts.playerName = anchor->GetName();
                facts.instance = previous.second;
                for (Player* bot : groupBots)
                    RecordMemory(bot->GetObjectGuid().GetRawValue(),
                        anchor->GetObjectGuid().GetRawValue(), MemoryType::DungeonCompleted, facts);
                if (state != m_groupStates.end())
                {
                    state->second.bossesKilledInInstance = 0;
                    state->second.instanceKey = 0;
                }
                HandleEvent(anchor, "dungeon_completed", previous.second);
            }
        }
        else if (m_config->groupChatterEnabled)
        {
            std::string area;
            std::string zone;
            std::string mapName;
            uint32_t mapId = 0;
            uint32_t areaId = 0;
            uint32_t zoneId = 0;
            FillLocation(anchor, area, zone, mapName, mapId, areaId, zoneId);
            uint32_t groupId = 0;
            CollectGroupBots(anchor, raid, groupId);
            if (GroupTriggerReady(groupId, GroupTrigger::ZoneChange,
                    m_config->groupZoneChangeCooldownSeconds) &&
                Roll(m_config->groupZoneChangeChance) &&
                QueueGroupChatter(GroupTrigger::ZoneChange, anchor,
                    "the group has just arrived in " + (zone.empty() ? mapName : zone), true))
                NoteGroupTrigger(groupId, GroupTrigger::ZoneChange,
                    m_config->groupZoneChangeCooldownSeconds);
        }
    }

    void Manager::EnsureGameEventMapsLoaded()
    {
        std::lock_guard<std::mutex> lock(m_gameEventMapsMutex);
        if (m_gameEventMapsLoaded)
            return;
        m_gameEventMapsLoaded = true;
        m_gameEventMaps.clear();
        m_gameEventNames.clear();

        std::string const query =
            "SELECT gec.event, c.map FROM game_event_creature gec JOIN creature c ON gec.guid = c.guid "
            "UNION "
            "SELECT gego.event, go.map FROM game_event_gameobject gego JOIN gameobject go ON gego.guid = go.guid";
        std::unique_ptr<QueryResult> result(WorldDatabase.Query(query.c_str()));
        if (result)
        {
            do
            {
                Field* fields = result->Fetch();
                int16_t ev = fields[0].GetInt16();
                if (ev > 0)
                {
                    uint32_t mapId = fields[1].GetUInt32();
                    m_gameEventMaps[static_cast<uint16_t>(ev)].insert(mapId);
                }
            } while (result->NextRow());
        }

        std::unique_ptr<QueryResult> nameResult(WorldDatabase.Query("SELECT entry, description FROM game_event WHERE description IS NOT NULL AND description != ''"));
        if (nameResult)
        {
            do
            {
                Field* fields = nameResult->Fetch();
                uint16_t entry = fields[0].GetUInt16();
                std::string desc = fields[1].GetCppString();
                if (!desc.empty())
                    m_gameEventNames[entry] = desc;
            } while (nameResult->NextRow());
        }
    }

    std::string Manager::GetGameEventName(uint16_t eventId)
    {
        EnsureGameEventMapsLoaded();

        std::string name;
        {
            std::lock_guard<std::mutex> lock(m_gameEventMapsMutex);
            auto it = m_gameEventNames.find(eventId);
            if (it != m_gameEventNames.end())
                name = it->second;
        }

        // Fallback to sGameEventMgr if not found in cached SQL
        if (name.empty())
        {
            auto const& events = sGameEventMgr.GetEventMap();
            if (eventId < events.size() && !events[eventId].description.empty())
                name = events[eventId].description;
        }

        // Fallback to static holiday dictionary
        if (name.empty())
        {
            static std::unordered_map<uint16_t, std::string> const s_knownHolidayNames = {
                { 1, "Midsummer Fire Festival" },
                { 2, "Feast of Winter Veil" },
                { 4, "Darkmoon Faire (Elwynn)" },
                { 5, "Darkmoon Faire (Mulgore)" },
                { 6, "New Year's Eve Fireworks" },
                { 7, "Lunar Festival" },
                { 8, "Love is in the Air" },
                { 9, "Noblegarden" },
                { 10, "Children's Week" },
                { 11, "Harvest Festival" },
                { 12, "Hallow's End" },
                { 13, "Elemental Invasion" },
                { 14, "Stranglethorn Fishing Extravaganza" },
                { 15, "Stranglethorn Fishing Extravaganza" },
                { 16, "Gurubashi Arena Booty Run" },
                { 17, "Scourge Invasion" },
                { 18, "Call to Arms: Alterac Valley" },
                { 19, "Call to Arms: Warsong Gulch" },
                { 20, "Call to Arms: Arathi Basin" },
                { 22, "Ahn'Qiraj War Effort" },
            };
            auto const hit = s_knownHolidayNames.find(eventId);
            if (hit != s_knownHolidayNames.end())
                name = hit->second;
        }

        // Clean up internal technical tags if present
        if (!name.empty())
        {
            size_t todoPos = name.find(" (TODO)");
            if (todoPos != std::string::npos)
                name = name.substr(0, todoPos);

            size_t devPos = name.find(" (NPC & GO");
            if (devPos != std::string::npos)
                name = name.substr(0, devPos);
        }
        else
        {
            name = "the world celebration";
        }

        return name;
    }

    void Manager::HandleGameEventState(uint16_t eventId, bool started, std::string const& description)
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused)
            return;

        std::string desc = description;
        if (desc.empty() || desc.compare(0, 6, "event ") == 0)
            desc = GetGameEventName(eventId);

        EnsureGameEventMapsLoaded();

        std::set<uint32_t> eventMaps;
        bool hasSpecificMaps = false;
        {
            std::lock_guard<std::mutex> lock(m_gameEventMapsMutex);
            auto const it = m_gameEventMaps.find(eventId);
            if (it != m_gameEventMaps.end() && !it->second.empty())
            {
                eventMaps = it->second;
                hasSpecificMaps = true;
            }
        }

        std::vector<Player*> targets;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (!player || !player->IsInWorld() || !player->IsAlive())
                    continue;

                if (Script_IsAIControlled(player))
                    continue;

                Map* map = player->GetMap();
                if (!map)
                    continue;

                // 1. Dungeon, Raid, Battleground & Arena Isolation:
                // Skip players running inside any instanced content (dungeon, raid, battleground, arena)
                if (map->IsDungeon() || map->IsBattleGround() || map->Instanceable() || player->InBattleGround() || player->InArena())
                    continue;

                // 2. Proximity / Continent Filtering:
                // If the game event is tied to specific maps, only trigger for players on matching maps
                if (hasSpecificMaps && eventMaps.find(player->GetMapId()) == eventMaps.end())
                    continue;

                targets.push_back(player);
            }
        }

        std::string const eventName = started ? "game_event_started" : "game_event_stopped";
        for (Player* target : targets)
            HandleEvent(target, eventName, desc);
    }

    void Manager::LoadInstanceLore()
    {
        m_instanceLore.clear();
        m_instanceLoreLoaded = false;
        if (!m_config)
            return;

        std::vector<fs::path> candidates = {
            fs::path("modules/mod-azeroth-voices/data/instance_lore.json"),
            fs::path("data/instance_lore.json")
        };
        if (!m_config->ragDirectory.empty())
            candidates.push_back(fs::path(m_config->ragDirectory).parent_path() / "instance_lore.json");
#ifdef TW_SOURCE_MODULES_DIR
        candidates.push_back(fs::path(TW_SOURCE_MODULES_DIR) / "mod-azeroth-voices" / "data" /
            "instance_lore.json");
#endif

        for (fs::path const& candidate : candidates)
        {
            std::error_code errorCode;
            if (!fs::exists(candidate, errorCode) || fs::is_directory(candidate, errorCode))
                continue;
            std::ifstream stream(candidate);
            if (!stream)
                continue;

            std::stringstream buffer;
            buffer << stream.rdbuf();
            std::string error;
            if (!ParseInstanceLore(buffer.str(), m_instanceLore, error))
            {
                sLog.outError("[AzerothVoices][LORE] %s could not be parsed: %s",
                    candidate.string().c_str(), error.c_str());
                m_instanceLore.clear();
                continue;
            }
            m_instanceLoreLoaded = true;
            if (!error.empty())
                sLog.outError("[AzerothVoices][LORE] %s loaded %u entries with warnings: %s",
                    candidate.string().c_str(), static_cast<unsigned>(m_instanceLore.size()), error.c_str());
            else
                sLog.outString("[AzerothVoices][LORE] Loaded %u curated instance lore entries from %s.",
                    static_cast<unsigned>(m_instanceLore.size()), candidate.string().c_str());
            return;
        }

        sLog.outString("[AzerothVoices][LORE] No instance_lore.json was found; instances fall back to the "
            "engine map name and the current area.");
    }

    void Manager::PruneGeneralPacing()
    {
        m_generalPacing.Prune(Clock::now());
    }

    void Manager::PrunePartyPacing()
    {
        m_partyPacing.Prune(Clock::now());
    }

    bool Manager::ReserveGeneralPacing(ChatScope scope, std::string const& channelName,
                                       ActorSnapshot const& location, size_t lines)
    {
        if (!m_config || !m_config->generalChatPacingEnabled)
            return true;
        std::string const key = NormalizePacingKey(scope, channelName, location.mapId,
            location.instanceId, location.zoneId, location.instance);
        if (key.empty())
            return true;

        auto const now = Clock::now();
        if (!m_generalPacing.CanDeliver(key, now))
            return false;

        uint32_t const assumedLineCharacters = std::max<uint32_t>(24, m_config->maximumReplyCharacters);
        uint32_t const duration = EstimateExchangeMilliseconds(
            std::max<size_t>(1, lines), m_config->typingSimulationEnabled,
            m_config->typingBaseDelayMilliseconds,
            m_config->typingDelayPerCharacterMilliseconds,
            assumedLineCharacters, 500);
        m_generalPacing.Reserve(key, now, duration,
            m_config->generalChatMinimumGapSeconds * 1000);
        return true;
    }

    void Manager::RunProximity()
    {
        if (!m_config || !m_config->proximityEnabled)
            return;

        auto const now = Clock::now();
        bool const instanceScanDue = now >= m_nextProximityInstanceScan;
        if (instanceScanDue)
            m_nextProximityInstanceScan = now +
                std::chrono::seconds(m_config->proximityInstanceScanSeconds);

        std::vector<Player*> allEligible;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (IsOnlineRealPlayer(player) && player->IsAlive())
                    allEligible.push_back(player);
            }
        }
        std::vector<Player*> players;
        if (allEligible.size() <= 64)
            players = std::move(allEligible);
        else
        {
            static size_t s_proxScanCursor = 0;
            size_t const start = s_proxScanCursor % allEligible.size();
            s_proxScanCursor = (start + 64) % allEligible.size();
            players.reserve(64);
            for (size_t i = 0; i < 64; ++i)
                players.push_back(allEligible[(start + i) % allEligible.size()]);
        }

        for (Player* player : players)
        {
            Map const* map = player->FindMap();
            if (!map)
                continue;
            bool const dungeon = map->IsDungeon();
            // Battlegrounds and arenas are always excluded. Dungeons and raids
            // are optional and use their own scan cadence.
            if (!IsProximityMapEligible(map->IsBattleGround(), false, dungeon,
                    m_config->proximityIncludeInstances))
                continue;
            if (dungeon && !instanceScanDue)
                continue;

            std::string const zoneKey = dungeon
                ? "map:" + InstanceIdentity(player->GetMapId(), CurrentInstanceId(player))
                : "zone:" + std::to_string(player->GetZoneId());
            uint32_t const baseChance = dungeon
                ? m_config->proximityInstanceChance : m_config->proximityOutdoorChance;
            auto counter = m_proximityZoneScenes.find(zoneKey);
            uint32_t const scenes = counter == m_proximityZoneScenes.end() ? 0 : counter->second;
            uint32_t const chance = ApplyZoneFatigue(baseChance, scenes,
                m_config->proximityZoneFatigueScenes,
                m_config->proximityZoneFatigueDecayPercent);

            bool queued = false;
            if (Roll(chance))
                queued = QueueProximityScene(player, false);

            if (queued)
            {
                if (m_proximityZoneScenes.size() < 512 ||
                    m_proximityZoneScenes.count(zoneKey))
                    m_proximityZoneScenes[zoneKey] = scenes + 1;
            }
            else
            {
                uint32_t const decayed = DecayZoneScenes(scenes,
                    m_config->proximityZoneFatigueDecayPercent);
                if (decayed)
                    m_proximityZoneScenes[zoneKey] = decayed;
                else
                    m_proximityZoneScenes.erase(zoneKey);
            }
        }
    }

    bool Manager::QueueProximityScene(Player* anchor, bool forced)
    {
        if (!m_started || m_stopping || m_paused || !m_config || !m_config->proximityEnabled ||
            !anchor || !anchor->IsInWorld() || !anchor->IsAlive())
            return false;
        Map const* map = anchor->FindMap();
        if (!map)
            return false;

        bool const dungeon = map->IsDungeon();
        if (!IsProximityMapEligible(map->IsBattleGround(), false, dungeon,
                m_config->proximityIncludeInstances))
            return false;

        uint32_t const mapId = anchor->GetMapId();
        uint32_t const instanceId = CurrentInstanceId(anchor);
        auto const now = Clock::now();

        std::string const proxKey = NormalizeProximityPacingKey(mapId, instanceId, anchor->GetZoneId());
        auto lastPlayerSay = m_proximityLastPlayerSay.find(proxKey);
        if (lastPlayerSay != m_proximityLastPlayerSay.end() &&
            now - lastPlayerSay->second < std::chrono::seconds(m_config->proximityPauseDuringPlayerChatSeconds))
            return false;

        if (m_config->proximityPacingEnabled && !m_proximityPacing.CanDeliver(proxKey, now))
            return false;

        float const playerDist = m_config->proximityPlayerDistance > 0.0f
            ? m_config->proximityPlayerDistance : 25.0f;
        MaNGOS::AllCreaturesInRange check(anchor, playerDist);
        std::list<Creature*> creatures;
        MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesInRange> searcher(creatures, check);
        Cell::VisitGridObjects(anchor, searcher, playerDist);

        std::vector<Creature*> eligible;
        for (Creature* creature : creatures)
        {
            if (!creature || creature->GetMapId() != mapId)
                continue;
            if (CurrentInstanceId(creature) != instanceId || creature->IsInCombat())
                continue;
            if (!creature->IsWithinLOSInMap(anchor) ||
                !creature->IsVisibleForOrDetect(anchor, anchor, true))
                continue;
            auto cooldown = m_proximitySpeakerCooldowns.find(
                creature->GetObjectGuid().GetRawValue());
            if (cooldown != m_proximitySpeakerCooldowns.end() && cooldown->second > now)
                continue;
            if (!EvaluateProximityCreature(creature, *m_config).eligible)
                continue;
            eligible.push_back(creature);
        }
        if (eligible.empty())
        {
            RecordPreflightRejection(PreflightReason::InvalidActor);
            return false;
        }

        std::shuffle(eligible.begin(), eligible.end(), RandomEngine());
        Creature* first = eligible.front();

        std::vector<Creature*> chosenSpeakers;
        chosenSpeakers.push_back(first);

        bool const wantsConversation = (m_config->proximityMaximumSpeakers > 1) &&
            (forced || (m_config->proximityConversationChance && Roll(m_config->proximityConversationChance)));

        if (wantsConversation)
        {
            float const interNpcDist = m_config->proximityInterNpcDistance > 0.0f
                ? m_config->proximityInterNpcDistance : 25.0f;
            MaNGOS::AllCreaturesInRange secondCheck(first, interNpcDist);
            std::list<Creature*> secondCreatures;
            MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesInRange> secondSearcher(secondCreatures, secondCheck);
            Cell::VisitGridObjects(first, secondSearcher, interNpcDist);

            std::vector<Creature*> secondEligible;
            for (Creature* c2 : secondCreatures)
            {
                if (!c2 || c2 == first || c2->GetMapId() != mapId)
                    continue;
                if (CurrentInstanceId(c2) != instanceId || c2->IsInCombat())
                    continue;
                if (!first->IsWithinLOSInMap(c2))
                    continue;
                if (!c2->IsWithinLOSInMap(anchor) || !c2->IsVisibleForOrDetect(anchor, anchor, true))
                    continue;
                auto cooldown = m_proximitySpeakerCooldowns.find(c2->GetObjectGuid().GetRawValue());
                if (cooldown != m_proximitySpeakerCooldowns.end() && cooldown->second > now)
                    continue;
                if (!EvaluateProximityCreature(c2, *m_config).eligible)
                    continue;
                secondEligible.push_back(c2);
            }

            if (!secondEligible.empty())
            {
                std::shuffle(secondEligible.begin(), secondEligible.end(), RandomEngine());
                chosenSpeakers.push_back(secondEligible.front());

                if (m_config->proximityMaximumSpeakers >= 3 && secondEligible.size() > 1)
                    chosenSpeakers.push_back(secondEligible[1]);
            }
        }

        ProximityScene scene;
        scene.id = m_nextProximitySceneId++;
        if (!scene.id)
            scene.id = m_nextProximitySceneId++;
        scene.anchorPlayerGuid = anchor->GetObjectGuid().GetRawValue();
        scene.mapId = mapId;
        scene.instanceId = instanceId;
        scene.zoneId = anchor->GetZoneId();
        scene.instance = dungeon;
        scene.zoneKey = dungeon
            ? "map:" + InstanceIdentity(mapId, instanceId)
            : "zone:" + std::to_string(scene.zoneId);
        std::string area, zone, mapName;
        uint32_t aMapId = 0, areaId = 0, zoneId = 0;
        FillLocation(anchor, area, zone, mapName, aMapId, areaId, zoneId);
        scene.locationName = !area.empty() ? area : (!zone.empty() ? zone : mapName);
        scene.maximumLines = std::max<uint32_t>(1, m_config->proximityMaximumLines);
        scene.conversation = chosenSpeakers.size() > 1;
        scene.nextTurn = now;
        scene.expires = now + std::chrono::seconds(
            m_config->proximityReplyWindowSeconds +
            (scene.conversation
                ? static_cast<int64_t>(m_config->proximityTurnGapSeconds) * scene.maximumLines : 0));
        for (Creature* creature : chosenSpeakers)
            scene.speakers.push_back(creature->GetObjectGuid().GetRawValue());

        NpcDisposition const disposition = ClassifyNpcDisposition(first, anchor);
        bool const firstIsBoss = ClassifyCreatureBoss(first, *m_config).boss;
        ActorSnapshot actor = SnapshotCreature(first, anchor, disposition,
            "proximity:" + std::string(ProximityRejectionName(ProximityRejection::None)), firstIsBoss);
        std::string topic = dungeon
            ? "this place and what is waiting further inside"
            : "the area around them";

        if (m_config->gossipRelayEnable && m_config->gossipRelaySayEnable)
        {
            uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());
            if (m_gossip.CanRelayToSay(anchor->GetObjectGuid().GetRawValue(), nowSec,
                    m_config->gossipRelayCooldownSeconds, m_config->gossipRelaySayChance, RandomUInt(1, 100)))
            {
                if (GossipItem const* item = m_gossip.GetLatestGossip(scene.zoneId, scene.mapId))
                {
                    topic = m_gossip.BuildGossipPrompt(*item, "say");
                    m_gossip.NoteRelay("say:" + std::to_string(anchor->GetObjectGuid().GetRawValue()), nowSec);
                }
            }
        }

        std::string const sceneKey = std::to_string(scene.id);
        ExchangeId const exchangeId{ m_epoch, 3, scene.id };
        scene.exchangeId = exchangeId;
        scene.laneKey = proxKey;
        scene.minimumGapMilliseconds = m_config->proximityMinimumGapSeconds * 1000;

        if (m_config->proximityPacingEnabled &&
            !m_proximityPacing.Acquire(proxKey, exchangeId, now, m_config->proximityMinimumGapSeconds * 1000))
        {
            return false;
        }

        m_proximityScenes[sceneKey] = scene;
        ProximityScene& stored = m_proximityScenes[sceneKey];

        if (!QueueDialogue(actor, SnapshotSpeaker(anchor), ChatScope::Say, "", "proximity",
                topic, RequestPriority::Ambient, true, false, 0, &stored))
        {
            TerminateExchange(exchangeId, "admission_failed");
            return false;
        }

        // F3: Immediate cooldown on 'first' REMOVED! Cooldown is only applied to deliveredSpeakers upon actual delivery.
        if (m_config->debug)
            sLog.outDebug("[AzerothVoices] Proximity scene %llu queued with %u speaker(s) on map %u:%u.",
                static_cast<unsigned long long>(scene.id),
                static_cast<unsigned>(scene.speakers.size()), mapId, instanceId);
        return true;
    }

    void Manager::MaybeQueueProximityTurn(ChatRequest const& request, std::string const& reply)
    {
        if (!m_config || !request.sceneId)
            return;
        auto found = m_proximityScenes.find(std::to_string(request.sceneId));
        if (found == m_proximityScenes.end())
            return;
        ProximityScene& scene = found->second;

        auto const now = Clock::now();
        if (!scene.conversation || scene.deliveredLines >= scene.maximumLines ||
            scene.replyTurns >= m_config->proximityMaximumReplyTurns || now > scene.expires)
        {
            TerminateExchange(scene.exchangeId, "finished");
            return;
        }

        Player* anchor = ObjectAccessor::FindPlayer(ObjectGuid(scene.anchorPlayerGuid));
        if (!anchor || !anchor->IsInWorld() || !anchor->IsAlive() ||
            anchor->GetMapId() != scene.mapId ||
            CurrentInstanceId(anchor) != scene.instanceId)
        {
            TerminateExchange(scene.exchangeId, "anchor_unavailable");
            return;
        }

        Creature* next = nullptr;
        if (!scene.speakers.empty())
        {
            size_t const count = scene.speakers.size();
            size_t targetIdx = scene.deliveredLines % count;
            if (scene.speakers[targetIdx] == request.actor.guid && count > 1)
                targetIdx = (targetIdx + 1) % count;

            for (size_t step = 0; step < count; ++step)
            {
                size_t const checkIdx = (targetIdx + step) % count;
                uint64_t const guid = scene.speakers[checkIdx];
                if (guid == request.actor.guid && count > 1)
                    continue;

                Creature* creature = GetCreatureFromAnchor(*anchor, ObjectGuid(guid));
                if (!creature || creature->IsInCombat())
                    continue;

                float const maxDist = m_config->proximityPlayerDistance > 0.0f
                    ? m_config->proximityPlayerDistance : 25.0f;
                if (!creature->IsWithinDist(anchor, maxDist, false))
                    continue;

                if (!creature->IsWithinLOSInMap(anchor) ||
                    !creature->IsVisibleForOrDetect(anchor, anchor, true))
                    continue;

                if (!EvaluateProximityCreature(creature, *m_config).eligible)
                    continue;

                next = creature;
                break;
            }
        }

        if (!next)
        {
            TerminateExchange(scene.exchangeId, "next_speaker_unavailable");
            return;
        }

        NpcDisposition const disposition = ClassifyNpcDisposition(next, anchor);
        ActorSnapshot actor = SnapshotCreature(next, anchor, disposition,
            "proximity-conversation", ClassifyCreatureBoss(next, *m_config).boss);

        SpeakerSnapshot previous;
        previous.guid = request.actor.guid;
        previous.name = request.actor.name;
        previous.race = request.actor.race;
        previous.className = request.actor.className;
        previous.gender = request.actor.gender;
        previous.faction = request.actor.faction;
        previous.guild = request.actor.guild;
        previous.groupStatus = request.actor.groupStatus;
        previous.level = request.actor.level;
        previous.isBot = false;

        uint32_t const delay = RandomUInt(m_config->proximityReplyDelayMinSeconds, m_config->proximityReplyDelayMaxSeconds);
        scene.nextTurn = now + std::chrono::seconds(delay);

        std::string continuityPrompt = "Respond in character to what " + previous.name + " just said: \"" + reply + "\". Keep the conversation between the two of you flowing naturally.";
        if (!scene.locationName.empty())
            continuityPrompt += " You are speaking in " + scene.locationName + ".";

        if (QueueDialogue(actor, previous, ChatScope::Say, "", "proximity-followup", reply,
                RequestPriority::Ambient, true, false, request.conversationDepth + 1, &scene, nullptr, false, nullptr, nullptr, continuityPrompt))
        {
            ++scene.replyTurns;
        }
        else
        {
            TerminateExchange(scene.exchangeId, "followup_failed");
        }
    }

    void Manager::PruneProximityScenes()
    {
        auto const now = Clock::now();
        std::vector<ExchangeId> expiredScenes;
        for (auto const& pair : m_proximityScenes)
        {
            if (pair.second.expires <= now)
                expiredScenes.push_back(pair.second.exchangeId);
        }
        for (auto const& exId : expiredScenes)
            TerminateExchange(exId, "expired");
        for (auto it = m_proximitySpeakerCooldowns.begin(); it != m_proximitySpeakerCooldowns.end(); )
            it = it->second <= now ? m_proximitySpeakerCooldowns.erase(it) : std::next(it);
        for (auto it = m_activeSayConversations.begin(); it != m_activeSayConversations.end(); )
            it = it->second.expires <= now ? m_activeSayConversations.erase(it) : std::next(it);
        for (auto it = m_partyLastSpeaker.begin(); it != m_partyLastSpeaker.end(); )
            it = now - it->second.second > std::chrono::minutes(5) ? m_partyLastSpeaker.erase(it) : std::next(it);

        m_proximityPacing.Prune(now);
        for (auto it = m_proximityLastPlayerSay.begin(); it != m_proximityLastPlayerSay.end(); )
            it = (now - it->second > std::chrono::minutes(30)) ? m_proximityLastPlayerSay.erase(it) : std::next(it);
    }

    void Manager::RecordSayConversationTurn(uint64_t playerGuid, uint64_t partnerGuid,
                                           std::string const& partnerName, bool isNpc,
                                           uint32_t mapId, uint32_t instanceId,
                                           std::string const& playerMessage,
                                           std::string const& reply)
    {
        if (!m_config || !playerGuid || !partnerGuid)
            return;

        auto const now = Clock::now();
        auto& conv = m_activeSayConversations[playerGuid];
        if (conv.playerGuid != playerGuid || conv.partnerGuid != partnerGuid || conv.expires < now)
        {
            conv.playerGuid = playerGuid;
            conv.partnerGuid = partnerGuid;
            conv.partnerName = partnerName;
            conv.isNpc = isNpc;
            conv.mapId = mapId;
            conv.instanceId = instanceId;
            conv.turnCount = 1;
        }
        else
        {
            ++conv.turnCount;
        }

        if (!playerMessage.empty())
            conv.lastPlayerMessage = playerMessage;
        if (!reply.empty())
            conv.lastReply = reply;
        conv.lastActivity = now;

        uint32_t const windowSeconds = m_config->sayConversationReplyWindowSeconds > 0
            ? m_config->sayConversationReplyWindowSeconds : m_config->proximityReplyWindowSeconds;
        conv.expires = now + std::chrono::seconds(windowSeconds);
    }

    Manager::ActiveSayConversation* Manager::FindActiveSayConversation(Player* player)
    {
        if (!player || !m_config)
            return nullptr;

        uint64_t const playerGuid = player->GetObjectGuid().GetRawValue();
        auto it = m_activeSayConversations.find(playerGuid);
        if (it == m_activeSayConversations.end())
            return nullptr;

        auto const now = Clock::now();
        if (it->second.expires < now)
        {
            m_activeSayConversations.erase(it);
            return nullptr;
        }

        uint32_t const maxTurns = m_config->sayConversationMaxTurns > 0
            ? m_config->sayConversationMaxTurns : m_config->proximityMaximumReplyTurns;
        if (it->second.turnCount >= maxTurns)
        {
            m_activeSayConversations.erase(it);
            return nullptr;
        }

        if (it->second.mapId != player->GetMapId() ||
            it->second.instanceId != CurrentInstanceId(player))
        {
            m_activeSayConversations.erase(it);
            return nullptr;
        }

        return &it->second;
    }

    void Manager::RunBossDialogue()
    {
        if (!m_config || !m_config->bossDialogueEnabled)
            return;

        auto const now = Clock::now();
        std::vector<Player*> allEligible;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (IsOnlineRealPlayer(player) && player->IsAlive())
                    allEligible.push_back(player);
            }
        }
        std::vector<Player*> players;
        if (allEligible.size() <= 64)
            players = std::move(allEligible);
        else
        {
            static size_t s_bossScanCursor = 0;
            size_t const start = s_bossScanCursor % allEligible.size();
            s_bossScanCursor = (start + 64) % allEligible.size();
            players.reserve(64);
            for (size_t i = 0; i < 64; ++i)
                players.push_back(allEligible[(start + i) % allEligible.size()]);
        }

        for (Player* player : players)
        {
            Map const* map = player->FindMap();
            if (!map || !map->IsDungeon() || map->IsBattleGround())
                continue;

            uint32_t const mapId = player->GetMapId();
            uint32_t const instanceId = CurrentInstanceId(player);
            float const distance = m_config->bossDialogueMaximumDistance;
            MaNGOS::AllCreaturesInRange check(player, distance);
            std::list<Creature*> creatures;
            MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesInRange> searcher(creatures, check);
            Cell::VisitGridObjects(player, searcher, distance);

            for (Creature* creature : creatures)
            {
                if (!creature || creature->GetMapId() != mapId ||
                    CurrentInstanceId(creature) != instanceId)
                    continue;
                if (!ClassifyCreatureBoss(creature, *m_config).boss)
                    continue;
                if (!creature->IsAlive() || creature->IsInCombat())
                    continue;
                if (NpcPlayableFactionReaction(creature) >= REP_NEUTRAL)
                    continue;
                if (!creature->IsWithinLOSInMap(player) ||
                    !creature->IsVisibleForOrDetect(player, player, true))
                    continue;
                float const safeDistance = creature->GetAttackDistance(player) +
                    m_config->bossDialogueAggroMargin;
                if (creature->IsWithinDist(player, safeDistance, false))
                    continue;

                std::string const key = InstanceIdentity(mapId, instanceId) + ':' +
                    std::to_string(creature->GetObjectGuid().GetRawValue());
                auto inserted = m_bossPresences.emplace(key, BossPresence());
                BossPresence& presence = inserted.first->second;
                if (inserted.second)
                {
                    presence.key = key;
                    presence.bossGuid = creature->GetObjectGuid().GetRawValue();
                    presence.entry = creature->GetCreatureInfo() ? creature->GetCreatureInfo()->entry : 0;
                    presence.mapId = mapId;
                    presence.instanceId = instanceId;
                    presence.anchorPlayerGuid = player->GetObjectGuid().GetRawValue();
                    presence.name = creature->GetName();
                    presence.subName = creature->GetSubName();
                    std::string area;
                    std::string zone;
                    std::string mapName;
                    uint32_t filledMapId = 0;
                    uint32_t areaId = 0;
                    uint32_t zoneId = 0;
                    FillLocation(creature, area, zone, mapName, filledMapId, areaId, zoneId);
                    presence.mapName = mapName.empty() ? map->GetMapName() : mapName;
                    presence.area = area.empty() ? zone : area;
                    presence.loreContext = BuildInstanceLoreContext(mapId, presence.mapName,
                        presence.area, m_instanceLore);
                    presence.chance = m_config->bossDialogueRepeatChance;
                    presence.lastSeen = now;
                    presence.nextAutomatic = now + std::chrono::seconds(RandomUInt(
                        m_config->bossDialogueInitialDelayMinimumSeconds,
                        m_config->bossDialogueInitialDelayMaximumSeconds));
                    continue;
                }

                presence.lastSeen = now;
                presence.anchorPlayerGuid = player->GetObjectGuid().GetRawValue();
                if (now < presence.nextAutomatic)
                    continue;

                bool queued = false;
                if (Roll(presence.chance))
                {
                    NpcDisposition const disposition = ClassifyNpcDisposition(creature, player);
                    ActorSnapshot actor = SnapshotCreature(creature, player, disposition,
                        "boss:" + std::string(BossClassificationSourceName(
                            ClassifyCreatureBoss(creature, *m_config).source)), true);
                    queued = QueueDialogue(actor, SnapshotSpeaker(player), ChatScope::Say, "",
                        "boss-automatic", presence.area, RequestPriority::Nearby, false, false,
                        0, nullptr, &presence);
                }

                if (queued)
                {
                    ++presence.automaticLines;
                    uint32_t const decay = m_config->bossDialogueRepeatChanceDecayPercent;
                    presence.chance = std::max<uint32_t>(m_config->bossDialogueRepeatChanceFloor,
                        static_cast<uint32_t>(static_cast<uint64_t>(presence.chance) *
                            (100 - std::min<uint32_t>(100, decay)) / 100));
                }
                presence.nextAutomatic = now + std::chrono::seconds(RandomUInt(
                    m_config->bossDialogueRepeatDelayMinimumSeconds,
                    m_config->bossDialogueRepeatDelayMaximumSeconds));
            }
        }
    }

    void Manager::PruneBossPresences()
    {
        if (!m_config)
            return;
        auto const now = Clock::now();
        for (auto it = m_bossPresences.begin(); it != m_bossPresences.end(); )
        {
            auto const age = now - it->second.lastSeen;
            it = age > std::chrono::seconds(m_config->bossDialoguePresenceResetSeconds)
                ? m_bossPresences.erase(it) : std::next(it);
        }
    }

    void Manager::NoteBossLineDelivered(ChatRequest const& request, std::string const& text)
    {
        if (!m_config || request.bossKey.empty())
            return;
        auto found = m_bossPresences.find(request.bossKey);
        if (found == m_bossPresences.end())
            return;
        BossPresence& presence = found->second;
        presence.recentLines.push_back(text);
        while (presence.recentLines.size() > 5)
            presence.recentLines.pop_front();
        presence.lastSeen = Clock::now();
        if (request.bossDirected && request.speaker.guid)
            presence.directedCooldowns[request.speaker.guid] = Clock::now() +
                std::chrono::seconds(m_config->bossDialogueDirectedReplyCooldownSeconds);
    }

    bool Manager::QueueBossDirectedReply(Player* speaker, std::string const& message)
    {
        if (!m_config || !m_config->bossDialogueEnabled || !speaker)
            return false;

        auto const now = Clock::now();
        uint64_t const playerGuid = speaker->GetObjectGuid().GetRawValue();
        uint32_t const mapId = speaker->GetMapId();
        uint32_t const instanceId = CurrentInstanceId(speaker);

        for (auto& entry : m_bossPresences)
        {
            BossPresence& presence = entry.second;
            if (presence.mapId != mapId || presence.instanceId != instanceId)
                continue;
            Creature* boss = GetCreatureFromAnchor(*speaker, ObjectGuid(presence.bossGuid));
            if (!boss || !boss->IsAlive() || boss->IsInCombat())
                continue;
            if (NpcPlayableFactionReaction(boss) >= REP_NEUTRAL)
                continue;
            if (!boss->IsWithinDist(speaker, m_config->bossDialogueMaximumDistance, false))
                continue;
            float const safeDistance = boss->GetAttackDistance(speaker) +
                m_config->bossDialogueAggroMargin;
            if (boss->IsWithinDist(speaker, safeDistance, false))
                continue;
            if (!boss->IsWithinLOSInMap(speaker) ||
                !boss->IsVisibleForOrDetect(speaker, speaker, true))
                continue;

            auto cooldown = presence.directedCooldowns.find(playerGuid);
            if (cooldown != presence.directedCooldowns.end() && cooldown->second > now)
                continue;

            NpcDisposition const disposition = ClassifyNpcDisposition(boss, speaker);
            ActorSnapshot actor = SnapshotCreature(boss, speaker, disposition, "boss-directed", true);
            presence.lastSeen = now;
            presence.anchorPlayerGuid = playerGuid;
            if (QueueDialogue(actor, SnapshotSpeaker(speaker), ChatScope::Say, "",
                    "boss-directed", message, RequestPriority::Direct, false, false,
                    0, nullptr, &presence, true))
                return true;
        }
        return false;
    }

    bool Manager::ProcessPlayerSay(Player* speaker, std::string const& message,
                                   std::string const& /*targetName*/,
                                   std::string const& /*channelName*/,
                                   Creature** outHandledNpc)
    {
        if (!m_started || !m_config || !speaker || !m_config->npcReplies)
            return false;

        float const distance = m_config->npcDistance;
        MaNGOS::AllCreaturesInRange check(speaker, distance);
        std::list<Creature*> creatures;
        MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesInRange> searcher(creatures, check);
        Cell::VisitGridObjects(speaker, searcher, distance);

        std::vector<Creature*> candidates;
        std::vector<std::string> names;
        for (Creature* creature : creatures)
        {
            if (!creature || !creature->IsInWorld() || !creature->IsAlive() ||
                !creature->GetCreatureInfo())
                continue;
            if (!creature->IsWithinLOSInMap(speaker))
                continue;
            bool const boss = ClassifyCreatureBoss(creature, *m_config).boss;
            if (boss)
            {
                if (creature->IsInCombat() || NpcPlayableFactionReaction(creature) >= REP_NEUTRAL)
                    continue;
            }
            else if (EvaluateNpcSpeaker(creature, m_config->sayDistance, *m_config) !=
                     NpcEligibilityResult::Eligible)
                continue;
            candidates.push_back(creature);
            names.push_back(creature->GetName());
        }

        // 1. An eligible named NPC. A full-name match beats a unique
        //    first-token match, and an ambiguous name selects nothing.
        NpcNameMatch const match = SelectNamedNpc(names, message);
        if (match.found && match.index < candidates.size())
        {
            Creature* chosen = candidates[match.index];
            if (ClassifyCreatureBoss(chosen, *m_config).boss)
                return QueueBossDirectedReply(speaker, message);
            NpcDisposition const disposition = ClassifyNpcDisposition(chosen, speaker);
            ActorSnapshot actor = SnapshotCreature(chosen, speaker, disposition,
                match.kind == NameMatchKind::FullName ? "named-full" : "named-first");
            if (QueueDialogue(actor, SnapshotSpeaker(speaker), ChatScope::Say, "",
                    "targeted-npc-named", message, RequestPriority::Direct, false, false))
            {
                RecordSayConversationTurn(speaker->GetObjectGuid().GetRawValue(),
                    chosen->GetObjectGuid().GetRawValue(), chosen->GetName(),
                    true, speaker->GetMapId(), CurrentInstanceId(speaker), message, "");
                if (outHandledNpc)
                    *outHandledNpc = chosen;
                return true;
            }
        }

        // 2. The explicitly selected target.
        ObjectGuid const selected = speaker->GetSelectionGuid();
        if (selected.IsCreature())
        {
            Creature* selectedNpc = GetCreatureFromAnchor(*speaker, selected);
            if (selectedNpc && selectedNpc->IsInWorld() && selectedNpc->IsAlive() &&
                selectedNpc->IsWithinLOSInMap(speaker) &&
                EvaluateNpcSpeaker(selectedNpc, m_config->sayDistance, *m_config) ==
                    NpcEligibilityResult::Eligible &&
                (!m_config->disableRepliesInCombat || !selectedNpc->IsInCombat()))
            {
                NpcDisposition const disposition = ClassifyNpcDisposition(selectedNpc, speaker);
                ActorSnapshot actor = SnapshotCreature(selectedNpc, speaker, disposition, "selected");
                if (QueueDialogue(actor, SnapshotSpeaker(speaker), ChatScope::Say, "",
                        "targeted-npc-selected", message, RequestPriority::Direct, false, false))
                {
                    RecordSayConversationTurn(speaker->GetObjectGuid().GetRawValue(),
                        selectedNpc->GetObjectGuid().GetRawValue(), selectedNpc->GetName(),
                        true, speaker->GetMapId(), CurrentInstanceId(speaker), message, "");
                    if (outHandledNpc)
                        *outHandledNpc = selectedNpc;
                    return true;
                }
            }
        }

        // 3. Active multi-turn proximity conversation sequence with an NPC.
        //    If the player already spoke to an NPC and speaks again in /say without naming
        //    or selecting another actor, the same NPC responds with high priority.
        if (!selected.IsPlayer())
        {
            ActiveSayConversation* activeConv = FindActiveSayConversation(speaker);
            if (activeConv)
            {
                if (activeConv->isNpc)
                {
                    Creature* partner = GetCreatureFromAnchor(*speaker, ObjectGuid(activeConv->partnerGuid));
                    if (partner && partner->IsInWorld() && partner->IsAlive() &&
                        partner->IsWithinDist(speaker, m_config->sayDistance, false) &&
                        partner->IsWithinLOSInMap(speaker) &&
                        (!m_config->disableRepliesInCombat || !partner->IsInCombat()) &&
                        EvaluateNpcSpeaker(partner, m_config->sayDistance, *m_config) == NpcEligibilityResult::Eligible)
                    {
                        NpcDisposition const disposition = ClassifyNpcDisposition(partner, speaker);
                        ActorSnapshot actor = SnapshotCreature(partner, speaker, disposition, "conversation-sequence");
                        if (QueueDialogue(actor, SnapshotSpeaker(speaker), ChatScope::Say, "",
                                "targeted-npc-conversation-sequence", message, RequestPriority::Direct,
                                false, false, activeConv->turnCount))
                        {
                            RecordSayConversationTurn(speaker->GetObjectGuid().GetRawValue(),
                                activeConv->partnerGuid, activeConv->partnerName,
                                true, speaker->GetMapId(), CurrentInstanceId(speaker), message, "");
                            if (outHandledNpc)
                                *outHandledNpc = partner;
                            return true;
                        }
                    }
                }
                else
                {
                    // Active conversation is with a PlayerBot; yield to ProcessChat bot routing
                    return false;
                }
            }
        }

        // 4. The last active scene participant, if the scene is still open.
        auto const now = Clock::now();
        for (auto& entry : m_proximityScenes)
        {
            ProximityScene& scene = entry.second;
            if (scene.anchorPlayerGuid != speaker->GetObjectGuid().GetRawValue() ||
                scene.expires <= now || scene.mapId != speaker->GetMapId() ||
                scene.instanceId != CurrentInstanceId(speaker))
                continue;
            for (uint64_t guid : scene.speakers)
            {
                Creature* participant = GetCreatureFromAnchor(*speaker, ObjectGuid(guid));
                if (!participant || !participant->IsAlive() || participant->IsInCombat() ||
                    !participant->IsWithinDist(speaker, m_config->sayDistance, false) ||
                    !participant->IsWithinLOSInMap(speaker) ||
                    !EvaluateProximityCreature(participant, *m_config).eligible)
                    continue;
                NpcDisposition const disposition = ClassifyNpcDisposition(participant, speaker);
                ActorSnapshot actor = SnapshotCreature(participant, speaker, disposition,
                    "scene-participant");
                if (QueueDialogue(actor, SnapshotSpeaker(speaker), ChatScope::Say, "",
                        "targeted-npc-scene", message, RequestPriority::Direct, false, false))
                {
                    if (outHandledNpc)
                        *outHandledNpc = participant;
                    return true;
                }
            }
            break;
        }

        // 5. Otherwise open a fresh proximity scene around the speaker.
        return QueueProximityScene(speaker, true);
    }

    Creature* Manager::FindMentionedNpc(Player* speaker, std::string const& message)
    {
        if (!speaker || !speaker->IsInWorld() || message.empty() || !m_config)
            return nullptr;

        float const distance = m_config->npcDistance;
        MaNGOS::AllCreaturesInRange check(speaker, distance);
        std::list<Creature*> creatures;
        MaNGOS::CreatureListSearcher<MaNGOS::AllCreaturesInRange> searcher(creatures, check);
        Cell::VisitGridObjects(speaker, searcher, distance);

        std::vector<Creature*> candidates;
        std::vector<std::string> names;
        for (Creature* creature : creatures)
        {
            if (!creature || !creature->IsInWorld() || !creature->IsAlive() || !creature->GetCreatureInfo())
                continue;
            if (!creature->IsWithinLOSInMap(speaker))
                continue;
            candidates.push_back(creature);
            names.push_back(creature->GetName());
        }

        if (candidates.empty())
            return nullptr;

        NpcNameMatch const match = SelectNamedNpc(names, message);
        if (match.found && match.index < candidates.size())
            return candidates[match.index];

        return nullptr;
    }

    void Manager::MaybeQueueTargetedNpcObserverComment(Player* speaker, Creature* targetedNpc,
                                                      std::string const& message,
                                                      std::string const& channelName)
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !speaker || !targetedNpc)
            return;
        if (!m_config->targetedNpcBotCommentsEnabled || m_config->targetedNpcMaxBotComments == 0)
            return;

        // Roll once for the interaction whether an observer comment should happen.
        if (!Roll(m_config->targetedNpcBotCommentChance))
            return;

        auto const now = Clock::now();
        uint64_t const npcGuid = targetedNpc->GetObjectGuid().GetRawValue();

        // Check if an observer comment already occurred recently for this NPC interaction
        auto lastComment = m_npcLastInteractionCommentTime.find(npcGuid);
        if (lastComment != m_npcLastInteractionCommentTime.end() &&
            now - lastComment->second < std::chrono::seconds(m_config->npcReplyObserverCooldownSeconds))
            return;

        std::vector<Player*> onlinePlayers;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
                if (entry.second)
                    onlinePlayers.push_back(entry.second);
        }

        std::vector<ObserverCandidate> eligibleBots;
        std::unordered_map<uint64_t, Player*> botMap;
        float const sayDist = m_config->sayDistance;

        for (Player* bot : onlinePlayers)
        {
            if (!bot || bot == speaker || !bot->IsInWorld() || !bot->IsAlive() ||
                !Script_IsAIControlled(bot))
                continue;

            uint64_t const botGuid = bot->GetObjectGuid().GetRawValue();

            if (bot->GetMapId() != speaker->GetMapId() ||
                CurrentInstanceId(bot) != CurrentInstanceId(speaker))
                continue;

            if (m_config->disableRepliesInCombat && bot->IsInCombat())
                continue;

            // Must be within say range of the interaction
            if (!bot->IsWithinDist(speaker, sayDist, false))
                continue;

            // Line of sight to the speaker
            if (!bot->IsWithinLOSInMap(speaker))
                continue;

            // Respect actor cooldown
            auto cd = m_actorCooldowns.find(botGuid);
            if (cd != m_actorCooldowns.end() && cd->second > now)
                continue;

            // Respect observer cooldown
            auto observerCd = m_npcReplyObserverCooldowns.find(botGuid);
            if (observerCd != m_npcReplyObserverCooldowns.end() && observerCd->second > now)
                continue;

            // Standard real player audience check
            if (!HasNearbyRealPlayer(bot, sayDist))
                continue;

            float const dist = bot->GetDistance(speaker);
            eligibleBots.push_back({ botGuid, bot->GetName(), dist });
            botMap[botGuid] = bot;
        }

        if (eligibleBots.empty())
            return;

        std::vector<ObserverCandidate> chosen = SelectObserverCandidates(
            eligibleBots, m_config->targetedNpcMaxBotComments);

        ActorSnapshot npcSnapshot = SnapshotCreature(targetedNpc, speaker,
            ClassifyNpcDisposition(targetedNpc, speaker), "targeted-npc");
        SpeakerSnapshot speakerSnapshot = SnapshotSpeaker(speaker);

        m_npcLastInteractionCommentTime[npcGuid] = now;

        for (ObserverCandidate const& candidate : chosen)
        {
            Player* bot = botMap[candidate.guid];
            if (!bot)
                continue;

            m_npcReplyObserverCooldowns[candidate.guid] =
                now + std::chrono::seconds(m_config->npcReplyObserverCooldownSeconds);

            ActorSnapshot botActor = SnapshotBot(bot);
            QueueDialogue(botActor, speakerSnapshot, ChatScope::Say, channelName,
                "targeted-npc-observer", message, RequestPriority::Nearby,
                false, false, 0, nullptr, nullptr, false, nullptr, &npcSnapshot);

            if (m_config->debug)
            {
                sLog.outDebug("[AzerothVoices] Queued targeted-npc-observer comment for bot %s overhearing %s speaking to %s",
                    botActor.name.c_str(), speaker->GetName(), npcSnapshot.name.c_str());
            }
        }
    }

    void Manager::MaybeQueueNpcReplyObserverComment(Player* originalPlayer,
                                                   ActorSnapshot const& npcActor,
                                                   std::string const& playerMessage,
                                                   std::string const& npcReply)
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !originalPlayer)
            return;
        if (!m_config->npcReplyObserverEnabled)
            return;

        // Roll once for whether a bot reacts to the NPC's reply
        if (!Roll(m_config->npcReplyObserverChance))
            return;

        auto const now = Clock::now();
        uint64_t const npcGuid = npcActor.guid;

        // Check if an interaction comment already occurred recently for this NPC interaction
        auto lastComment = m_npcLastInteractionCommentTime.find(npcGuid);
        if (lastComment != m_npcLastInteractionCommentTime.end() &&
            now - lastComment->second < std::chrono::seconds(m_config->npcReplyObserverCooldownSeconds))
            return;

        std::vector<Player*> onlinePlayers;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
                if (entry.second)
                    onlinePlayers.push_back(entry.second);
        }

        std::vector<ObserverCandidate> eligibleBots;
        std::unordered_map<uint64_t, Player*> botMap;
        float const sayDist = m_config->sayDistance;

        for (Player* bot : onlinePlayers)
        {
            if (!bot || bot == originalPlayer || !bot->IsInWorld() || !bot->IsAlive() ||
                !Script_IsAIControlled(bot))
                continue;

            uint64_t const botGuid = bot->GetObjectGuid().GetRawValue();

            if (bot->GetMapId() != originalPlayer->GetMapId() ||
                CurrentInstanceId(bot) != CurrentInstanceId(originalPlayer))
                continue;

            if (m_config->disableRepliesInCombat && bot->IsInCombat())
                continue;

            // Must be within say range of original player
            if (!bot->IsWithinDist(originalPlayer, sayDist, false))
                continue;

            // Line of sight to original player
            if (!bot->IsWithinLOSInMap(originalPlayer))
                continue;

            // Respect actor cooldown
            auto cd = m_actorCooldowns.find(botGuid);
            if (cd != m_actorCooldowns.end() && cd->second > now)
                continue;

            // Respect observer cooldown
            auto observerCd = m_npcReplyObserverCooldowns.find(botGuid);
            if (observerCd != m_npcReplyObserverCooldowns.end() && observerCd->second > now)
                continue;

            // Standard real player audience check
            if (!HasNearbyRealPlayer(bot, sayDist))
                continue;

            float const dist = bot->GetDistance(originalPlayer);
            eligibleBots.push_back({ botGuid, bot->GetName(), dist });
            botMap[botGuid] = bot;
        }

        if (eligibleBots.empty())
            return;

        // Pick one observer candidate to react to the NPC's response
        std::vector<ObserverCandidate> chosen = SelectObserverCandidates(eligibleBots, 1);
        if (chosen.empty())
            return;

        Player* bot = botMap[chosen.front().guid];
        if (!bot)
            return;

        m_npcLastInteractionCommentTime[npcGuid] = now;
        m_npcReplyObserverCooldowns[chosen.front().guid] =
            now + std::chrono::seconds(m_config->npcReplyObserverCooldownSeconds);

        ActorSnapshot botActor = SnapshotBot(bot);
        SpeakerSnapshot speakerSnapshot = SnapshotSpeaker(originalPlayer);

        QueueDialogue(botActor, speakerSnapshot, ChatScope::Say, "",
            "npc-reply-observer", npcReply, RequestPriority::Nearby,
            false, false, 0, nullptr, nullptr, false, nullptr, &npcActor, playerMessage);

        if (m_config->debug)
        {
            sLog.outDebug("[AzerothVoices] Queued npc-reply-observer comment for bot %s reacting to NPC %s's reply to %s",
                botActor.name.c_str(), npcActor.name.c_str(), originalPlayer->GetName());
        }
    }

    void Manager::MaybeQueueTargetedBotObserverComment(Player* speaker, Player* targetedBot,
                                                      ChatScope scope,
                                                      std::string const& message,
                                                      std::string const& channelName)
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !speaker || !targetedBot)
            return;
        if (!m_config->targetedBotObserverEnabled)
            return;
        // A whisper is private: a bot standing next to the player must not have overheard it.
        if (scope == ChatScope::Whisper)
            return;

        if (!Roll(m_config->targetedBotCommentOnPlayerChance))
            return;

        auto const now = Clock::now();
        uint64_t const targetedGuid = targetedBot->GetObjectGuid().GetRawValue();

        auto lastComment = m_botLastInteractionCommentTime.find(targetedGuid);
        if (lastComment != m_botLastInteractionCommentTime.end() &&
            now - lastComment->second < std::chrono::seconds(m_config->targetedBotObserverCooldownSeconds))
            return;

        std::vector<Player*> eligibleBots;
        float const distLimit = (scope == ChatScope::Yell) ? m_config->yellDistance : m_config->sayDistance;

        if (scope == ChatScope::Party || scope == ChatScope::Raid)
        {
            if (Group* grp = speaker->GetGroup())
            {
                for (GroupReference* ref = grp->GetFirstMember(); ref; ref = ref->next())
                {
                    Player* member = ref->getSource();
                    if (!member || member == speaker || member == targetedBot ||
                        !member->IsInWorld() || !member->IsAlive() || !Script_IsAIControlled(member))
                        continue;
                    if (m_config->disableRepliesInCombat && member->IsInCombat())
                        continue;
                    auto cd = m_botReplyObserverCooldowns.find(member->GetObjectGuid().GetRawValue());
                    if (cd != m_botReplyObserverCooldowns.end() && cd->second > now)
                        continue;
                    eligibleBots.push_back(member);
                }
            }
        }
        else
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* bot = entry.second;
                if (!bot || bot == speaker || bot == targetedBot || !bot->IsInWorld() || !bot->IsAlive() ||
                    !Script_IsAIControlled(bot))
                    continue;
                if (bot->GetMapId() != speaker->GetMapId() ||
                    CurrentInstanceId(bot) != CurrentInstanceId(speaker))
                    continue;
                if (m_config->disableRepliesInCombat && bot->IsInCombat())
                    continue;
                if (!bot->IsWithinDist(speaker, distLimit, false))
                    continue;
                if (!bot->IsWithinLOSInMap(speaker))
                    continue;
                auto cd = m_botReplyObserverCooldowns.find(bot->GetObjectGuid().GetRawValue());
                if (cd != m_botReplyObserverCooldowns.end() && cd->second > now)
                    continue;
                if (!HasNearbyRealPlayer(bot, distLimit))
                    continue;
                eligibleBots.push_back(bot);
            }
        }

        if (eligibleBots.empty())
            return;

        Player* chosen = eligibleBots[RandomUInt(0, static_cast<uint32_t>(eligibleBots.size() - 1))];
        m_botLastInteractionCommentTime[targetedGuid] = now;
        m_botReplyObserverCooldowns[chosen->GetObjectGuid().GetRawValue()] =
            now + std::chrono::seconds(m_config->targetedBotObserverCooldownSeconds);

        ActorSnapshot botActor = SnapshotBot(chosen);
        ActorSnapshot targetedBotSnapshot = SnapshotBot(targetedBot);
        SpeakerSnapshot speakerSnapshot = SnapshotSpeaker(speaker);

        QueueDialogue(botActor, speakerSnapshot, scope, channelName,
            "targeted-bot-observer", message, RequestPriority::Nearby,
            false, false, 0, nullptr, nullptr, false, nullptr, nullptr, "", &targetedBotSnapshot);

        if (m_config->debug)
        {
            sLog.outDebug("[AzerothVoices] Queued targeted-bot-observer comment for bot %s observing %s speaking to %s",
                botActor.name.c_str(), speaker->GetName(), targetedBotSnapshot.name.c_str());
        }
    }

    void Manager::MaybeQueueBotReplyObserverComment(Player* originalPlayer,
                                                   ActorSnapshot const& botActor,
                                                   ChatScope scope,
                                                   std::string const& channelName,
                                                   std::string const& playerMessage,
                                                   std::string const& botReply)
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !originalPlayer)
            return;
        if (!m_config->targetedBotObserverEnabled)
            return;
        // A whisper is private: a bot standing next to the player must not have overheard it.
        if (scope == ChatScope::Whisper)
            return;

        if (!Roll(m_config->targetedBotCommentOnReplyChance))
            return;

        auto const now = Clock::now();
        uint64_t const targetedGuid = botActor.guid;

        auto lastComment = m_botLastInteractionCommentTime.find(targetedGuid);
        if (lastComment != m_botLastInteractionCommentTime.end() &&
            now - lastComment->second < std::chrono::seconds(m_config->targetedBotObserverCooldownSeconds))
            return;

        std::vector<Player*> eligibleBots;
        float const distLimit = (scope == ChatScope::Yell) ? m_config->yellDistance : m_config->sayDistance;

        if (scope == ChatScope::Party || scope == ChatScope::Raid)
        {
            if (Group* grp = originalPlayer->GetGroup())
            {
                for (GroupReference* ref = grp->GetFirstMember(); ref; ref = ref->next())
                {
                    Player* member = ref->getSource();
                    if (!member || member == originalPlayer || member->GetObjectGuid().GetRawValue() == targetedGuid ||
                        !member->IsInWorld() || !member->IsAlive() || !Script_IsAIControlled(member))
                        continue;
                    if (m_config->disableRepliesInCombat && member->IsInCombat())
                        continue;
                    auto cd = m_botReplyObserverCooldowns.find(member->GetObjectGuid().GetRawValue());
                    if (cd != m_botReplyObserverCooldowns.end() && cd->second > now)
                        continue;
                    eligibleBots.push_back(member);
                }
            }
        }
        else
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* bot = entry.second;
                if (!bot || bot == originalPlayer || bot->GetObjectGuid().GetRawValue() == targetedGuid ||
                    !bot->IsInWorld() || !bot->IsAlive() || !Script_IsAIControlled(bot))
                    continue;
                if (bot->GetMapId() != originalPlayer->GetMapId() ||
                    CurrentInstanceId(bot) != CurrentInstanceId(originalPlayer))
                    continue;
                if (m_config->disableRepliesInCombat && bot->IsInCombat())
                    continue;
                if (!bot->IsWithinDist(originalPlayer, distLimit, false))
                    continue;
                if (!bot->IsWithinLOSInMap(originalPlayer))
                    continue;
                auto cd = m_botReplyObserverCooldowns.find(bot->GetObjectGuid().GetRawValue());
                if (cd != m_botReplyObserverCooldowns.end() && cd->second > now)
                    continue;
                if (!HasNearbyRealPlayer(bot, distLimit))
                    continue;
                eligibleBots.push_back(bot);
            }
        }

        if (eligibleBots.empty())
            return;

        Player* chosen = eligibleBots[RandomUInt(0, static_cast<uint32_t>(eligibleBots.size() - 1))];
        m_botLastInteractionCommentTime[targetedGuid] = now;
        m_botReplyObserverCooldowns[chosen->GetObjectGuid().GetRawValue()] =
            now + std::chrono::seconds(m_config->targetedBotObserverCooldownSeconds);

        ActorSnapshot observerActor = SnapshotBot(chosen);
        SpeakerSnapshot speakerSnapshot = SnapshotSpeaker(originalPlayer);

        QueueDialogue(observerActor, speakerSnapshot, scope, channelName,
            "bot-reply-observer", botReply, RequestPriority::Nearby,
            false, false, 0, nullptr, nullptr, false, nullptr, nullptr, playerMessage, &botActor);

        if (m_config->debug)
        {
            sLog.outDebug("[AzerothVoices] Queued bot-reply-observer comment for bot %s reacting to bot %s's reply to %s",
                observerActor.name.c_str(), botActor.name.c_str(), originalPlayer->GetName());
        }
    }

    void Manager::SetPaused(bool paused)
    {
        m_paused = paused;
        if (paused)
        {
            ++m_barrensEpoch;
            m_barrensScenes.clear();
        }
    }

    bool Manager::IsPaused() const
    {
        return m_paused;
    }

    StatusSnapshot Manager::GetStatus() const
    {
        StatusSnapshot status;
        status.configurationLoaded = m_config != nullptr;
        status.enabled = m_started && m_config && m_config->enabled;
        status.playerbotsLlmEnabled = m_config ? m_config->playerbotsLlmEnabled : false;
        status.paused = m_paused;
        status.workers = static_cast<uint32_t>(m_workers.size());
        status.inFlight = m_inFlight;
        status.accepted = m_accepted;
        status.completed = m_completed;
        status.failed = m_failed;
        status.dropped = m_dropped;
        status.conversations = m_history.size();
        status.surroundingScopes = m_surroundingChat.size();
        status.snapshotHistories = m_snapshotHistory.size();
        status.historyDatabaseAvailable = m_historyDatabaseAvailable;
        status.snapshotDatabaseAvailable = m_snapshotDatabaseAvailable;
        status.personalityDatabaseAvailable = m_personalityDatabaseAvailable;
        status.personalities = m_personalities.size();
        status.personalityGenerationsPending = m_pendingPersonalityRequests.size();
        status.sentimentDatabaseAvailable = m_sentimentDatabaseAvailable;
        status.sentiments = m_sentiments.size();
        status.sentimentWritesPending = m_pendingSentimentWrites.size();
        status.addonDatabaseAvailable = m_addonDatabaseAvailable;
        status.groupConversations = m_groupConversations.size();
        status.trackedGroups = m_groupStates.size();
        status.memoryDatabaseAvailable = m_memoryDatabaseAvailable;
        status.memoryPairs = m_memories.size();
        status.memoryWritesPending = m_pendingMemoryWrites.size();
        status.thinkingFallbacks = m_thinkingFallbacks;
        status.proximityScenes = m_proximityScenes.size();
        status.proximityZoneCounters = m_proximityZoneScenes.size();
        status.bossPresences = m_bossPresences.size();
        status.instanceLoreEntries = m_instanceLore.size();
        status.generalPacingWindows = m_generalPacing.Size();
        status.partyPacingWindows = m_partyPacing.Size();
        status.pendingGuildGreetings = m_pendingGuildGreetings.size();
        status.guildSessionHistories = m_guildSessionHistory.size();
        status.generalSpeakersOnCooldown = m_generalSpeakerTracker.Size();
        status.gossipTargetsOnCooldown = 0;
        status.ragEntries = m_rag.size();
        status.ragFiles = m_ragFiles;
        status.ragParseFailures = m_ragParseFailures;
        status.scheduledLines = m_scheduled.size();
        if (m_config)
        {
            status.endpoint = SanitizeEndpoint(m_config->endpoint);
            status.model = m_config->model;
            status.worldChannelName = m_config->worldChannelName;
            status.historyStorageMode = m_config->historyStorageMode;
            status.snapshotStorageMode = m_config->snapshotStorageMode;
            status.personalityEnabled = m_config->personalityEnabled;
            status.sentimentEnabled = m_config->sentimentEnabled;
            status.addonEnabled = m_config->addonEnabled;
            status.proximityEnabled = m_config->proximityEnabled;
            status.bossDialogueEnabled = m_config->bossDialogueEnabled;
            status.groupChatterEnabled = m_config->groupChatterEnabled;
            status.raidChatterEnabled = m_config->raidChatterEnabled;
            status.guildChatterEnabled = m_config->guildChatterEnabled;
            status.generalChatterEnabled = m_config->generalChatterEnabled;
            status.targetedNpcBotCommentsEnabled = m_config->targetedNpcBotCommentsEnabled;
            status.targetedNpcBotCommentChance = m_config->targetedNpcBotCommentChance;
            status.memoryEnabled = m_config->memoryEnabled;
            status.thinkingMode = m_config->thinkingMode;
            status.thinkingProvider = Reasoning::ProviderName(
                Reasoning::DetectProvider(m_config->endpoint));
            status.thinkingCapability = Reasoning::CapabilityName(
                Reasoning::DetectCapability(Reasoning::DetectProvider(m_config->endpoint),
                    m_config->model));
            status.thinkingEffort = m_config->thinkingEffort;
            status.thinkingAutoKinds = m_config->thinkingAutoKinds;
            status.ragEnabled = m_config->ragEnabled;
            status.environmentEnabled = m_config->environmentContextEnabled;
            status.snapshotEnabled = m_config->snapshotEnabled;
            status.apiConfigured = !m_config->endpoint.empty() &&
                (!m_config->model.empty() || !m_config->apiJsonTemplate.empty()) &&
                (!m_config->ResolveApiKey().empty() || IsLocalEndpoint(m_config->endpoint));
        }
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            for (auto const& queue : m_queues)
                status.queued += queue.size();
        }
        return status;
    }

    bool Manager::IsWorldChannel(std::string const& channelName) const
    {
        if (!m_config)
            return false;
        std::string a = channelName;
        std::string b = m_config->worldChannelName;
        std::transform(a.begin(), a.end(), a.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        std::transform(b.begin(), b.end(), b.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        return a == b;
    }

    bool Manager::HasActiveBarrensScene(std::string const& channelName) const
    {
        if (!m_config || !m_config->barrensEnabled)
            return false;

        std::string ch = channelName.empty() ? m_config->worldChannelName : channelName;
        std::transform(ch.begin(), ch.end(), ch.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        std::string const audienceKey = "world:" + ch;
        auto it = m_barrensScenes.find(audienceKey);
        return it != m_barrensScenes.end() && it->second.phase != BarrensScenePhase::Finished && it->second.phase != BarrensScenePhase::Cancelled;
    }

    bool Manager::HasActiveGeneralConversation(std::string const& channelName) const
    {
        if (!m_config || !m_config->generalChatterEnabled)
            return false;

        std::string ch = channelName.empty() ? m_config->worldChannelName : channelName;
        std::transform(ch.begin(), ch.end(), ch.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });

        auto const now = Clock::now();
        for (auto const& pair : m_generalConversations)
        {
            if (pair.second.expires > now)
            {
                std::string convCh = pair.second.channel.empty() ? m_config->worldChannelName : pair.second.channel;
                std::transform(convCh.begin(), convCh.end(), convCh.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                if (convCh == ch)
                    return true;
            }
        }
        return false;
    }

    void Manager::NotePlayerWorldChat(std::string const& channelName)
    {
        std::string ch = channelName.empty() ? (m_config ? m_config->worldChannelName : "world") : channelName;
        std::transform(ch.begin(), ch.end(), ch.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        m_barrensLastPlayerChat["world:" + ch] = Clock::now();
        m_generalLastPlayerChat["world:" + ch] = Clock::now();
    }

    void Manager::MaybeQueueGeneralTurn(ChatRequest const& request, std::string const& reply)
    {
        if (!m_config || !request.generalConversationId)
            return;

        auto it = m_generalConversations.find(request.generalConversationId);
        if (it == m_generalConversations.end())
            return;

        GeneralConversation& scene = it->second;
        auto const now = Clock::now();

        if (scene.deliveredLines >= scene.maximumLines || now > scene.expires)
        {
            TerminateExchange(scene.exchangeId, "finished");
            return;
        }

        size_t const turn = scene.deliveredLines;
        size_t const poolSize = scene.speakers.size();
        if (poolSize < 2)
        {
            TerminateExchange(scene.exchangeId, "too_few_speakers");
            return;
        }

        uint64_t const nextGuid = scene.speakers[turn % poolSize];
        Player* nextSpeaker = ObjectAccessor::FindPlayer(ObjectGuid(nextGuid));
        if (!nextSpeaker || !nextSpeaker->IsInWorld() || !nextSpeaker->IsAlive())
        {
            TerminateExchange(scene.exchangeId, "speaker_dead_or_offline");
            return;
        }

        Player* anchor = ObjectAccessor::FindPlayer(ObjectGuid(scene.anchorPlayerGuid));
        if (!anchor || !anchor->IsInWorld())
            anchor = nextSpeaker;

        ActorSnapshot actor = SnapshotBot(nextSpeaker);
        SpeakerSnapshot prevSpeaker;
        prevSpeaker.guid = request.actor.guid;
        prevSpeaker.name = request.actor.name;
        prevSpeaker.race = request.actor.race;
        prevSpeaker.className = request.actor.className;
        prevSpeaker.gender = request.actor.gender;
        prevSpeaker.faction = request.actor.faction;
        prevSpeaker.guild = request.actor.guild;
        prevSpeaker.level = request.actor.level;
        prevSpeaker.isBot = true;

        uint32_t const delay = RandomUInt(m_config->generalReplyDelayMinSeconds, m_config->generalReplyDelayMaxSeconds);

        // "Respond to what X said" alone makes small models echo the line back as a question and then
        // brag about their own activity; a sampled reply move mirrors how real channel replies vary.
        static char const* const replyMoves[] = {
            "React with one to three words only (like 'lul', 'lol', 'kek', 'based', 'nah', 'cope', 'F', 'true', 'skill issue', '?').",
            "React with one to three words only: a short laugh, groan or one-word verdict.",
            "Make a joke or roast about what they said, one line.",
            "Disagree bluntly and give one reason.",
            "Add one concrete fact, tip or personal anecdote that builds on it, without asking anything.",
            "Ignore the thread and drop an unrelated thought, complaint or trade/LFG message, like real channel noise.",
            "Answer or agree plainly, in one short sentence."
        };
        std::string continuityPrompt = request.actor.name + " just posted in the channel: \"" + reply + "\". Reply as another player. Your move: " + replyMoves[RandomUInt(0, 6)] +
            " Do not repeat or paraphrase their message, do not ask them a question back, and do not compare it to what you are doing.";

        if (!QueueGeneralDialogue(actor, prevSpeaker, scene.channel, "conversation",
                reply, scene.id, static_cast<uint32_t>(turn), delay, continuityPrompt))
        {
            TerminateExchange(scene.exchangeId, "dialogue_enqueue_failed");
        }
    }

    void Manager::TerminateExchange(ExchangeId exchangeId, char const* reason)
    {
        if (!exchangeId.IsValid() || exchangeId.epoch != m_epoch)
            return;

        auto const now = Clock::now();
        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count());

        if (m_config && m_config->debug)
        {
            sLog.outDebug("[AzerothVoices] Terminating exchange d=%u id=%llu reason=%s",
                exchangeId.domain, static_cast<unsigned long long>(exchangeId.id), reason ? reason : "unspecified");
        }

        switch (exchangeId.domain)
        {
            case 0: // General
            {
                auto it = m_generalConversations.find(exchangeId.id);
                if (it != m_generalConversations.end())
                {
                    GeneralConversation const scene = std::move(it->second);
                    m_generalConversations.erase(it);

                    for (uint64_t guid : scene.deliveredSpeakers)
                        m_generalSpeakerTracker.RecordSpeech(guid, nowSec);
                    bool const delivered = scene.deliveredLines > 0;
                    std::string const pacingKey = !scene.laneKey.empty() ? scene.laneKey :
                        NormalizePacingKey(ChatScope::World, scene.channel, 0, 0, scene.zoneId, false);
                    m_generalPacing.Release(pacingKey, exchangeId, now, delivered);
                }
                else
                {
                    m_generalPacing.Release("", exchangeId, now, false);
                }
                break;
            }
            case 1: // Group / Party
            {
                auto it = m_groupConversations.find(std::to_string(exchangeId.id));
                if (it != m_groupConversations.end())
                {
                    GroupConversation const scene = std::move(it->second);
                    m_groupConversations.erase(it);

                    for (uint64_t guid : scene.deliveredSpeakers)
                        m_groupSpeakerTracker.RecordSpeech(guid, nowSec);
                    bool const delivered = scene.deliveredLines > 0;
                    std::string const partyKey = !scene.laneKey.empty() ? scene.laneKey :
                        PartyPacingKey(scene.groupId, -1);
                    m_partyPacing.Release(partyKey, exchangeId, now, delivered);
                }
                else
                {
                    m_partyPacing.Release("", exchangeId, now, false);
                }
                break;
            }
            case 2: // Guild
            {
                auto it = m_groupConversations.find(std::to_string(exchangeId.id));
                if (it != m_groupConversations.end())
                {
                    GroupConversation const scene = std::move(it->second);
                    m_groupConversations.erase(it);

                    for (uint64_t guid : scene.deliveredSpeakers)
                        m_guildSpeakerTracker.RecordSpeech(guid, nowSec);
                    bool const delivered = scene.deliveredLines > 0;
                    std::string const guildKey = !scene.laneKey.empty() ? scene.laneKey :
                        NormalizeGuildPacingKey(scene.groupId);
                    m_guildPacing.Release(guildKey, exchangeId, now, delivered);
                }
                else
                {
                    m_guildPacing.Release("", exchangeId, now, false);
                }
                break;
            }
            case 3: // Proximity
            {
                auto it = m_proximityScenes.find(std::to_string(exchangeId.id));
                if (it != m_proximityScenes.end())
                {
                    ProximityScene const scene = std::move(it->second);
                    m_proximityScenes.erase(it);

                    for (uint64_t guid : scene.deliveredSpeakers)
                    {
                        m_proximitySpeakerCooldowns[guid] = now +
                            std::chrono::seconds(m_config->proximityEntityCooldownSeconds);
                    }
                    bool const delivered = scene.deliveredLines > 0;
                    std::string const proxKey = !scene.laneKey.empty() ? scene.laneKey :
                        NormalizeProximityPacingKey(scene.mapId, scene.instanceId, scene.zoneId, scene.instance);
                    m_proximityPacing.Release(proxKey, exchangeId, now, delivered);
                }
                else
                {
                    m_proximityPacing.Release("", exchangeId, now, false);
                }
                break;
            }
            default:
                break;
        }
    }

    void Manager::OnGeneralDeliveryFailed(ChatRequest const& request)
    {
        if (request.exchangeId.IsValid())
        {
            TerminateExchange(request.exchangeId, "delivery_failed");
            return;
        }
        if (!request.generalConversationId)
            return;
        auto it = m_generalConversations.find(request.generalConversationId);
        if (it == m_generalConversations.end())
            return;
        auto const now = Clock::now();
        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
            now.time_since_epoch()).count());
        for (uint64_t guid : it->second.deliveredSpeakers)
            m_generalSpeakerTracker.RecordSpeech(guid, nowSec);
        if (m_config->generalChatPacingEnabled)
        {
            std::string const pacingKey = !it->second.laneKey.empty() ? it->second.laneKey :
                NormalizePacingKey(ChatScope::World, it->second.channel, 0, 0, it->second.zoneId, false);
            m_generalPacing.Release(pacingKey, it->second.exchangeId, now, it->second.deliveredLines > 0);
        }
        m_generalConversations.erase(it);
    }

    void Manager::OnGroupDeliveryFailed(ChatRequest const& request)
    {
        if (request.exchangeId.IsValid())
        {
            TerminateExchange(request.exchangeId, "delivery_failed");
            return;
        }
        if (!request.groupConversationId)
            return;
        auto it = m_groupConversations.find(std::to_string(request.groupConversationId));
        if (it == m_groupConversations.end())
            return;
        auto const now = Clock::now();
        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
            now.time_since_epoch()).count());
        for (uint64_t guid : it->second.deliveredSpeakers)
        {
            if (it->second.guild)
                m_guildSpeakerTracker.RecordSpeech(guid, nowSec);
            else
                m_groupSpeakerTracker.RecordSpeech(guid, nowSec);
        }
        m_groupConversations.erase(it);
    }

    void Manager::OnProximityDeliveryFailed(ChatRequest const& request)
    {
        if (request.exchangeId.IsValid())
        {
            TerminateExchange(request.exchangeId, "delivery_failed");
            return;
        }
        if (!request.sceneId)
            return;
        auto it = m_proximityScenes.find(std::to_string(request.sceneId));
        if (it == m_proximityScenes.end())
            return;
        auto const now = Clock::now();
        uint32_t const cooldown = (m_config && m_config->proximityEntityCooldownSeconds > 0)
            ? m_config->proximityEntityCooldownSeconds : 300;
        for (uint64_t guid : it->second.deliveredSpeakers)
            m_proximitySpeakerCooldowns[guid] = now + std::chrono::seconds(cooldown);
        m_proximityScenes.erase(it);
    }

    void Manager::ScheduleNextBarrensCheck()
    {
        uint32_t const interval = (m_config && m_config->barrensCheckIntervalSeconds > 0)
            ? m_config->barrensCheckIntervalSeconds : 60;
        m_nextBarrensCheck = Clock::now() + std::chrono::seconds(interval);
    }

    void Manager::PruneBarrensNovelty()
    {
        if (!m_config)
            return;

        auto const now = Clock::now();
        for (auto& pair : m_barrensNoveltyRings)
            pair.second.Prune(now, m_config->barrensAITopicNoveltyWindowSeconds);

        for (auto it = m_barrensTopicCooldowns.begin(); it != m_barrensTopicCooldowns.end(); )
        {
            if (it->second <= now)
                it = m_barrensTopicCooldowns.erase(it);
            else
                ++it;
        }

        for (auto it = m_barrensBotCooldowns.begin(); it != m_barrensBotCooldowns.end(); )
        {
            if (it->second <= now)
                it = m_barrensBotCooldowns.erase(it);
            else
                ++it;
        }
    }

    void Manager::RunBarrensChatter()
    {
        if (!m_started || !m_config || !m_config->enabled || m_paused || !m_config->barrensEnabled ||
            !IsScopeEnabled(*m_config, ChatScope::World))
            return;

        std::string const channel = m_config->worldChannelName.empty() ? "world" : Lower(m_config->worldChannelName);
        std::string const audienceKey = "world:" + channel;

        auto const now = Clock::now();
        auto cdIt = m_barrensChannelCooldowns.find(audienceKey);
        if (cdIt != m_barrensChannelCooldowns.end() && cdIt->second > now)
            return;

        if (m_barrensScenes.count(audienceKey) > 0)
            return;

        if (HasActiveGeneralConversation(channel))
            return;

        if (!FindOnlineRealPlayer())
        {
            ++m_barrensNoAudience;
            return;
        }

        std::vector<Player*> eligibleBots;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (!player || !player->IsInWorld() || !player->IsAlive() || !Script_IsAIControlled(player))
                    continue;

                if (m_config->disableRepliesInCombat && player->IsInCombat())
                    continue;

                auto botCd = m_barrensBotCooldowns.find(player->GetObjectGuid().GetRawValue());
                if (botCd != m_barrensBotCooldowns.end() && botCd->second > now)
                    continue;

                if (!HasRealPlayerAudience(player, ChatScope::World, m_config->worldChannelName, 0.0f))
                    continue;

                eligibleBots.push_back(player);
            }
        }

        if (eligibleBots.size() < m_config->barrensMinParticipants)
        {
            ++m_barrensInsufficientCast;
            return;
        }

        ++m_barrensChecks;
        if (!Roll(m_config->barrensStartChance))
            return;

        ++m_barrensChancePasses;
        TryStartBarrensScene(audienceKey);
    }

    bool Manager::TryStartBarrensScene(std::string const& audienceKey)
    {
        if (HasActiveGeneralConversation(m_config->worldChannelName))
            return false;

        auto const now = Clock::now();

        std::vector<Player*> eligibleBots;
        {
            HashMapHolder<Player>::ReadGuard guard(HashMapHolder<Player>::GetLock());
            for (auto const& entry : sObjectAccessor.GetPlayers())
            {
                Player* player = entry.second;
                if (!player || !player->IsInWorld() || !player->IsAlive() || !Script_IsAIControlled(player))
                    continue;

                if (m_config->disableRepliesInCombat && player->IsInCombat())
                    continue;

                auto botCd = m_barrensBotCooldowns.find(player->GetObjectGuid().GetRawValue());
                if (botCd != m_barrensBotCooldowns.end() && botCd->second > now)
                    continue;

                if (!HasRealPlayerAudience(player, ChatScope::World, m_config->worldChannelName, 0.0f))
                    continue;

                eligibleBots.push_back(player);
            }
        }

        if (eligibleBots.size() < m_config->barrensMinParticipants)
        {
            ++m_barrensInsufficientCast;
            return false;
        }

        static thread_local std::mt19937 rng(std::random_device{}());
        std::shuffle(eligibleBots.begin(), eligibleBots.end(), rng);

        uint32_t const minPart = m_config->barrensMinParticipants;
        uint32_t const maxPart = std::max(minPart, m_config->barrensMaxParticipants);
        uint32_t const participantCount = std::min<uint32_t>(static_cast<uint32_t>(eligibleBots.size()),
            RandomUInt(minPart, maxPart));

        BarrensScene scene;
        scene.sceneId = m_nextBarrensSceneId++;
        scene.epoch = m_barrensEpoch;
        scene.audienceKey = audienceKey;
        scene.startTime = now;
        scene.deadline = now + std::chrono::seconds(m_config->barrensMaxDurationSeconds);
        scene.targetMessageCount = RandomUInt(m_config->barrensMinMessages, m_config->barrensMaxMessages);

        static std::vector<std::string> const s_roles = {
            "bait_poster", "contrarian", "deadpan_responder", "salty_veteran", "practical_interrupter"
        };

        for (uint32_t i = 0; i < participantCount; ++i)
        {
            uint64_t const guid = eligibleBots[i]->GetObjectGuid().GetRawValue();
            scene.participantGuids.push_back(guid);
            scene.participantRoles[guid] = s_roles[i % s_roles.size()];
            scene.participantDeliveredCount[guid] = 0;

            uint32_t const rSalt = RandomUInt(1, std::max<uint32_t>(1, m_config->barrensSaltWeights.TotalWeight()));
            uint32_t const rSarc = RandomUInt(1, std::max<uint32_t>(1, m_config->barrensSarcasmWeights.TotalWeight()));
            uint32_t const rTox = RandomUInt(1, std::max<uint32_t>(1, m_config->barrensToxicityWeights.TotalWeight()));

            scene.participantBaselines[guid] = SampleBarrensBaselineTone(
                m_config->barrensSaltLevel, m_config->barrensSarcasmLevel, m_config->barrensToxicityLevel,
                m_config->barrensSaltWeights, m_config->barrensSarcasmWeights, m_config->barrensToxicityWeights,
                rSalt, rSarc, rTox);
        }

        std::string family;
        if (m_config->barrensTopicMode != "auto" && IsValidBarrensTopicFamily(m_config->barrensTopicMode))
            family = m_config->barrensTopicMode;
        else
            family = SampleBarrensTopicFamily(m_config->barrensTopicWeights, "", false, RandomUInt(1, 1000));

        scene.currentTopicFamily = family;

        bool useAI = false;
        if (m_config->barrensTopicSource == BarrensTopicSource::AI)
            useAI = true;
        else if (m_config->barrensTopicSource == BarrensTopicSource::Curated)
            useAI = false;
        else
            useAI = Roll(m_config->barrensAITopicChance);

        scene.isAITopic = useAI;

        if (useAI)
        {
            scene.phase = BarrensScenePhase::TopicPending;
            m_barrensScenes[audienceKey] = std::move(scene);
            ++m_barrensStarts;
            RequestBarrensAITopic(audienceKey, family, false);
            return true;
        }

        std::set<std::string> activeTopicCds;
        for (auto const& pair : m_barrensTopicCooldowns)
            if (pair.second > now) activeTopicCds.insert(pair.first);

        BarrensCuratedTopic const* curated = SelectBarrensCuratedTopic(family, activeTopicCds, RandomUInt(0, 1000000));
        if (!curated)
        {
            ++m_barrensTopicExhaustions;
            return false;
        }

        scene.currentSeedId = curated->id;
        scene.currentTopicPremise = curated->premise;
        uint32_t const variantIdx = curated->variants.empty() ? 0 : RandomUInt(0, static_cast<uint32_t>(curated->variants.size() - 1));
        scene.currentOpeningIntent = curated->variants.empty() ? curated->premise : curated->variants[variantIdx];
        scene.phase = BarrensScenePhase::OpeningPending;

        m_barrensScenes[audienceKey] = std::move(scene);
        ++m_barrensStarts;
        QueueBarrensTurn(m_barrensScenes[audienceKey]);
        return true;
    }

    void Manager::RequestBarrensAITopic(std::string const& audienceKey, std::string const& family, bool isDerail)
    {
        auto it = m_barrensScenes.find(audienceKey);
        if (it == m_barrensScenes.end())
            return;

        BarrensScene& scene = it->second;
        std::vector<std::string> recentPremises;
        auto ringIt = m_barrensNoveltyRings.find(audienceKey);
        if (ringIt != m_barrensNoveltyRings.end())
            recentPremises = ringIt->second.GetRecentPremises(m_config->barrensAITopicRecentTopics);

        ChatRequest request;
        request.id = m_nextRequestId++;
        request.kind = RequestKind::BarrensTopicGeneration;
        request.priority = RequestPriority::Ambient;
        request.barrensScene = true;
        request.barrensSceneId = scene.sceneId;
        request.barrensEpoch = scene.epoch;
        request.barrensAudienceKey = audienceKey;
        request.maxTokensOverride = m_config->barrensAITopicMaxTokens;
        request.trigger = isDerail ? "barrens-derail-topic" : "barrens-opener-topic";
        request.incomingMessage = family;
        request.systemPrompt = BuildBarrensTopicProposalPrompt(family, recentPremises,
            SampleChatCulture(m_chatCultureInspirations, m_config->barrensAITopicInspirations));
        request.userPrompt = "Generate one new topic proposal in the family: " + family;

        auto const now = Clock::now();
        request.created = now;
        request.expires = now + std::chrono::seconds(m_config->barrensAITopicTimeoutSeconds);

        ++m_barrensAITopicAttempts;
        scene.phase = isDerail ? BarrensScenePhase::DerailTopicPending : BarrensScenePhase::TopicPending;
        scene.pendingRequestId = request.id;

        if (!Enqueue(std::move(request)))
        {
            ++m_barrensQueueRejections;
            if (m_config->barrensAITopicFallbackToCurated)
            {
                ++m_barrensAITopicFallbacks;
                std::set<std::string> activeCds;
                for (auto const& cd : m_barrensTopicCooldowns)
                    if (cd.second > now) activeCds.insert(cd.first);

                BarrensCuratedTopic const* curated = SelectBarrensCuratedTopic(family, activeCds, RandomUInt(0, 1000000));
                if (curated)
                {
                    scene.currentTopicFamily = family;
                    scene.currentSeedId = curated->id;
                    scene.currentTopicPremise = curated->premise;
                    uint32_t const vIdx = curated->variants.empty() ? 0 : RandomUInt(0, static_cast<uint32_t>(curated->variants.size() - 1));
                    scene.currentOpeningIntent = curated->variants.empty() ? curated->premise : curated->variants[vIdx];
                    scene.phase = isDerail ? BarrensScenePhase::ReplyPending : BarrensScenePhase::OpeningPending;
                    QueueBarrensTurn(scene);
                    return;
                }
            }

            if (isDerail)
            {
                scene.phase = BarrensScenePhase::ReplyPending;
                QueueBarrensTurn(scene);
            }
            else
            {
                ++m_barrensAITopicSkips;
                CancelBarrensScene(audienceKey, "ai_proposal_enqueue_failed", true);
            }
        }
    }

    void Manager::HandleBarrensTopicCompletion(ChatCompletion const& completion)
    {
        ChatRequest const& req = completion.request;
        std::string const& audienceKey = req.barrensAudienceKey;

        auto it = m_barrensScenes.find(audienceKey);
        if (it == m_barrensScenes.end())
        {
            ++m_barrensStaleCallbacks;
            return;
        }

        BarrensScene& scene = it->second;
        if (scene.sceneId != req.barrensSceneId || scene.epoch != req.barrensEpoch)
        {
            ++m_barrensStaleCallbacks;
            return;
        }

        if (scene.phase != BarrensScenePhase::TopicPending && scene.phase != BarrensScenePhase::DerailTopicPending)
        {
            ++m_barrensStaleCallbacks;
            return;
        }

        bool const isDerail = (scene.phase == BarrensScenePhase::DerailTopicPending);
        auto const now = Clock::now();

        if (completion.success)
        {
            std::string premise;
            std::string intent;
            std::string err;
            if (ValidateBarrensTopicProposal(completion.responseText, scene.currentTopicFamily, premise, intent, err))
            {
                std::string const norm = NormalizeBarrensPremise(premise);
                auto& ring = m_barrensNoveltyRings[audienceKey];
                if (ring.IsNovel(norm, now, m_config->barrensAITopicNoveltyWindowSeconds))
                {
                    ++m_barrensAITopicSuccess;
                    scene.currentTopicPremise = premise;
                    scene.currentOpeningIntent = intent;
                    scene.currentSeedId = "ai_" + std::to_string(scene.sceneId) + "_" + std::to_string(scene.deliveredCount);
                    scene.phase = isDerail ? BarrensScenePhase::ReplyPending : BarrensScenePhase::OpeningPending;
                    QueueBarrensTurn(scene);
                    return;
                }
                else if (m_config->debug)
                    sLog.outDebug("[AzerothVoices] AI topic rejected by novelty ring: %s", premise.c_str());
            }
            else if (m_config->debug)
                sLog.outDebug("[AzerothVoices] AI topic validation error: %s", err.c_str());
        }
        else
        {
            ++m_barrensAITopicTimeouts;
        }

        if (scene.proposalAttempts + 1 < m_config->barrensAITopicMaxAttempts)
        {
            ++scene.proposalAttempts;
            RequestBarrensAITopic(audienceKey, scene.currentTopicFamily, isDerail);
            return;
        }

        if (m_config->barrensAITopicFallbackToCurated)
        {
            ++m_barrensAITopicFallbacks;
            std::set<std::string> activeCds;
            for (auto const& cd : m_barrensTopicCooldowns)
                if (cd.second > now) activeCds.insert(cd.first);

            BarrensCuratedTopic const* curated = SelectBarrensCuratedTopic(scene.currentTopicFamily, activeCds, RandomUInt(0, 1000000));
            if (curated)
            {
                scene.currentSeedId = curated->id;
                scene.currentTopicPremise = curated->premise;
                uint32_t const vIdx = curated->variants.empty() ? 0 : RandomUInt(0, static_cast<uint32_t>(curated->variants.size() - 1));
                scene.currentOpeningIntent = curated->variants.empty() ? curated->premise : curated->variants[vIdx];
                scene.phase = isDerail ? BarrensScenePhase::ReplyPending : BarrensScenePhase::OpeningPending;
                QueueBarrensTurn(scene);
                return;
            }
        }

        if (isDerail)
        {
            scene.phase = BarrensScenePhase::ReplyPending;
            QueueBarrensTurn(scene);
        }
        else
        {
            ++m_barrensAITopicSkips;
            CancelBarrensScene(audienceKey, "ai_proposal_failed_no_fallback", true);
        }
    }

    void Manager::QueueBarrensTurn(BarrensScene& scene)
    {
        auto const now = Clock::now();
        uint32_t const turn = scene.deliveredCount;

        BarrensLinePlan plan;
        plan.sceneId = scene.sceneId;
        plan.turnIndex = turn;
        plan.topicFamily = scene.currentTopicFamily;
        plan.topicPremise = scene.currentTopicPremise;
        plan.openingIntent = scene.currentOpeningIntent;
        plan.seedId = scene.currentSeedId;

        uint64_t speakerGuid = 0;
        Player* speakerPlayer = nullptr;

        if (turn == 0)
        {
            speakerGuid = scene.participantGuids.front();
            speakerPlayer = ObjectAccessor::FindPlayer(ObjectGuid(speakerGuid));
            if (!speakerPlayer || !speakerPlayer->IsInWorld() || !speakerPlayer->IsAlive())
            {
                CancelBarrensScene(scene.audienceKey, "opener_bot_unavailable", true);
                return;
            }

            plan.speakerGuid = speakerGuid;
            plan.speakerRole = scene.participantRoles[speakerGuid];
            plan.beat = BarrensBeat::Reply;
            plan.tone = scene.participantBaselines[speakerGuid];
            plan.profanityAllowed = ResolveBarrensProfanityPermission(
                m_config->barrensProfanityMode, m_config->barrensProfanityChance, plan.tone, RandomUInt(1, 100));
        }
        else
        {
            std::vector<Player*> aliveParticipants;
            for (uint64_t guid : scene.participantGuids)
            {
                if (guid == scene.previousSpeakerGuid)
                    continue;

                Player* p = ObjectAccessor::FindPlayer(ObjectGuid(guid));
                if (p && p->IsInWorld() && p->IsAlive() && Script_IsAIControlled(p))
                {
                    if (!m_config->disableRepliesInCombat || !p->IsInCombat())
                        aliveParticipants.push_back(p);
                }
            }

            if (aliveParticipants.empty())
            {
                CancelBarrensScene(scene.audienceKey, "insufficient_participants", false);
                return;
            }

            std::sort(aliveParticipants.begin(), aliveParticipants.end(),
                [&scene](Player* a, Player* b) {
                    uint32_t const ca = scene.participantDeliveredCount[a->GetObjectGuid().GetRawValue()];
                    uint32_t const cb = scene.participantDeliveredCount[b->GetObjectGuid().GetRawValue()];
                    return ca < cb;
                });

            speakerPlayer = aliveParticipants.front();
            speakerGuid = speakerPlayer->GetObjectGuid().GetRawValue();

            std::vector<BarrensBeat> const eligibleBeats = FilterEligibleBarrensBeats(
                m_config->barrensBeatMode, turn, scene.targetMessageCount, scene.derailCount, scene.interruptionUsed, true);
            BarrensBeat const sampledBeat = SampleBarrensBeat(
                m_config->barrensBeatWeights, eligibleBeats, RandomUInt(1, 1000));

            if (sampledBeat == BarrensBeat::Derail)
            {
                std::string const altFamily = SampleBarrensTopicFamily(
                    m_config->barrensTopicWeights, scene.currentTopicFamily, true, RandomUInt(1, 1000));
                scene.currentTopicFamily = altFamily;

                bool useAI = false;
                if (m_config->barrensTopicSource == BarrensTopicSource::AI)
                    useAI = true;
                else if (m_config->barrensTopicSource == BarrensTopicSource::Curated)
                    useAI = false;
                else
                    useAI = Roll(m_config->barrensAITopicChance);

                if (useAI)
                {
                    scene.phase = BarrensScenePhase::DerailTopicPending;
                    RequestBarrensAITopic(scene.audienceKey, altFamily, true);
                    return;
                }
                else
                {
                    std::set<std::string> activeCds;
                    for (auto const& cd : m_barrensTopicCooldowns)
                        if (cd.second > now) activeCds.insert(cd.first);

                    BarrensCuratedTopic const* curated = SelectBarrensCuratedTopic(altFamily, activeCds, RandomUInt(0, 1000000));
                    if (curated)
                    {
                        scene.currentSeedId = curated->id;
                        scene.currentTopicPremise = curated->premise;
                        uint32_t const vIdx = curated->variants.empty() ? 0 : RandomUInt(0, static_cast<uint32_t>(curated->variants.size() - 1));
                        scene.currentOpeningIntent = curated->variants.empty() ? curated->premise : curated->variants[vIdx];
                    }
                }
            }

            plan.speakerGuid = speakerGuid;
            plan.speakerRole = scene.participantRoles[speakerGuid];
            plan.beat = sampledBeat;
            plan.topicFamily = scene.currentTopicFamily;
            plan.topicPremise = scene.currentTopicPremise;
            plan.openingIntent = scene.currentOpeningIntent;
            plan.seedId = scene.currentSeedId;

            uint32_t const rReroll = RandomUInt(1, 100);
            uint32_t const rSalt = RandomUInt(1, std::max<uint32_t>(1, m_config->barrensSaltWeights.TotalWeight()));
            uint32_t const rSarc = RandomUInt(1, std::max<uint32_t>(1, m_config->barrensSarcasmWeights.TotalWeight()));
            uint32_t const rTox = RandomUInt(1, std::max<uint32_t>(1, m_config->barrensToxicityWeights.TotalWeight()));

            plan.tone = ResolveBarrensLineTone(
                scene.participantBaselines[speakerGuid],
                m_config->barrensSaltLevel, m_config->barrensSarcasmLevel, m_config->barrensToxicityLevel,
                m_config->barrensSaltWeights, m_config->barrensSarcasmWeights, m_config->barrensToxicityWeights,
                rReroll, m_config->barrensToneRerollChance, rSalt, rSarc, rTox);

            plan.profanityAllowed = ResolveBarrensProfanityPermission(
                m_config->barrensProfanityMode, m_config->barrensProfanityChance, plan.tone, RandomUInt(1, 100));
        }

        ActorSnapshot const actor = SnapshotBot(speakerPlayer);
        std::string const pacingKey = NormalizePacingKey(ChatScope::World, m_config->worldChannelName,
            actor.mapId, actor.instanceId, actor.zoneId, actor.instance);

        if (!pacingKey.empty() && m_config->generalChatPacingEnabled)
        {
            if (!m_generalPacing.CanDeliver(pacingKey, now))
            {
                ++m_barrensPacingDeferrals;
                scene.phase = BarrensScenePhase::Waiting;
                scene.nextTurnTime = m_generalPacing.NextEligible(pacingKey);
                return;
            }
            ReserveGeneralPacing(ChatScope::World, m_config->worldChannelName, actor, 1);
        }

        scene.pendingPlan = plan;

        SpeakerSnapshot speaker;
        if (scene.transcript.empty())
            speaker = SnapshotSpeaker(speakerPlayer);
        else
        {
            Player* prevBot = ObjectAccessor::FindPlayer(ObjectGuid(scene.previousSpeakerGuid));
            if (prevBot)
                speaker = SnapshotSpeaker(prevBot);
            else
            {
                speaker.guid = scene.previousSpeakerGuid;
                speaker.name = scene.transcript.back().speakerName;
                speaker.isBot = true;
            }
        }

        std::string const promptExt = BuildBarrensSystemPromptExtension(scene.pendingPlan, m_config->barrensMaxMessageCharacters);
        std::string const contextBlock = BuildBarrensContextBlock(scene.transcript, m_config->barrensMaxContextMessages,
            scene.currentTopicPremise, scene.currentOpeningIntent, scene.pendingPlan.beat,
            scene.targetMessageCount - scene.deliveredCount);

        std::string const trigger = (turn == 0) ? "barrens-opener" : "barrens-reply";
        std::string const promptMsg = (turn == 0) ? scene.currentTopicPremise : scene.transcript.back().text;

        if (!PreflightDialogue(actor, speaker, ChatScope::World, m_config->worldChannelName, trigger, RequestPriority::Ambient, false))
        {
            CancelBarrensScene(scene.audienceKey, "preflight_failed", turn == 0);
            return;
        }

        ChatRequest request = BuildRequest(actor, speaker, ChatScope::World, m_config->worldChannelName,
            trigger, promptMsg, RequestPriority::Ambient, false, false, nullptr, nullptr, false, nullptr, nullptr, promptExt);
        request.barrensScene = true;
        request.barrensSceneId = scene.sceneId;
        request.barrensTurnIndex = turn;
        request.barrensEpoch = scene.epoch;
        request.barrensAudienceKey = scene.audienceKey;
        request.context = contextBlock;

        uint64_t const reqId = request.id;
        if (Enqueue(std::move(request)))
        {
            scene.pendingRequestId = reqId;
            scene.phase = (turn == 0) ? BarrensScenePhase::OpeningPending : BarrensScenePhase::ReplyPending;
        }
        else
        {
            ++m_barrensQueueRejections;
            CancelBarrensScene(scene.audienceKey, "enqueue_rejected", turn == 0);
        }
    }

    void Manager::OnBarrensDelivered(ChatRequest const& request, std::string const& text)
    {
        std::string const& audienceKey = request.barrensAudienceKey;
        auto it = m_barrensScenes.find(audienceKey);
        if (it == m_barrensScenes.end())
        {
            ++m_barrensStaleCallbacks;
            return;
        }

        BarrensScene& scene = it->second;
        if (scene.sceneId != request.barrensSceneId || scene.epoch != request.barrensEpoch)
        {
            ++m_barrensStaleCallbacks;
            return;
        }

        auto const now = Clock::now();
        ++m_barrensLinesDelivered;
        ++scene.deliveredCount;
        scene.previousSpeakerGuid = request.actor.guid;
        ++scene.participantDeliveredCount[request.actor.guid];

        BarrensTranscriptEntry entry;
        entry.speakerGuid = request.actor.guid;
        entry.speakerName = request.actor.name;
        entry.text = text;
        entry.beat = scene.pendingPlan.beat;
        scene.transcript.push_back(std::move(entry));

        if (scene.pendingPlan.beat == BarrensBeat::Derail)
            ++scene.derailCount;
        else if (scene.pendingPlan.beat == BarrensBeat::Interruption)
            scene.interruptionUsed = true;

        if (!scene.currentSeedId.empty())
            m_barrensTopicCooldowns[scene.currentSeedId] = now + std::chrono::seconds(m_config->barrensTopicCooldownSeconds);

        std::string const normPremise = NormalizeBarrensPremise(scene.currentTopicPremise);
        m_barrensNoveltyRings[audienceKey].Record(normPremise, now);

        uint32_t const nowSec = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::seconds>(
            now.time_since_epoch()).count());
        m_generalSpeakerTracker.RecordSpeech(request.actor.guid, nowSec);

        scene.pendingRequestId = 0;

        if (scene.deliveredCount >= scene.targetMessageCount)
        {
            ++m_barrensScenesCompleted;
            for (uint64_t guid : scene.participantGuids)
                m_barrensBotCooldowns[guid] = now + std::chrono::seconds(m_config->barrensParticipantCooldownSeconds);

            uint32_t const cooldown = RandomUInt(m_config->barrensCooldownMinSeconds, m_config->barrensCooldownMaxSeconds);
            m_barrensChannelCooldowns[audienceKey] = now + std::chrono::seconds(cooldown);

            if (m_config->debug)
            {
                sLog.outDebug("[AzerothVoices] Barrens scene %llu completed with %u delivered lines. Cooldown %u seconds.",
                    static_cast<unsigned long long>(scene.sceneId), scene.deliveredCount, cooldown);
            }

            RecordBarrensSceneComplete(scene.currentTopicPremise, request.actor.name, text, 0, 0);

            m_barrensScenes.erase(it);
            return;
        }

        scene.phase = BarrensScenePhase::Waiting;
        uint32_t const delay = RandomUInt(m_config->barrensReplyDelayMinSeconds, m_config->barrensReplyDelayMaxSeconds);
        scene.nextTurnTime = now + std::chrono::seconds(delay);
    }

    void Manager::OnBarrensDeliveryFailed(ChatRequest const& request)
    {
        std::string const& audienceKey = request.barrensAudienceKey;
        auto it = m_barrensScenes.find(audienceKey);
        if (it == m_barrensScenes.end())
            return;

        BarrensScene& scene = it->second;
        if (scene.sceneId != request.barrensSceneId || scene.epoch != request.barrensEpoch)
            return;

        CancelBarrensScene(audienceKey, "delivery_failed", scene.deliveredCount == 0);
    }

    void Manager::CancelBarrensScene(std::string const& audienceKey, char const* reason, bool failureBackoff)
    {
        auto it = m_barrensScenes.find(audienceKey);
        if (it == m_barrensScenes.end())
            return;

        BarrensScene& scene = it->second;
        auto const now = Clock::now();
        uint32_t cooldown = 0;
        if (failureBackoff)
        {
            cooldown = m_config ? m_config->barrensFailureBackoffSeconds : 120;
        }
        else
        {
            uint32_t const minCd = m_config ? m_config->barrensCooldownMinSeconds : 900;
            uint32_t const maxCd = m_config ? m_config->barrensCooldownMaxSeconds : 1800;
            cooldown = RandomUInt(minCd, maxCd);
            for (uint64_t guid : scene.participantGuids)
                m_barrensBotCooldowns[guid] = now + std::chrono::seconds(m_config ? m_config->barrensParticipantCooldownSeconds : 900);
        }

        m_barrensChannelCooldowns[audienceKey] = now + std::chrono::seconds(cooldown);
        ++m_barrensScenesCancelled;

        if (m_config && m_config->debug)
        {
            sLog.outDebug("[AzerothVoices] Barrens scene %llu cancelled: reason=%s, failureBackoff=%s, cooldown=%u sec.",
                static_cast<unsigned long long>(scene.sceneId), reason, failureBackoff ? "true" : "false", cooldown);
        }

        m_barrensScenes.erase(it);
    }

    void Manager::HandleBarrensTerminalDrop(ChatRequest const& request, char const* reason)
    {
        if (!request.barrensScene)
            return;

        std::string const& audienceKey = request.barrensAudienceKey;
        auto it = m_barrensScenes.find(audienceKey);
        if (it == m_barrensScenes.end())
        {
            ++m_barrensStaleCallbacks;
            return;
        }

        BarrensScene& scene = it->second;
        if (scene.sceneId != request.barrensSceneId || scene.epoch != request.barrensEpoch)
        {
            ++m_barrensStaleCallbacks;
            return;
        }

        CancelBarrensScene(audienceKey, reason, scene.deliveredCount == 0);
    }

    void Manager::UpdateBarrensScenes()
    {
        if (!m_started || m_stopping || m_paused || !m_config || !m_config->barrensEnabled)
            return;

        auto const now = Clock::now();
        std::vector<std::string> toCancel;

        for (auto& pair : m_barrensScenes)
        {
            std::string const& audienceKey = pair.first;
            BarrensScene& scene = pair.second;

            if (now > scene.deadline)
            {
                toCancel.push_back(audienceKey);
                continue;
            }

            if (!FindOnlineRealPlayer())
            {
                toCancel.push_back(audienceKey);
                continue;
            }

            if (scene.phase == BarrensScenePhase::Waiting && now >= scene.nextTurnTime)
            {
                auto chatIt = m_barrensLastPlayerChat.find(audienceKey);
                if (chatIt != m_barrensLastPlayerChat.end())
                {
                    auto pauseUntil = chatIt->second + std::chrono::seconds(m_config->barrensPauseDuringPlayerChatSeconds);
                    if (now < pauseUntil)
                    {
                        scene.nextTurnTime = pauseUntil;
                        continue;
                    }
                }

                QueueBarrensTurn(scene);
            }
        }

        for (std::string const& key : toCancel)
        {
            auto it = m_barrensScenes.find(key);
            if (it != m_barrensScenes.end())
                CancelBarrensScene(key, "deadline_or_audience_lost", it->second.deliveredCount == 0);
        }
    }
}

