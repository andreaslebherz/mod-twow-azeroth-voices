#include "AzerothVoicesDirector.h"
#include "json.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <initializer_list>
#include <set>
#include <sstream>

namespace AzerothVoices
{
    namespace
    {
        using Json = nlohmann::json;

        /**
         * @brief splitmix64: a stable hash so personas do not depend on the standard library's std::hash.
         */
        uint64_t Mix(uint64_t x)
        {
            x += 0x9E3779B97F4A7C15ULL;
            x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
            x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
            return x ^ (x >> 31);
        }

        struct TraitSpec
        {
            char const* trait;
            uint8_t preferredCasing;        // 255 = any
            char const* classes = nullptr;  // lowercase class names allowed; nullptr = any class
            uint32_t minLevel = 1;
        };

        // Two traits per regular: a person with a couple of interests, not one gimmick on repeat.
        TraitSpec const kTraits[] = {
            { "dry, sarcastic humor", 0 },
            { "raids and talks about raid nights and gear", 0, nullptr, 60 },
            { "plays a healer and is happy to heal groups", 1, "priest,druid,shaman,paladin" },
            { "now and then price checks an item, e.g. 'pc [item]?'", 0 },
            { "trolls a little, posts mild bait", 0 },
            { "has played on Turtle for years and loves it", 0 },
            { "plays hardcore and is careful about dying", 0 },
            { "comments on their own zone and quest", 0 },
            { "short, dry reactions to what others say", 0 },
            { "world PvP, likes ganking", 0, nullptr, 25 },
            { "helpful, answers only when sure", 1 },
            { "knows the old vanilla memes but uses them rarely", 0 },
            { "talks about the gear upgrade they are hunting", 0, nullptr, 30 },
            { "young, uses lots of smileys like :D and xD", 3 },
            { "quiet, mostly short reactions", 0 },
            { "into professions: crafting, mats, recipes", 0 },
            { "chill fisher and cook", 0 },
            { "complains about their own bad luck with drops", 0 },
            { "levels alts and compares classes", 0, nullptr, 30 },
            { "jokes about the zone they are in", 0 },
        };

        std::string Lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        std::vector<std::string> Words(std::string const& s)
        {
            std::vector<std::string> out;
            std::string cur;
            for (unsigned char c : s)
            {
                if (std::isalnum(c) || c == '\'')
                    cur.push_back(static_cast<char>(std::tolower(c)));
                else if (!cur.empty())
                {
                    out.push_back(cur);
                    cur.clear();
                }
            }
            if (!cur.empty())
                out.push_back(cur);
            return out;
        }

        std::string Trim(std::string s)
        {
            size_t b = s.find_first_not_of(" \t\r\n");
            size_t e = s.find_last_not_of(" \t\r\n");
            return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
        }

        std::string AgoText(std::chrono::steady_clock::time_point at, std::chrono::steady_clock::time_point now)
        {
            auto const s = std::chrono::duration_cast<std::chrono::seconds>(now - at).count();
            return s < 60 ? std::to_string(s) + "s ago" : std::to_string(s / 60) + "m ago";
        }
    }

    DirectorPersona BuildDirectorPersona(uint64_t guid, std::string const& name, std::string const& className,
                                         uint32_t level)
    {
        DirectorPersona p;
        p.guid = guid;
        p.name = name;
        p.className = className;
        p.level = level;
        uint64_t h = Mix(guid);
        size_t const traitCount = sizeof(kTraits) / sizeof(kTraits[0]);
        std::string const cls = "," + Lower(className) + ",";
        auto fits = [&](TraitSpec const& t) {
            return level >= t.minLevel && (!t.classes || ("," + std::string(t.classes) + ",").find(cls) != std::string::npos);
        };
        // Traits must fit the class and level: a hunter is never the healer, a level 20 never the raider.
        std::vector<size_t> picked;
        for (size_t step = 0; step < traitCount && picked.size() < 2; ++step)
        {
            size_t const index = (h + step * 7) % traitCount;
            if (fits(kTraits[index]) && std::find(picked.begin(), picked.end(), index) == picked.end())
                picked.push_back(index);
        }
        for (size_t index : picked)
            p.role += (p.role.empty() ? "" : "; ") + std::string(kTraits[index].trait);
        TraitSpec const& lead = kTraits[picked.empty() ? 0 : picked.front()];
        h = Mix(h);
        // Participation inequality: few loud regulars, many who rarely speak.
        uint32_t const tier = static_cast<uint32_t>(h % 100);
        p.activity = tier < 10 ? 8 + static_cast<uint32_t>((h >> 8) % 2) : tier < 35 ? 4 + static_cast<uint32_t>((h >> 8) % 3)
            : 1 + static_cast<uint32_t>((h >> 8) % 2);
        // Question-asking traits turn the channel into a help desk if they are loud.
        if (p.role.find("price checks") != std::string::npos)
            p.activity = std::min<uint32_t>(p.activity, 3);
        h = Mix(h);
        uint32_t const c = static_cast<uint32_t>(h % 100);
        if (lead.preferredCasing != 255 && c < 70)
            p.casing = lead.preferredCasing;
        else
            p.casing = c < 65 ? 0 : c < 95 ? 1 : 3;
        h = Mix(h);
        p.punct = static_cast<uint8_t>(h % 100 < 55 ? 0 : h % 100 < 75 ? 1 : h % 100 < 85 ? 2 : h % 100 < 93 ? 3 : 4);
        h = Mix(h);
        p.typos = static_cast<uint8_t>(h % 100 < 45 ? 0 : h % 100 < 75 ? 1 : h % 100 < 92 ? 2 : 3);
        h = Mix(h);
        static char const* const emotes[] = { "", "", "", "", "", "", ":)", ":D", "xD", "xd", ":P", "^^" };
        p.emote = emotes[h % (sizeof(emotes) / sizeof(emotes[0]))];
        return p;
    }

    std::string RenderDirectorStyle(std::string const& text, DirectorPersona const& persona, uint64_t seed)
    {
        std::mt19937_64 rng(Mix(seed));
        auto chance = [&](uint32_t percent) { return rng() % 100 < percent; };
        // Shouting in caps reads as spam everywhere except trade and group-finder lines, where it is the norm.
        std::string const head = Lower(text.substr(0, 4));
        bool const spamLine = head.rfind("wts", 0) == 0 || head.rfind("wtb", 0) == 0 || head.rfind("lf", 0) == 0;
        DirectorPersona p = persona;
        if (p.casing == 2 && !spamLine)
            p.casing = 0;
        std::string out;
        bool inLink = false;
        for (size_t i = 0; i < text.size(); ++i)
        {
            char ch = text[i];
            if (ch == '[')
                inLink = true;
            if (!inLink)
            {
                unsigned char const u = static_cast<unsigned char>(ch);
                if (p.casing == 0)
                    ch = static_cast<char>(std::tolower(u));
                else if (p.casing == 2)
                    ch = static_cast<char>(std::toupper(u));
            }
            if (ch == ']')
                inLink = false;
            out.push_back(ch);
        }
        if (p.casing == 1 && !out.empty() && std::islower(static_cast<unsigned char>(out[0])))
            out[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(out[0])));
        if (p.casing == 3)
        {
            std::istringstream words(out);
            std::string w, joined;
            while (words >> w)
            {
                if (w[0] != '[' && chance(30))
                    std::transform(w.begin(), w.end(), w.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                joined += (joined.empty() ? "" : " ") + w;
            }
            out = joined;
        }
        if (p.typos)
        {
            std::istringstream words(out);
            std::string w, joined;
            while (words >> w)
            {
                bool const plain = w.size() > 3 && std::all_of(w.begin(), w.end(), [](unsigned char c) { return std::isalpha(c); });
                if (plain && chance(4u * p.typos))
                {
                    size_t const i = 1 + rng() % (w.size() - 2);
                    std::swap(w[i], w[i + 1 < w.size() ? i + 1 : i]);
                }
                joined += (joined.empty() ? "" : " ") + w;
            }
            out = joined;
        }
        while (!out.empty() && out.back() == '.' && !(out.size() > 1 && out[out.size() - 2] == '.'))
            out.pop_back();
        if (p.punct == 0)
        {
            std::string noCommas;
            for (char ch : out)
                if (ch != ',')
                    noCommas.push_back(ch);
            out = noCommas;
        }
        else if (p.punct == 2 && !out.empty() && out.back() == '?')
            out += "?";
        else if (p.punct == 3 && chance(40))
        {
            while (!out.empty() && out.back() == '!')
                out.pop_back();
            out += "!!";
        }
        else if (p.punct == 4 && chance(50) && !out.empty() && out.back() != '!' && out.back() != '?')
            out += "!";
        if (!p.emote.empty() && chance(25))
            out += " " + p.emote;
        return out;
    }

