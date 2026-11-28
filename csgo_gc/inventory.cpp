#include "stdafx.h"
#include "inventory.h"
#include "case_opening.h"
#include "config.h"
#include "gc_const.h"
#include "inventory_messages.h"
#include "inventory_modify.h"
#include "keyvalue.h"
#include "random.h"

#include "base_gcmessages.pb.h"
#include "cstrike15_gcmessages.pb.h"

constexpr const char *InventoryFilePath = "csgo_gc/inventory.txt";

// mikkotodo move
constexpr uint32_t SlotUneqip = 0xffff;

// get the full item id of the casket item is in
static uint64_t GetCasketId(const Item &item)
{
    uint64_t low = item.GetAttributeValue<uint32_t>(AttributeDefIndex::CasketIdLow);
    uint64_t high = item.GetAttributeValue<uint32_t>(AttributeDefIndex::CasketIdHigh);
    return low ? ((high << 32) | low) : 0;
}

// helper, see ItemIdDefaultItemMask for more information
inline bool IsDefaultItemId(uint64_t itemId, uint32_t &defIndex, uint32_t &paintKitIndex)
{
    if ((itemId & ItemIdDefaultItemMask) == ItemIdDefaultItemMask)
    {
        defIndex = itemId & 0xffff;
        paintKitIndex = (itemId >> 16) & 0xffff;
        return true;
    }

    return false;
}

inline void DefaultEquipToProto(
    CSOEconDefaultEquippedDefinitionInstanceClient &proto,
    const DefaultEquip &defaultEquip,
    uint32_t accountId)
{
    proto.set_account_id(accountId);
    proto.set_item_definition(defaultEquip.defIndex);
    proto.set_class_id(defaultEquip.classId);
    proto.set_slot_id(defaultEquip.slotId);
}

Inventory::Inventory(uint64_t steamId)
    : m_steamId{ steamId }
    , m_editor{ m_itemSchema }
{
    ReadFromFile();
}

Inventory::~Inventory()
{
    WriteToFile();
}

bool Inventory::Update(InventoryChangeMessages &changeMessages)
{
    EditorChanges changes;
    const bool hasChanges = m_editor.GetChanges(changes);

    if (m_editor.WantsFullInventory())
    {
        SendFullInventoryToEditor();
    }

    if (!hasChanges)
    {
        return false;
    }

    // FIXME: this will cause the changes to be sent back to the editor!!! ideally we would not do this,
    // but we have cases like removal of caskets or casketed items that will cause more item modifications
    InventoryModify modify;

    // not const ref since we move the item descs
    for (EditorItem &editorItem : changes.items)
    {
        if (editorItem.type == EditorItemChangeType::Destroyed)
        {
            Item *item = FindItem(ComposeItemId(AccountId(), editorItem.lowId));
            if (item)
            {
                DestroyItem(modify, item);
            }
            else
            {
                assert(false);
            }

            continue;
        }

        if (editorItem.type == EditorItemChangeType::Created)
        {
            // editorItem.lowId is NOT the item id we should use!!!!
            // it's an opaque "item request id" from the editor, we
            // need to send the actual item id back now that we've determined it
            Item &item = CreateItem(modify, std::move(editorItem.desc));
            m_editor.SendItemId(editorItem.lowId, item.LowId());
            continue;
        }

        // modification
        Item *item = FindItem(ComposeItemId(AccountId(), editorItem.lowId));
        if (!item)
        {
            assert(false);
            continue;
        }

        modify.UpdateFromDesc(*item, std::move(editorItem.desc));
    }

    changeMessages = FinishChanges(modify);
    return true;
}

void Inventory::SendFullInventoryToEditor()
{
    EditorChanges changes;

    m_editorVisibleItems.clear();

    for (const auto &pair : m_items)
    {
        if (GetCasketId(pair.second))
        {
            // don't expose casketed items to the editor
            continue;
        }

        EditorItem &item = changes.items.emplace_back();
        item.type = EditorItemChangeType::Created;
        item.lowId = pair.second.LowId();
        item.desc = pair.second.GetDesc();

        m_editorVisibleItems.insert(item.lowId);
    }

    m_editor.SendChanges(changes, true);
}

void Inventory::SendChangesToEditor(const InventoryModify &modify)
{
    EditorChanges changes;

    for (const auto &[lowId, change] : modify.m_itemChanges)
    {
        const Item *source = FindItem(ComposeItemId(AccountId(), lowId));
        if (!source || GetCasketId(*source))
        {
            if (m_editorVisibleItems.erase(lowId))
            {
                EditorItem &dest = changes.items.emplace_back();
                dest.lowId = lowId;
                dest.type = EditorItemChangeType::Destroyed;
            }

            continue;
        }

        bool inserted = m_editorVisibleItems.insert(lowId).second;

        EditorItem &dest = changes.items.emplace_back();
        dest.lowId = lowId;
        dest.type = inserted ? EditorItemChangeType::Created : EditorItemChangeType::Modified;
        dest.desc = source->GetDesc();
    }

    m_editor.SendChanges(changes, false);
}

