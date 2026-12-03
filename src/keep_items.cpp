// Crimson Bridge - "Items don't decrease" (v2, rewritten 2026-11-01 after v1 inflated inventories).
// Stackable items you give away (donations, deliveries, crafting, eating...) are topped back up.
// Runs on the game thread (Trinity's per-frame pump in teleport.cpp calls keep_items_tick after
// Inventory::Tick) and only while the trainer panel is CLOSED; closing the panel takes a fresh baseline.
//
// v1 bug: during loading screens / fast travel the inventory read back partly or fully empty, v1 thought
// everything was consumed and re-ADDED the whole stock (AddItem) - 14 times = x16000. v2 rules:
//  - never AddItem: only raise an existing, visible stack (SetQuantity) up to the remembered total;
//  - a tick where the inventory looks different in shape (storage count changed, stack count dropped by
//    more than 2, more than 10 item types dropped at once, or a type vanished) is treated as "the game
//    is busy", and the baseline is NOT trusted until 3 calm ticks in a row;
//  - after topping a type up, gains on that type are ignored for 10 s, and if the total ends up ABOVE the
//    remembered amount in that window (a hidden stack came back) the excess is taken off again;
//  - one top-up per type per 2 s at most, and a type that keeps dropping (5 top-ups in a minute) is given up.
// Only items that stack (ItemInfo _maxStackCount > 1) are kept, never gear; Quest Items + hidden storage are
// never touched.
#include "common.h"
#include <map>
#include "trinity/game/inventory.h"

// Trinity's own data files (equipment profiles, dye cache) live in the trainer's bin folder, never the game folder.
bool cb_trinity_data_path(char* out, size_t n) {
    if (!out || n < 4) return false;
    const std::string p = wb::g_cfg.root + "\\_";
    if (p.size() + 1 > n) return false;
    memcpy(out, p.c_str(), p.size() + 1);
    return true;
}