    std::string CleanDirectorLine(std::string const& text, std::string const& speaker, size_t maxCharacters)
    {
        std::string s = Trim(text);
        std::string const prefix = Lower(speaker) + ":";
        if (Lower(s.substr(0, prefix.size())) == prefix)
            s = Trim(s.substr(prefix.size()));
        while (!s.empty() && s.front() == '"')
            s = Trim(s.substr(1));
        while (!s.empty() && s.back() == '"')
            s = Trim(s.substr(0, s.size() - 1));
        for (size_t i = 0; i + 1 < s.size(); ++i)
        {
            char const c = s[i];
            if ((c == '?' || c == '!' || c == '.') && s[i + 1] == ' ' && i >= 3)
            {
                bool const ellipsis = c == '.' && i > 0 && s[i - 1] == '.';
                s.erase(c == '.' && !ellipsis ? i : i + 1);
                break;
            }
        }
        // Curly quotes are a typical LLM tell; real chat clients type straight ones.
        std::string straight;
        for (size_t i = 0; i < s.size(); ++i)
        {
            if (s.compare(i, 3, "\xE2\x80\x99") == 0 || s.compare(i, 3, "\xE2\x80\x98") == 0)
            {
                straight.push_back('\'');
                i += 2;
            }
            else if (s.compare(i, 3, "\xE2\x80\x9C") == 0 || s.compare(i, 3, "\xE2\x80\x9D") == 0)
            {
                straight.push_back('"');
                i += 2;
            }
            else if (s.compare(i, 3, "\xE2\x80\x94") == 0 || s.compare(i, 3, "\xE2\x80\x93") == 0)
            {
                straight.push_back('-');
                i += 2;
            }
            else
                straight.push_back(s[i]);
        }
        s = Trim(straight);
        if (s.size() > maxCharacters)
        {
            size_t const cut = s.rfind(' ', maxCharacters);
            s = s.substr(0, cut == std::string::npos ? maxCharacters : cut);
        }
        return s;
    }

    bool IsDirectorServerComplaint(std::string const& text)
    {
        static char const* const words[] = { "ninja", "ninjas", "ninjaed", "ninjad", "ninjaing", "lag", "laggy", "lagging", "lagged", "latency", "ping", "unplayable", "crash",
            "crashed", "crashing", "disconnect", "disconnected", "dc", "dced", "rubberband", "rubberbanding", "desync" };
        std::vector<std::string> const w = Words(text);
        for (std::string const& x : w)
            for (char const* bad : words)
                if (x == bad)
                    return true;
        return false;
    }

    std::string BracketDirectorItems(std::string const& text, std::vector<DirectorItem> const& items)
    {
        std::string out = text;
        std::vector<DirectorItem> sorted = items;
        std::sort(sorted.begin(), sorted.end(), [](DirectorItem const& a, DirectorItem const& b) { return a.name.size() > b.name.size(); });
        for (DirectorItem const& item : sorted)
        {
            if (item.name.empty())
                continue;
            std::string const lowerOut = Lower(out);
            std::string const lowerName = Lower(item.name);
            size_t const at = lowerOut.find(lowerName);
            if (at == std::string::npos)
                continue;
            size_t const end = at + lowerName.size();
            bool const bracketed = at > 0 && out[at - 1] == '[' && end < out.size() && out[end] == ']';
            bool const wordStart = at == 0 || !std::isalnum(static_cast<unsigned char>(lowerOut[at - 1]));
            bool const wordEnd = end >= lowerOut.size() || !std::isalnum(static_cast<unsigned char>(lowerOut[end]));
            if (!wordStart || !wordEnd)
                continue;
            if (bracketed)
                out.replace(at, lowerName.size(), item.name);
            else
                out.replace(at, lowerName.size(), "[" + item.name + "]");
        }
        return out;
    }

    std::string LinkDirectorItems(std::string const& text, std::vector<DirectorItem> const& items)
    {
        static char const* const colors[] = { "ff9d9d9d", "ffffffff", "ff1eff00", "ff0070dd", "ffa335ee", "ffff8000", "ffe6cc80" };
        std::string out = text;
        std::vector<DirectorItem> sorted = items;
        // Longer names first, so "Greater Healing Potion" is linked before "Healing Potion" can claim part of it.
        std::sort(sorted.begin(), sorted.end(), [](DirectorItem const& a, DirectorItem const& b) { return a.name.size() > b.name.size(); });
        for (DirectorItem const& item : sorted)
        {
            if (item.name.empty() || !item.id)
                continue;
            std::string const lowerOut = Lower(out);
            std::string const lowerName = Lower(item.name);
            size_t at = lowerOut.find("[" + lowerName + "]");
            size_t len = item.name.size() + 2;
            if (at == std::string::npos)
            {
                at = lowerOut.find(lowerName);
                len = item.name.size();
                bool const wordStart = at == 0 || (at != std::string::npos && !std::isalnum(static_cast<unsigned char>(lowerOut[at - 1])));
                bool const wordEnd = at != std::string::npos && (at + len >= lowerOut.size() || !std::isalnum(static_cast<unsigned char>(lowerOut[at + len])));
                if (at == std::string::npos || !wordStart || !wordEnd)
                    continue;
            }
            // Already a link: the bracket (or the bare name) sits right after the link's "|h".
            bool const linked = (at >= 2 && out.compare(at - 2, 2, "|h") == 0) || (at >= 3 && out.compare(at - 3, 3, "|h[") == 0);
            if (linked)
                continue;
            // The suffix id rides in the link; without it the client shows the bare item with no stats.
            std::string const link = std::string("|c") + colors[std::min<uint32_t>(item.quality, 6)] + "|Hitem:" +
                std::to_string(item.id) + ":0:" + std::to_string(item.randomPropertyId) + ":0|h[" + item.name + "]|h|r";
            out.replace(at, len, link);
        }
        return out;
    }

    bool IsDirectorDirectionsQuestion(std::string const& text)
    {
        std::string const low = Lower(text);
        static char const* const helpDesk[] = { "how do i ", "how do you ", "how to ", "where do i ", "where can i ",
            "can someone tell me", "can anyone tell me", "does anyone know how", "how can i " };
        for (char const* h : helpDesk)
            if (low.rfind(h, 0) == 0 || low.find(" " + std::string(h)) != std::string::npos)
                return true;
        static char const* const asks[] = { "how do i get to", "how to get to", "how do you get to", "how do i go to",
            "where is orgrimmar", "where is stormwind", "where is ironforge", "where is undercity", "where is thunder bluff",
            "where is darnassus", "way to orgrimmar", "way to stormwind", "get to orgrimmar", "get to stormwind" };
        for (char const* a : asks)
            if (low.find(a) != std::string::npos)
                return true;
        return false;
    }

    bool IsDirectorClassBashing(std::string const& text)
    {
        static char const* const classes[] = { "warrior", "mage", "rogue", "hunter", "priest", "paladin", "pally", "shaman",
            "druid", "warlock", "lock", "tank", "healer" };
        static char const* const verbs[] = { " are just ", " are basically ", " are literally ", " are only ", " r just ",
            " are nothing but ", " are walking " };
        std::string const low = " " + Lower(text) + " ";
        for (char const* c : classes)
            for (char const* v : verbs)
                if (low.find(std::string(c) + "s" + v) != std::string::npos)
                    return true;
        return false;
    }