InventoryChangeMessages Inventory::FinishChanges(
    InventoryModify &modify,
    std::optional<EGCItemCustomizationNotification> customizationType,
    std::initializer_list<uint64_t> customizationItemIds)
{
    InventoryChangeMessages messages;

    if (modify.HasChanges())
    {
        m_version++;
    }

    BuildSOCacheMessages(modify, m_clientCache, messages.client, false);
    BuildSOCacheMessages(modify, m_gameServerCache, messages.gameServer, true);

    if (customizationType.has_value())
    {
        messages.notification.mutable_item_id()->Assign(customizationItemIds.begin(), customizationItemIds.end());
        messages.notification.set_request(*customizationType);
    }

    if (modify.HasChanges())
    {
        SendChangesToEditor(modify);
        WriteToFile();
    }

    assert(!modify.m_finished);
    modify.m_finished = true;

    return messages;
}

void Inventory::BuildSOCacheMessages(
    const InventoryModify &modify,
    SOCacheState &state,
    SOCacheMessages &messages,
    bool server)
{
    if (!state.subscribed)
    {
        return;
    }

    for (auto [lowId, change] : modify.m_itemChanges)
    {
        uint64_t itemId = ComposeItemId(AccountId(), lowId);

        if (change == ItemChangeType::Destroyed)
        {
            assert(!FindItem(itemId));
            if (state.items.erase(itemId))
            {
                CSOEconItem econItem;
                econItem.set_id(itemId);
                ToSingleObject(messages.destroyed.emplace_back(), SOTypeItem, econItem);
            }

            continue;
        }

        Item *item = FindItem(itemId);
        if (!item)
        {
            assert(false);
            continue;
        }

        // keep items in the server socache even if they get unequipped later
        if (server && !item->HasEquips() && !state.items.contains(itemId))
        {
            continue;
        }

        // don't add items that are created casketed (rio2022 caskets)
        if (GetCasketId(*item) && !state.items.contains(itemId))
        {
            continue;
        }

        CSOEconItem econItem;
        item->ToCSOEconItem(econItem, AccountId(), m_itemSchema, m_oldProtocol);

        if (state.items.insert(itemId).second)
        {
            ToSingleObject(messages.created.emplace_back(), SOTypeItem, econItem);
        }
        else
        {
            AddToMultipleObjects(messages.updated, SOTypeItem, econItem);
        }
    }

    for (const DefaultEquip &defaultEquip : modify.m_defaultEquipChanges)
    {
        CSOEconDefaultEquippedDefinitionInstanceClient proto;
        DefaultEquipToProto(proto, defaultEquip, AccountId());

        // always create these, not sure if strictly needed for old builds but no harm in doing it
        ToSingleObject(messages.created.emplace_back(), SOTypeDefaultEquippedDefinitionInstanceClient, proto);
    }
}

void Inventory::AddToMultipleObjects(CMsgSOMultipleObjects &message, SOTypeId type, const google::protobuf::MessageLite &object)
{
    if (!message.has_version())
    {
        assert(!message.has_owner_soid());
        message.set_owner(m_steamId); // for old builds
        message.set_version(m_version);
        message.mutable_owner_soid()->set_type(SoIdTypeSteamId);
        message.mutable_owner_soid()->set_id(m_steamId);
    }
    else
    {
        assert(message.has_owner_soid());
    }

    CMsgSOMultipleObjects_SingleObject *single = message.add_objects_modified();
    single->set_type_id(type);
    object.SerializeToString(single->mutable_object_data());
}

void Inventory::ToSingleObject(CMsgSOSingleObject &message, SOTypeId type, const google::protobuf::MessageLite &object)
{
    assert(!message.has_owner_soid());
    assert(!message.has_version());
    assert(!message.has_type_id());
    assert(!message.has_object_data());

    message.set_owner(m_steamId); // for old builds
    message.set_version(m_version);
    message.mutable_owner_soid()->set_type(SoIdTypeSteamId);
    message.mutable_owner_soid()->set_id(m_steamId);

    message.set_type_id(type);
    object.SerializeToString(message.mutable_object_data());
}

uint32_t Inventory::AccountId() const
{
    return m_steamId & 0xffffffff;
}

uint32_t Inventory::GetLowItemId(uint32_t lowItemId)
{
    // Players fuck up their inventory files constantly and end up with item id collisions...
    // This doesn't return until the item id is unique for this session, try with the provided
    // item id first, if it's invalid or already in use increment it

    if (!lowItemId)
    {
        m_lastLowItemId++;
        lowItemId = m_lastLowItemId;
    }

    for (;; lowItemId++)
    {
        if (!lowItemId)
        {
            // item ids should be strictly monotonically increasing, but
            // if the situation gets this cooked then we need to reset
            m_lastLowItemId = 1;
            lowItemId = m_lastLowItemId;
        }

        if (m_items.count(ComposeItemId(AccountId(), lowItemId)))
        {
            // item id collision
            continue;
        }

        if (lowItemId > m_lastLowItemId)
        {
            m_lastLowItemId = lowItemId;
        }

        // ok
        return lowItemId;
    }
}

void Inventory::CreateItem(uint32_t lowId, const KeyValue &kv)
{
    lowId = GetLowItemId(lowId);
    uint64_t itemId = ComposeItemId(AccountId(), lowId);

    // this will succeed, GetLowItemId confirmed there are no collisions
    [[maybe_unused]] auto [it, inserted] = m_items.try_emplace(itemId, lowId, AccountId(), kv, m_itemSchema);
    assert(inserted);
}

