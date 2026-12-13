/*
 * Lore companions: lore characters as party companions (Lady Jaina Proudmoore, High Inquisitor Sally Whitemane, and whoever
 * else is added to the world table `lore_companion`).
 *
 * A port of the WotLK realm's mod-lorecompanions to the bot module (src/modules/PlayerbotV2). Each companion is a real
 * character that the bot module's factory creates on its bot pool account, the first time someone summons her. A summon binds
 * her to the summoner as one of the bot module's own companions (OwnerRegistry), so the module does the rest the way it does for
 * `.bot call`: it logs her in, sets her up, brings her over and puts her in the party, and from then on she follows, fights,
 * heals and loots like any companion of that player. Nothing but a summon logs her in: an owned bot is never a world bot.
 *
 * What this adds to an ordinary companion:
 *
 *   model  - her native display is the lore creature's (Jaina 2970, Whitemane 2043), so anything that restores a player's
 *            appearance (a polymorph ending, a flight) restores the lore model. Set again whenever it differs.
 *   level  - always her summoner's level, up and down. The bot module only ever raises a companion, at its setup. XP gain is
 *            switched off: the summoner's level is the only thing that moves hers.
 *   voice  - her lines come from lore_companion_text, written for her, picked by trigger and filtered by place, foe, creature
 *            type, the side she fights for and which other companions are present. A line may open a conversation with the
 *            others (LoreCompanionsConversation.h). The bot module's own chatter is kept out of her mouth (SetSilentBot).
 *
 * Threading: script hooks only push events onto a locked queue. Everything that touches a companion or the bot module happens
 * in WorldScript::OnUpdate, on the world thread.
 */

#include "CharacterCache.h"
#include "Chat.h"
#include "ChatCommand.h"
#include "ChatPackets.h"
#include "Config.h"
#include "Creature.h"
#include "DB2Stores.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "QuestDef.h"
#include "RBAC.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringFormat.h"
#include "World.h"
#include "WorldSession.h"

#include "LoreCompanionsConversation.h"

#include "Services.h"
#include "Bot/BotPersonality.h"
#include "Bot/BotTypes.h"
#include "Fleet/BotCharacterFactory.h"
#include "Fleet/BotIdentityRegistry.h"
#include "Fleet/BotPopulationManager.h"
#include "Fleet/BotSetupPipeline.h"
#include "Fleet/OwnerRegistry.h"
#include "Session/BotSessionMgr.h"

#include <algorithm>
#include <array>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace Trinity::ChatCommands;

namespace
{
    constexpr char const* T_SUMMON         = "summon";
    constexpr char const* T_DISMISS        = "dismiss";
    constexpr char const* T_ZONE_ENTER     = "zone_enter";
    constexpr char const* T_QUEST_ACCEPT   = "quest_accept";
    constexpr char const* T_QUEST_COMPLETE = "quest_complete";
    constexpr char const* T_COMBAT_START   = "combat_start";
    constexpr char const* T_KILL           = "kill";
    constexpr char const* T_DEATH          = "death";
    constexpr char const* T_REVIVED        = "revived";
    constexpr char const* T_ALLY_DOWN      = "ally_down";
    constexpr char const* T_GROW_STRONGER  = "grow_stronger";
    constexpr char const* T_IDLE           = "idle";

    enum Channel : uint8 { CHANNEL_SAY = 0, CHANNEL_EMOTE = 1, CHANNEL_PARTY = 2, CHANNEL_YELL = 3 };
    enum RankFilter : int8 { RANK_ANY = -1, RANK_NORMAL = 0, RANK_NOTABLE = 1 };

    struct Config
    {
        bool   Enable              = true;
        uint32 MaxPerPlayer        = 4;
        uint32 JoinTimeoutSeconds  = 90;
        uint32 JoinGraceSeconds    = 20;
        uint32 CooldownSeconds     = 45;
        uint32 GroupGapSeconds     = 12;
        uint32 IdleMinSeconds      = 240;
        uint32 IdleMaxSeconds      = 480;
        uint32 ReplyDelayMs        = 3500;
        uint32 ReplyDelayPerCharMs = 20;

        uint32 ChanceZoneEnter     = 60;
        uint32 ChanceQuestAccept   = 30;
        uint32 ChanceQuestComplete = 45;
        uint32 ChanceCombat        = 10;
        uint32 ChanceCombatNotable = 60;
        uint32 ChanceKill          = 6;
        uint32 ChanceKillNotable   = 60;
        uint32 ChanceDeath         = 100;
        uint32 ChanceRevived       = 80;
        uint32 ChanceAllyDown      = 80;
        uint32 ChanceIdle          = 100;
    } cfg;

    struct CompanionDef
    {
        std::string id;         // "jaina": what commands and line files use
        std::string name;       // the character name
        std::string surname;
        std::string title;      // "Lady Jaina Proudmoore", for messages
        uint8 race = 0;
        uint8 cls = 0;
        uint8 gender = 0;
        uint32 displayId = 0;
        float scale = 1.0f;
        Playerbot::Role role = Playerbot::Role::Dps;
        uint32 spec = 0;        // a Classic spec id (retail numbering: 64 Frost, 257 Holy)
        std::array<int32, 3> weapons = { };   // drawn in her main hand, off hand and ranged slot (0 none)
        std::array<int32, EQUIPMENT_SLOT_END> outfit = { };   // her lore creature's outfit item per armour slot (0 none)
        std::vector<UF::ChrCustomizationChoice> choices;     // her lore creature's face, hair and skin
        bool hasLook = false;                                // lore_companion_look has rows for her (a look built by hand when she has no lore display)
        ObjectGuid guid;        // empty until she is first summoned

        // For messages: the companion's own pronouns (gender 0 male, 1 female)
        char const* His() const { return gender == 0 ? "his" : "her"; }
    };

    struct Line
    {
        uint32 id = 0;
        std::string text;
        std::vector<uint32> places;         // zone or area ids
        std::vector<uint32> creatureTypes;
        std::vector<std::string> foes;      // lowercased creature names
        int8 rank = RANK_ANY;
        int8 side = -1;                     // TeamId the companion fights for
        std::string with;                   // another companion who must be present
        std::vector<LoreCompanions::Reply> replies;
        uint8 channel = CHANNEL_SAY;
        uint32 weight = 1;
    };

    struct Context
    {
        uint32 zoneId = 0;
        uint32 areaId = 0;
        bool areaOnly = false;              // an area change inside a zone: only lines naming that area
        std::string target;
        std::string targetLower;
        uint32 creatureType = 0;
        int8 rank = RANK_ANY;
        std::string quest;
        std::string other;
    };

    enum class Stage { Joining, Ready, Leaving };

    struct Active
    {
        size_t def = 0;
        ObjectGuid master;
        Stage stage = Stage::Joining;
        bool greet = false;         // a fresh summon: speak a summon line on joining
        time_t since = 0;
        time_t nextLine = 0;
        time_t idleAt = 0;
        time_t leaveAt = 0;
        time_t outOfPartySince = 0;
        uint32 zoneId = 0;
        uint32 areaId = 0;
        bool alive = true;
        bool masterAlive = true;
        std::deque<uint32> recent;
    };