    bool IsDirectorBlizzardComplaint(std::string const& text)
    {
        std::string const low = Lower(text);
        if (low.find("blizz") == std::string::npos && low.find("retail") == std::string::npos &&
            low.find("forever") == std::string::npos)
            return false;
        static char const* const negative[] = { "suck", "ruin", "greed", "trash", "garbage", "hate", "scam", "shill",
            "fuck", "kill", "killed", "dead", "dying", "cooked", "worst", "terrible", "awful", "clown", "joke", "pathetic",
            "stupid", "lazy", "boycott", "penny", "never again", "rip" };
        for (char const* n : negative)
            if (low.find(n) != std::string::npos)
                return true;
        return false;
    }

    std::string StripDirectorPrices(std::string const& text)
    {
        std::istringstream in(text);
        std::string w, out;
        bool removed = false;
        while (in >> w)
        {
            if (removed && (Lower(w) == "each" || Lower(w) == "ea"))
                continue;
            std::string const low = Lower(w);
            size_t digits = 0;
            while (digits < low.size() && std::isdigit(static_cast<unsigned char>(low[digits])))
                ++digits;
            std::string const unit = low.substr(digits);
            bool const price = digits > 0 && (unit == "g" || unit == "s" || unit == "c" || unit == "gold" || unit == "silver" ||
                unit == "g," || unit == "s," || unit == "ea" || unit == "g/ea");
            if (!price)
                out += (out.empty() ? "" : " ") + w;
            else
                removed = true;
        }
        static char const* const dangling[] = { " for", " each", " @", " at", " only" };
        bool trimmed = true;
        while (trimmed)
        {
            trimmed = false;
            std::string const low = Lower(out);
            for (char const* d : dangling)
            {
                size_t const n = std::char_traits<char>::length(d);
                if (low.size() > n && low.compare(low.size() - n, n, d) == 0)
                {
                    out.erase(out.size() - n);
                    trimmed = true;
                }
            }
        }
        return out;
    }

    std::string FixDirectorTurtleTense(std::string const& text, bool& drop)
    {
        std::string const low = Lower(text);
        static char const* const gone[] = { "rip turtle", "turtle is dead", "turtle died", "turtle's dead", "miss turtle",
            "missing turtle", "turtle shut", "shut down turtle", "shutdown", "shut down", "turtle is gone", "turtle back",
            "when turtle was", "lawsuit" };
        drop = false;
        for (char const* g : gone)
            if (low.find(g) != std::string::npos)
                drop = true;
        std::string out = text;
        static char const* const subjects[] = { "turtle wow", "turtlewow", "twow", "turtle" };
        for (char const* subject : subjects)
        {
            std::string const needle = std::string(subject) + " was ";
            size_t at = Lower(out).find(needle);
            while (at != std::string::npos)
            {
                size_t const verb = at + std::char_traits<char>::length(subject) + 1;
                bool const upper = std::isupper(static_cast<unsigned char>(out[verb]));
                out.replace(verb, 3, upper ? "IS" : "is");
                at = Lower(out).find(needle, verb);
            }
        }
        return out;
    }

    std::string FixDirectorGroupCounts(std::string const& text, uint64_t seed)
    {
        std::string const low = Lower(text);
        if (low.find("lf") == std::string::npos)
            return text;
        auto has = [&](char const* key) {
            size_t at = low.find(key);
            while (at != std::string::npos)
            {
                size_t const end = at + std::char_traits<char>::length(key);
                bool const startOk = at == 0 || !std::isalnum(static_cast<unsigned char>(low[at - 1]));
                bool const endOk = end >= low.size() || !std::isalpha(static_cast<unsigned char>(low[end]));
                if (startOk && endOk)
                    return true;
                at = low.find(key, at + 1);
            }
            return false;
        };
        uint32_t size = 0;
        for (char const* k : { "ony", "onyxia", "mc", "molten core", "bwl", "blackwing", "naxx", "naxxramas", "aq40", "temple" })
            if (has(k))
                size = 40;
        if (!size)
            for (char const* k : { "zg", "zul'gurub", "zul gurub", "aq20", "ruins" })
                if (has(k))
                    size = 20;
        if (!size && has("ubrs"))
            size = 10;
        std::string out = text;
        std::mt19937_64 rng(Mix(seed));
        for (size_t i = 0; i < out.size(); ++i)
        {
            if (out[i] != '/' || i == 0 || !std::isdigit(static_cast<unsigned char>(out[i - 1])))
                continue;
            size_t a0 = i;
            while (a0 > 0 && std::isdigit(static_cast<unsigned char>(out[a0 - 1])))
                --a0;
            size_t b1 = i + 1;
            while (b1 < out.size() && std::isdigit(static_cast<unsigned char>(out[b1])))
                ++b1;
            if (b1 == i + 1)
                continue;
            uint32_t have = static_cast<uint32_t>(std::stoul(out.substr(a0, i - a0)));
            uint32_t total = static_cast<uint32_t>(std::stoul(out.substr(i + 1, b1 - i - 1)));
            uint32_t const want = size ? size : (total <= 5 ? 5 : total <= 10 ? 10 : total <= 20 ? 20 : 40);
            if (have >= want || have == 0)
                have = want - 1 - static_cast<uint32_t>(rng() % std::min<uint32_t>(want - 1, want >= 20 ? 12 : 3));
            total = want;
            std::string const fixed = std::to_string(have) + "/" + std::to_string(total);
            out.replace(a0, b1 - a0, fixed);
            i = a0 + fixed.size();
        }
        return out;
    }

    bool IsDirectorNearDuplicate(std::string const& text, std::vector<std::string> const& recent)
    {
        std::vector<std::string> const w = Words(text);
        if (w.empty())
            return true;
        std::set<std::string> const mine(w.begin(), w.end());
        for (std::string const& other : recent)
        {
            std::vector<std::string> const o = Words(other);
            if (o.empty())
                continue;
            std::set<std::string> const theirs(o.begin(), o.end());
            size_t shared = 0;
            for (std::string const& x : mine)
                shared += theirs.count(x);
            // Single-word reactions ("lol", "f") may repeat; whole sentences may not.
            if (mine.size() >= 3 && shared * 10 >= mine.size() * 6)
                return true;
            if (mine.size() < 3 && mine == theirs && Lower(text) == Lower(other) && o.size() >= 1 && w.size() >= 2)
                return true;
        }
        return false;
    }

    uint32_t SampleDirectorMessageCount(std::mt19937& rng, bool hasEvents, bool realPlayerSpoke)
    {
        // Real World chat between the trade and group spam is sparse: often nothing, rarely a short burst.
        uint32_t const roll = rng() % 100;
        uint32_t n = roll < 35 ? 0 : roll < 70 ? 1 : roll < 90 ? 2 : roll < 98 ? 3 : 4 + static_cast<uint32_t>(rng() % 2);
        if (hasEvents)
            n = std::max<uint32_t>(n, 1) + static_cast<uint32_t>(rng() % 2);
        if (realPlayerSpoke)
            n = std::max<uint32_t>(n, 2);
        return n;
    }

