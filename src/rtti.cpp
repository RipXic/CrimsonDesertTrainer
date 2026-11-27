// Crimson Bridge - MSVC x64 RTTI tools. Crimson Desert ships with RTTI ("pa::" classes), so any
// polymorphic object can be named from its vtable, classes can be found by name, and live instances
// can be listed by scanning the heap for their vtable pointer.
//   vtable[-1] -> CompleteObjectLocator {u32 sig=1, off, cdOff, i32 typeDescRva, i32 classDescRva, i32 selfRva}
//   TypeDescriptor {vfptr, spare, char name[] ".?AVName@ns@@"}
#include "common.h"
#include <map>
#include <algorithm>
#include <cmath>

namespace wb {

static std::mutex g_rtti_mtx;
static std::map<uintptr_t, std::string> g_vt_cache;     // vtable -> class ("" = not RTTI)

static std::string demangle(const std::string& raw) {
    // ".?AVPlayer@pa@@" -> "pa::Player" ; templates (?$) kept readable-ish
    std::string s = raw;
    if (s.rfind(".?AV", 0) == 0 || s.rfind(".?AU", 0) == 0) s = s.substr(4);
    else return raw;
    if (s.size() >= 2 && s.compare(s.size() - 2, 2, "@@") == 0) s = s.substr(0, s.size() - 2);
    if (s.find("?$") != std::string::npos) return s;   // template - leave the mangled form
    std::vector<std::string> parts; size_t st = 0;
    for (size_t i = 0; i <= s.size(); ++i) if (i == s.size() || s[i] == '@') { if (i > st) parts.push_back(s.substr(st, i - st)); st = i + 1; }
    std::string out;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) { if (!out.empty()) out += "::"; out += *it; }
    return out;
}

static bool col_of(uintptr_t vt, uintptr_t& col, uintptr_t& imgbase) {
    if (!read_as(vt - 8, col)) return false;
    uint32_t sig = 0; int32_t self = 0;
    if (!read_as(col, sig) || sig != 1 || !read_as(col + 0x14, self)) return false;
    imgbase = col - (uintptr_t)(uint32_t)self;
    return true;
}

static std::string typedesc_name(uintptr_t td) {
    char buf[256] = {};
    if (!safe_read(td + 0x10, buf, sizeof buf - 1)) return "";
    if (buf[0] != '.' || buf[1] != '?') return "";
    return buf;
}

static std::string class_of_vtable(uintptr_t vt, std::string* raw = nullptr) {
    {
        std::lock_guard<std::mutex> lk(g_rtti_mtx);
        auto it = g_vt_cache.find(vt);
        if (it != g_vt_cache.end() && !raw) return it->second;
    }
    std::string name;
    uintptr_t col, ib; int32_t tdr = 0;
    if (col_of(vt, col, ib) && read_as(col + 0x0C, tdr)) {
        std::string r = typedesc_name(ib + (uint32_t)tdr);
        if (raw) *raw = r;
        if (!r.empty()) name = demangle(r);
    }
    std::lock_guard<std::mutex> lk(g_rtti_mtx);
    g_vt_cache[vt] = name;
    return name;
}

std::string rtti_class_of(uintptr_t obj) {
    uintptr_t vt;
    if (obj < 0x10000 || !read_as(obj, vt) || vt < 0x10000) return "";
    if (module_name_of(vt).empty()) return "";
    return class_of_vtable(vt);
}

static json bases_of(uintptr_t vt) {
    json arr = json::array();
    uintptr_t col, ib; int32_t chdr = 0;
    if (!col_of(vt, col, ib) || !read_as(col + 0x10, chdr)) return arr;
    uintptr_t chd = ib + (uint32_t)chdr;
    uint32_t n = 0; int32_t bca = 0;
    if (!read_as(chd + 8, n) || !read_as(chd + 0x0C, bca) || n > 64) return arr;
    for (uint32_t i = 0; i < n; ++i) {
        int32_t bcdr = 0, tdr = 0;
        if (!read_as(ib + (uint32_t)bca + i * 4, bcdr) || !read_as(ib + (uint32_t)bcdr, tdr)) break;
        arr.push_back(demangle(typedesc_name(ib + (uint32_t)tdr)));
    }
    return arr;
}

