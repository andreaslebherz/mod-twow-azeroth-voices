#ifndef AZEROTH_VOICES_IN_BAND_H
#define AZEROTH_VOICES_IN_BAND_H

// Picks a group post a real player online can answer: a bot near the player's level and a dungeon
// that fits both. Standard library only, so it tests with plain g++.

#include <cstdint>
#include <utility>
#include <vector>

namespace AzerothVoices
{
    /**
     * @brief Whether a dungeon is one a character of this level would look for: from its lowest level until a
     *        couple of levels before outgrowing it.
     */
    inline bool DungeonFitsLevel(uint32_t minLevel, uint32_t maxLevel, uint32_t level)
    {
        uint32_t const last = maxLevel < 60 && maxLevel >= minLevel + 4 ? maxLevel - 2 : maxLevel;
        return level >= minLevel && level <= last;
    }

    /**
     * @brief A bot that could lead the post.
     */
    struct InBandPoster
    {
        uint32_t level = 0;
        bool busy = false;   // already leading a group or selling
    };

    /**
     * @brief A dungeon the post could name.
     */
    struct InBandDungeon
    {
        uint32_t minLevel = 0;
        uint32_t maxLevel = 0;
        uint32_t size = 5;
        uint8_t team = 0;    // 0 both, 1 Alliance only, 2 Horde only
        bool taken = false;  // another open group already names it
    };

    /**
     * @brief The real player the post is for, the bot that posts it and the dungeon it names; -1 when none fits.
     */
    struct InBandChoice
    {
        int player = -1;
        int poster = -1;
        int dungeon = -1;
    };

    /** @brief Bots this many levels from the player count as the player's level. */
    constexpr uint32_t kInBandLevelSpread = 3;

    /**
     * @brief A seeded pick: a random real player that has a fit, then a random bot near that player's level with a
     *        five-player dungeon (raids only make chatter) that fits both.
     */
    inline InBandChoice PickInBand(std::vector<uint32_t> const& playerLevels, std::vector<InBandPoster> const& posters,
        std::vector<InBandDungeon> const& dungeons, bool horde, uint64_t seed)
    {
        auto next = [&seed]() {
            seed += 0x9E3779B97F4A7C15ULL;
            uint64_t z = seed;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            return z ^ (z >> 31);
        };
        std::vector<int> order;
        for (size_t i = 0; i < playerLevels.size(); ++i)
            order.push_back(static_cast<int>(i));
        for (size_t i = order.size(); i > 1; --i)
            std::swap(order[i - 1], order[next() % i]);
        for (int player : order)
        {
            uint32_t const level = playerLevels[size_t(player)];
            std::vector<std::pair<int, int>> fits;
            for (size_t d = 0; d < dungeons.size(); ++d)
            {
                InBandDungeon const& dg = dungeons[d];
                if (dg.taken || dg.size > 5 || (dg.team == 1 && horde) || (dg.team == 2 && !horde) ||
                    !DungeonFitsLevel(dg.minLevel, dg.maxLevel, level))
                    continue;
                for (size_t p = 0; p < posters.size(); ++p)
                {
                    InBandPoster const& bot = posters[p];
                    uint32_t const gap = bot.level > level ? bot.level - level : level - bot.level;
                    if (!bot.busy && gap <= kInBandLevelSpread && bot.level >= dg.minLevel && bot.level <= dg.maxLevel)
                        fits.emplace_back(static_cast<int>(p), static_cast<int>(d));
                }
            }
            if (fits.empty())
                continue;
            std::pair<int, int> const pick = fits[next() % fits.size()];
            InBandChoice choice;
            choice.player = player;
            choice.poster = pick.first;
            choice.dungeon = pick.second;
            return choice;
        }
        return InBandChoice();
    }
}

#endif