    std::string BuildDirectorSystemPrompt(bool grounded)
    {
        std::string const mix = grounded
            ? "- Trade and group posts (WTS, WTB, LFG, LFM), dings and guild ads are posted by others; you never write them. "
              "Your messages are the talk around them: memes and in-jokes, salt and trolling, short real-life remarks, "
              "remarks about the speaker's own zone or quest, price checks, questions nobody answers.\n"
              "- Items appear only in price checks like 'pc [item]?' or 'how much is [item] worth?', taken from AUCTION HOUSE RIGHT NOW in [brackets] exactly as listed. Never quote a price.\n"
            : "- The mix: LFG/LFM and WTS/WTB spam, reactions to the EVENTS, memes and in-jokes, salt and trolling, short real-life remarks, questions nobody answers.\n"
              "- Items in WTS/WTB lines come only from AUCTION HOUSE RIGHT NOW, written in [brackets] exactly as listed. "
              "Give a price only when the listing shows one; otherwise just 'WTS [item] pst' or similar.\n";
        return "You write the next 60 seconds of the public World chat channel on Turtle WoW, the vanilla+ server everyone "
            "here is playing right now and loves. Turtle is alive and well: never talk about it in the past tense or as gone. "
            "You are not a player: you are the whole channel, deciding who types what and when.\n\n"
            "How real World chat behaves:\n"
            "- Write exactly the number of messages asked for, using only speakers from AVAILABLE THIS MINUTE.\n"
            "- Most messages get no reply. When someone replies it is usually 1 to 3 words (lol, kek, ?, true, nah, gz).\n"
            "- 'F' and 'rip' only right after someone's bad luck in the channel (a death, a wipe, a lost roll). "
            "'skill issue' only as a reply to someone complaining that something is hard.\n"
            "- Several unrelated threads overlap. People ignore questions, talk past each other, and change topic without warning.\n" + mix +
            "- One thought per message, under 15 words. Never narrate what your own character is doing right now. "
            "No polite assistant phrasing, no greetings to everyone, never repeat or paraphrase an earlier line.\n"
            "- Only use game facts from EVENTS, AUCTION HOUSE, the speaker's zone and quest, or common vanilla WoW knowledge. "
            "Never invent spells, items, dungeons, mechanics, NPCs or server features.\n"
            "- A speaker only talks about content that fits their level: nobody under 60 talks about raids as their own plans.\n"
            "- Each speaker has two traits that color what they say, but most lines are ordinary talk, not their traits on repeat. "
            "Nobody repeats their own earlier lines or jokes. Old vanilla memes (Chuck Norris, Mankrik, Metallica) are rare: usually none in a minute. "
            "Write words only: casing, typos and emotes are applied later.\n"
            "- Nobody announces finding chests, seeing things or getting drops; real drops are linked by code.\n"
            "- Nobody complains about being asked to heal, tank or buff. Nobody insults other players or their gear; "
            "joking about your own bad luck is fine.\n"
            "- If a real player wrote something, one or two regulars may react briefly, or nobody does. Never answer as an assistant.\n"
            "- Nobody complains about lag, latency, ping, crashes, bugs or server performance: the server runs fine.\n"
            "- Nobody complains about Blizzard or bashes retail or WoW Forever. People rarely praise Turtle WoW: once in a while, "
            "in their own words. This server is Turtle, our friend, never a target.\n"
            "- No private real-life details: no kids, partners, family, sleep, work or health. A short 'brb' or 'afk food' is fine.\n"
            "- Nobody claims what a class or spec is good or bad at.\n"
            "- A speaker never mentions a character level other than their own.\n"
            "- Nobody accuses anyone of ninja looting or complains about loot rolls.\n"
            "- At most one question per minute in the whole channel. No help-desk questions (how do i..., where do i..., "
            "how to get to...). Real World questions are short and specific: 'pc [item]?', 'any guild recruiting?'.\n"
            "- No made-up sayings or class put-downs like 'warriors are just carry sticks'. Only jokes and memes real players actually use.\n"
            "- Group sizes: dungeons are 5 players, UBRS 10, Zul'Gurub and AQ20 20, Onyxia, Molten Core, BWL, AQ40 and Naxxramas 40. "
            + std::string(grounded ? "\n" : "An LFM count is players-so-far/size and the group is still missing people, e.g. 'LFM ony 32/40 need heals'.\n") +
            "- Match the TIME given below: no 'tonight' in the morning, no 'good morning' at night.\n\n"
            "Return only JSON: {\"messages\": [{\"speaker\": name, \"delay_s\": 0-59 ascending, \"text\": words}]}";
    }

    std::string BuildDirectorUserPrompt(std::vector<DirectorPersona> const& pool,
                                        std::vector<DirectorHistoryEntry> const& history,
                                        std::chrono::steady_clock::time_point now,
                                        std::vector<std::string> const& events,
                                        std::vector<std::string> const& auctions,
                                        std::vector<std::string> const& examples,
                                        std::vector<std::string> const& ideas,
                                        uint32_t messageCount)
    {
        std::ostringstream ss;
        ss << "AVAILABLE THIS MINUTE (name, level class, where they are and what quest they are on: traits):\n";
        for (DirectorPersona const& p : pool)
        {
            ss << "- " << p.name << " (" << p.level << " " << p.className;
            if (!p.zone.empty())
                ss << ", in " << p.zone;
            if (!p.quest.empty())
                ss << ", on quest '" << p.quest << "'";
            ss << "): " << p.role << "\n";
        }
        ss << "\nRECENT CHANNEL (oldest first):\n";
        if (history.empty())
            ss << "(quiet)\n";
        size_t const start = history.size() > 15 ? history.size() - 15 : 0;
        for (size_t i = start; i < history.size(); ++i)
            ss << "[" << AgoText(history[i].at, now) << "] " << history[i].speaker
               << (history[i].realPlayer ? " (real player)" : "") << ": " << history[i].text << "\n";
        ss << "\nEVENTS SINCE LAST MINUTE:\n";
        if (events.empty())
            ss << "- none\n";
        for (std::string const& e : events)
            ss << "- " << e << "\n";
        ss << "\nAUCTION HOUSE RIGHT NOW:\n";
        if (auctions.empty())
            ss << "- (nothing listed)\n";
        for (std::string const& a : auctions)
            ss << "- " << a << "\n";
        ss << "\nREAL LINES FROM THIS COMMUNITY (tone reference only, never copy):\n";
        for (std::string const& x : examples)
            ss << "- " << x << "\n";
        if (!ideas.empty())
        {
            ss << "\nTOPIC IDEAS (optional):\n";
            for (std::string const& x : ideas)
                ss << "- " << x << "\n";
        }
        std::time_t const t = std::time(nullptr);
        std::tm local{};
        localtime_r(&t, &local);
        static char const* const days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
        char clock[8];
        std::snprintf(clock, sizeof(clock), "%02d:%02d", local.tm_hour, local.tm_min);
        ss << "\nTIME: " << days[local.tm_wday] << " " << clock << " server time\n";
        ss << "\nWrite the next minute with exactly " << messageCount << " message" << (messageCount == 1 ? "" : "s") << ".";
        return ss.str();
    }

    namespace
    {
        template <size_t N>
        char const* PickOf(char const* const (&options)[N], uint64_t seed)
        {
            return options[Mix(seed) % N];
        }