    enum class EventType { Combat, Kill, QuestStatus };

    struct Event
    {
        EventType type;
        ObjectGuid subject;
        Context context;
        uint32 questId = 0;
    };

    struct PendingReply
    {
        uint32 conversation = 0;
        ObjectGuid speaker;
        std::string text;
        uint8 channel = CHANNEL_SAY;
        uint32 dueMs = 0;
    };

    std::vector<CompanionDef> defs;
    std::unordered_map<std::string, std::vector<Line>> lines;   // "companion/trigger" -> lines

    // World thread only.
    std::unordered_map<ObjectGuid, Active> active;
    std::unordered_map<ObjectGuid, time_t> groupLastLine;       // keyed by master
    std::unordered_map<ObjectGuid, std::unordered_set<uint32>> questsSeen;   // master -> quests already announced
    std::vector<PendingReply> pendingReplies;
    uint32 nextConversation = 1;
    uint32 tickTimer = 0;

    // Read by the hooks (any thread): companions and their masters, refreshed every tick.
    std::mutex eventLock;
    std::unordered_set<ObjectGuid> watched;
    std::vector<Event> events;

    std::string Lower(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
        return text;
    }

    std::vector<std::string> Split(std::string const& text, char separator)
    {
        std::vector<std::string> out;
        size_t start = 0;
        while (start <= text.size())
        {
            size_t end = text.find(separator, start);
            if (end == std::string::npos)
                end = text.size();
            std::string token = text.substr(start, end - start);
            token.erase(0, token.find_first_not_of(" \t"));
            token.erase(token.find_last_not_of(" \t") + 1);
            if (!token.empty())
                out.push_back(token);
            start = end + 1;
        }
        return out;
    }

    std::vector<uint32> SplitIds(std::string const& text)
    {
        std::vector<uint32> out;
        for (std::string const& token : Split(text, ','))
            out.push_back(uint32(std::strtoul(token.c_str(), nullptr, 10)));
        return out;
    }

    uint32 Opt(char const* name, uint32 def) { return uint32(sConfigMgr->GetIntDefault(name, int32(def))); }

    void LoadConfig()
    {
        cfg.Enable              = sConfigMgr->GetBoolDefault("LoreCompanions.Enable", true);
        cfg.MaxPerPlayer        = Opt("LoreCompanions.MaxPerPlayer", 4);
        cfg.JoinTimeoutSeconds  = Opt("LoreCompanions.JoinTimeoutSeconds", 90);
        cfg.JoinGraceSeconds    = Opt("LoreCompanions.JoinGraceSeconds", 20);
        cfg.CooldownSeconds     = Opt("LoreCompanions.CooldownSeconds", 45);
        cfg.GroupGapSeconds     = Opt("LoreCompanions.GroupGapSeconds", 12);
        cfg.IdleMinSeconds      = Opt("LoreCompanions.IdleMinSeconds", 240);
        cfg.IdleMaxSeconds      = std::max(cfg.IdleMinSeconds, Opt("LoreCompanions.IdleMaxSeconds", 480));
        cfg.ReplyDelayMs        = Opt("LoreCompanions.ReplyDelayMs", 3500);
        cfg.ReplyDelayPerCharMs = Opt("LoreCompanions.ReplyDelayPerCharMs", 20);
        cfg.ChanceZoneEnter     = Opt("LoreCompanions.Chance.ZoneEnter", 60);
        cfg.ChanceQuestAccept   = Opt("LoreCompanions.Chance.QuestAccept", 30);
        cfg.ChanceQuestComplete = Opt("LoreCompanions.Chance.QuestComplete", 45);
        cfg.ChanceCombat        = Opt("LoreCompanions.Chance.Combat", 10);
        cfg.ChanceCombatNotable = Opt("LoreCompanions.Chance.CombatNotable", 60);
        cfg.ChanceKill          = Opt("LoreCompanions.Chance.Kill", 6);
        cfg.ChanceKillNotable   = Opt("LoreCompanions.Chance.KillNotable", 60);
        cfg.ChanceDeath         = Opt("LoreCompanions.Chance.Death", 100);
        cfg.ChanceRevived       = Opt("LoreCompanions.Chance.Revived", 80);
        cfg.ChanceAllyDown      = Opt("LoreCompanions.Chance.AllyDown", 80);
        cfg.ChanceIdle          = Opt("LoreCompanions.Chance.Idle", 100);
    }

    // ---------------------------------------------------------------------
    // Data
    // ---------------------------------------------------------------------

    void LoadDefs()
    {
        defs.clear();
        QueryResult result = WorldDatabase.Query(
            "SELECT Id, Name, Surname, Title, Race, Class, Gender, DisplayId, Scale, Role, Spec, MainHand, OffHand, Ranged "
            "FROM lore_companion WHERE Enabled = 1 ORDER BY SortOrder, Id");
        if (!result)
        {
            TC_LOG_ERROR("server.loading", "Lore companions: lore_companion is empty or missing");
            return;
        }
        do
        {
            Field* fields = result->Fetch();
            CompanionDef def;
            def.id        = Lower(fields[0].GetString());
            def.name      = fields[1].GetString();
            def.surname   = fields[2].GetString();
            def.title     = fields[3].GetString();
            def.race      = fields[4].GetUInt8();
            def.cls       = fields[5].GetUInt8();
            def.gender    = fields[6].GetUInt8();
            def.displayId = fields[7].GetUInt32();
            def.scale     = fields[8].GetFloat();
            std::string const role = Lower(fields[9].GetString());
            def.role      = role == "tank" ? Playerbot::Role::Tank : role == "healer" ? Playerbot::Role::Healer : Playerbot::Role::Dps;
            def.spec      = fields[10].GetUInt32();
            for (uint8 i = 0; i < 3; ++i)
                def.weapons[i] = int32(fields[11 + i].GetUInt32());
            defs.push_back(std::move(def));
        } while (result->NextRow());

        // Her look (world lore_companion_look, tools/lore_companion_looks.py): the lore creature's customization choices and
        // the outfit items (hotfixes, 098) drawn in her armour slots.
        if (QueryResult looks = WorldDatabase.Query("SELECT Companion, Kind, Slot, Value FROM lore_companion_look ORDER BY Companion, Kind, Slot"))
        {
            do
            {
                Field* fields = looks->Fetch();
                std::string const id = Lower(fields[0].GetString());
                auto def = std::ranges::find(defs, id, &CompanionDef::id);
                if (def == defs.end())
                    continue;
                std::string const kind = fields[1].GetString();
                uint32 const slot = fields[2].GetUInt32();
                uint32 const value = fields[3].GetUInt32();
                if (kind == "slot" && slot < EQUIPMENT_SLOT_END)
                {
                    def->outfit[slot] = int32(value);
                    def->hasLook = true;
                }
                else if (kind == "option")
                {
                    UF::ChrCustomizationChoice choice;
                    choice.ChrCustomizationOptionID = slot;
                    choice.ChrCustomizationChoiceID = value;
                    def->choices.push_back(choice);
                    def->hasLook = true;
                }
            } while (looks->NextRow());
        }

        // Her character, once she has one. A character deleted since is forgotten, and made again at the next summon.
        if (QueryResult chars = CharacterDatabase.Query("SELECT Id, Guid FROM lore_companion_character"))
        {
            do
            {
                Field* fields = chars->Fetch();
                std::string const id = Lower(fields[0].GetString());
                ObjectGuid const guid = ObjectGuid::Create<HighGuid::Player>(fields[1].GetUInt64());
                auto def = std::find_if(defs.begin(), defs.end(), [&id](CompanionDef const& d) { return d.id == id; });
                if (def == defs.end())
                    continue;
                if (!sCharacterCache->GetCharacterCacheByGuid(guid))
                {
                    TC_LOG_WARN("server.loading", "Lore companions: {}'s character {} is gone; she is made again at her next summon", id, guid.ToString());
                    continue;
                }
                def->guid = guid;
                Playerbot::SetSilentBot(guid.GetCounter(), true);
                sObjectMgr->SetReservedNameAllowed(guid.GetCounter());
            } while (chars->NextRow());
        }
    }

