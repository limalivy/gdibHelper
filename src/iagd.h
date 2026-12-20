#pragma once

#include "helper.h"

#include <functional>

namespace helper {
struct IagdItem {
    std::string base, prefix, suffix, modifier, transmute, materia, relic_bonus, enchantment;
    std::string ascendant1, ascendant2, mod, cloud_id;
    std::uint32_t seed = 0, relic_seed = 0, enchantment_seed = 0;
    std::uint32_t seed_rerolls = 0, affix_rerolls = 0, materia_combines = 0, prefix_rarity = 0;
    std::uint32_t count = 1, unknown = 0;
    std::uint64_t created_at = 0;
    bool hardcore = false;
};

void ReadIagdItems(const fs::path& source, const std::function<void(const IagdItem&)>& consume);
}