Item &Inventory::CreateItem(InventoryModify &modify, ItemDesc &&desc)
{
    uint32_t lowId = GetLowItemId(0);
    uint64_t itemId = ComposeItemId(AccountId(), lowId);

    // this will succeed, GetLowItemId confirmed there are no collisions
    auto [it, inserted] = m_items.try_emplace(itemId, lowId, std::move(desc));
    assert(inserted);

    modify.MarkItemCreated(lowId);

    // new item: if a cached icon exists, it's because
    // of item id reuse and the icon is likely wrong
    RemoveCachedIcon(lowId);

    return it->second;
}

void Inventory::ReadFromFile()
{
    KeyValueRead inventoryRead{ InventoryFilePath };
    if (!inventoryRead.Good())
    {
        return;
    }

    const KeyValue &inventoryKey = inventoryRead.Root();

    const KeyValue *itemsKey = inventoryKey.GetSubkey("items");
    if (itemsKey)
    {
        m_items.reserve(itemsKey->Subkeys().size());

        for (const KeyValue &itemKey : itemsKey->Subkeys())
        {
            uint32_t lowItemId = FromString<uint32_t>(itemKey.Name());
            CreateItem(lowItemId, itemKey);
        }
    }

    const KeyValue *defaultEquipsKey = inventoryKey.GetSubkey("default_equips");
    if (defaultEquipsKey)
    {
        m_defaultEquips.reserve(defaultEquipsKey->Subkeys().size());

        for (const KeyValue &defaultEquipKey : defaultEquipsKey->Subkeys())
        {
            uint32_t defIndex = FromString<uint32_t>(defaultEquipKey.Name());
            uint32_t classId = defaultEquipKey.GetNumber<uint32_t>("class_id");
            uint32_t slotId = defaultEquipKey.GetNumber<uint32_t>("slot_id");
            m_defaultEquips.emplace_back(defIndex, classId, slotId);
        }
    }
}

void Inventory::WriteToFile() const
{
    Platform::Print("Writing inventory to {} ({} items, {} default equips)\n",
        InventoryFilePath,
        m_items.size(),
        m_defaultEquips.size());

    FILE *f = fopen(InventoryFilePath, "wb");
    if (!f)
    {
        Platform::Print("Could not open {} for writing\n", InventoryFilePath);
        return;
    }

    KeyValueWrite write{ f };

    if (!m_items.empty())
    {
        write.BeginBlock("items");

        for (const auto &pair : m_items)
        {
            write.BeginBlock(std::to_string(pair.second.LowId()));
            pair.second.ToKeyValue(write);
            write.EndBlock();
        }

        write.EndBlock();
    }

    if (!m_defaultEquips.empty())
    {
        write.BeginBlock("default_equips");

        for (const DefaultEquip &defaultEquip : m_defaultEquips)
        {
            write.BeginBlock(std::to_string(defaultEquip.defIndex));
            write.AddNumber("class_id", defaultEquip.classId);
            write.AddNumber("slot_id", defaultEquip.slotId);
            write.EndBlock();
        }

        write.EndBlock();
    }

    bool writeFailed = ferror(f) != 0;
    int closeError = (fclose(f) == EOF) ? errno : 0;

    if (writeFailed)
    {
        Platform::Print("Writing {} failed\n", InventoryFilePath);
    }

    if (closeError != 0)
    {
        Platform::Print("Closing {} failed: {} ({})\n",
            InventoryFilePath,
            strerror(closeError),
            closeError);
    }
}

void Inventory::BuildCacheSubscription(CMsgSOCacheSubscribed &message, int level, bool server)
{
    SOCacheState &state = server ? m_gameServerCache : m_clientCache;
    state.subscribed = true;
    state.items.clear();

    message.set_owner(m_steamId); // for old builds
    message.set_version(m_version);
    message.mutable_owner_soid()->set_type(SoIdTypeSteamId);
    message.mutable_owner_soid()->set_id(m_steamId);

    {
        CMsgSOCacheSubscribed_SubscribedType *object = message.add_objects();
        object->set_type_id(SOTypeItem);

        for (const auto &pair : m_items)
        {
            if (server && !pair.second.HasEquips())
            {
                continue;
            }

            if (GetCasketId(pair.second))
            {
                // don't add casketed items
                continue;
            }

            CSOEconItem serialized;
            pair.second.ToCSOEconItem(serialized, AccountId(), m_itemSchema, m_oldProtocol);
            serialized.SerializeToString(object->add_object_data());
            state.items.insert(pair.first);
        }
    }

    {
        CSOPersonaDataPublic personaData;
        personaData.set_player_level(level);
        personaData.set_elevated_state(true);

        CMsgSOCacheSubscribed_SubscribedType *object = message.add_objects();
        object->set_type_id(SOTypePersonaDataPublic);
        personaData.SerializeToString(object->add_object_data());
    }

    if (!server)
    {
        CSOEconGameAccountClient accountClient;
        accountClient.set_additional_backpack_slots(0);
        accountClient.set_bonus_xp_timestamp_refresh(static_cast<uint32_t>(time(nullptr)));
        accountClient.set_bonus_xp_usedflags(16); // caught cheater lobbies, overwatch bonus etc
        accountClient.set_elevated_state(ElevatedStatePrime);
        accountClient.set_elevated_timestamp(ElevatedStatePrime); // is this actually 5????

        CMsgSOCacheSubscribed_SubscribedType *object = message.add_objects();
        object->set_type_id(SOTypeGameAccountClient);
        accountClient.SerializeToString(object->add_object_data());
    }

    {
        CMsgSOCacheSubscribed_SubscribedType *object = message.add_objects();
        object->set_type_id(SOTypeDefaultEquippedDefinitionInstanceClient);

        for (const DefaultEquip &defaultEquip : m_defaultEquips)
        {
            CSOEconDefaultEquippedDefinitionInstanceClient proto;
            DefaultEquipToProto(proto, defaultEquip, AccountId());
            proto.SerializeToString(object->add_object_data());
        }
    }
}