    uint32 LoadLines()
    {
        lines.clear();
        std::unordered_map<uint32, std::vector<LoreCompanions::Reply>> repliesByLine;
        if (QueryResult replies = WorldDatabase.Query("SELECT TextId, Speaker, Text FROM lore_companion_reply ORDER BY TextId, Seq"))
        {
            do
            {
                Field* fields = replies->Fetch();
                repliesByLine[fields[0].GetUInt32()].push_back({ Lower(fields[1].GetString()), fields[2].GetString() });
            } while (replies->NextRow());
        }

        QueryResult result = WorldDatabase.Query(
            "SELECT Id, Companion, `Trigger`, Text, Places, CreatureTypes, Foes, `Rank`, Side, `With`, Channel, Weight "
            "FROM lore_companion_text");
        if (!result)
        {
            TC_LOG_ERROR("server.loading", "Lore companions: lore_companion_text is empty or missing");
            return 0;
        }
        uint32 count = 0;
        do
        {
            Field* fields = result->Fetch();
            Line line;
            line.id            = fields[0].GetUInt32();
            std::string const key = Lower(fields[1].GetString()) + "/" + Lower(fields[2].GetString());
            line.text          = fields[3].GetString();
            line.places        = SplitIds(fields[4].GetString());
            line.creatureTypes = SplitIds(fields[5].GetString());
            for (std::string const& foe : Split(fields[6].GetString(), '|'))
                line.foes.push_back(Lower(foe));
            line.rank          = fields[7].GetInt8();
            line.side          = fields[8].GetInt8();
            line.with          = Lower(fields[9].GetString());
            line.channel       = fields[10].GetUInt8();
            line.weight        = std::max<uint32>(1, fields[11].GetUInt32());
            if (auto replies = repliesByLine.find(line.id); replies != repliesByLine.end())
                line.replies = std::move(replies->second);
            lines[key].push_back(std::move(line));
            ++count;
        } while (result->NextRow());
        return count;
    }

    CompanionDef* FindDef(std::string const& key)
    {
        std::string const wanted = Lower(key);
        for (CompanionDef& def : defs)
            if (def.id == wanted || Lower(def.name) == wanted || (!def.surname.empty() && (Lower(def.surname) == wanted
                || Lower(def.name + " " + def.surname) == wanted)))
                return &def;
        return nullptr;
    }

    CompanionDef* DefOf(ObjectGuid guid)
    {
        for (CompanionDef& def : defs)
            if (!def.guid.IsEmpty() && def.guid == guid)
                return &def;
        return nullptr;
    }

    size_t IndexOf(CompanionDef const* def) { return size_t(def - defs.data()); }

    std::string NameOf(ObjectGuid guid)
    {
        std::string name;
        return sCharacterCache->GetCharacterNameByGuid(guid, name) ? name : std::string("someone");
    }

    // ---------------------------------------------------------------------
    // Model and level
    // ---------------------------------------------------------------------

    // What she is drawn wearing. The client draws a player from her customizations and her visible item slots, never from a
    // creature model's own outfit, so her armour slots draw the lore creature's outfit pieces (look-only hotfix items, 098)
    // and her hands the lore creature's weapons; a slot the creature has nothing in is drawn empty. The picture only: the items she fights with stay. Anything that redraws
    // a slot (equipping, a regear) puts the real item back, until the next second's check here.
    void ApplyLook(Player* bot, CompanionDef const& def)
    {
        for (uint8 slot = EQUIPMENT_SLOT_START; slot < EQUIPMENT_SLOT_END; ++slot)
        {
            int32 wanted = def.outfit[slot];
            if (slot == EQUIPMENT_SLOT_MAINHAND)
                wanted = def.weapons[0];
            else if (slot == EQUIPMENT_SLOT_OFFHAND)
                wanted = def.weapons[1];
            else if (slot == EQUIPMENT_SLOT_RANGED)
                wanted = def.weapons[2];
            UF::VisibleItem const& shown = bot->m_playerData->VisibleItems[slot];
            if (shown.ItemID != wanted || shown.HasTransmog || shown.ItemVisual || shown.ItemAppearanceModID)
                bot->SetVisibleItemSlotOverride(slot, wanted);
        }
    }

    // Her face, hair and skin: the lore creature's choices over her own (kept for any option the creature has none for).
    // Saved with her character, so this changes something only the first time.
    void ApplyCustomizations(Player* bot, CompanionDef const& def)
    {
        if (def.choices.empty())
            return;
        std::vector<UF::ChrCustomizationChoice> wanted(def.choices);
        for (UF::ChrCustomizationChoice const& own : bot->m_playerData->Customizations)
            if (std::ranges::none_of(def.choices, [&own](UF::ChrCustomizationChoice const& c) { return c.ChrCustomizationOptionID == own.ChrCustomizationOptionID; }))
                wanted.push_back(own);
        std::ranges::sort(wanted, std::ranges::less(), &UF::ChrCustomizationChoice::ChrCustomizationOptionID);

        auto const& current = bot->m_playerData->Customizations;
        bool same = current.size() == wanted.size();
        for (uint32 i = 0; same && i < wanted.size(); ++i)
            same = current[i].ChrCustomizationOptionID == wanted[i].ChrCustomizationOptionID
                && current[i].ChrCustomizationChoiceID == wanted[i].ChrCustomizationChoiceID;
        if (!same)
            bot->SetCustomizations(Trinity::Containers::MakeIteratorPair(wanted.begin(), wanted.end()));
    }