json rtti_cmd_class(const json& a) {
    uintptr_t addr; std::string e;
    if (!eval_addr(a.value("addr", ""), addr, &e)) return fail("BAD_ADDR", e);
    uintptr_t vt = addr;
    if (!a.value("is_vtable", false) && !read_as(addr, vt)) return fail("UNREADABLE", "cannot read " + hexstr(addr));
    std::string raw, name = class_of_vtable(vt, &raw);
    if (name.empty()) return fail("NO_RTTI", hexstr(addr) + " is not a polymorphic object with RTTI (vtable " + hexstr(vt) + ")");
    uintptr_t gb = game_base();
    return ok({ {"addr", hexstr(addr)}, {"vtable", hexstr(vt)}, {"vtable_rva", hexstr(vt - gb)}, {"class", name}, {"mangled", raw}, {"bases", bases_of(vt)} });
}

// all ".?AV" type descriptor names in the game image
static void each_typedesc(const std::function<bool(uintptr_t td, const std::string& raw)>& fn) {
    size_t gsz; uintptr_t gb = game_base(&gsz);
    static const char kA[] = ".?AV", kU[] = ".?AU";
    for (auto& r : readable_regions(gb, gsz)) {
        if (r.exec) continue;
        const uint8_t* p = (const uint8_t*)r.start;
        for (size_t i = 0x10; i + 8 < r.size; i += 8) {      // TypeDescriptors are 8-aligned, name at +0x10
            const char* nm = (const char*)p + i;
            if (nm[0] != '.' || nm[1] != '?' || nm[2] != 'A' || (nm[3] != 'V' && nm[3] != 'U')) continue;
            size_t len = strnlen(nm, std::min<size_t>(255, r.size - i));
            if (len < 6 || len >= 255) continue;
            if (!fn(r.start + i - 0x10, std::string(nm, len))) return;
        }
    }
    (void)kA; (void)kU;
}

json rtti_cmd_list(const json& a) {
    std::string f = a.value("filter", ""); std::string fl = f; std::transform(fl.begin(), fl.end(), fl.begin(), ::tolower);
    size_t maxn = a.value("max", 200);
    json arr = json::array(); size_t total = 0;
    each_typedesc([&](uintptr_t, const std::string& raw) {
        std::string n = demangle(raw), nl = n; std::transform(nl.begin(), nl.end(), nl.begin(), ::tolower);
        if (!fl.empty() && nl.find(fl) == std::string::npos) return true;
        ++total; if (arr.size() < maxn) arr.push_back(n);
        return true;
    });
    return ok({ {"count", total}, {"classes", arr} });
}

// class name -> type descriptor -> complete object locators -> vtables
static std::vector<std::pair<uintptr_t, int>> vtables_for(const std::string& want, std::string& matched) {
    std::vector<std::pair<uintptr_t, int>> out;
    size_t gsz; uintptr_t gb = game_base(&gsz);
    std::vector<uintptr_t> tds;
    each_typedesc([&](uintptr_t td, const std::string& raw) {
        std::string n = demangle(raw);
        if (_stricmp(n.c_str(), want.c_str()) == 0 || _stricmp(raw.c_str(), want.c_str()) == 0) { tds.push_back(td); matched = n; }
        return true;
    });
    for (uintptr_t td : tds) {
        uint32_t tdrva = (uint32_t)(td - gb);
        auto regions = readable_regions(gb, gsz);
        for (auto& r : regions) {
            if (r.exec) continue;
            const uint8_t* p = (const uint8_t*)r.start;
            for (size_t i = 0; i + 0x18 <= r.size; i += 4) {
                uint32_t sig, tdr, self; memcpy(&sig, p + i, 4); if (sig != 1) continue;
                memcpy(&tdr, p + i + 0x0C, 4); if (tdr != tdrva) continue;
                memcpy(&self, p + i + 0x14, 4); if (self != (uint32_t)(r.start + i - gb)) continue;
                uintptr_t col = r.start + i; int32_t off; memcpy(&off, p + i + 4, 4);
                // vtable slot -1 holds &col
                for (auto& r2 : regions) {
                    if (r2.exec) continue;
                    const uint8_t* q = (const uint8_t*)r2.start;
                    for (size_t k = 0; k + 16 <= r2.size; k += 8) {
                        uint64_t v; memcpy(&v, q + k, 8);
                        if (v == col) out.push_back({ r2.start + k + 8, off });
                    }
                }
            }
        }
    }
    return out;
}