// yes this function is inefficent!!! but i think that makes it more clear
// also i think this is the way valve gc does it???? can't remember
InventoryChangeMessages Inventory::EquipItem(uint64_t itemId, uint32_t classId, uint32_t slotId)
{
    InventoryModify modify;
    if (!EquipItem(modify, itemId, classId, slotId))
    {
        assert(false);
        return {};
    }

    return FinishChanges(modify);
}

bool Inventory::EquipItem(InventoryModify &modify, uint64_t itemId, uint32_t classId, uint32_t slotId)
{
    if (slotId == SlotUneqip)
    {
        // unequipping a specific item from all slots
        return UnequipItem(modify, itemId);
    }

    // mikkotodo cleanup, old junk
    assert(itemId != UINT64_MAX); // probably an old csgo thing

    if (!itemId)
    {
        // unequip from this slot, itemid not provided so nothing gets equipped
        UnequipItem(modify, classId, slotId);
        return true;
    }

    uint32_t defIndex, paintKitIndex;
    if (IsDefaultItemId(itemId, defIndex, paintKitIndex))
    {
        // if an item is equipped in this slot, unequip it first
        UnequipItem(modify, classId, slotId);

        Platform::Print("EquipItem def {} class {} slot {}\n", defIndex, classId, slotId);

        DefaultEquip &defaultEquip = m_defaultEquips.emplace_back(defIndex, classId, slotId);
        modify.MarkDefaultEquipChanged(defaultEquip);

        return true;
    }

    Item *item = FindItem(itemId);
    if (!item)
    {
        Platform::Print("EquipItem: no such item {}!!!!\n", itemId);
        return false; // didn't modify anything
    }

    // if an item is equipped in this slot, unequip it first
    UnequipItem(modify, classId, slotId);

    Platform::Print("EquipItem {} class {} slot {}\n", itemId, classId,
        slotId);

    modify.AddItemEquip(*item, classId, slotId);

    return true;
}

InventoryChangeMessages Inventory::RemoveItem(uint64_t itemId)
{
    InventoryModify modify;
    if (!DestroyItemById(modify, itemId))
    {
        assert(false);
        return {};
    }

    return FinishChanges(modify);
}

InventoryChangeMessages Inventory::UseItem(uint64_t itemId)
{
    InventoryModify modify;
    Item *item = FindItem(itemId);
    if (!item)
    {
        assert(false);
        return {};
    }

    if (item->DefIndex() != ItemDefIndex::Spray)
    {
        assert(false);
        return {};
    }

    // create an unsealed spray based on the sealed one
    ItemDesc temp = item->GetDesc();
    temp.defIndex = ItemDefIndex::SprayPaint;
    Item &unsealed = CreateItem(modify, std::move(temp));
    uint64_t unsealedId = unsealed.FullIdFor(AccountId());

    // remove the sealed spray from our inventory
    DestroyItem(modify, item);

    // equip the new spray, this will also unequip the old one if we had one
    EquipItem(modify, unsealedId, 0, LoadoutSlotGraffiti);

    // remove this to have unlimited sprays
    modify.SetItemAttribute(unsealed, AttributeDefIndex::SpraysRemaining, 50u);

    return FinishChanges(modify, k_EGCItemCustomizationNotification_GraffitiUnseal, { unsealedId });
}

InventoryChangeMessages Inventory::UnlockCrate(uint64_t crateId, uint64_t keyId)
{
    Item *crate = FindItem(crateId);
    if (!crate)
    {
        assert(false);
        return {};
    }

    // CASE OPENING
    CaseOpening caseOpening{ m_itemSchema };

    ItemDesc temp;
    if (!caseOpening.SelectItemFromCrate(crate->DefIndex(), temp))
    {
        assert(false);
        return {};
    }

    InventoryModify modify;
    Item &item = CreateItem(modify, std::move(temp));
    uint64_t itemId = item.FullIdFor(AccountId());

    if (GetConfig().m_destroyUsedItems)
    {
        assert(keyId != itemId);
        DestroyItem(modify, crate);
        DestroyItemById(modify, keyId);
    }

    return FinishChanges(modify, k_EGCItemCustomizationNotification_UnlockCrate, { itemId });
}