    // Her own look is the lore model: native, so anything that restores a player's look (a polymorph or a flight ending) puts
    // it back. A shapeshift or a transform aura holds the current display while it lasts; otherwise the current display is
    // put back too whenever it is not hers (checked every second, so nothing that sets it straight back to the race model wins).
    void ApplyModel(Player* bot, CompanionDef const& def)
    {
        if (def.displayId)
        {
            bool const held = bot->GetShapeshiftForm() != FORM_NONE || bot->HasAuraType(SPELL_AURA_TRANSFORM);
            if (bot->GetNativeDisplayId() != def.displayId)
            {
                uint32 const current = bot->GetDisplayId();
                bot->SetDisplayId(def.displayId, true);
                if (held)
                    bot->SetDisplayId(current);
            }
            else if (!held && bot->GetDisplayId() != def.displayId)
                bot->SetDisplayId(def.displayId);
        }
        if (def.displayId || def.hasLook)
        {
            ApplyCustomizations(bot, def);
            ApplyLook(bot, def);
        }
        if (def.scale > 0.f && std::abs(bot->GetObjectScale() - def.scale) > 0.001f)
            bot->SetObjectScale(def.scale);
        if (!bot->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN))
            bot->SetPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);
    }

    // Down: her class's spells above the level go first (a lower rank comes back in their place), and her talents. Up: the
    // level, and the bot module's level kit (trainer, class quest, weapon and riding spells). Either way the bot module's own
    // level hook (Module::OnLevelUp) and talent rule then fill her in, and her gear is picked again for the level.
    void SetLevel(Player* bot, uint8 level)
    {
        uint8 const old = bot->GetLevel();
        if (level == old)
            return;
        if (level < old)
        {
            uint32 family = 0;
            if (ChrClassesEntry const* cls = sChrClassesStore.LookupEntry(bot->GetClass()))
                family = cls->SpellClassSet;
            std::vector<uint32> above;
            for (auto const& [spellId, spell] : bot->GetSpellMap())
            {
                if (spell.state == PLAYERSPELL_REMOVED || spell.disabled)
                    continue;
                SpellInfo const* info = sSpellMgr->GetSpellInfo(spellId, DIFFICULTY_NONE);
                if (info && family && info->SpellFamilyName == family && info->SpellLevel > level)
                    above.push_back(spellId);
            }
            for (uint32 spellId : above)
                bot->RemoveSpell(spellId, false, true);
            bot->ResetTalents(true);
            bot->GiveLevel(level);
        }
        else
        {
            bot->GiveLevel(level);
            Playerbot::V2::Fleet::BotSetupPipeline::LearnLevelKit(bot);
        }
        bot->InitTalentForLevel();
        bot->SetXP(0);
        Playerbot::Services::Population().RegearNow(bot);
        TC_LOG_INFO("scripts", "Lore companions: {} from level {} to {}", bot->GetName(), uint32(old), uint32(level));
    }

    // ---------------------------------------------------------------------
    // Speech
    // ---------------------------------------------------------------------

    uint32 ChanceFor(std::string const& trigger, int8 rank)
    {
        bool const notable = rank == RANK_NOTABLE;
        if (trigger == T_ZONE_ENTER)     return cfg.ChanceZoneEnter;
        if (trigger == T_QUEST_ACCEPT)   return cfg.ChanceQuestAccept;
        if (trigger == T_QUEST_COMPLETE) return cfg.ChanceQuestComplete;
        if (trigger == T_COMBAT_START)   return notable ? cfg.ChanceCombatNotable : cfg.ChanceCombat;
        if (trigger == T_KILL)           return notable ? cfg.ChanceKillNotable : cfg.ChanceKill;
        if (trigger == T_DEATH)          return cfg.ChanceDeath;
        if (trigger == T_REVIVED)        return cfg.ChanceRevived;
        if (trigger == T_ALLY_DOWN)      return cfg.ChanceAllyDown;
        if (trigger == T_IDLE)           return cfg.ChanceIdle;
        return 100;
    }

    bool Contains(std::vector<uint32> const& list, uint32 value)
    {
        return std::find(list.begin(), list.end(), value) != list.end();
    }

    std::unordered_set<std::string> PresentCompanions(Player* bot)
    {
        std::unordered_set<std::string> present;
        Group* group = bot->GetGroup();
        if (!group)
            return present;
        for (auto const& [guid, state] : active)
            if (state.stage == Stage::Ready && group->IsMember(guid))
                present.insert(defs[state.def].id);
        return present;
    }

    Line const* PickLine(Active const& state, Player* bot, std::string const& trigger, Context const& context)
    {
        auto const found = lines.find(defs[state.def].id + "/" + trigger);
        if (found == lines.end())
            return nullptr;

        std::unordered_set<std::string> const present = PresentCompanions(bot);
        int8 const side = bot->GetTeamId() == TEAM_HORDE ? 1 : 0;

        std::vector<std::pair<Line const*, uint32>> candidates;
        uint32 total = 0;
        bool anyFresh = false;
        for (Line const& line : found->second)
        {
            uint32 score = line.weight;
            if (!line.places.empty())
            {
                bool const here = context.areaOnly ? Contains(line.places, context.areaId)
                    : Contains(line.places, context.zoneId) || Contains(line.places, context.areaId);
                if (!here)
                    continue;
                score *= 6;
            }
            else if (context.areaOnly)
                continue;
            if (!line.foes.empty())
            {
                if (std::find(line.foes.begin(), line.foes.end(), context.targetLower) == line.foes.end())
                    continue;
                score *= 12;
            }
            if (!line.creatureTypes.empty())
            {
                if (!Contains(line.creatureTypes, context.creatureType))
                    continue;
                score *= 4;
            }
            if (line.rank != RANK_ANY && line.rank != context.rank)
                continue;
            if (line.side >= 0)
            {
                if (line.side != side)
                    continue;
                score *= 2;
            }
            if (!line.with.empty())
            {
                if (!present.count(line.with))
                    continue;
                score *= 4;
            }
            std::vector<std::string> const speakers = LoreCompanions::OtherSpeakers(defs[state.def].id, line.replies);
            if (std::any_of(speakers.begin(), speakers.end(), [&present](std::string const& id) { return !present.count(id); }))
                continue;
            if (line.with.empty() && !speakers.empty())
                score *= 4;

            bool const recent = std::find(state.recent.begin(), state.recent.end(), line.id) != state.recent.end();
            anyFresh |= !recent;
            candidates.emplace_back(&line, recent ? 0 : score);
            total += recent ? 0 : score;
        }
        if (candidates.empty())
            return nullptr;
        if (!anyFresh)
        {
            total = 0;
            for (auto& [line, score] : candidates)
            {
                score = line->weight;
                total += score;
            }
        }
        uint32 roll = urand(1, std::max<uint32>(total, 1));
        for (auto const& [line, score] : candidates)
        {
            if (roll <= score)
                return line;
            roll -= score;
        }
        return candidates.back().first;
    }

    std::string AreaName(uint32 id)
    {
        AreaTableEntry const* area = sAreaTableStore.LookupEntry(id);
        if (!area)
            return "";
        char const* name = area->AreaName[sWorld->GetDefaultDbcLocale()];
        return name && *name ? name : area->AreaName[LOCALE_enUS];
    }

    std::string Substitute(std::string text, Player* bot, Context const& context, Player* master)
    {
        auto replace = [&text](std::string const& token, std::string const& value)
        {
            for (size_t pos = text.find(token); pos != std::string::npos; pos = text.find(token, pos + value.size()))
                text.replace(pos, token.size(), value);
        };
        Player* leader = nullptr;
        if (Group* group = bot->GetGroup())
            leader = ObjectAccessor::FindConnectedPlayer(group->GetLeaderGUID());
        replace("%summoner", master ? master->GetName() : "friend");
        replace("%leader", leader ? leader->GetName() : (master ? master->GetName() : "friend"));
        replace("%target", context.target);
        replace("%quest", context.quest);
        replace("%other", context.other);
        replace("%zone", AreaName(context.zoneId));
        replace("%area", AreaName(context.areaId ? context.areaId : context.zoneId));
        replace("%name", bot->GetName());
        return text;
    }

    // Universal: these are people who mean to be understood, and their parties are often of both sides.
    void Emit(Player* bot, uint8 channel, std::string const& text)
    {
        switch (channel)
        {
            case CHANNEL_EMOTE:
                bot->TextEmote(text);
                break;
            case CHANNEL_YELL:
                bot->Yell(text, LANG_UNIVERSAL);
                break;
            case CHANNEL_PARTY:
                if (Group* group = bot->GetGroup())
                {
                    WorldPackets::Chat::Chat packet;
                    packet.Initialize(CHAT_MSG_PARTY, LANG_UNIVERSAL, bot, nullptr, text);
                    group->BroadcastPacket(packet.Write(), false);
                    break;
                }
                [[fallthrough]];
            case CHANNEL_SAY:
            default:
                bot->Say(text, LANG_UNIVERSAL);
                break;
        }
    }

    void Remember(Active& state, uint32 lineId)
    {
        state.recent.push_back(lineId);
        while (state.recent.size() > 8)
            state.recent.pop_front();
    }

    void Converse(Active const& opener, Player* bot, Line const& line, Context const& context, Player* master, time_t now)
    {
        std::string const openerId = defs[opener.def].id;
        std::unordered_map<std::string, std::pair<ObjectGuid, Player*>> speakers;
        speakers[openerId] = { bot->GetGUID(), bot };
        Group* group = bot->GetGroup();
        for (std::string const& id : LoreCompanions::OtherSpeakers(openerId, line.replies))
        {
            for (auto& [guid, other] : active)
            {
                if (defs[other.def].id != id || other.stage != Stage::Ready || !group || !group->IsMember(guid))
                    continue;
                if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
                    speakers[id] = { guid, player };
                break;
            }
            if (!speakers.count(id))
                return;
        }

        uint32 const nowMs = GameTime::GetGameTimeMS();
        std::vector<uint64_t> const due = LoreCompanions::ReplyTimes(line.text, line.replies, nowMs, cfg.ReplyDelayMs, cfg.ReplyDelayPerCharMs);
        uint32 const conversation = nextConversation++;
        for (size_t i = 0; i < line.replies.size(); ++i)
        {
            auto const& [guid, player] = speakers[line.replies[i].speaker];
            PendingReply reply;
            reply.conversation = conversation;
            reply.speaker = guid;
            reply.text = Substitute(line.replies[i].text, player, context, master);
            reply.channel = line.channel == CHANNEL_EMOTE ? CHANNEL_SAY : line.channel;
            reply.dueMs = uint32(due[i]);
            pendingReplies.push_back(std::move(reply));
        }
        for (auto const& [id, speaker] : speakers)
        {
            auto const it = active.find(speaker.first);
            if (it != active.end() && id != openerId)
                Remember(it->second, line.id);
        }
        groupLastLine[opener.master] = now + time_t((due.back() - nowMs) / IN_MILLISECONDS);
    }

    // `forced` skips the chance roll and both cooldowns: a summon, a goodbye or a test.
    bool Speak(ObjectGuid guid, std::string const& trigger, Context const& context, bool forced = false)
    {
        auto const it = active.find(guid);
        if (it == active.end())
            return false;
        Active& state = it->second;
        Player* bot = ObjectAccessor::FindConnectedPlayer(guid);
        if (!bot || !bot->IsInWorld())
            return false;

        time_t const now = GameTime::GetGameTime();
        if (!forced)
        {
            if (state.stage != Stage::Ready || now < state.nextLine)
                return false;
            auto const last = groupLastLine.find(state.master);
            if (last != groupLastLine.end() && now < last->second + time_t(cfg.GroupGapSeconds))
                return false;
            if (urand(0, 99) >= ChanceFor(trigger, context.rank))
                return false;
        }

        Line const* line = PickLine(state, bot, trigger, context);
        if (!line)
            return false;
        Player* master = ObjectAccessor::FindConnectedPlayer(state.master);
        Emit(bot, line->channel, Substitute(line->text, bot, context, master));
        state.nextLine = now + urand(cfg.CooldownSeconds / 2, cfg.CooldownSeconds + cfg.CooldownSeconds / 2);
        Remember(state, line->id);
        groupLastLine[state.master] = now;
        if (!line->replies.empty())
            Converse(state, bot, *line, context, master, now);
        return true;
    }

    // One of the master's companions who are ready, at random: for what happens to the master rather than to one of them.
    ObjectGuid AnyCompanionOf(ObjectGuid master)
    {
        std::vector<ObjectGuid> ready;
        for (auto const& [guid, state] : active)
            if (state.master == master && state.stage == Stage::Ready)
                ready.push_back(guid);
        return ready.empty() ? ObjectGuid::Empty : ready[urand(0, uint32(ready.size() - 1))];
    }

    void SetCreature(Context& context, Unit* unit)
    {
        if (!unit)
            return;
        context.target = unit->GetName();
        context.targetLower = Lower(context.target);
        if (Creature* creature = unit->ToCreature())
        {
            CreatureTemplate const* info = creature->GetCreatureTemplate();
            context.creatureType = info ? info->type : 0;
            context.rank = creature->IsElite() || creature->isWorldBoss() || creature->IsDungeonBoss()
                || (info && info->Classification != CreatureClassifications::Normal) ? RANK_NOTABLE : RANK_NORMAL;
        }
        else
            context.rank = RANK_NORMAL;
    }

    // ---------------------------------------------------------------------
    // Summoning and dismissal
    // ---------------------------------------------------------------------

    uint32 CountFor(ObjectGuid master)
    {
        uint32 count = 0;
        for (auto const& [guid, state] : active)
            if (state.master == master && state.stage != Stage::Leaving)
                ++count;
        return count;
    }

    // Makes her character the first time she is summoned, on the bot module's pool account, and remembers it.
    // A new character's row is written asynchronously: she is logged in from onCommitted, once the database has it (a login
    // racing the INSERT loads no row and silently fails). `created` tells the caller not to log her in itself.
    bool EnsureCharacter(CompanionDef& def, WorldSession* session, std::string& error, bool& created)
    {
        created = false;
        if (!def.guid.IsEmpty())
            return true;
        Playerbot::V2::BotCharacterFactory::CreateOptions options;
        options.nameFromPool = false;
        std::string const name = def.name;
        options.onCommitted = [name](bool committed)
        {
            ObjectGuid guid;
            for (CompanionDef const& d : defs)
                if (d.name == name)
                    guid = d.guid;
            if (!committed || guid.IsEmpty())
            {
                TC_LOG_ERROR("scripts", "Lore companions: {}'s new character was not stored", name);
                return;
            }
            if (!ObjectAccessor::FindConnectedPlayer(guid))
            {
                auto const login = Playerbot::Services::SessionMgr().LoginBot(guid);
                if (!login.ok)
                    TC_LOG_ERROR("scripts", "Lore companions: {} could not log in ({})", name, login.reason);
            }
        };
        options.allowReservedName = true;   // lore names (Tyrande) are on the client's reserved list
        auto const result = Playerbot::V2::BotCharacterFactory::Create(session, def.name, def.race, def.cls, def.gender, def.surname, options);
        if (!result.ok)
        {
            error = result.reason;
            TC_LOG_ERROR("scripts", "Lore companions: could not create {} ({})", def.name, result.reason);
            return false;
        }
        def.guid = result.guid;
        created = true;
        Playerbot::SetSilentBot(def.guid.GetCounter(), true);
        sObjectMgr->SetReservedNameAllowed(def.guid.GetCounter());
        CharacterDatabase.DirectExecute(Trinity::StringFormat(
            "REPLACE INTO lore_companion_character (Id, Guid) VALUES ('{}', {})", def.id, def.guid.GetCounter()).c_str());
        TC_LOG_INFO("scripts", "Lore companions: created {} ({})", def.name, def.guid.ToString());
        return true;
    }

    std::string Summon(Player* player, CompanionDef& def)
    {
        if (!Playerbot::Services::Initialized())
            return "The bots are not running on this realm.";
        if (player->InBattleground() || player->InArena())
            return "Not in a battleground.";

        // Where she really is, not what was last asked of her: in a party with its player online, or nowhere. A summon that
        // never arrived (or a state left behind) is forgotten here, so it can be tried again.
        if (!def.guid.IsEmpty())
        {
            Player* bot = ObjectAccessor::FindConnectedPlayer(def.guid);
            Group* group = bot ? bot->GetGroup() : nullptr;
            if (group && group == player->GetGroup())
                return def.title + " is already with you.";
            if (group)
                for (GroupReference const& ref : group->GetMembers())
                    if (Player* member = ref.GetSource(); member && member != bot && !member->GetSession()->IsBot() && member->IsInWorld())
                        return def.title + " is with " + member->GetName() + " now.";
            if (auto it = active.find(def.guid); it != active.end())
            {
                std::erase_if(pendingReplies, [&def](PendingReply const& reply) { return reply.speaker == def.guid; });
                active.erase(it);
            }
        }
        if (CountFor(player->GetGUID()) >= cfg.MaxPerPlayer)
            return Trinity::StringFormat("You have {} lore companions with you already.", cfg.MaxPerPlayer);
        if (Group* group = player->GetGroup(); group && group->IsFull())
            return "Your group is full.";

        std::string error;
        bool created = false;
        if (!EnsureCharacter(def, player->GetSession(), error, created))
            return def.title + " could not be made: " + error;

        Playerbot::BotId const id = def.guid.GetCounter();
        Playerbot::OwnerRegistry& owners = Playerbot::Services::Owners();
        owners.SetOwner(id, player->GetSession()->GetAccountId(), player->GetGUID().GetCounter());
        owners.SetDeclaredRole(id, def.role);
        if (def.spec)
            owners.SetStoredSpec(id, def.spec);
        Playerbot::Services::Population().QueueCompanionSetup(id, player->GetGUID().GetCounter(), uint8(def.role));
        if (!created && !ObjectAccessor::FindConnectedPlayer(def.guid))
        {
            auto const login = Playerbot::Services::SessionMgr().LoginBot(def.guid);
            if (!login.ok)
                return def.title + " could not come: " + login.reason;
        }

        Active& state = active[def.guid];
        state = Active{};
        state.def = IndexOf(&def);
        state.master = player->GetGUID();
        state.stage = Stage::Joining;
        state.greet = true;
        state.since = GameTime::GetGameTime();
        TC_LOG_INFO("scripts", "Lore companions: {} summons {}", player->GetName(), def.name);
        return "";
    }

    // A line, out of the party, logged out. Her owner stays the last summoner until someone else summons her.
    void Dismiss(ObjectGuid guid, bool sayGoodbye)
    {
        auto const it = active.find(guid);
        if (it == active.end() || it->second.stage == Stage::Leaving)
            return;
        if (sayGoodbye)
        {
            Player* bot = ObjectAccessor::FindConnectedPlayer(guid);
            Speak(guid, T_DISMISS, bot ? Context{ bot->GetZoneId(), bot->GetAreaId() } : Context{}, true);
        }
        it->second.stage = Stage::Leaving;
        it->second.leaveAt = GameTime::GetGameTime() + (sayGoodbye ? 3 : 0);
    }

    void LogOut(ObjectGuid guid)
    {
        if (Player* bot = ObjectAccessor::FindConnectedPlayer(guid))
            if (Group* group = bot->GetGroup())
                group->RemoveMember(guid);
        Playerbot::Services::SessionMgr().LogoutBot(guid);
        std::erase_if(pendingReplies, [guid](PendingReply const& reply) { return reply.speaker == guid; });
    }

    // ---------------------------------------------------------------------
    // The tick
    // ---------------------------------------------------------------------

    void SpeakZone(ObjectGuid guid, Active& state, Player* bot)
    {
        uint32 const zone = bot->GetZoneId();
        uint32 const area = bot->GetAreaId();
        if (zone == state.zoneId && area == state.areaId)
            return;
        bool const zoneChanged = zone != state.zoneId;
        bool const first = state.zoneId == 0;
        state.zoneId = zone;
        state.areaId = area;
        if (first || state.stage != Stage::Ready || bot->IsInCombat())
            return;
        Context context{ zone, area };
        context.areaOnly = !zoneChanged;
        Speak(guid, T_ZONE_ENTER, context);
    }

    void Maintain()
    {
        time_t const now = GameTime::GetGameTime();
        std::unordered_set<ObjectGuid> watch;

        for (CompanionDef& def : defs)
        {
            if (def.guid.IsEmpty())
                continue;
            Player* bot = ObjectAccessor::FindConnectedPlayer(def.guid);
            auto it = active.find(def.guid);
            if (!bot || !bot->IsInWorld())
            {
                if (it != active.end() && !(it->second.stage == Stage::Joining && now < it->second.since + time_t(cfg.JoinTimeoutSeconds)))
                {
                    std::erase_if(pendingReplies, [&def](PendingReply const& reply) { return reply.speaker == def.guid; });
                    active.erase(it);
                }
                continue;
            }

            ApplyModel(bot, def);

            ObjectGuid const master = ObjectGuid::Create<HighGuid::Player>(Playerbot::Services::Owners().GetOwner(def.guid.GetCounter()).player_guid);
            if (it == active.end())
            {
                // Logged in by the bot module (her summoner logged back in, with her still in the party).
                Active state;
                state.def = IndexOf(&def);
                state.master = master;
                state.since = now;
                it = active.emplace(def.guid, std::move(state)).first;
            }
            Active& state = it->second;
            state.master = master;
            watch.insert(def.guid);
            watch.insert(master);

            Player* masterPlayer = ObjectAccessor::FindConnectedPlayer(master);
            Group* group = bot->GetGroup();
            bool const inParty = masterPlayer && group && group == masterPlayer->GetGroup();

            switch (state.stage)
            {
                case Stage::Joining:
                    if (inParty)
                    {
                        state.stage = Stage::Ready;
                        state.alive = bot->IsAlive();
                        state.masterAlive = masterPlayer->IsAlive();
                        state.zoneId = bot->GetZoneId();
                        state.areaId = bot->GetAreaId();
                        state.idleAt = now + urand(cfg.IdleMinSeconds, cfg.IdleMaxSeconds);
                        if (bot->GetLevel() != masterPlayer->GetLevel() && !bot->IsInCombat())
                            SetLevel(bot, masterPlayer->GetLevel());
                        if (state.greet)
                            Speak(def.guid, T_SUMMON, Context{ state.zoneId, state.areaId }, true);
                        state.greet = false;
                    }
                    else if (now >= state.since + time_t(cfg.JoinTimeoutSeconds))
                    {
                        if (state.greet && masterPlayer)
                            ChatHandler(masterPlayer->GetSession()).SendSysMessage(def.title + " could not join your party.");
                        state.greet = false;
                        state.since = now;   // keeps waiting quietly: the bot module may still bring her over
                    }
                    break;
                case Stage::Ready:
                {
                    if (!masterPlayer)
                        break;      // her summoner logged out; the bot module keeps her in the party for the relog
                    if (!inParty)
                    {
                        if (!state.outOfPartySince)
                            state.outOfPartySince = now;
                        else if (now >= state.outOfPartySince + time_t(cfg.JoinGraceSeconds))
                        {
                            TC_LOG_INFO("scripts", "Lore companions: {} is no longer in {}'s party, sent home", def.name, masterPlayer->GetName());
                            Dismiss(def.guid, false);
                        }
                        break;
                    }
                    state.outOfPartySince = 0;

                    if (bot->GetLevel() != masterPlayer->GetLevel() && !bot->IsInCombat() && bot->IsAlive())
                    {
                        bool const up = masterPlayer->GetLevel() > bot->GetLevel();
                        SetLevel(bot, masterPlayer->GetLevel());
                        if (up)
                            Speak(def.guid, T_GROW_STRONGER, Context{ bot->GetZoneId(), bot->GetAreaId() }, true);
                    }

                    SpeakZone(def.guid, state, bot);

                    bool const alive = bot->IsAlive();
                    if (alive != state.alive)
                    {
                        state.alive = alive;
                        Speak(def.guid, alive ? T_REVIVED : T_DEATH, Context{ bot->GetZoneId(), bot->GetAreaId() }, false);
                    }
                    bool const masterAlive = masterPlayer->IsAlive();
                    if (masterAlive != state.masterAlive)
                    {
                        state.masterAlive = masterAlive;
                        if (!masterAlive && alive)
                        {
                            Context context{ bot->GetZoneId(), bot->GetAreaId() };
                            context.other = masterPlayer->GetName();
                            Speak(def.guid, T_ALLY_DOWN, context);
                        }
                    }

                    if (now >= state.idleAt)
                    {
                        state.idleAt = now + urand(cfg.IdleMinSeconds, cfg.IdleMaxSeconds);
                        if (alive && !bot->IsInCombat() && !masterPlayer->IsInCombat())
                            Speak(def.guid, T_IDLE, Context{ bot->GetZoneId(), bot->GetAreaId() });
                    }
                    break;
                }
                case Stage::Leaving:
                    if (now >= state.leaveAt)
                    {
                        LogOut(def.guid);
                        active.erase(it);
                    }
                    break;
            }
        }

        std::lock_guard lock(eventLock);
        watched = std::move(watch);
    }

    void HandleEvent(Event const& event)
    {
        switch (event.type)
        {
            case EventType::Combat:
                if (active.count(event.subject))
                    Speak(event.subject, T_COMBAT_START, event.context);
                break;
            case EventType::Kill:
            {
                // her own kill, or her summoner's: one of the summoner's companions remarks on it
                ObjectGuid speaker = active.count(event.subject) ? event.subject : AnyCompanionOf(event.subject);
                if (!speaker.IsEmpty())
                    Speak(speaker, T_KILL, event.context);
                break;
            }
            case EventType::QuestStatus:
            {
                Player* master = ObjectAccessor::FindConnectedPlayer(event.subject);
                Quest const* quest = sObjectMgr->GetQuestTemplate(event.questId);
                if (!master || !quest)
                    break;
                QuestStatus const status = master->GetQuestStatus(event.questId);
                std::unordered_set<uint32>& seen = questsSeen[event.subject];
                char const* trigger = nullptr;
                if ((status == QUEST_STATUS_INCOMPLETE || status == QUEST_STATUS_COMPLETE) && seen.insert(event.questId).second)
                    trigger = T_QUEST_ACCEPT;
                else if (status == QUEST_STATUS_REWARDED && seen.insert(event.questId | 0x80000000).second)
                    trigger = T_QUEST_COMPLETE;
                if (!trigger)
                    break;
                ObjectGuid const speaker = AnyCompanionOf(event.subject);
                if (speaker.IsEmpty())
                    break;
                Context context{ master->GetZoneId(), master->GetAreaId() };
                context.quest = quest->GetLogTitle();
                Speak(speaker, trigger, context);
                break;
            }
        }
    }

    void DeliverReplies()
    {
        uint32 const nowMs = GameTime::GetGameTimeMS();
        std::vector<PendingReply> due;
        std::erase_if(pendingReplies, [&](PendingReply& reply)
        {
            if (int32(nowMs - reply.dueMs) < 0)
                return false;
            due.push_back(std::move(reply));
            return true;
        });
        for (PendingReply const& reply : due)
        {
            Player* speaker = ObjectAccessor::FindConnectedPlayer(reply.speaker);
            auto const state = active.find(reply.speaker);
            if (!speaker || !speaker->IsInWorld() || state == active.end() || state->second.stage != Stage::Ready)
            {
                // a speaker is gone: the rest of the conversation goes with her
                uint32 const conversation = reply.conversation;
                std::erase_if(pendingReplies, [conversation](PendingReply const& r) { return r.conversation == conversation; });
                continue;
            }
            Emit(speaker, reply.channel, reply.text);
        }
    }

    void Push(Event event)
    {
        std::lock_guard lock(eventLock);
        if (watched.count(event.subject))
            events.push_back(std::move(event));
    }

    bool Watched(ObjectGuid guid)
    {
        std::lock_guard lock(eventLock);
        return watched.count(guid) != 0;
    }
}