json rtti_cmd_find(const json& a) {
    std::string name = a.value("name", "");
    if (name.empty()) return fail("MISSING_ARG", "name is required (e.g. pa::ClientPlayer or a substring from RTTI.LIST)");
    std::string matched;
    auto v = vtables_for(name, matched);
    if (v.empty()) return fail("NOT_FOUND", "No vtable for class '" + name + "'. Use RTTI.LIST {filter} to find the exact name.");
    json arr = json::array(); uintptr_t gb = game_base();
    for (auto& x : v) arr.push_back({ {"vtable", hexstr(x.first)}, {"rva", hexstr(x.first - gb)}, {"subobject_offset", x.second} });
    return ok({ {"class", matched}, {"vtables", arr} });
}

json rtti_cmd_instances(const json& a) {
    if (sig_gate_safe_mode() && !a.value("force", false)) return fail("SAFE_MODE", "heap-wide scans killed the game on this unverified version (2026-10-31) - pass force:true only if you accept a possible crash");
    std::vector<uintptr_t> vts;
    std::string cls;
    if (a.contains("vtable")) { uintptr_t vt; std::string e; if (!eval_addr(a["vtable"].get<std::string>(), vt, &e)) return fail("BAD_ADDR", e); vts.push_back(vt); }
    else {
        std::string matched; auto v = vtables_for(a.value("name", ""), matched);
        for (auto& x : v) if (x.second == 0) vts.push_back(x.first);
        if (vts.empty()) return fail("NOT_FOUND", "No primary vtable for that class.");
        cls = matched;
    }
    size_t maxn = a.value("max", 64);
    json hits = json::array(); uint64_t scanned = 0;
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t addr = (uintptr_t)si.lpMinimumApplicationAddress, top = (uintptr_t)si.lpMaximumApplicationAddress;
    while (addr < top && hits.size() < maxn) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((LPCVOID)addr, &mbi, sizeof mbi)) break;
        uintptr_t rs = (uintptr_t)mbi.BaseAddress; size_t rsz = mbi.RegionSize;
        bool rw = mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && (mbi.Protect & 0xFF) == PAGE_READWRITE && !(mbi.Protect & PAGE_GUARD);
        if (rw) {
            const uint8_t* p = (const uint8_t*)rs; scanned += rsz;
            for (size_t i = 0; i + 8 <= rsz && hits.size() < maxn; i += 8) {
                uint64_t q; memcpy(&q, p + i, 8);
                for (uintptr_t vt : vts) if (q == vt) { hits.push_back(hexstr(rs + i)); break; }
            }
        }
        addr = rs + rsz;
    }
    return ok({ {"class", cls}, {"count", hits.size()}, {"instances", hits}, {"scanned_mb", scanned >> 20} });
}

// Annotated struct dump: each qword with what it points to (class name, module+rva) and int/float views.
json rtti_cmd_dump(const json& a) {
    uintptr_t addr; std::string e;
    if (!eval_addr(a.value("addr", ""), addr, &e)) return fail("BAD_ADDR", e);
    size_t len = std::min<size_t>(a.value("len", 0x100), 0x1000);
    std::vector<uint8_t> buf(len);
    if (!safe_read(addr, buf.data(), len)) return fail("UNREADABLE", "cannot read " + hexstr(addr));
    json rows = json::array();
    std::string self = rtti_class_of(addr);
    for (size_t i = 0; i + 8 <= len; i += 8) {
        uint64_t q; memcpy(&q, &buf[i], 8);
        int32_t lo, hi; memcpy(&lo, &buf[i], 4); memcpy(&hi, &buf[i + 4], 4);
        float flo, fhi; memcpy(&flo, &buf[i], 4); memcpy(&fhi, &buf[i + 4], 4);
        json r = { {"off", hexstr(i)}, {"q", hexstr(q)} };
        std::string m = module_name_of(q);
        if (!m.empty()) { r["mod"] = m + "+" + hexstr(q - module_base(m)); std::string c = class_of_vtable(q); if (!c.empty()) r["vtable_of"] = c; }
        else if (q > 0x10000 && q < 0x7FFFFFFFFFFF) { std::string c = rtti_class_of(q); if (!c.empty()) r["ptr_to"] = c; }
        auto looks_float = [](float f) { float af = fabsf(f); return af > 1e-4f && af < 1e8f; };
        if (q < 0x10000 || (lo != 0 && hi == 0) || (hi != 0 && (uint32_t)hi < 0x10000)) { r["i32"] = { lo, hi }; }
        if (looks_float(flo) || looks_float(fhi)) r["f32"] = { flo, fhi };
        rows.push_back(r);
    }
    json d = { {"addr", hexstr(addr)}, {"rows", rows} };
    if (!self.empty()) d["class"] = self;
    return ok(d);
}

} // namespace wb