InventoryChangeMessages Inventory::SetItemPositions(
    const CMsgSetItemPositions &message,
    std::vector<CMsgItemAcknowledged> &acknowledgements)
{
    for (const CMsgSetItemPositions_ItemPosition &position : message.item_positions())
    {
        assert(position.item_id() || position.legacy_item_id());
        uint64_t itemId = position.has_item_id() ? position.item_id() : ComposeItemId(AccountId(), position.legacy_item_id());
        if (!FindItem(itemId))
        {
            assert(false);
            return {};
        }
    }

    InventoryModify modify;

    for (const CMsgSetItemPositions_ItemPosition &position : message.item_positions())
    {
        uint64_t itemId = position.has_item_id() ? position.item_id() : ComposeItemId(AccountId(), position.legacy_item_id());
        Item *item = FindItem(itemId);

        CMsgItemAcknowledged &acknowledgement = acknowledgements.emplace_back();
        item->ToEconItemPreviewDataBlock(*acknowledgement.mutable_iteminfo(), AccountId());

        Platform::Print("SetItemPositions: {} --> {}\n", itemId, position.position());
        modify.SetItemInventory(*item, position.position());
    }

    return FinishChanges(modify);
}

static AttributeDefIndex StickerAttributeForSlot(AttributeDefIndex defIndex, uint32_t slot)
{
    // offset by id, wear, scale, rotation
    uint32_t result = FromEnum(defIndex) + (slot * 4);
    return ToEnum<AttributeDefIndex>(result);
}

InventoryChangeMessages Inventory::ApplySticker(const CMsgApplySticker &message)
{
    InventoryModify modify;

    assert(message.has_sticker_item_id());
    assert(message.has_sticker_slot());
    assert(!message.has_sticker_wear());

    Item *sticker = FindItem(message.sticker_item_id());
    if (!sticker)
    {
        assert(false);
        return {};
    }

    Item *item = nullptr;
    if (!message.baseitem_defidx())
    {
        item = FindItem(message.item_item_id());
        if (!item)
        {
            assert(false);
            return {};
        }
    }

    // get the sticker kit def index
    uint32_t stickerKit = sticker->GetAttributeValue<uint32_t>(AttributeDefIndex::StickerId0);
    if (!stickerKit)
    {
        assert(false);
        return {};
    }

    if (!item)
    {
        assert(message.baseitem_defidx() && !message.item_item_id());

        ItemDesc desc{};
        m_itemSchema.GetItemDesc(ToEnum<ItemDefIndex>(message.baseitem_defidx()), ItemOriginBaseItem, UnacknowledgedInvalid, desc);
        item = &CreateItem(modify, std::move(desc));
    }
    else
    {
        assert(!message.baseitem_defidx() && message.item_item_id());
    }

    auto attributeStickerId = StickerAttributeForSlot(AttributeDefIndex::StickerId0, message.sticker_slot());
    auto attributeStickerWear = StickerAttributeForSlot(AttributeDefIndex::StickerWear0, message.sticker_slot());

    // add the sticker id attribute
    modify.SetItemAttribute(*item, attributeStickerId, stickerKit);

    // add the sticker wear attribute if this is not a patch (mikkotodo revisit...)
    if (sticker->DefIndex() != ItemDefIndex::Patch)
    {
        modify.SetItemAttribute(*item, attributeStickerWear, 0.0f);
    }

    uint64_t itemId = item->FullIdFor(AccountId());

    if (GetConfig().m_destroyUsedItems)
    {
        DestroyItem(modify, sticker);
    }

    return FinishChanges(modify, k_EGCItemCustomizationNotification_ApplySticker, { itemId });
}

static void RemoveStickerAttributes(InventoryModify &modify, Item &item, uint32_t slot)
{
    // mikkotodo rest of attribs???
    auto attributeStickerId = StickerAttributeForSlot(AttributeDefIndex::StickerId0, slot);
    auto attributeStickerWear = StickerAttributeForSlot(AttributeDefIndex::StickerWear0, slot);
    modify.RemoveItemAttributes(item, { attributeStickerId, attributeStickerWear });
}

InventoryChangeMessages Inventory::ScrapeSticker(const CMsgApplySticker &message)
{
    InventoryModify modify;
    Item *item = FindItem(message.item_item_id());
    if (!item)
    {
        assert(false);
        return {};
    }

    auto attributeStickerWear = StickerAttributeForSlot(AttributeDefIndex::StickerWear0, message.sticker_slot());

    // mikkotodo randomize
    float wearIncrement = 1.0f / 9;

    // increment the wear, if there was no war (patches) or it went over 1, remove the sticker/patch
    auto wearUpdate = modify.IncrementItemAttribute(*item, attributeStickerWear, wearIncrement, 0.0f, 1.0f);
    if (wearUpdate != AttributeIncrement::Ok)
    {
        // mikkotodo fix... should this be deduced from the item???
        EGCItemCustomizationNotification request = k_EGCItemCustomizationNotification_RemoveSticker;
        if (wearUpdate == AttributeIncrement::NoAttribute)
        {
            request = k_EGCItemCustomizationNotification_RemovePatch;
        }

        if (item->GetRarity() == Rarity::Default)
        {
            // this was a default weapon clone with a sticker so destroy the entire item
            uint64_t fakeItemId = static_cast<uint64_t>(item->DefIndex()) | ItemIdDefaultItemMask;
            DestroyItem(modify, item);
            return FinishChanges(modify, request, { fakeItemId });
        }

        // remove the sticker
        RemoveStickerAttributes(modify, *item, message.sticker_slot());

        return FinishChanges(modify, request, { item->FullIdFor(AccountId()) });
    }

    return FinishChanges(modify);
}