class lore_companions_world : public WorldScript
{
public:
    lore_companions_world() : WorldScript("lore_companions_world") { }

    void OnConfigLoad(bool /*reload*/) override
    {
        LoadConfig();
    }

    void OnStartup() override
    {
        LoadConfig();
        LoadDefs();
        uint32 const count = LoadLines();
        TC_LOG_INFO("server.loading", ">> Lore companions: {} companions, {} lines", defs.size(), count);
    }

    void OnUpdate(uint32 diff) override
    {
        if (!cfg.Enable || defs.empty() || !Playerbot::Services::Initialized())
            return;

        std::vector<Event> pending;
        {
            std::lock_guard lock(eventLock);
            pending.swap(events);
        }
        for (Event const& event : pending)
            HandleEvent(event);

        DeliverReplies();

        tickTimer += diff;
        if (tickTimer < 1000)
            return;
        tickTimer = 0;
        Maintain();
    }
};

class lore_companions_player : public PlayerScript
{
public:
    lore_companions_player() : PlayerScript("lore_companions_player") { }

    void OnEnterCombat(Player* player, Unit* enemy) override
    {
        if (!Watched(player->GetGUID()))
            return;
        Event event{ EventType::Combat, player->GetGUID(), Context{ player->GetZoneId(), player->GetAreaId() } };
        SetCreature(event.context, enemy);
        Push(std::move(event));
    }

