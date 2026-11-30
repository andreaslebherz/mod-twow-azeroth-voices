#ifndef AZEROTH_VOICES_GROUP_INTENT_H
#define AZEROTH_VOICES_GROUP_INTENT_H

// Reads a player's public group post ("LFM sm lib need heals", "lf2m rfc tank and dps",
// "lfg wc 18 warrior tank", "LF30M MC") so bots can answer it. Standard library only,
// so it tests with plain g++.

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace AzerothVoices
{
    /**
     * @brief A dungeon a post may name, by the spellings players use.
     */
    struct GroupPostDungeon
    {
        std::vector<std::string> names;   // lower-case aliases, e.g. "sm lib", "lib"
        uint32_t size = 5;
    };

    /**
     * @brief What a player's post asks for; kind 0 when it is no group post.
     */
    struct GroupPost
    {
        uint8_t kind = 0;            // 0 none, 1 LFM (his group needs members), 2 LFG (he looks for a group)
        int dungeon = -1;            // index into the dungeon list, -1 when the post named none
        std::string label;           // the alias the post used
        uint32_t missing = 0;        // players asked for
        uint32_t needTanks = 0;
        uint32_t needHealers = 0;
        uint32_t needDamage = 0;
        uint8_t role = 0;            // LFG: the poster's own role, 1 tank 2 healer 3 damage
        uint32_t size = 5;
    };

    /**
     * @brief Lower-case words; '/' kept inside words so "32/40" stays one word.
     */
    inline std::vector<std::string> GroupPostWords(std::string const& text)
    {
        std::vector<std::string> words;
        std::string current;
        for (char c : text)
        {
            char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower == '\'')
                continue;
            if ((lower >= 'a' && lower <= 'z') || (lower >= '0' && lower <= '9') || lower == '/')
                current.push_back(lower);
            else if (!current.empty())
            {
                words.push_back(current);
                current.clear();
            }
        }
        if (!current.empty())
            words.push_back(current);
        return words;
    }

    inline int GroupPostRoleOf(std::string const& w)
    {
        if (w == "tank" || w == "tanks" || w == "tanking" || w == "prot")
            return 1;
        if (w == "heal" || w == "heals" || w == "healer" || w == "healers" || w == "healing" || w == "resto" || w == "holy")
            return 2;
        if (w == "dps" || w == "dd" || w == "damage" || w == "deeps")
            return 3;
        return 0;
    }

    inline bool GroupPostIsNumber(std::string const& w)
    {
        if (w.empty() || w.size() > 2)
            return false;
        for (char c : w)
            if (c < '0' || c > '9')
                return false;
        return true;
    }

    /**
     * @brief Parses one chat line against the dungeon list.
     */
    inline GroupPost ParseGroupPost(std::string const& text, std::vector<GroupPostDungeon> const& dungeons)
    {
        GroupPost post;
        std::vector<std::string> const w = GroupPostWords(text);
        if (w.empty() || w.size() > 24)
            return post;
        bool lfm = false, lfg = false;
        uint32_t lfCount = 0;
        for (size_t i = 0; i < w.size(); ++i)
        {
            std::string const& x = w[i];
            if (x == "lfm")
                lfm = true;
            else if (x == "lfg")
                lfg = true;
            else if (x.size() >= 4 && x[0] == 'l' && x[1] == 'f' && x.back() == 'm' &&
                     GroupPostIsNumber(x.substr(2, x.size() - 3)))
            {
                lfm = true;
                lfCount = static_cast<uint32_t>(std::atoi(x.substr(2, x.size() - 3).c_str()));
            }
            else if (x == "lf" && i + 1 < w.size())
            {
                std::string const& next = w[i + 1];
                if (next == "group" || next == "grp")
                    lfg = true;
                else if (GroupPostRoleOf(next) || next == "more" || GroupPostIsNumber(next))
                    lfm = true;
            }
            else if (x == "looking" && i + 2 < w.size() && w[i + 1] == "for")
            {
                if (w[i + 2] == "group" || w[i + 2] == "grp")
                    lfg = true;
                else if (w[i + 2] == "more" || GroupPostRoleOf(w[i + 2]))
                    lfm = true;
            }
        }
        if (!lfm && !lfg)
            return post;
        post.kind = lfm ? 1 : 2;

        // The longest alias that stands as whole words wins: "sm lib" before "sm".
        std::string joined = " ";
        for (std::string const& x : w)
            joined += x + " ";
        size_t bestLen = 0;
        for (size_t d = 0; d < dungeons.size(); ++d)
            for (std::string const& name : dungeons[d].names)
            {
                if (name.size() <= bestLen)
                    continue;
                if (joined.find(" " + name + " ") != std::string::npos)
                {
                    bestLen = name.size();
                    post.dungeon = static_cast<int>(d);
                    post.label = name;
                    post.size = dungeons[d].size;
                }
            }

        uint32_t counted = 0;
        for (size_t i = 0; i < w.size(); ++i)
        {
            int const role = GroupPostRoleOf(w[i]);
            if (!role)
                continue;
            uint32_t n = 1;
            if (i > 0 && GroupPostIsNumber(w[i - 1]))
                n = static_cast<uint32_t>(std::atoi(w[i - 1].c_str()));
            if (lfg && !lfm)
            {
                if (!post.role)
                    post.role = static_cast<uint8_t>(role);
                continue;
            }
            (role == 1 ? post.needTanks : role == 2 ? post.needHealers : post.needDamage) += n;
            counted += n;
        }
        if (post.kind == 1)
        {
            uint32_t have = 0, cap = 0;
            for (std::string const& x : w)
            {
                size_t const slash = x.find('/');
                if (slash != std::string::npos && slash > 0 && slash + 1 < x.size())
                {
                    have = static_cast<uint32_t>(std::atoi(x.substr(0, slash).c_str()));
                    cap = static_cast<uint32_t>(std::atoi(x.substr(slash + 1).c_str()));
                }
            }
            if (lfCount)
                post.missing = lfCount;
            else if (cap > have)
                post.missing = cap - have;
            else
                post.missing = counted ? counted : 1;
            if (post.missing > 39)
                post.missing = 39;
            if (post.missing >= 5 && post.size < 10)
                post.size = post.missing >= 15 ? 40 : 20;
        }
        return post;
    }
}

#endif