namespace wb {
using trinity::game::Inventory;

static std::atomic<bool> g_keep_on{false};
static std::mutex g_inv_ui_mtx;
std::mutex& inventory_ui_mutex() { return g_inv_ui_mtx; }

struct TypeState { int64_t base = 0; ULONGLONG restored_at = 0; int recent = 0; ULONGLONG window = 0; bool given_up = false; };
static std::map<uint16_t, TypeState> g_types;
static bool g_rebase = true;
static int g_calm = 0;
static int g_last_storages = -1, g_last_stacks = -1;
static uint64_t g_restored = 0;

void keep_items_set(bool on) { g_keep_on = on; g_rebase = true; g_calm = 0; }
bool keep_items_on() { return g_keep_on; }
uint64_t keep_items_restored() { return g_restored; }

// Quest Items and the hidden storage are never touched. Decided by the engine key, so a localised storage name
// can't let them through. Cached per storage type.
static bool excluded_storage(uint16_t stype) {
    static std::map<uint16_t, bool> cache;
    auto it = cache.find(stype); if (it != cache.end()) return it->second;
    char key[64]{};
    // An unreadable key (the storage table does not resolve on game 3850) means "not excluded", the same as 1.0.14,
    // where the name check never matched there either.
    const bool ex = Inventory::StorageKeyOfType(stype, key, sizeof key) && key[0] &&
                    (_stricmp(key, "Quest") == 0 || _stricmp(key, "InvisibleInventory") == 0);
    cache[stype] = ex;
    return ex;
}

static bool stackable(uint16_t t) {
    static std::map<uint16_t, bool> cache;
    auto it = cache.find(t); if (it != cache.end()) return it->second;
    const uintptr_t g = Inventory::FindTableGlobal("iteminfo");
    uintptr_t mgr = 0, rows = 0, def = 0; uint32_t n = 0; int64_t mx = 0;
    bool r = g && read_as(g, mgr) && mgr && read_as(mgr + 8, n) && t < n && read_as(mgr + 0x58, rows) && rows &&
             read_as(rows + 8ull * t, def) && def && read_as(def + 0x10, mx) && mx > 1;
    cache[t] = r;
    return r;
}

static bool inv_ready() {
    __try { return Inventory::Ready() && Inventory::EditsPersist(); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}


void keep_items_tick() {
    static ULONGLONG last = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - last < 300) return;
    last = now;
    if (!g_keep_on) { g_types.clear(); return; }
    { static bool said = false; if (!said) { said = true; log("[keep_items] v2 game-thread tick running"); } }
    if (overlay_visible()) { g_rebase = true; g_calm = 0; return; }          // panel open: your own edits win
    if (tx_active()) { g_calm = 0; return; }
    std::unique_lock<std::mutex> lk(g_inv_ui_mtx, std::try_to_lock);
    if (!lk) return;
    if (!inv_ready()) { g_calm = 0; return; }
    // 2026-12-03: a raw scan of type ids and quantities only. It used to rebuild the whole Items page model
    // (names, icons, categories, sorting of every stack) here every 300 ms on the game thread, which stuttered
    // with big inventories (reported on Nexus).
    static Inventory::RawStack buf[16384];
    int storages = 0;
    const int n = Inventory::ScanStacks(buf, (int)(sizeof buf / sizeof buf[0]), &storages);
    if (n < 0) { g_calm = 0; return; }

    std::map<uint16_t, int64_t> tot;
    std::map<uint16_t, const Inventory::RawStack*> where;   // the biggest visible stack of each type
    int stacks = 0, skipped = 0;
    for (int k = 0; k < n; ++k) {
        const Inventory::RawStack& it = buf[k];
        if (excluded_storage(it.storageType)) { ++skipped; continue; }
        if (it.typeId == 0xFFFF) continue;
        ++stacks;
        if (!stackable(it.typeId)) continue;
        tot[it.typeId] += it.qty;
        auto w = where.find(it.typeId);
        if (w == where.end() || it.qty > w->second->qty) where[it.typeId] = &it;
    }

    // shape check: anything that looks like a loading screen / partial read resets the calm counter
    int dropped = 0; bool vanished = false;
    for (auto& kv : g_types) {
        auto t = tot.find(kv.first);
        if (t == tot.end()) { vanished = true; continue; }
        if (t->second < kv.second.base) ++dropped;
    }
    const bool shape_changed = (g_last_storages >= 0 && storages != g_last_storages) ||
                               (g_last_stacks >= 0 && stacks < g_last_stacks - 2);
    g_last_storages = storages; g_last_stacks = stacks;
    if (g_rebase || shape_changed || vanished || dropped > 10) {
        g_calm = 0;
        if (g_rebase && !shape_changed && !vanished) {
            g_types.clear();
            for (auto& kv : tot) g_types[kv.first].base = kv.second;
            g_rebase = false;
            log("[keep_items] baseline: %d stackable item types (%d stacks in %d storages, %d in quest/hidden storage)",
                (int)tot.size(), n, storages, skipped);
        }
        return;
    }
    if (++g_calm < 3) return;                         // need 3 calm reads in a row before acting

    for (auto& kv : g_types) {
        const uint16_t t = kv.first; TypeState& s = kv.second;
        if (s.given_up) continue;
        auto tt = tot.find(t); if (tt == tot.end()) continue;
        const int64_t have = tt->second;
        auto w = where.find(t); if (w == where.end()) continue;
        if (now - s.window > 60000) { s.window = now; s.recent = 0; }
        if (have < s.base) {
            if (now - s.restored_at < 2000) continue;
            if (++s.recent > 5) { s.given_up = true; s.base = have; log("[keep_items] type %u keeps dropping - left alone", t); continue; }
            const int64_t miss = s.base - have;
            if (Inventory::SetStackQuantity(*w->second, w->second->qty + miss)) {
                s.restored_at = now; g_restored += (uint64_t)miss;
                log("[keep_items] topped up %lld of type %u (to %lld)", (long long)miss, t, (long long)s.base);
            }
        } else if (have > s.base) {
            if (now - s.restored_at < 10000) {        // a hidden stack came back right after a top-up: undo the excess
                const int64_t extra = have - s.base;
                if (w->second->qty - extra >= 1 && Inventory::SetStackQuantity(*w->second, w->second->qty - extra))
                    log("[keep_items] took back %lld duplicated of type %u", (long long)extra, t);
            } else s.base = have;                     // real gain (loot, purchase)
        }
    }
    for (auto& kv : tot) if (!g_types.count(kv.first)) g_types[kv.first].base = kv.second;   // new item types
}

}  // namespace wb