    void OnCreatureKill(Player* killer, Creature* killed) override
    {
        if (!Watched(killer->GetGUID()))
            return;
        Event event{ EventType::Kill, killer->GetGUID(), Context{ killer->GetZoneId(), killer->GetAreaId() } };
        SetCreature(event.context, killed);
        Push(std::move(event));
    }

    void OnQuestStatusChange(Player* player, uint32 questId) override
    {
        if (!Watched(player->GetGUID()))
            return;
        Event event{ EventType::QuestStatus, player->GetGUID(), Context{} };
        event.questId = questId;
        Push(std::move(event));
    }
};

class lore_companions_command : public CommandScript
{
public:
    lore_companions_command() : CommandScript("lore_companions_command") { }

    std::span<ChatCommandBuilder const> GetCommands() const override
    {
        static ChatCommandTable companionTable =
        {
            { "list",    HandleList,    rbac::RBAC_PERM_JOIN_NORMAL_BG, Console::No },
            { "summon",  HandleSummon,  rbac::RBAC_PERM_JOIN_NORMAL_BG, Console::No },
            { "dismiss", HandleDismiss, rbac::RBAC_PERM_JOIN_NORMAL_BG, Console::No },
            { "say",     HandleSay,     rbac::RBAC_PERM_COMMAND_RELOAD, Console::No },
            { "reload",  HandleReload,  rbac::RBAC_PERM_COMMAND_RELOAD, Console::Yes },
            { "debug",   HandleDebug,   rbac::RBAC_PERM_COMMAND_RELOAD, Console::Yes },
        };
        static ChatCommandTable commandTable =
        {
            { "companion", companionTable },
        };
        return commandTable;
    }

