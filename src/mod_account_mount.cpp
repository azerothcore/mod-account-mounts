#include "Chat.h"
#include "Config.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include <algorithm>
#include <array>
#include <set>         // Required for std::set             -- might be redundant
#include <sstream>     // Required for std::istringstream   -- might be redundant
#include <string>      // Required for std::string          -- might be redundant
#include <unordered_map>
#include <utility>

namespace
{
    constexpr uint32 SPELL_APPRENTICE_RIDING = 33388;
    constexpr uint32 SPELL_JOURNEYMAN_RIDING = 33391;
    constexpr uint32 SPELL_EXPERT_RIDING = 34090;
    constexpr uint32 SPELL_ARTISAN_RIDING = 34091;
    constexpr uint32 RIDING_RANK_APPRENTICE = 75;
    constexpr uint32 RIDING_RANK_JOURNEYMAN = 150;
    constexpr uint32 RIDING_RANK_EXPERT = 225;
    constexpr uint32 RIDING_RANK_ARTISAN = 300;
    // Speed auras store the bonus minus one: 99 is 100%, 279 is 280%.
    constexpr int32 FAST_GROUND_MOUNT_SPEED = 99;
    constexpr int32 FAST_FLYING_MOUNT_SPEED = 279;

    // Highest first, so a mount that lists several Riding spells gets the highest rank.
    constexpr std::array<std::pair<uint32, uint32>, 4> RIDING_SPELL_RANKS = {{
        {SPELL_ARTISAN_RIDING, RIDING_RANK_ARTISAN},
        {SPELL_EXPERT_RIDING, RIDING_RANK_EXPERT},
        {SPELL_JOURNEYMAN_RIDING, RIDING_RANK_JOURNEYMAN},
        {SPELL_APPRENTICE_RIDING, RIDING_RANK_APPRENTICE},
    }};

    // Mount spell -> Riding rank, from the items that teach it or from spell_required.
    // Built once at startup and read-only afterwards.
    std::unordered_map<uint32, uint32> ridingRankByMount;

    void LoadRidingRanks()
    {
        ridingRankByMount.clear();

        // Mount spells carry no Riding requirement; their items do. The highest wins: the old
        // Black War mount items still say 75 for a 100% mount.
        for (auto const& [itemId, itemTemplate] : *sObjectMgr->GetItemTemplateStore())
        {
            if (itemTemplate.RequiredSkill != SKILL_RIDING)
                continue;

            for (_Spell const& itemSpell : itemTemplate.Spells)
            {
                if (itemSpell.SpellId <= 0 || itemSpell.SpellTrigger != ITEM_SPELLTRIGGER_LEARN_SPELL_ID)
                    continue;

                auto [itr, inserted] = ridingRankByMount.try_emplace(uint32(itemSpell.SpellId), itemTemplate.RequiredSkillRank);
                if (!inserted)
                    itr->second = std::max(itr->second, itemTemplate.RequiredSkillRank);
            }
        }

        // Fast class mounts are taught by no item; spell_required lists their Riding spell.
        for (auto const& [ridingSpell, rank] : RIDING_SPELL_RANKS)
        {
            SpellsRequiringSpellMapBounds const bounds = sSpellMgr->GetSpellsRequiringSpellBounds(ridingSpell);
            for (auto itr = bounds.first; itr != bounds.second; ++itr)
                ridingRankByMount.try_emplace(itr->second, rank);
        }
    }

    uint32 GetRequiredRidingRank(SpellInfo const* mountSpell)
    {
        auto const itr = ridingRankByMount.find(mountSpell->Id);
        if (itr != ridingRankByMount.end())
            return itr->second;

        // No item or spell_required row (Acherus Deathcharger, slow class and quest mounts): rate by speed.
        int32 speed = 0;
        bool flying = false;
        for (SpellEffectInfo const& effect : mountSpell->GetEffects())
        {
            switch (effect.ApplyAuraName)
            {
                case SPELL_AURA_MOD_INCREASE_MOUNTED_FLIGHT_SPEED:
                case SPELL_AURA_MOD_MOUNTED_FLIGHT_SPEED_ALWAYS:
                    flying = true;
                    speed = std::max(speed, effect.BasePoints);
                    break;
                case SPELL_AURA_MOD_INCREASE_MOUNTED_SPEED:
                case SPELL_AURA_MOD_MOUNTED_SPEED_ALWAYS:
                case SPELL_AURA_MOD_MOUNTED_SPEED_NOT_STACK:
                    speed = std::max(speed, effect.BasePoints);
                    break;
                default:
                    break;
            }
        }

        if (speed <= 0)
            return 0;

        if (flying)
            return speed >= FAST_FLYING_MOUNT_SPEED ? RIDING_RANK_ARTISAN : RIDING_RANK_EXPERT;

        return speed >= FAST_GROUND_MOUNT_SPEED ? RIDING_RANK_JOURNEYMAN : RIDING_RANK_APPRENTICE;
    }
}

