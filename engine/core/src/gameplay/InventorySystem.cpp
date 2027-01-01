/**
 * @file InventorySystem.cpp
 * @brief 通用物品、背包槽位、网格/无序/工作站合成配方与权重掉落表实现
 */

#include "vipterra/gameplay/InventorySystem.h"

#include <algorithm>
#include <cmath>

namespace vipterra {
namespace {

inline std::uint32_t NextLootRand(std::uint32_t& s) noexcept {
    if (s == 0) s = 0x6D2B79F5u;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    return s;
}

inline int RandRange(std::uint32_t& s, int lo, int hi) noexcept {
    if (hi <= lo) return lo;
    return lo + static_cast<int>(NextLootRand(s) % static_cast<std::uint32_t>(hi - lo + 1));
}

void TrimGrid(int w, int h, const std::vector<std::string>& items,
              int& outW, int& outH, std::vector<std::string>& outTrimmed) {
    if (w <= 0 || h <= 0) {
        outW = 0; outH = 0; outTrimmed.clear();
        return;
    }
    int minX = w, maxX = -1, minY = h, maxY = -1;
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
            if (idx < items.size() && !items[idx].empty()) {
                minX = std::min(minX, x);
                maxX = std::max(maxX, x);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
            }
        }
    }
    if (maxX < minX || maxY < minY) {
        outW = 0; outH = 0; outTrimmed.clear();
        return;
    }
    outW = maxX - minX + 1;
    outH = maxY - minY + 1;
    outTrimmed.assign(static_cast<std::size_t>(outW) * static_cast<std::size_t>(outH), {});
    for (int y = minY; y <= maxY; ++y) {
        for (int x = minX; x <= maxX; ++x) {
            const std::size_t srcIdx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
            if (srcIdx < items.size()) {
                outTrimmed[static_cast<std::size_t>(y - minY) * static_cast<std::size_t>(outW) + static_cast<std::size_t>(x - minX)] =
                    items[srcIdx];
            }
        }
    }
}

} // namespace

int InventoryComponent::AddItem(const ItemStack& stack, int maxStackLimit) {
    if (stack.IsEmpty()) return 0;
    int remaining = stack.count;
    const int limit = std::max(1, maxStackLimit);

    // 1. 先尝试合并到已有同类且无耐久损耗、metadata 相同的槽位
    if (stack.durability <= 0 && limit > 1) {
        for (auto& s : slots) {
            if (s.itemId == stack.itemId && s.durability <= 0 && s.metadataJson == stack.metadataJson && s.count < limit) {
                const int add = std::min(remaining, limit - s.count);
                s.count += add;
                remaining -= add;
                if (remaining <= 0) return 0;
            }
        }
    }

    // 2. 放入空槽位
    for (auto& s : slots) {
        if (s.IsEmpty()) {
            const int add = std::min(remaining, limit);
            s = stack;
            s.count = add;
            remaining -= add;
            if (remaining <= 0) return 0;
        }
    }
    return remaining;
}

bool InventoryComponent::RemoveItem(const std::string& itemId, int count) {
    if (itemId.empty() || count <= 0) return false;
    if (CountItem(itemId) < count) return false;
    int left = count;
    for (auto& s : slots) {
        if (s.itemId == itemId && s.count > 0) {
            const int take = std::min(left, s.count);
            s.count -= take;
            left -= take;
            if (s.count <= 0) s.Clear();
            if (left <= 0) return true;
        }
    }
    return true;
}

int InventoryComponent::CountItem(const std::string& itemId) const {
    int total = 0;
    for (const auto& s : slots) {
        if (s.itemId == itemId && s.count > 0) total += s.count;
    }
    return total;
}

bool InventoryComponent::SwapSlots(std::size_t a, std::size_t b) {
    if (a >= slots.size() || b >= slots.size()) return false;
    std::swap(slots[a], slots[b]);
    return true;
}