InventoryChangeMessages Inventory::IncrementKillCountAttribute(uint64_t itemId, uint32_t amount)
{
    Item *item = FindItem(itemId);
    if (!item)
    {
        assert(false);
        return {};
    }

    InventoryModify modify;
    modify.IncrementItemAttribute(*item, AttributeDefIndex::KillEater, static_cast<int>(amount));
    return FinishChanges(modify);
}

InventoryChangeMessages Inventory::NameItem(uint64_t nameTagId, uint64_t itemId, std::string_view name)
{
    InventoryModify modify;
    Item *item = FindItem(itemId);
    if (!item)
    {
        assert(false);
        return {};
    }

    modify.SetItemAttribute(*item, AttributeDefIndex::CustomName, std::string{ name });

    // caskets get updated here...
    if (item->DefIndex() == ItemDefIndex::Casket)
    {
        if (!item->HasAttribute(AttributeDefIndex::CasketItemsCount))
        {
            modify.SetItemAttribute(*item, AttributeDefIndex::CasketItemsCount, 0u);
        }

        uint32_t modifyTime = static_cast<uint32_t>(time(nullptr));
        modify.SetItemAttribute(*item, AttributeDefIndex::CasketModificationDate, modifyTime);
    }

    if (GetConfig().m_destroyUsedItems)
    {
        assert(nameTagId != itemId);
        DestroyItemById(modify, nameTagId);
    }

    return FinishChanges(modify, k_EGCItemCustomizationNotification_NameItem, { itemId });
}

InventoryChangeMessages Inventory::NameBaseItem(uint64_t nameTagId, uint32_t defIndex, std::string_view name)
{
    InventoryModify modify;

    ItemDesc desc{};
    m_itemSchema.GetItemDesc(ToEnum<ItemDefIndex>(defIndex), ItemOriginBaseItem, UnacknowledgedInvalid, desc);

    Item &item = CreateItem(modify, std::move(desc));
    uint64_t itemId = item.FullIdFor(AccountId());

    modify.SetItemAttribute(item, AttributeDefIndex::CustomName, std::string{ name });

    if (GetConfig().m_destroyUsedItems)
    {
        assert(nameTagId != itemId);
        DestroyItemById(modify, nameTagId);
    }

    // mikkotodo def index???
    return FinishChanges(modify, k_EGCItemCustomizationNotification_NameBaseItem, { itemId });
}

InventoryChangeMessages Inventory::RemoveItemName(uint64_t itemId)
{
    InventoryModify modify;
    Item *item = FindItem(itemId);
    if (!item)
    {
        assert(false);
        return {};
    }

    if (item->GetRarity() == Rarity::Default)
    {
        uint64_t fakeItemId = static_cast<uint64_t>(item->DefIndex()) | ItemIdDefaultItemMask;
        DestroyItem(modify, item);
        return FinishChanges(modify, k_EGCItemCustomizationNotification_RemoveItemName, { fakeItemId });
    }

    modify.RemoveItemAttributes(*item, { AttributeDefIndex::CustomName });

    return FinishChanges(modify, k_EGCItemCustomizationNotification_RemoveItemName, { item->FullIdFor(AccountId()) });
}

Item *Inventory::FindItem(uint64_t itemId)
{
    auto it = m_items.find(itemId);
    if (it != m_items.end())
    {
        return &it->second;
    }

    return nullptr;
}

static void EmbedStorageReference(InventoryModify &modify, Item &item, uint64_t storageId)
{
    uint32_t low = (storageId & UINT32_MAX);
    modify.SetItemAttribute(item, AttributeDefIndex::CasketIdLow, low);

    uint32_t high = (storageId >> 32) & UINT32_MAX;
    modify.SetItemAttribute(item, AttributeDefIndex::CasketIdHigh, high);

    modify.RemoveItemEquips(item);
}

InventoryChangeMessages Inventory::LoadCasketContents(uint64_t casketId)
{
    if (!m_clientCache.subscribed)
    {
        return {};
    }

    InventoryChangeMessages messages;

    for (const auto &[itemId, item] : m_items)
    {
        if (m_clientCache.items.contains(itemId) || GetCasketId(item) != casketId)
        {
            continue;
        }

        CSOEconItem econItem;
        item.ToCSOEconItem(econItem, AccountId(), m_itemSchema, m_oldProtocol);
        ToSingleObject(messages.client.created.emplace_back(), SOTypeItem, econItem);
        m_clientCache.items.insert(itemId);
    }

    return messages;
}