class AccountMountsWorld : public WorldScript
{
public:
    AccountMountsWorld() : WorldScript("AccountMountsWorld", {
        WORLDHOOK_ON_BEFORE_WORLD_INITIALIZED
    }) { }

    // Runs after item templates and spell_required are loaded.
    void OnBeforeWorldInitialized() override
    {
        LoadRidingRanks();
    }
};

class AccountMounts : public PlayerScript
{
    bool limitRace; // Boolean to hold limit race option
    bool limitClass; // Boolean to hold limit class option
    bool requireRidingSkill; // Boolean to hold require riding skill option
    std::set<uint32> excludedSpellIds; // Set to hold the Spell IDs to be excluded

public:
    AccountMounts() : PlayerScript("AccountMounts", {
        PLAYERHOOK_ON_LOGIN
    })
    {
        // Retrieve limitRace / limitClass options from the config file
        limitRace = sConfigMgr->GetOption<bool>("Account.Mounts.LimitRace", true);
        limitClass = sConfigMgr->GetOption<bool>("Account.Mounts.LimitClass", true);
        requireRidingSkill = sConfigMgr->GetOption<bool>("Account.Mounts.RequireRidingSkill", true);
        // Retrieve the string of excluded Spell IDs from the config file
        std::string excludedSpellsStr = sConfigMgr->GetOption<std::string>("Account.Mounts.ExcludedSpellIDs", "");
        // Proceed only if the configuration is not "0" or empty, indicating exclusions are specified
        if (excludedSpellsStr != "0" && !excludedSpellsStr.empty())
        {
            std::istringstream spellStream(excludedSpellsStr);
            std::string spellIdStr;
            while (std::getline(spellStream, spellIdStr, ','))
            {
                uint32 spellId = static_cast<uint32>(std::stoul(spellIdStr));
                if (spellId != 0) // Ensure the spell ID is not 0, as 0 is used to indicate no exclusions
                    excludedSpellIds.insert(spellId); // Add the Spell ID to the set of exclusions
            }
        }
    }
    
    void OnPlayerLogin(Player* pPlayer)
    {
        if (sConfigMgr->GetOption<bool>("Account.Mounts.Enable", true))
        {
            if (sConfigMgr->GetOption<bool>("Account.Mounts.Announce", false))
                ChatHandler(pPlayer->GetSession()).SendSysMessage("This server is running the |cff4CFF00AccountMounts |rmodule.");

            std::vector<uint32> Guids;
            uint32 playerAccountID = pPlayer->GetSession()->GetAccountId();
            QueryResult result1 = CharacterDatabase.Query("SELECT `guid`, `race`, `class` FROM `characters` WHERE `account`={};", playerAccountID);

            if (!result1)
                return;

            do
            {
                Field* fields = result1->Fetch();
                uint32 race = fields[1].Get<uint8>();
                uint32 clazz = fields[2].Get<uint8>();

                bool push_back = true;
                push_back &= Player::TeamIdForRace(race) == Player::TeamIdForRace(pPlayer->getRace()) || !limitRace;
                push_back &= clazz == pPlayer->getClass() || !limitClass;

                if (push_back)
                    Guids.push_back(fields[0].Get<uint32>());

            } while (result1->NextRow());

            std::vector<uint32> Spells;

            for (auto& i : Guids)
            {
                QueryResult result2 = CharacterDatabase.Query("SELECT `spell` FROM `character_spell` WHERE `guid`={};", i);
                if (!result2)
                    continue;

                do
                {
                    Spells.push_back(result2->Fetch()[0].Get<uint32>());
                } while (result2->NextRow());
            }

            for (auto& i : Spells)
            {
                // Check if the spell is in the excluded list before learning it
                if (excludedSpellIds.find(i) == excludedSpellIds.end())
                {
                    auto sSpell = sSpellStore.LookupEntry(i);
                    if (!sSpell || sSpell->Effect[0] != SPELL_EFFECT_APPLY_AURA || sSpell->EffectApplyAuraName[0] != SPELL_AURA_MOUNTED)
                        continue;

                    // The core casts a known mount without checking Riding, so only share what this character's Riding allows.
                    if (requireRidingSkill && pPlayer->GetSkillValue(SKILL_RIDING) < GetRequiredRidingRank(sSpellMgr->AssertSpellInfo(i)))
                        continue;

                    pPlayer->learnSpell(sSpell->Id);
                }
            }
        }
    }
};

void AddAccountMountsScripts()
{
    new AccountMountsWorld();
    new AccountMounts();
}
