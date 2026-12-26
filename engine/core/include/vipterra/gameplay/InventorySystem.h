#pragma once
/**
 * @file InventorySystem.h
 * @brief 通用物品、背包槽位、有序/无序/工作站配方合成与权重掉落表系统
 */

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace vipterra {

struct ItemDef {
    std::string id;
    std::string displayName;
    std::string category = "Misc";
    int maxStack = 64;
    int maxDurability = 0; // > 0 表示具备耐久度（工具/武器/护甲）
    std::string iconTexture;
    std::vector<std::string> tags;
};

struct ItemStack {
    std::string itemId;
    int count = 0;
    int durability = 0;
    std::string metadataJson; // 附魔 / 命名 / 圣遗物词条 / 精炼等级等自定义 JSON

    bool IsEmpty() const noexcept { return itemId.empty() || count <= 0; }
    void Clear() { itemId.clear(); count = 0; durability = 0; metadataJson.clear(); }
};

/// 通用背包组件（支持任意槽位数：MC 41 格、箱子 27 格、原神多页签背包）
struct InventoryComponent {
    std::vector<ItemStack> slots;
    int selectedSlot = 0;

    void Resize(std::size_t slotCount) { slots.resize(slotCount); }
    int AddItem(const ItemStack& stack, int maxStackLimit = 64);
    bool RemoveItem(const std::string& itemId, int count);
    int CountItem(const std::string& itemId) const;
    bool SwapSlots(std::size_t a, std::size_t b);
    bool SplitSlot(std::size_t src, std::size_t dst, int moveCount);
};

enum class RecipeKind : std::uint8_t {
    Shaped    = 0, // 2×2 / 3×3 有序网格合成（支持自动裁剪空行空列偏移匹配）
    Shapeless = 1, // 无序材料合成
    Station   = 2  // 熔炉 / 烹饪台 / 炼金台 / 锻造台加工配方
};

struct RecipeDef {
    std::string id;
    RecipeKind kind = RecipeKind::Shaped;
    std::string stationType; // 例如 "furnace", "cooking", "alchemy"
    int gridWidth = 0;
    int gridHeight = 0;
    std::vector<std::string> pattern; // 有序网格每个格子所需的 itemId（空串表示留空）
    std::vector<std::pair<std::string, int>> ingredients; // 无序/工作站材料 (itemId, count)
    ItemStack output;
    float processTimeSec = 0.0f;

    // RegisterRecipe 时预编译加速字段（零匹配期裁剪与哈希分配）
    int trimmedWidth = 0;
    int trimmedHeight = 0;
    std::vector<std::string> trimmedPattern;
    std::vector<std::pair<std::string, int>> compiledIngredients;
};

struct LootEntry {
    std::string itemId;
    float weight = 1.0f;
    int minCount = 1;
    int maxCount = 1;
    float fortuneBonus = 0.0f; // 每级幸运/时运增加的最大掉落数量系数
};

struct LootPool {
    int minRolls = 1;
    int maxRolls = 1;
    std::vector<LootEntry> entries;
    float cachedTotalWeight = 0.0f;
};

struct LootTable {
    std::string id;
    std::vector<LootPool> pools;
};

class InventoryRegistry {
public:
    void RegisterItem(ItemDef def);
    const ItemDef* GetItemDef(const std::string& id) const;

    void RegisterRecipe(RecipeDef recipe);
    const RecipeDef* MatchShapedGrid(int gridWidth, int gridHeight, const std::vector<std::string>& gridItems) const;
    const RecipeDef* MatchShapeless(const std::vector<std::string>& gridItems) const;
    const RecipeDef* MatchStationRecipe(const std::string& stationType, const InventoryComponent& inputInv) const;

    /// 从指定背包消耗材料并执行工作站或无序配方合成，返回生成物
    bool CraftInInventory(const std::string& recipeId, InventoryComponent& inv) const;

    void RegisterLootTable(LootTable table);
    std::vector<ItemStack> RollLoot(const std::string& tableId, std::uint32_t seed, float luckLevel = 0.0f) const;

    void Clear();

private:
    std::unordered_map<std::string, ItemDef> m_items;
    std::vector<RecipeDef> m_recipes;
    std::unordered_map<std::string, std::size_t> m_recipeIdToIndex;
    std::unordered_map<std::string, LootTable> m_lootTables;
};

} // namespace vipterra
