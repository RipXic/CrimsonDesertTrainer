// Crimson Bridge - skill lending (knowledge.cpp) API for the Skills tab.
#pragma once
#include <string>
#include <vector>
#include <cstdint>

namespace wb {

struct SkillRow {
    uint16_t idx = 0;          // knowledge index (row in KnowledgeInfoManager)
    uint32_t key = 0;          // knowledge key (stable id, used for saved settings)
    std::string id;            // internal name, e.g. Knowledge_Kliff_MpLightning
    std::string name;          // in-game name, e.g. Lightning Surge
    std::string group;         // skill-tree branch / section title
    int chr = 3;               // 0 Kliff, 1 Damiane, 2 Oongka, 3 common / other
    int levels = 1;            // number of levels the skill has
    bool story = false;        // taught by the main story ("learn X" quest step)
    bool hidden = false;       // no skill-tree entry
    bool risky = false;        // story-gated (Call Dragon)
    bool is_default = false;
};

void knowledge_init();
std::vector<SkillRow> knowledge_catalog();
bool knowledge_available(std::string* why);
int  knowledge_real_level(uint16_t idx);   // -1 = unknown
int  knowledge_lend_get(uint16_t idx);
void knowledge_lend_set(uint16_t idx, int level);
void knowledge_lend_set_many(const std::vector<std::pair<uint16_t, int>>& v);
bool knowledge_lend_on();
bool knowledge_set_on(bool on, std::string* err);
int  knowledge_paired();
uint64_t knowledge_answers();

}  // namespace wb