    static std::string Names()
    {
        std::string names;
        for (CompanionDef const& def : defs)
            names += (names.empty() ? "" : ", ") + def.id;
        return names;
    }

    static bool HandleList(ChatHandler* handler)
    {
        if (defs.empty())
        {
            handler->SendSysMessage("There are no lore companions.");
            return true;
        }
        for (CompanionDef const& def : defs)
        {
            std::string where = "free";
            if (auto it = active.find(def.guid); !def.guid.IsEmpty() && it != active.end() && it->second.stage != Stage::Leaving)
                where = "with " + NameOf(it->second.master);
            handler->SendSysMessage(Trinity::StringFormat("{} ({}): {}", def.title, def.id, where));
        }
        handler->SendSysMessage(".companion summon <name>, .companion dismiss [name]");
        return true;
    }

    static bool HandleSummon(ChatHandler* handler, std::string name)
    {
        Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        CompanionDef* def = FindDef(name);
        if (!player || !def)
        {
            handler->SendSysMessage("Who? There are: " + Names() + ".");
            handler->SetSentErrorMessage(true);
            return false;
        }
        std::string const error = Summon(player, *def);
        if (!error.empty())
        {
            handler->SendSysMessage(error);
            handler->SetSentErrorMessage(true);
            return false;
        }
        handler->SendSysMessage(def->title + " is on " + def->His() + " way.");
        return true;
    }