InventoryChangeMessages Inventory::CasketItemAdd(uint64_t casketId, uint64_t itemId)
{
    InventoryModify modify;
    Item *storage = FindItem(casketId);
    if (!storage)
    {
        assert(false);
        return {};
    }

    Item *target = FindItem(itemId);
    if (!target)
    {
        assert(false);
        return {};
    }

    if (storage->DefIndex() != ItemDefIndex::Casket)
    {
        assert(false);
        return {};
    }

    auto result = modify.IncrementItemAttribute(*storage, AttributeDefIndex::CasketItemsCount, 1, 1000);
    if (result == AttributeIncrement::OutOfRange)
    {
        return FinishChanges(modify, k_EGCItemCustomizationNotification_CasketTooFull, { casketId });
    }

    if (result != AttributeIncrement::Ok)
    {
        assert(false);
        return {};
    }

    uint32_t modifyTime = static_cast<uint32_t>(time(nullptr));
    modify.SetItemAttribute(*storage, AttributeDefIndex::CasketModificationDate, modifyTime);

    EmbedStorageReference(modify, *target, casketId);

    return FinishChanges(modify, k_EGCItemCustomizationNotification_CasketAdded, { casketId });
}

InventoryChangeMessages Inventory::CasketItemExtract(uint64_t casketId, uint64_t itemId)
{
    InventoryModify modify;
    Item *storage = FindItem(casketId);
    if (!storage)
    {
        assert(false);
        return {};
    }

    Item *target = FindItem(itemId);
    if (!target)
    {
        assert(false);
        return {};
    }

    if (storage->DefIndex() != ItemDefIndex::Casket)
    {
        assert(false);
        return {};
    }

    auto result = modify.IncrementItemAttribute(*storage, AttributeDefIndex::CasketItemsCount, -1, 1000);
    if (result != AttributeIncrement::Ok)
    {
        assert(false);
        return {};
    }

    uint32_t modifyTime = static_cast<uint32_t>(time(nullptr));
    modify.SetItemAttribute(*storage, AttributeDefIndex::CasketModificationDate, modifyTime);

    modify.RemoveItemAttributes(*target, { AttributeDefIndex::CasketIdLow, AttributeDefIndex::CasketIdHigh });

    return FinishChanges(modify, k_EGCItemCustomizationNotification_CasketRemoved, { casketId });
}

constexpr size_t CraftInputItemCount = 10;

// get the item set the item belongs to
static const ItemSet *GetItemSet(const Item &item, const ItemSchema &itemSchema)
{
    uint32_t paintKit = static_cast<uint32_t>(item.GetAttributeValue<float>(AttributeDefIndex::TexturePrefab));
    assert(paintKit); // FIXME: allow unpainted? why not
    return itemSchema.ItemSetFromItemAndKit(item.DefIndex(), paintKit);
}

static std::span<const LootListItem> RaritySpan(std::span<const LootListItem> items, Rarity rarity)
{
    assert(std::is_sorted(items.begin(), items.end(), [](const LootListItem &a, const LootListItem &b)
        { return a.CaseRarity() < b.CaseRarity(); }));

    auto first = items.begin();
    while (first->rarity != rarity)
    {
        first++;
    }

    auto last = first + 1;
    while (last != items.end() && last->rarity == rarity)
    {
        last++;
    }

    return { first, last };
}

static bool SelectCraftOutputItem(const Item *(&inputItems)[CraftInputItemCount], const ItemSchema &itemSchema, ItemDesc &outputDesc)
{
    size_t total = 0;
    std::span<const LootListItem> lists[CraftInputItemCount];

    // assume that the game validated these...
    Rarity rarity = ToEnum<Rarity>(FromEnum(inputItems[0]->GetRarity()) + 1u);

    // select the output item by getting all eligible ones, and then picking one
    for (size_t i = 0; i < CraftInputItemCount; i++)
    {
        const ItemSet *set = GetItemSet(*inputItems[i], itemSchema);
        if (!set)
        {
            assert(0);
            return false;
        }

        lists[i] = RaritySpan(set->items, rarity);
        total += lists[i].size();
    }

    size_t index = Random::Uint32(0, static_cast<uint32_t>(total - 1));
    const LootListItem *selected = nullptr;

    for (std::span<const LootListItem> list : lists)
    {
        if (index < list.size())
        {
            selected = &list[index];
            break;
        }

        index -= list.size();
    }

    assert(selected);

    // GetCraftOutput will set the wear as lerp(minWear, maxWear, averageWear)
    float averageWear = 0.0f;

    for (const Item *item : inputItems)
    {
        // don't bother checking if the attribute exists
        averageWear += item->GetAttributeValue<float>(AttributeDefIndex::TextureWear);
    }

    averageWear /= CraftInputItemCount;

    bool statTrak = inputItems[0]->HasAttribute(AttributeDefIndex::KillEater);

    return itemSchema.GetCraftOutput(*selected, averageWear, statTrak, outputDesc);
}

InventoryChangeMessages Inventory::CraftItem(std::span<const uint64_t> inputItemIds, uint64_t &outputItemId)
{
    if (inputItemIds.size() != CraftInputItemCount)
    {
        assert(0);
        return {};
    }

    // just resolve them all...
    const Item *inputItems[CraftInputItemCount]{};
    for (size_t i = 0; i < CraftInputItemCount; i++)
    {
        inputItems[i] = FindItem(inputItemIds[i]);
        if (!inputItems[i])
        {
            assert(0);
            return {};
        }
    }

    ItemDesc outputDesc;
    if (!SelectCraftOutputItem(inputItems, m_itemSchema, outputDesc))
    {
        assert(0);
        return {};
    }

    InventoryModify modify;

    Item &outputItem = CreateItem(modify, std::move(outputDesc));
    outputItemId = outputItem.FullIdFor(AccountId());

    if (GetConfig().m_destroyUsedItems)
    {
        for (uint64_t id : inputItemIds)
        {
            DestroyItemById(modify, id);
        }
    }

    return FinishChanges(modify);
}

