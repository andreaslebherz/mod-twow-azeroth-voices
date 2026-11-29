#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace AzerothVoices
{
    /**
     * @brief Stable identity of a World-chat regular, derived from the bot's guid so it never changes between sessions.
     */
    struct DirectorPersona
    {
        uint64_t guid = 0;
        std::string name;
        std::string className;
        uint32_t level = 0;
        std::string role;
        uint32_t activity = 1;   // 1..9; speaking weight is activity squared
        uint8_t casing = 0;      // 0 lower, 1 proper, 2 caps, 3 mixed
        uint8_t punct = 0;       // 0 none, 1 normal, 2 double question marks, 3 double bangs, 4 excited
        uint8_t typos = 0;       // 0..3
        std::string emote;
        bool horde = false;
        std::string zone;
        std::string quest;
    };

    /**
     * @brief The part a regular plays in a group, fixed per guid the way a talent spec would be.
     */
    enum class DirectorRole : uint8_t
    {
        Tank,
        Healer,
        Damage
    };

    /**
     * @brief A dungeon or raid regulars may form groups for, with the levels it suits.
     */
    struct DirectorDungeon
    {
        std::string key;
        std::vector<std::string> names;  // how players write it; each poster keeps one spelling
        uint32_t mapId = 0;
        uint32_t minLevel = 0;
        uint32_t maxLevel = 0;
        uint32_t size = 5;
        uint8_t team = 0;                // 0 both, 1 Alliance only, 2 Horde only
    };

    /**
     * @brief A group a regular is forming, reposted with updated needs until it fills or the leader gives up.
     */
    struct DirectorGroup
    {
        uint64_t leader = 0;
        std::string dungeonKey;
        std::string alias;
        uint32_t size = 5;
        uint32_t have = 1;
        uint32_t needTanks = 0;
        uint32_t needHealers = 0;
        uint32_t needDamage = 0;
        uint32_t posts = 0;
        uint8_t style = 0;
        bool solo = false;               // an LFG post from one player instead of an LFM
        std::chrono::steady_clock::time_point nextPost{};
        std::chrono::steady_clock::time_point endsAt{};
        std::chrono::steady_clock::time_point lastSeen{};
    };

    /**
     * @brief One line the director model asked for, before validation and styling.
     */
    struct DirectorLine
    {
        std::string speaker;
        uint32_t delaySeconds = 0;
        std::string text;
    };

    /**
     * @brief An item the director may mention, with what a real client needs to draw a clickable link.
     */
    struct DirectorItem
    {
        std::string name;                // with its random suffix, e.g. "Embersilk Leggings of the Owl"
        uint32_t id = 0;
        uint32_t quality = 1;
        int32_t randomPropertyId = 0;
        uint32_t requiredLevel = 0;
        uint32_t itemLevel = 0;
        uint32_t buyout = 0;             // copper; 0 when nobody listed a price
        uint32_t vendorPrice = 0;        // what a vendor pays, in copper
        uint64_t holder = 0;             // raw guid of the auction owner or the bot carrying it
        uint64_t itemGuid = 0;           // raw guid of the carried item, to find it again before each repost
        bool bindOnEquip = false;
    };

    /**
     * @brief An item a regular is selling in World, reposted a few times like a real seller does.
     */
    struct DirectorOffer
    {
        uint64_t seller = 0;
        DirectorItem item;
        uint32_t priceCopper = 0;
        uint32_t posts = 0;
        uint8_t style = 0;
        bool tip = false;                // an auction listing pointed out, not something the poster carries
        std::chrono::steady_clock::time_point nextPost{};
        std::chrono::steady_clock::time_point lastSeen{};
    };

    /**
     * @brief A line that appeared in the World channel, from a bot or a real player.
     */
    struct DirectorHistoryEntry
    {
        std::string speaker;
        std::string text;
        std::chrono::steady_clock::time_point at;
        bool realPlayer = false;
    };

    /**
     * @brief Derives role, activity and typing habits from the guid, so a regular keeps the same voice forever.
     */
    DirectorPersona BuildDirectorPersona(uint64_t guid, std::string const& name, std::string const& className,
                                         uint32_t level);

    /**
     * @brief Applies the persona's typing habits in code, so speakers sound different whatever the model writes.
     */
    std::string RenderDirectorStyle(std::string const& text, DirectorPersona const& persona, uint64_t seed);

    /**
     * @brief Trims a model line to one short thought: strips quotes and name prefixes, cuts at the first sentence end.
     */
    std::string CleanDirectorLine(std::string const& text, std::string const& speaker, size_t maxCharacters);

    /**
     * @brief True when the line repeats most words of a recent channel line.
     */
    bool IsDirectorNearDuplicate(std::string const& text, std::vector<std::string> const& recent);

    /**
     * @brief True for lines about lag, crashes or server performance, which the owner does not want in the channel.
     */
    bool IsDirectorServerComplaint(std::string const& text);

    /**
     * @brief True for lines that bash Blizzard, retail or WoW Forever; fond Turtle nostalgia passes.
     */
    bool IsDirectorBlizzardComplaint(std::string const& text);

    /**
     * @brief True for invented class put-downs of the form "warriors are just ...".
     */
    bool IsDirectorClassBashing(std::string const& text);

    /**
     * @brief True for "how do I get to Orgrimmar" style direction questions, which flood the channel.
     */
    bool IsDirectorDirectionsQuestion(std::string const& text);

    /**
     * @brief Removes gold/silver price tokens, for trade lines about items too cheap to quote a price for.
     */
    std::string StripDirectorPrices(std::string const& text);

    /**
     * @brief Makes LFM counts plausible: real instance size, and the group is never already full.
     */
    std::string FixDirectorGroupCounts(std::string const& text, uint64_t seed);

    /**
     * @brief Keeps Turtle WoW in the present tense ("turtle was" becomes "turtle is"); flags lines that treat it as gone.
     */
    std::string FixDirectorTurtleTense(std::string const& text, bool& drop);

    /**
     * @brief Turns known item names (bracketed or not, any case) into real shift-click item links.
     */
    std::string LinkDirectorItems(std::string const& text, std::vector<DirectorItem> const& items);

    /**
     * @brief Wraps unbracketed known item names in [brackets] with their exact spelling, so styling leaves them intact.
     */
    std::string BracketDirectorItems(std::string const& text, std::vector<DirectorItem> const& items);

    /**
     * @brief Bursty per-minute volume: mostly quiet or a few lines, sometimes a burst.
     */
    uint32_t SampleDirectorMessageCount(std::mt19937& rng, bool hasEvents, bool realPlayerSpoke);

    /**
     * @brief True for "F", "rip" or "skill issue" style reactions that have nothing in the recent lines to react to.
     */
    bool IsDirectorUnprovokedReaction(std::string const& text, std::vector<std::string> const& recent);

    /**
     * @brief Names the classic meme a line plays on ("chuck_norris", "mankrik", ...); empty for anything else.
     */
    std::string DirectorMemeFamily(std::string const& text);

    /**
     * @brief Lowercases a shouted line unless it is a trade or group post, where caps are the norm.
     */
    std::string CalmDirectorShouting(std::string const& text);

    /**
     * @brief True when a character below 50 talks about raids, which are far beyond them.
     */
    bool IsDirectorRaidTalkBelowLevel(std::string const& text, uint32_t level);

    /**
     * @brief True when a line repeats one of the speaker's own recent lines: mostly the same words or the same opening.
     */
    bool IsDirectorSelfRepeat(std::string const& text, std::vector<std::string> const& ownRecent);

    /**
     * @brief True for vague brags about finds nobody can see ("I found a chest", "just got the drop") with no item linked.
     */
    bool IsDirectorVagueBrag(std::string const& text);

    /**
     * @brief True for private real-life details (kids, partners, sleep, work) nobody posts in World chat.
     */
    bool IsDirectorPrivateLife(std::string const& text);

    /**
     * @brief True for claims about what a class or spec is good or bad at, which the model gets wrong ("moonkin is good for healing").
     */
    bool IsDirectorSpecClaim(std::string const& text);

    /**
     * @brief True when a speaker talks as if they had a level far from their own ("is zf worth it at 44" from a level 18).
     */
    bool IsDirectorWrongOwnLevel(std::string const& text, uint32_t level);

    /**
     * @brief True for put-downs aimed at another player ("your gear is embarrassing", "you suck", "noob").
     */
    bool IsDirectorInsult(std::string const& text);

    /**
     * @brief True for complaints about being asked to heal, tank or buff.
     */
    bool IsDirectorRoleComplaint(std::string const& text);

    /**
     * @brief True for trade (WTS/WTB) and group-finder (LFG/LFM) posts, which code writes from real game state.
     */
    bool IsDirectorTradeOrGroupPost(std::string const& text);

    /**
     * @brief The vanilla dungeons and raids, plus Turtle's own dungeons whose levels come from their creatures.
     * @param levelsForMap Fills the level range of a map from its elite creatures; false when the map has none.
     */
    std::vector<DirectorDungeon> BuildDirectorDungeons(
        std::function<bool(uint32_t mapId, uint32_t& minLevel, uint32_t& maxLevel)> const& levelsForMap);

    /**
     * @brief Dungeons a player of this level and faction would really look for, raids only at 60.
     */
    std::vector<DirectorDungeon const*> DirectorDungeonsForLevel(std::vector<DirectorDungeon> const& dungeons,
                                                                 uint32_t level, bool horde);

    /**
     * @brief The group role a regular plays, fixed per guid and allowed by the class.
     */
    DirectorRole DirectorRoleFor(uint64_t guid, std::string const& className);

    /**
     * @brief Starts a group for a dungeon: the leader's role is filled, plus a few earlier joiners.
     */
    DirectorGroup StartDirectorGroup(DirectorDungeon const& dungeon, DirectorPersona const& leader, bool solo, uint64_t seed);

    /**
     * @brief One more player joins between reposts, filling a role the group still needed.
     */
    void GrowDirectorGroup(DirectorGroup& group, uint64_t seed);

    /**
     * @brief The LFM or LFG post for a group, in the poster's own fixed wording.
     */
    std::string RenderDirectorGroupPost(DirectorGroup const& group, DirectorPersona const& poster, uint64_t seed);

    /**
     * @brief A WTS post for an offer, with the price only when the seller set one.
     */
    std::string RenderDirectorOfferPost(DirectorOffer const& offer, uint64_t seed);

    /**
     * @brief Points out an auction listing ("[item] is on ah for 150g btw"); the owner says it as their own listing.
     */
    std::string RenderDirectorTipPost(DirectorOffer const& offer, bool ownListing, uint64_t seed);

    /**
     * @brief Formats copper the way players quote prices ("150g", "4g 50s"), never below the real price,
     *        so a buyer who pays the quote always pays enough.
     */
    std::string FormatDirectorPrice(uint32_t copper);

    /**
     * @brief "ding 37" style post for a real level-up.
     */
    std::string RenderDirectorDing(uint32_t level, uint64_t seed);

    /**
     * @brief A short congratulation for someone's ding.
     */
    std::string RenderDirectorGrats(std::string const& dinger, uint64_t seed);

    /**
     * @brief A recruitment post for the speaker's real guild.
     */
    std::string RenderDirectorGuildAd(std::string const& guild, uint32_t speakerLevel, uint64_t seed);

    /**
     * @brief A question about where a real quest objective is.
     */
    std::string RenderDirectorQuestQuestion(std::string const& target, std::string const& quest, uint64_t seed);

    /**
     * @brief A short answer naming the zone of a quest objective.
     */
    std::string RenderDirectorQuestAnswer(std::string const& zone, uint64_t seed);

    /**
     * @brief Rewrites "pc [item]?" in the asker's own fixed way of asking ("how much is [item] worth?"), so price checks
     *        do not all read the same.
     */
    std::string VaryDirectorPriceCheck(std::string const& text, uint64_t askerGuid);

    /**
     * @brief A short answer to a price check, quoting a real auction price.
     */
    std::string RenderDirectorPriceAnswer(uint32_t copper, uint64_t seed);

    /**
     * @brief Fixed instructions describing how real World chat behaves.
     * @param grounded True when code writes the trade, group, ding and guild posts, so the model must not.
     */
    std::string BuildDirectorSystemPrompt(bool grounded);

    /**
     * @brief Per-minute brief: who may speak, the recent channel, live events, auction listings and real example lines.
     */
    std::string BuildDirectorUserPrompt(std::vector<DirectorPersona> const& pool,
                                        std::vector<DirectorHistoryEntry> const& history,
                                        std::chrono::steady_clock::time_point now,
                                        std::vector<std::string> const& events,
                                        std::vector<std::string> const& auctions,
                                        std::vector<std::string> const& examples,
                                        std::vector<std::string> const& ideas,
                                        uint32_t messageCount);

    /**
     * @brief Parses the model's JSON reply; tolerates text around the object.
     */
    bool ParseDirectorResponse(std::string const& raw, std::vector<DirectorLine>& out);
}