bool InventoryComponent::SplitSlot(std::size_t src, std::size_t dst, int moveCount) {
    if (src >= slots.size() || dst >= slots.size() || src == dst || moveCount <= 0) return false;
    if (slots[src].IsEmpty() || slots[src].count < moveCount) return false;
    if (!slots[dst].IsEmpty()) {
        if (slots[dst].itemId != slots[src].itemId ||
            slots[dst].metadataJson != slots[src].metadataJson ||
            slots[src].durability > 0 || slots[dst].durability > 0) {
            return false;
        }
        constexpr int kDefaultSplitMaxStack = 64;
        const int room = kDefaultSplitMaxStack - slots[dst].count;
        if (room < moveCount) return false;
        slots[dst].count += moveCount;
    } else {
        slots[dst] = slots[src];
        slots[dst].count = moveCount;
    }
    slots[src].count -= moveCount;
    if (slots[src].count <= 0) slots[src].Clear();
    return true;
}

void InventoryRegistry::RegisterItem(ItemDef def) {
    if (def.id.empty()) return;
    m_items[def.id] = std::move(def);
}

const ItemDef* InventoryRegistry::GetItemDef(const std::string& id) const {
    auto it = m_items.find(id);
    return (it != m_items.end()) ? &it->second : nullptr;
}