InventoryChangeMessages Inventory::PurchaseItems(const std::vector<uint32_t> &defIndexes, std::vector<uint64_t> &itemIds)
{
    itemIds.clear();
    itemIds.reserve(defIndexes.size());

    InventoryModify modify;

    for (uint32_t defIndex : defIndexes)
    {
        std::vector<ItemDesc> descs;
        std::vector<ItemDesc> casketedDescs;
        m_itemSchema.GetPurchaseItemDescs(ToEnum<ItemDefIndex>(defIndex), descs, casketedDescs);

        // fucked up handling of the rio2022 caskets
        // FIXME: the tournament event id is missing!!!
        uint64_t storageId = 0;

        for (ItemDesc &desc : descs)
        {
            Item &item = CreateItem(modify, std::move(desc));
            const uint64_t itemId = item.FullIdFor(AccountId());
            itemIds.push_back(itemId);

            if (casketedDescs.size())
            {
                storageId = itemId;

                modify.SetItemAttribute(item,
                    AttributeDefIndex::CasketItemsCount,
                    static_cast<uint32_t>(casketedDescs.size()));
            }
        }

        for (ItemDesc &desc : casketedDescs)
        {
            // ack them (FIXME: do this properly)
            desc.inventory = 1;
            Item &item = CreateItem(modify, std::move(desc));
            EmbedStorageReference(modify, item, storageId);
        }
    }

    return FinishChanges(modify);
}

bool Inventory::UnequipItem(InventoryModify &modify, uint64_t itemId)
{
    uint32_t defIndex, paintKitIndex;
    if (IsDefaultItemId(itemId, defIndex, paintKitIndex))
    {
        // not supported
        assert(false);
        return false;
    }

    Item *item = FindItem(itemId);
    if (!item)
    {
        assert(false);
        return false;
    }

    modify.RemoveItemEquips(*item);

    return true;
}

// this goes through everything on purpose
void Inventory::UnequipItem(InventoryModify &modify, uint32_t classId, uint32_t slotId)
{
    // check non default items first
    for (auto &pair : m_items)
    {
        modify.RemoveItemEquip(pair.second, classId, slotId);
    }

    // check default equips, just delete the references locally
    auto predicate = [classId, slotId](const DefaultEquip &equip)
    {
        return equip.classId == classId && equip.slotId == slotId;
    };

    std::erase_if(m_defaultEquips, predicate);
}

bool Inventory::DestroyItemById(InventoryModify &modify, uint64_t itemId)
{
    auto it = m_items.find(itemId);
    if (it == m_items.end())
    {
        return false;
    }

    Item &item = it->second;

    // schizo: if this item was in a casket, decrement the casket item count
    Item *casket = FindItem(GetCasketId(item));
    if (casket && casket->DefIndex() == ItemDefIndex::Casket)
    {
        modify.IncrementItemAttribute(*casket, AttributeDefIndex::CasketItemsCount, -1);
        modify.SetItemAttribute(*casket, AttributeDefIndex::CasketModificationDate, static_cast<uint32_t>(time(nullptr)));
    }

    // schizo: if this was a casket, take all of the items out
    if (item.DefIndex() == ItemDefIndex::Casket)
    {
        for (auto &pair : m_items)
        {
            if (GetCasketId(pair.second) == itemId)
            {
                modify.RemoveItemAttributes(pair.second, { AttributeDefIndex::CasketIdLow, AttributeDefIndex::CasketIdHigh });
            }
        }
    }

    m_items.erase(it);

    RemoveCachedIcon(static_cast<uint32_t>(itemId));

    modify.MarkItemDestroyed(static_cast<uint32_t>(itemId));
    return true;
}

void Inventory::DestroyItem(InventoryModify &modify, Item *item)
{
    bool destroyed = DestroyItemById(modify, item->FullIdFor(AccountId()));
    if (!destroyed)
    {
        // how is this possible???
        assert(false);
    }
}

static bool RemoveCachedIconVersion(int version, uint32_t highId, uint32_t lowId)
{
    char path[128];

    auto result = std::format_to_n(
        path,
        sizeof(path) - 1,
        "csgo/resource/flash/econ/weapons/cached/{:x}-{:x}-{:x}.iic",
        version,
        highId,
        lowId);

    assert(result.size < sizeof(path));
    *result.out = '\0';

    if (Platform::RemoveFile(path))
    {
        Platform::Print("Deleted {}\n", path);
        return true;
    }

    return false;
}

void Inventory::RemoveCachedIcon(uint32_t lowId)
{
    uint32_t highId = HighItemIdFromAccountId(AccountId());

    if (m_iconCacheVersion >= 0)
    {
        RemoveCachedIconVersion(m_iconCacheVersion, highId, lowId);
        return;
    }

    constexpr int MinVersion = 0x6;
    constexpr int MaxVersion = 0x13;

    for (int i = MaxVersion; i >= MinVersion; i--)
    {
        if (RemoveCachedIconVersion(i, highId, lowId))
        {
            m_iconCacheVersion = i;
            break;
        }
    }
}