    static bool HandleDismiss(ChatHandler* handler, Optional<std::string> name)
    {
        Player* player = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!player)
            return false;
        CompanionDef const* only = name ? FindDef(*name) : nullptr;
        if (name && !only)
        {
            handler->SendSysMessage("Who? There are: " + Names() + ".");
            handler->SetSentErrorMessage(true);
            return false;
        }
        std::vector<ObjectGuid> leaving;
        for (auto const& [guid, state] : active)
            if (state.master == player->GetGUID() && state.stage != Stage::Leaving && (!only || only->guid == guid))
                leaving.push_back(guid);
        if (leaving.empty())
        {
            handler->SendSysMessage(only ? only->title + " is not with you." : "No lore companion is with you.");
            handler->SetSentErrorMessage(true);
            return false;
        }
        for (ObjectGuid guid : leaving)
            Dismiss(guid, true);
        return true;
    }

    static bool HandleSay(ChatHandler* handler, std::string name, std::string trigger)
    {
        CompanionDef const* def = FindDef(name);
        Player* bot = def && !def->guid.IsEmpty() ? ObjectAccessor::FindConnectedPlayer(def->guid) : nullptr;
        if (!bot || !active.count(def->guid))
        {
            handler->SendSysMessage(def ? def->title + " is not out." : "Who? There are: " + Names() + ".");
            handler->SetSentErrorMessage(true);
            return false;
        }
        Context context{ bot->GetZoneId(), bot->GetAreaId() };
        if (Unit* target = bot->GetVictim())
            SetCreature(context, target);
        if (!Speak(def->guid, Lower(trigger), context, true))
            handler->SendSysMessage("No line fits that here.");
        return true;
    }

    // What the server holds for each companion that is logged in: her display ids, gender, form and transforms.
    static bool HandleDebug(ChatHandler* handler)
    {
        for (CompanionDef const& def : defs)
        {
            Player* bot = def.guid.IsEmpty() ? nullptr : ObjectAccessor::FindConnectedPlayer(def.guid);
            if (!bot)
            {
                handler->SendSysMessage(Trinity::StringFormat("{}: not logged in", def.id));
                continue;
            }
            handler->SendSysMessage(Trinity::StringFormat("{} ({}): display {} native {} wanted {} gender {} native gender {} form {} "
                "transforms {} scale {:.2f} level {} in world {}", def.id, bot->GetName(), bot->GetDisplayId(), bot->GetNativeDisplayId(),
                def.displayId, uint32(bot->GetGender()), uint32(bot->GetNativeGender()), uint32(bot->GetShapeshiftForm()),
                uint32(std::ranges::distance(bot->GetAuraEffectsByType(SPELL_AURA_TRANSFORM))), bot->GetObjectScale(), bot->GetLevel(), bot->IsInWorld()));
        }
        return true;
    }

    static bool HandleReload(ChatHandler* handler)
    {
        uint32 const count = LoadLines();
        handler->SendSysMessage(Trinity::StringFormat("Lore companions: {} lines loaded.", count));
        return true;
    }
};

void AddSC_lore_companions()
{
    new lore_companions_world();
    new lore_companions_player();
    new lore_companions_command();
}