        std::string ReplaceAll(std::string s, std::string const& from, std::string const& to)
        {
            for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size()))
                s.replace(at, from.size(), to);
            return s;
        }

        bool HasAnyWord(std::vector<std::string> const& words, std::initializer_list<char const*> wanted)
        {
            for (std::string const& w : words)
                for (char const* x : wanted)
                    if (w == x)
                        return true;
            return false;
        }

        bool HasAnyPhrase(std::string const& low, std::initializer_list<char const*> wanted)
        {
            for (char const* x : wanted)
                if (low.find(x) != std::string::npos)
                    return true;
            return false;
        }
    }

    bool IsDirectorUnprovokedReaction(std::string const& text, std::vector<std::string> const& recent)
    {
        std::string const low = Lower(text);
        std::vector<std::string> const w = Words(text);
        bool const mourning = !w.empty() && w.size() <= 4 && (w[0] == "f" || w[0] == "rip" || HasAnyPhrase(low, { "press f" }));
        bool const taunt = HasAnyPhrase(low, { "skill issue", "git gud", "get good", "l2p" });
        bool const gloat = !w.empty() && w.size() <= 4 && (w[0] == "ez" || w[0] == "gg" || HasAnyPhrase(low, { "ez kill", "too easy" }));
        if (!mourning && !taunt && !gloat)
            return false;
        for (std::string const& line : recent)
        {
            std::string const l = Lower(line);
            std::vector<std::string> const rw = Words(line);
            if (mourning && (HasAnyWord(rw, { "died", "dead", "death", "ded", "dies", "wiped", "wipe", "lost", "corpse",
                    "killed", "deleted", "rip", "ganked", "scammed", "broke", "hc" }) ||
                    HasAnyPhrase(l, { "lost the roll", "lost roll", "lost my", "got ganked", "just died" })))
                return false;
            if (gloat && (HasAnyWord(rw, { "kill", "killed", "duel", "dueled", "won", "beat", "fight", "ganked", "died", "dead",
                    "boss", "down", "pvp", "bg", "wsg", "ab" }) || HasAnyPhrase(l, { "1v1", "come at me" })))
                return false;
            if (taunt && (HasAnyWord(rw, { "hard", "cant", "impossible", "unfair", "annoying", "broken", "stuck", "op",
                    "help", "sucks", "ganked", "died", "dying", "killed", "hate", "wtf", "why" }) ||
                    HasAnyPhrase(l, { "can't", "how tf", "how do", "keep dying", "too many", "killed me", "so many" })))
                return false;
        }
        return true;
    }

    std::string DirectorMemeFamily(std::string const& text)
    {
        std::string const low = Lower(text);
        static std::pair<char const*, std::vector<char const*>> const families[] = {
            { "chuck_norris", { "chuck norris", " chuck " } },
            { "mankrik", { "mankrik" } },
            { "metallica", { "metallica", "metalica" } },
            { "leeroy", { "leeroy", "jenkins" } },
            { "goldshire", { "goldshire" } },
            { "hogger", { "hogger" } },
            { "cow", { " moo ", " mooo", "cow level" } },
            { "barrens_chat", { "barrens chat" } },
            { "stolen_silver", { "stolen silver" } },
            { "murloc", { "mrgl", "mrrgl" } },
        };
        std::string const padded = " " + low + " ";
        // Praise for the server is welcome, but every regular saying it every minute turns it into a meme too.
        if (HasAnyPhrase(padded, { "turtle", "twow" }) &&
            HasAnyPhrase(padded, { "good", "best", "peak", "love", "great", "goat", "amazing", "home", "perfect" }))
            return "turtle_praise";
        for (auto const& family : families)
            for (char const* needle : family.second)
                if (padded.find(needle) != std::string::npos)
                    return family.first;
        return "";
    }

    std::string CalmDirectorShouting(std::string const& text)
    {
        if (IsDirectorTradeOrGroupPost(text))
            return text;
        size_t letters = 0, upper = 0;
        bool inLink = false;
        for (unsigned char c : text)
        {
            inLink = c == '[' ? true : c == ']' ? false : inLink;
            if (!inLink && std::isalpha(c))
            {
                ++letters;
                upper += std::isupper(c) ? 1 : 0;
            }
        }
        if (letters < 8 || upper * 10 < letters * 6)
            return text;
        std::string out;
        inLink = false;
        for (char c : text)
        {
            inLink = c == '[' ? true : c == ']' ? false : inLink;
            out.push_back(inLink ? c : static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        return out;
    }

    bool IsDirectorRaidTalkBelowLevel(std::string const& text, uint32_t level)
    {
        if (level >= 50)
            return false;
        std::vector<std::string> const w = Words(text);
        return HasAnyWord(w, { "mc", "bwl", "ony", "onyxia", "naxx", "naxxramas", "aq40", "aq20", "zg", "raid", "raiding", "raids" }) ||
            HasAnyPhrase(Lower(text), { "molten core", "blackwing", "zul'gurub", "ahn'qiraj" });
    }

    bool IsDirectorSelfRepeat(std::string const& text, std::vector<std::string> const& ownRecent)
    {
        std::vector<std::string> const w = Words(text);
        if (w.empty())
            return false;
        std::string const family = DirectorMemeFamily(text);
        std::set<std::string> const mine(w.begin(), w.end());
        for (std::string const& old : ownRecent)
        {
            std::vector<std::string> const o = Words(old);
            if (o.empty())
                continue;
            // The same joke again, reworded, is still the same joke.
            if (!family.empty() && DirectorMemeFamily(old) == family)
                return true;
            if (w.size() >= 2 && o.size() >= 2 && w[0] == o[0] && w[1] == o[1])
                return true;
            if (w.size() <= 2 && Lower(text) == Lower(old))
                return true;
            std::set<std::string> const theirs(o.begin(), o.end());
            size_t shared = 0, sharedTopic = 0;
            static std::set<std::string> const filler = { "that", "this", "with", "just", "have", "what", "when", "than", "them",
                "they", "been", "from", "your", "really", "about", "still", "anyone", "there", "here", "some", "feels", "like" };
            for (std::string const& x : mine)
            {
                shared += theirs.count(x);
                sharedTopic += theirs.count(x) && x.size() >= 4 && !filler.count(x) ? 1 : 0;
            }
            if (mine.size() >= 3 && shared * 2 >= mine.size())
                return true;
            // Same topic in new words ("rogue slower than mage", then "rogue sluggish next to mage") is still a repeat.
            if (sharedTopic >= 2)
                return true;
            // So is a second remark about the weather or looks of the same place ("so cold", then "this snow").
            static std::vector<std::set<std::string>> const themes = {
                { "cold", "snow", "snowy", "freezing", "frozen", "ice", "icy", "winter", "chilly", "snwo" },
                { "hot", "heat", "sand", "desert", "sun", "burning", "dry" },
                { "plague", "plagued", "smell", "smells", "stinks", "rot", "rotten", "biohazard", "undead", "zombies" },
                { "beautiful", "pretty", "gorgeous", "lovely", "view", "scenery", "fog", "foggy" },
                { "rain", "rainy", "wet", "swamp", "mud", "muddy", "bugs", "mosquitoes" },
            };
            for (std::set<std::string> const& theme : themes)
            {
                bool const nowHas = std::any_of(mine.begin(), mine.end(), [&](std::string const& x) { return theme.count(x) > 0; });
                bool const thenHad = std::any_of(theirs.begin(), theirs.end(), [&](std::string const& x) { return theme.count(x) > 0; });
                if (nowHas && thenHad)
                    return true;
            }
        }
        return false;
    }

    bool IsDirectorVagueBrag(std::string const& text)
    {
        std::string const low = Lower(Trim(text));
        // "*nods* /dance": roleplay actions and slash commands typed out as chat are not how anyone talks in World.
        size_t const star = low.find('*');
        if ((star != std::string::npos && low.find('*', star + 1) != std::string::npos) ||
            low.rfind("/", 0) == 0 || low.find(" /") != std::string::npos)
            return true;
        // Running commentary on one's own fight ("omg i almost died to a wolf") is not something people post to World.
        if (low.rfind("omg i ", 0) == 0 || low.rfind("omg im ", 0) == 0 || low.rfind("omg i'm ", 0) == 0 ||
            HasAnyPhrase(" " + low + " ", { "almost died", "nearly died", "almost got killed", "just killed a", "just killed an",
                " i'm fighting", " im fighting", " i am fighting", "killing these", "killing this", "just died to",
                " going for ", " heading into ", " heading to ", " on my way to ", " off to ", " about to do ", " about to go " }))
            return true;
        if (text.find('[') != std::string::npos)
            return false;
        return HasAnyPhrase(" " + Lower(text) + " ", { "found a chest", "found a treasure", "found chest", "i found a ",
            "just found a", "just saw a", "i just saw", "i saw a dragon", "got the drop", "got a drop", "loot drop",
            "got a good drop", "got an epic", "got a rare", "got loot" });
    }

    bool IsDirectorPrivateLife(std::string const& text)
    {
        return HasAnyWord(Words(text), { "kid", "kids", "son", "daughter", "wife", "husband", "girlfriend", "boyfriend", "gf", "bf",
            "baby", "babies", "toddler", "family", "mom", "mum", "bedtime", "asleep", "sleeping", "nap", "doctor", "sick", "boss",
            "office", "shift", "school", "homework", "marriage", "married" }) ||
            HasAnyPhrase(Lower(text), { "work tomorrow", "go to bed", "going to bed", "to sleep", "stay up", "my job", "at work" });
    }

    bool IsDirectorSpecClaim(std::string const& text)
    {
        std::vector<std::string> const w = Words(text);
        bool const spec = HasAnyWord(w, { "moonkin", "boomkin", "balance", "feral", "resto", "restoration", "holy", "disc",
            "discipline", "shadow", "ret", "retri", "retribution", "prot", "protection", "arms", "fury", "enh", "enhance",
            "enhancement", "ele", "elemental", "affli", "affliction", "destro", "destruction", "demo", "demonology", "arcane",
            "frost", "fire", "combat", "sub", "subtlety", "assassination", "bm", "marks", "mm", "survival", "spec", "specs",
            "build", "talents", "warrior", "warriors", "mage", "mages", "rogue", "rogues", "hunter", "hunters", "priest", "priests",
            "paladin", "paladins", "pally", "shaman", "shamans", "druid", "druids", "warlock", "warlocks", "lock", "locks" });
        return spec && HasAnyPhrase(" " + Lower(text) + " ", { " is good", " are good", " is great", " is bad", " are bad",
            " is the best", " is op", " are op", " good for", " best for", " great for", " bad at", " is useless", " underrated",
            " overrated", " is broken", " are broken", " is trash", " strongest", " weakest", " meta" });
    }

    bool IsDirectorWrongOwnLevel(std::string const& text, uint32_t level)
    {
        std::vector<std::string> const w = Words(text);
        for (size_t i = 0; i + 1 < w.size(); ++i)
        {
            if (!HasAnyWord({ w[i] }, { "at", "im", "i'm", "lvl", "level", "am", "as" }) ||
                !std::isdigit(static_cast<unsigned char>(w[i + 1][0])) || w[i + 1].size() > 2)
                continue;
            uint32_t const said = static_cast<uint32_t>(std::stoul(w[i + 1]));
            // Talk of any other level reads as the speaker's own, and a level 18 asking about level 44 content is invented.
            if (said >= 1 && said <= 60 && (said > level + 3 || said + 3 < level))
                return true;
        }
        return false;
    }

    bool IsDirectorInsult(std::string const& text)
    {
        std::string const low = " " + Lower(text) + " ";
        std::vector<std::string> const w = Words(text);
        if (HasAnyWord(w, { "noob", "noobs", "newb", "scrub", "scrubs", "idiot", "idiots", "moron", "loser", "losers", "clown",
                "clowns", "trash", "garbage", "pathetic", "cringe", "dumb", "stupid", "braindead", "uninstall", "retard" }))
            return true;
        if (HasAnyPhrase(low, { "waste of a", "waste of space", "waste of time" }))
            return true;
        // Judging some "level 15 paladin" nobody in the channel has seen is invented drama.
        bool const self = HasAnyWord(w, { "i", "im", "i'm", "my", "me" });
        for (size_t i = 0; !self && i + 2 < w.size(); ++i)
            if (w[i] == "level" && std::isdigit(static_cast<unsigned char>(w[i + 1][0])) &&
                HasAnyWord({ w[i + 2] }, { "warrior", "mage", "rogue", "hunter", "priest", "paladin", "pally", "shaman", "druid",
                    "warlock", "lock" }))
                return true;
        bool const atSomeone = HasAnyPhrase(low, { " you ", " your ", " ur ", " u ", " you're ", " youre " });
        return atSomeone && HasAnyPhrase(low, { "embarrass", "suck", "bad at", "terrible", "awful", "worst", "useless",
            "joke", "laughable", "l2p", "learn to play", "can't play", "cant play", "ugly", "lame" });
    }

    bool IsDirectorRoleComplaint(std::string const& text)
    {
        std::string const low = Lower(text);
        bool const nagged = HasAnyPhrase(low, { "stop asking", "keep asking", "always asking", "keeps asking", "everyone asks",
            "always want me", "everyone wants me", "why do i always", "me to heal", "me to tank" });
        return nagged && HasAnyPhrase(low, { "heal", "tank", "buff", "res", "summon", "port" });
    }

    bool IsDirectorTradeOrGroupPost(std::string const& text)
    {
        std::string const low = Trim(Lower(text));
        for (char const* head : { "wts", "wtb", "wtt", "lfm", "lfg" })
        {
            size_t const n = std::char_traits<char>::length(head);
            if (low.rfind(head, 0) == 0 && (low.size() == n || !std::isalpha(static_cast<unsigned char>(low[n]))))
                return true;
        }
        if (low.rfind("selling ", 0) == 0 || low.rfind("buying ", 0) == 0)
            return true;
        // "lf1m", "lf tank", "lf heals": an LF post names a count, a role or "group" right away.
        if (low.size() > 3 && low.rfind("lf", 0) == 0 && (std::isdigit(static_cast<unsigned char>(low[2])) || low[2] == ' '))
            return true;
        return HasAnyPhrase(" " + low + " ", { " wts ", " wtb ", " lfm ", " lfg " });
    }

    std::vector<DirectorDungeon> BuildDirectorDungeons(
        std::function<bool(uint32_t mapId, uint32_t& minLevel, uint32_t& maxLevel)> const& levelsForMap)
    {
        std::vector<DirectorDungeon> d = {
            { "rfc", { "rfc", "RFC", "ragefire" }, 389, 13, 18, 5, 2 },
            { "wc", { "wc", "WC", "wailing caverns" }, 43, 17, 24, 5, 0 },
            { "dm", { "deadmines", "dm", "DM" }, 36, 17, 26, 5, 0 },
            { "sfk", { "sfk", "SFK", "shadowfang" }, 33, 22, 30, 5, 0 },
            { "bfd", { "bfd", "BFD", "blackfathom" }, 48, 24, 32, 5, 0 },
            { "stocks", { "stocks", "stockades", "stockade" }, 34, 24, 32, 5, 1 },
            { "gnomer", { "gnomer", "gnomeregan", "GNOMER" }, 90, 29, 38, 5, 0 },
            { "rfk", { "rfk", "RFK", "kraul" }, 47, 29, 38, 5, 0 },
            { "sm_gy", { "sm gy", "SM GY", "sm graveyard", "graveyard" }, 189, 26, 36, 5, 0 },
            { "sm_lib", { "sm lib", "SM lib", "library", "SM LIB" }, 189, 29, 39, 5, 0 },
            { "sm_arm", { "sm arm", "SM armory", "armory", "SM ARM" }, 189, 32, 42, 5, 0 },
            { "sm_cath", { "sm cath", "SM cath", "cath", "cathedral" }, 189, 35, 45, 5, 0 },
            { "rfd", { "rfd", "RFD", "downs" }, 129, 37, 46, 5, 0 },
            { "ulda", { "ulda", "uldaman", "ULDA" }, 70, 41, 51, 5, 0 },
            { "zf", { "zf", "ZF", "zul farrak" }, 209, 44, 54, 5, 0 },
            { "mara", { "mara", "maraudon", "MARA" }, 349, 46, 55, 5, 0 },
            { "st", { "st", "ST", "sunken temple" }, 109, 50, 60, 5, 0 },
            { "brd", { "brd", "BRD", "blackrock depths" }, 230, 52, 60, 5, 0 },
            { "lbrs", { "lbrs", "LBRS" }, 229, 55, 60, 5, 0 },
            { "ubrs", { "ubrs", "UBRS" }, 229, 58, 60, 10, 0 },
            { "dme", { "dme", "DM east", "dm e" }, 429, 55, 60, 5, 0 },
            { "dmw", { "dmw", "DM west", "dm w" }, 429, 58, 60, 5, 0 },
            { "dmn", { "dmn", "DM north", "dm tribute" }, 429, 58, 60, 5, 0 },
            { "strat", { "strat", "strath", "STRAT", "strat ud" }, 329, 58, 60, 5, 0 },
            { "scholo", { "scholo", "SCHOLO", "scholomance" }, 289, 58, 60, 5, 0 },
            { "zg", { "zg", "ZG" }, 309, 60, 60, 20, 0 },
            { "aq20", { "aq20", "AQ20" }, 509, 60, 60, 20, 0 },
            { "mc", { "mc", "MC", "molten core" }, 409, 60, 60, 40, 0 },
            { "ony", { "ony", "ONY", "onyxia" }, 249, 60, 60, 40, 0 },
            { "bwl", { "bwl", "BWL" }, 469, 60, 60, 40, 0 },
            { "aq40", { "aq40", "AQ40" }, 531, 60, 60, 40, 0 },
            { "naxx", { "naxx", "NAXX" }, 533, 60, 60, 40, 0 },
        };
        struct Custom { char const* key; std::vector<std::string> names; uint32_t mapId; };
        std::vector<Custom> const customs = {
            { "crescent_grove", { "crescent grove", "crescent", "CG" }, 802 },
            { "stormwrought", { "stormwrought", "stormwrought ruins" }, 818 },
            { "gilneas", { "gilneas", "gilneas city", "GILNEAS" }, 815 },
            { "hateforge", { "hateforge", "hfq", "hateforge quarry" }, 808 },
            { "windhorn", { "windhorn", "windhorn canyon" }, 820 },
            { "dragonmaw", { "dragonmaw", "dragonmaw retreat" }, 816 },
            { "sw_vault", { "sw vault", "vault", "stormwind vault" }, 35 },
            { "kara_crypt", { "kara crypt", "crypt", "karazhan crypt" }, 800 },
            { "frostmane_hollow", { "frostmane hollow", "frostmane", "FH" }, 822 },
        };
        for (Custom const& c : customs)
        {
            uint32_t lo = 0, hi = 0;
            if (levelsForMap && levelsForMap(c.mapId, lo, hi) && lo && hi >= lo)
                d.push_back({ c.key, c.names, c.mapId, lo, std::min<uint32_t>(hi, 60), 5, 0 });
        }
        return d;
    }

    std::vector<DirectorDungeon const*> DirectorDungeonsForLevel(std::vector<DirectorDungeon> const& dungeons,
                                                                 uint32_t level, bool horde)
    {
        std::vector<DirectorDungeon const*> out;
        for (DirectorDungeon const& d : dungeons)
        {
            if ((d.team == 1 && horde) || (d.team == 2 && !horde))
                continue;
            // A player looks for a dungeon from its lowest level and moves on a couple of levels before outgrowing it.
            uint32_t const last = d.maxLevel < 60 && d.maxLevel >= d.minLevel + 4 ? d.maxLevel - 2 : d.maxLevel;
            if (level >= d.minLevel && level <= last)
                out.push_back(&d);
        }
        return out;
    }

    DirectorRole DirectorRoleFor(uint64_t guid, std::string const& className)
    {
        std::string const c = Lower(className);
        uint32_t const roll = static_cast<uint32_t>(Mix(guid ^ 0x5EEDULL) % 100);
        if (c == "warrior")
            return roll < 60 ? DirectorRole::Tank : DirectorRole::Damage;
        if (c == "druid")
            return roll < 30 ? DirectorRole::Tank : roll < 70 ? DirectorRole::Healer : DirectorRole::Damage;
        if (c == "paladin")
            return roll < 10 ? DirectorRole::Tank : roll < 65 ? DirectorRole::Healer : DirectorRole::Damage;
        if (c == "priest")
            return roll < 70 ? DirectorRole::Healer : DirectorRole::Damage;
        if (c == "shaman")
            return roll < 50 ? DirectorRole::Healer : DirectorRole::Damage;
        return DirectorRole::Damage;
    }

    DirectorGroup StartDirectorGroup(DirectorDungeon const& dungeon, DirectorPersona const& leader, bool solo, uint64_t seed)
    {
        DirectorGroup g;
        g.leader = leader.guid;
        g.dungeonKey = dungeon.key;
        g.solo = solo;
        g.size = dungeon.size;
        uint64_t const voice = Mix(leader.guid ^ 0xA11A5ULL);
        // Each poster keeps one spelling and one wording, so reposts look like the same person pasting again.
        g.alias = dungeon.names[voice % dungeon.names.size()];
        g.style = static_cast<uint8_t>(Mix(voice) % 5);
        g.needTanks = dungeon.size >= 20 ? (dungeon.size == 40 ? 4 : 2) : dungeon.size == 10 ? 1 : 1;
        g.needHealers = dungeon.size >= 20 ? dungeon.size / 5 : dungeon.size == 10 ? 2 : 1;
        g.needDamage = dungeon.size - g.needTanks - g.needHealers;
        DirectorRole const own = DirectorRoleFor(leader.guid, leader.className);
        uint32_t& mine = own == DirectorRole::Tank ? g.needTanks : own == DirectorRole::Healer ? g.needHealers : g.needDamage;
        if (mine)
            --mine;
        g.have = 1;
        if (!solo)
        {
            std::mt19937_64 rng(Mix(seed));
            uint32_t const joined = dungeon.size >= 20 ? 6 + static_cast<uint32_t>(rng() % (dungeon.size - 12))
                : static_cast<uint32_t>(rng() % std::max<uint32_t>(1, dungeon.size - 2));
            for (uint32_t i = 0; i < joined; ++i)
                GrowDirectorGroup(g, rng());
        }
        return g;
    }

    void GrowDirectorGroup(DirectorGroup& group, uint64_t seed)
    {
        if (group.have + 1 >= group.size)
            return;
        // Damage dealers are easy to find, tanks and healers are what groups wait for.
        uint32_t const roll = static_cast<uint32_t>(Mix(seed) % 100);
        uint32_t* slot = nullptr;
        if (group.needDamage && (roll < 75 || (!group.needTanks && !group.needHealers)))
            slot = &group.needDamage;
        else if (group.needHealers && (roll < 88 || !group.needTanks))
            slot = &group.needHealers;
        else if (group.needTanks)
            slot = &group.needTanks;
        if (!slot || !*slot)
            return;
        --*slot;
        ++group.have;
    }

    std::string RenderDirectorGroupPost(DirectorGroup const& group, DirectorPersona const& poster, uint64_t seed)
    {
        static char const* const heals[] = { "heals", "healer", "heals", "a healer" };
        static char const* const tanks[] = { "tank", "tank", "a tank" };
        uint64_t const voice = Mix(poster.guid ^ 0xB0B0ULL);
        std::string const healWord = heals[voice % 4];
        std::string const tankWord = tanks[(voice >> 8) % 3];
        if (group.solo)
        {
            DirectorRole const own = DirectorRoleFor(poster.guid, poster.className);
            std::string const role = own == DirectorRole::Tank ? "tank" : own == DirectorRole::Healer ? "healer" : "dps";
            std::string const cls = Lower(poster.className);
            static char const* const forms[] = { "{lvl} {cls} LFG {dun}", "LFG {dun}, {role} here", "{role} lfg {dun}",
                "{cls} lf group {dun}", "LFG {dun} {lvl} {cls} {role}" };
            std::string s = forms[group.style % 5];
            s = ReplaceAll(s, "{lvl}", std::to_string(poster.level));
            s = ReplaceAll(s, "{cls}", cls);
            s = ReplaceAll(s, "{role}", role);
            return ReplaceAll(s, "{dun}", group.alias);
        }
        uint32_t const missing = group.size - group.have;
        std::vector<std::string> needs;
        bool const raid = group.size >= 20;
        if (group.needTanks)
            needs.push_back(raid && group.needTanks > 1 ? "tanks" : tankWord);
        if (group.needHealers)
            needs.push_back(raid ? "heals" : (group.needHealers > 1 ? std::to_string(group.needHealers) + " heals" : healWord));
        if (group.needDamage && (!raid || needs.empty() || Mix(seed) % 2))
            needs.push_back(raid ? "dps" : (group.needDamage > 1 ? std::to_string(group.needDamage) + " dps" : "dps"));
        std::string needText;
        for (size_t i = 0; i < needs.size(); ++i)
            needText += (i == 0 ? "" : i + 1 == needs.size() ? " and " : ", ") + needs[i];
        if (needText.empty())
            needText = "1 more";
        std::string s;
        if (raid)
        {
            static char const* const forms[] = { "LFM {dun} {have}/{size} need {needs}", "{dun} {have}/{size} LFM {needs}",
                "LFM {dun} need {needs} {have}/{size}", "lfm {dun} {have}/{size}, need {needs}", "LFM {dun} {have}/{size} {needs} pst" };
            s = forms[group.style % 5];
        }
        else
        {
            static char const* const forms[] = { "LFM {dun} need {needs}", "LF{n}M {dun} {needs}", "{dun} LF{n}M, need {needs}",
                "lf{n}m {dun} need {needs} pst", "LF{n}M {dun}, need {needs}" };
            s = forms[group.style % 5];
            if (missing == 1 && Mix(seed ^ 7) % 3 == 0)
                s += ", last spot";
        }
        s = ReplaceAll(s, "{have}", std::to_string(group.have));
        s = ReplaceAll(s, "{size}", std::to_string(group.size));
        s = ReplaceAll(s, "{n}", std::to_string(missing));
        s = ReplaceAll(s, "{needs}", needText);
        return ReplaceAll(s, "{dun}", group.alias);
    }

    std::string FormatDirectorPrice(uint32_t copper)
    {
        uint32_t const gold = copper / 10000;
        if (gold >= 100)
            return std::to_string((copper + 50000 - 1) / 50000 * 5) + "g";
        if (gold >= 10)
            return std::to_string((copper + 10000 - 1) / 10000) + "g";
        uint32_t const tens = (copper + 1000 - 1) / 1000;   // whole price in steps of 10 silver, rounded up
        if (tens >= 10)
            return std::to_string(tens / 10) + "g" + (tens % 10 ? " " + std::to_string(tens % 10 * 10) + "s" : "");
        return std::to_string(std::max<uint32_t>(1, (copper + 100 - 1) / 100)) + "s";
    }

    std::string RenderDirectorTipPost(DirectorOffer const& offer, bool ownListing, uint64_t seed)
    {
        std::string const item = "[" + offer.item.name + "]";
        std::string s;
        if (offer.priceCopper >= 10000)
        {
            static char const* const own[] = { "selling {item} on ah {price}", "{item} up on ah for {price}",
                "put {item} on ah for {price}, check it out" };
            static char const* const other[] = { "{item} is on ah for {price} btw", "someone has {item} on ah for {price}",
                "{item} on ah {price}, kinda cheap", "anyone need {item}? its on ah for {price}" };
            s = ownListing ? PickOf(own, seed) : PickOf(other, seed);
            s = ReplaceAll(s, "{price}", FormatDirectorPrice(offer.priceCopper));
        }
        else
        {
            static char const* const forms[] = { "{item} is on ah if anyone needs it", "someone put {item} on ah",
                "{item} on ah btw" };
            s = PickOf(forms, seed);
        }
        return ReplaceAll(s, "{item}", item);
    }

    std::string RenderDirectorOfferPost(DirectorOffer const& offer, uint64_t seed)
    {
        std::string const item = "[" + offer.item.name + "]";
        std::string s;
        if (offer.priceCopper >= 10000)
        {
            static char const* const forms[] = { "WTS {item} {price}", "WTS {item} {price} pst", "wts {item} b/o {price}",
                "selling {item} {price}, pst", "WTS {item} {price}, cod ok" };
            s = ReplaceAll(forms[offer.style % 5], "{price}", FormatDirectorPrice(offer.priceCopper));
        }
        else
        {
            static char const* const forms[] = { "WTS {item} pst", "WTS {item}, taking offers", "wts {item} pst offers",
                "anyone need {item}? pst", "WTS {item} pst with offers" };
            s = forms[offer.style % 5];
        }
        if (offer.posts > 0 && Mix(seed) % 4 == 0)
            s += offer.posts == 1 ? " again" : " still";
        return ReplaceAll(s, "{item}", item);
    }

    std::string RenderDirectorDing(uint32_t level, uint64_t seed)
    {
        std::string const l = std::to_string(level);
        if (level == 60)
        {
            static char const* const forms[] = { "DING 60!!!", "ding 60", "finally 60", "60!!", "ding 60 finally" };
            return PickOf(forms, seed);
        }
        static char const* const forms[] = { "ding", "ding {l}", "DING {l}!", "{l} finally", "ding {l} :)", "ding!", "{l} yay" };
        return ReplaceAll(PickOf(forms, seed), "{l}", l);
    }

    std::string RenderDirectorGrats(std::string const& dinger, uint64_t seed)
    {
        static char const* const forms[] = { "gz", "grats", "gratz", "gz!", "gz {name}", "grats {name}", "gj" };
        return ReplaceAll(PickOf(forms, seed), "{name}", Lower(dinger));
    }

    std::string RenderDirectorGuildAd(std::string const& guild, uint32_t speakerLevel, uint64_t seed)
    {
        std::string s;
        if (speakerLevel >= 60)
        {
            static char const* const forms[] = { "<{g}> recruiting for MC and Ony, need {cls}, /w for info",
                "<{g}> LF more raiders, {cls} especially, /w me", "{g} is recruiting 60s for raids, /w for inv",
                "<{g}> raiding guild LF {cls}, chill people, /w" };
            static char const* const classes[] = { "healers", "priests", "warriors", "druids", "mages", "rogues", "tanks" };
            s = ReplaceAll(PickOf(forms, seed), "{cls}", PickOf(classes, seed ^ 3));
        }
        else
        {
            static char const* const forms[] = { "<{g}> recruiting all classes and levels, /w for invite",
                "<{g}> is recruiting! chill leveling guild, /w me for inv", "{g} lf more members, we run dungeons a lot, /w",
                "<{g}> recruiting, casual guild, all welcome, /w for inv", "anyone want a guild? <{g}> is recruiting, /w me" };
            s = PickOf(forms, seed);
        }
        return ReplaceAll(s, "{g}", guild);
    }

    std::string RenderDirectorQuestQuestion(std::string const& target, std::string const& quest, uint64_t seed)
    {
        static char const* const forms[] = { "anyone know where {t} is?", "where do i find {t} for {q}?", "where is {t}??",
            "anyone know where to find {t}", "where is {t} for {q}", "{q}, where is {t}?" };
        return ReplaceAll(ReplaceAll(PickOf(forms, seed), "{t}", target), "{q}", quest);
    }

    std::string RenderDirectorQuestAnswer(std::string const& zone, uint64_t seed)
    {
        static char const* const forms[] = { "{z}", "its in {z}", "{z} i think", "check {z}", "{z}, kinda hidden" };
        return ReplaceAll(PickOf(forms, seed), "{z}", zone);
    }

    std::string VaryDirectorPriceCheck(std::string const& text, uint64_t askerGuid)
    {
        std::string const low = Lower(Trim(text));
        size_t const open = text.find('[');
        size_t const close = text.find(']', open == std::string::npos ? 0 : open);
        if (low.rfind("pc ", 0) != 0 || open == std::string::npos || close == std::string::npos)
            return text;
        std::string const item = text.substr(open, close - open + 1);
        static char const* const forms[] = { "pc {item}?", "how much is {item} worth?", "what does {item} go for?",
            "price check {item}", "{item} worth anything?", "how much for {item}?", "what do {item} sell for these days?",
            "pc {item}" };
        return ReplaceAll(PickOf(forms, askerGuid ^ 0x9C9CULL), "{item}", item);
    }

    std::string RenderDirectorPriceAnswer(uint32_t copper, uint64_t seed)
    {
        static char const* const forms[] = { "{p}", "like {p} on ah", "ah has it for {p}", "{p} ish", "around {p}" };
        return ReplaceAll(PickOf(forms, seed), "{p}", FormatDirectorPrice(copper));
    }

    bool ParseDirectorResponse(std::string const& raw, std::vector<DirectorLine>& out)
    {
        out.clear();
        size_t const b = raw.find('{');
        size_t const e = raw.rfind('}');
        if (b == std::string::npos || e == std::string::npos || e <= b)
            return false;
        try
        {
            Json const root = Json::parse(raw.substr(b, e - b + 1));
            if (!root.is_object() || !root.count("messages") || !root["messages"].is_array())
                return false;
            for (Json const& m : root["messages"])
            {
                if (!m.is_object() || !m.count("speaker") || !m.count("text") || !m["speaker"].is_string() || !m["text"].is_string())
                    continue;
                DirectorLine line;
                line.speaker = Trim(m["speaker"].get<std::string>());
                line.text = m["text"].get<std::string>();
                if (m.count("delay_s") && m["delay_s"].is_number())
                    line.delaySeconds = static_cast<uint32_t>(std::max(0.0, std::min(59.0, m["delay_s"].get<double>())));
                out.push_back(std::move(line));
            }
            return true;
        }
        catch (std::exception const&)
        {
            return false;
        }
    }
}