void InventoryRegistry::RegisterRecipe(RecipeDef recipe) {
    if (recipe.id.empty()) return;

    if (recipe.kind == RecipeKind::Shaped) {
        TrimGrid(recipe.gridWidth, recipe.gridHeight, recipe.pattern,
                 recipe.trimmedWidth, recipe.trimmedHeight, recipe.trimmedPattern);
    }

    // 预合并并排序原料列表，匹配与合成零临时哈希表分配
    std::unordered_map<std::string, int> counts;
    if (recipe.kind == RecipeKind::Shaped) {
        for (const auto& cell : recipe.pattern) {
            if (!cell.empty()) ++counts[cell];
        }
    } else {
        for (const auto& ing : recipe.ingredients) {
            if (!ing.first.empty() && ing.second > 0) counts[ing.first] += ing.second;
        }
    }
    recipe.compiledIngredients.clear();
    recipe.compiledIngredients.reserve(counts.size());
    for (const auto& kv : counts) {
        recipe.compiledIngredients.emplace_back(kv.first, kv.second);
    }
    std::sort(recipe.compiledIngredients.begin(), recipe.compiledIngredients.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    auto it = m_recipeIdToIndex.find(recipe.id);
    if (it != m_recipeIdToIndex.end()) {
        m_recipes[it->second] = std::move(recipe);
    } else {
        m_recipeIdToIndex[recipe.id] = m_recipes.size();
        m_recipes.push_back(std::move(recipe));
    }
}

const RecipeDef* InventoryRegistry::MatchShapedGrid(
    int gridWidth,
    int gridHeight,
    const std::vector<std::string>& gridItems
) const {
    int inW = 0, inH = 0;
    std::vector<std::string> inTrimmed;
    TrimGrid(gridWidth, gridHeight, gridItems, inW, inH, inTrimmed);
    if (inW == 0 || inH == 0) return nullptr;

    for (const auto& r : m_recipes) {
        if (r.kind != RecipeKind::Shaped) continue;
        if (r.trimmedWidth == inW && r.trimmedHeight == inH && r.trimmedPattern == inTrimmed) {
            return &r;
        }
    }
    return nullptr;
}

const RecipeDef* InventoryRegistry::MatchShapeless(const std::vector<std::string>& gridItems) const {
    std::vector<std::pair<std::string, int>> inputSorted;
    for (const auto& s : gridItems) {
        if (s.empty()) continue;
        bool found = false;
        for (auto& kv : inputSorted) {
            if (kv.first == s) {
                ++kv.second;
                found = true;
                break;
            }
        }
        if (!found) inputSorted.emplace_back(s, 1);
    }
    if (inputSorted.empty()) return nullptr;
    std::sort(inputSorted.begin(), inputSorted.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    for (const auto& r : m_recipes) {
        if (r.kind != RecipeKind::Shapeless) continue;
        if (r.compiledIngredients == inputSorted) return &r;
    }
    return nullptr;
}

const RecipeDef* InventoryRegistry::MatchStationRecipe(
    const std::string& stationType,
    const InventoryComponent& inputInv
) const {
    for (const auto& r : m_recipes) {
        if (r.kind != RecipeKind::Station || r.stationType != stationType) continue;
        bool ok = true;
        for (const auto& req : r.compiledIngredients) {
            if (inputInv.CountItem(req.first) < req.second) {
                ok = false;
                break;
            }
        }
        if (ok) return &r;
    }
    return nullptr;
}

bool InventoryRegistry::CraftInInventory(const std::string& recipeId, InventoryComponent& inv) const {
    auto it = m_recipeIdToIndex.find(recipeId);
    if (it == m_recipeIdToIndex.end()) return false;
    const RecipeDef& recipe = m_recipes[it->second];
    if (recipe.compiledIngredients.empty() || recipe.output.IsEmpty()) return false;

    for (const auto& kv : recipe.compiledIngredients) {
        if (inv.CountItem(kv.first) < kv.second) return false;
    }

    // 事务化合成：先备份槽位，若成品无法完全放入背包则完整回滚
    std::vector<ItemStack> savedSlots = inv.slots;
    for (const auto& kv : recipe.compiledIngredients) {
        if (!inv.RemoveItem(kv.first, kv.second)) {
            inv.slots = std::move(savedSlots);
            return false;
        }
    }
    const ItemDef* outDef = GetItemDef(recipe.output.itemId);
    const int limit = outDef ? std::max(1, outDef->maxStack) : 64;
    ItemStack outStack = recipe.output;
    if (outDef && outDef->maxDurability > 0 && outStack.durability <= 0) {
        outStack.durability = outDef->maxDurability;
    }
    if (inv.AddItem(outStack, limit) > 0) {
        inv.slots = std::move(savedSlots);
        return false;
    }
    return true;
}

void InventoryRegistry::RegisterLootTable(LootTable table) {
    if (table.id.empty()) return;
    for (auto& pool : table.pools) {
        float w = 0.0f;
        for (const auto& e : pool.entries) w += std::max(0.0f, e.weight);
        pool.cachedTotalWeight = w;
    }
    m_lootTables[table.id] = std::move(table);
}

std::vector<ItemStack> InventoryRegistry::RollLoot(const std::string& tableId, std::uint32_t seed, float luckLevel) const {
    std::vector<ItemStack> out;
    auto it = m_lootTables.find(tableId);
    if (it == m_lootTables.end()) return out;

    std::uint32_t rng = seed ? seed : 0x9E3779B9u;
    for (const auto& pool : it->second.pools) {
        if (pool.entries.empty()) continue;
        const float totalWeight = pool.cachedTotalWeight;
        if (totalWeight <= 0.0f) continue;

        const int rolls = RandRange(rng, std::max(0, pool.minRolls), std::max(pool.minRolls, pool.maxRolls));
        for (int r = 0; r < rolls; ++r) {
            const float pick = (static_cast<float>(NextLootRand(rng) & 0x00FFFFFFu) / static_cast<float>(0x01000000u)) * totalWeight;
            float acc = 0.0f;
            const LootEntry* chosen = nullptr;
            for (const auto& e : pool.entries) {
                if (e.weight <= 0.0f) continue;
                chosen = &e;
                acc += e.weight;
                if (pick < acc) break;
            }
            if (!chosen) continue;
            const int extraMax = static_cast<int>(std::floor(std::max(0.0f, luckLevel) * chosen->fortuneBonus));
            const int count = RandRange(rng, chosen->minCount, chosen->maxCount + extraMax);
            if (count > 0 && !chosen->itemId.empty()) {
                const ItemDef* def = GetItemDef(chosen->itemId);
                ItemStack s;
                s.itemId = chosen->itemId;
                s.count = count;
                s.durability = def ? def->maxDurability : 0;
                out.push_back(std::move(s));
            }
        }
    }
    return out;
}

void InventoryRegistry::Clear() {
    m_items.clear();
    m_recipes.clear();
    m_recipeIdToIndex.clear();
    m_lootTables.clear();
}

} // namespace vipterra
