// Crimson Bridge - self-heal: the decision logic (shared by src/heal.cpp and tools/healtest). See heal_core.h.
// Input: an Image of the unknown build + bin\heal_db.json (fingerprints recorded on verified builds by tools\healtest record).
// Output (json): allow_patterns (gate), anchors {id: ok/rva/why}, layouts, itemdef_shift, features, per-pattern evidence.
// ACCEPT rules (never relaxed at run time):
//   unique pattern  : hit count == recorded count (1) AND code shape at the hit == a recorded fingerprint (SAME), or only
//                     struct displacements differ by exactly the ItemInfo shift detected from the deserializer (LAYOUT) and
//                     the pattern belongs to the ItemInfo-dependent group (inventory functions)
//   multi-hit 2..64 : same count AND same multiset of hit shapes (first 6 instructions)
//   0 == 0          : nothing to resolve (reload-only helper patterns that match our own hook jumps)
//   >64 both        : generic helper fragment (e.g. "4C 8B 05 ?? ?? ?? ??"), only used inside an already-found function
//   anchors         : unique pattern hit + SAME fingerprint (+ call target / expected bytes / RTTI uniqueness)
//   layouts         : every listed field found; ItemInfo may shift as one block from shift_from on, others must be identical
#pragma once
#include "heal_core.h"

namespace heal {

struct LayoutStrings {   // fast search: one memchr pass for the Korean "ÃƒÂ¬Ã‚ÂÃ‹Å“ " marker, then match struct + field names
    std::map<std::string, std::set<std::string>> want;   // struct -> fields
    void find(const Image& img, FieldMap& fm) {
        for (auto& r : img.ranges) {
            const uint8_t* p = r.ptr; size_t i = 0;
            while (i + 4 < r.len) {
                const void* f = memchr(p + i, 0xEC, r.len - i - 4); if (!f) break;
                const size_t pos = (const uint8_t*)f - p; i = pos + 1;
                if (p[pos + 1] != 0x9D || p[pos + 2] != 0x98 || p[pos + 3] != 0x20) continue;
                for (auto& sw : want) {
                    const std::string& st = sw.first; if (pos < st.size() + 1) continue;
                    if (memcmp(p + pos - st.size(), st.data(), st.size()) != 0 || p[pos - st.size() - 1] != 0) continue;
                    size_t e = pos + 4; std::string fld;
                    while (e < r.len && fld.size() < 80) { const char c = (char)p[e]; if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_') { fld += c; ++e; } else break; }
                    if (sw.second.count(fld)) fm.strAt[r.rva + pos - st.size()] = st + "." + fld;
                }
            }
        }
    }
};

struct HealOpts {
    std::set<std::string> excludeRefs;   // test: pretend these builds were never verified
    int max_ins = 20;
    bool offline = false;                // no data reads (disk image)
};

inline bool name_in(const json& names, const std::string& n) {   // "stat_commit" also matches its variants "stat_commit#alt1"...
    for (auto& x : names) if (x.is_string()) { const std::string& s = x.get_ref<const std::string&>(); if (s == n || (s.size() > n.size() + 4 && s.compare(0, n.size(), n) == 0 && s.compare(n.size(), 4, "#alt") == 0)) return true; }
    return false;
}
inline bool has_prefix_any(const json& names, const json& prefixes) {
    for (auto& x : names) if (x.is_string()) for (auto& p : prefixes) if (p.is_string() && x.get<std::string>().rfind(p.get<std::string>(), 0) == 0) return true;
    return false;
}
// newest non-excluded reference build that has an entry
inline std::vector<std::string> usable_refs(const json& refs, const HealOpts& o) {
    std::vector<std::string> v;
    for (auto it = refs.begin(); it != refs.end(); ++it) if (!o.excludeRefs.count(it.key())) v.push_back(it.key());
    std::sort(v.begin(), v.end(), [](const std::string& a, const std::string& b) { return a.size() != b.size() ? a.size() > b.size() : a > b; });
    return v;
}
inline std::vector<uint8_t> read_vec(const Image& img, size_t rva, size_t n) {
    std::vector<uint8_t> v(n); if (!img.read(rva, v.data(), n)) v.clear(); return v;
}

inline json run_heal(const Image& img, const json& db, const HealOpts& o, const std::function<void(const std::string&)>& logf = nullptr) {
    json out = { {"engine", 1}, {"refs_used", json::array()}, {"allow_patterns", json::array()}, {"sigs", json::array()},
                 {"anchors", json::object()}, {"layouts", json::object()}, {"features", json::array()} };
    auto say = [&](const std::string& s) { if (logf) logf(s); };
    std::set<std::string> allRefs;
    for (auto& s : db.value("sigs", json::array())) for (auto it = s["refs"].begin(); it != s["refs"].end(); ++it) allRefs.insert(it.key());
    for (auto& r : allRefs) if (!o.excludeRefs.count(r)) out["refs_used"].push_back(r);

    // ---- layouts: strings first (data pass), xrefs during the code pass
    FieldMap fm; LayoutStrings ls;
    const json layouts = db.value("layouts", json::object());
    for (auto it = layouts.begin(); it != layouts.end(); ++it) for (auto f = it.value()["fields"].begin(); f != it.value()["fields"].end(); ++f) ls.want[it.key()].insert(f.key());
    ls.find(img, fm);

    // ---- one code pass: sig candidates + anchor patterns + lea xrefs of the layout strings
    std::vector<ScanReq> reqs; std::vector<std::pair<int, int>> owner;   // (kind 0 sig / 1 anchor, index) ; anchors: index*16+pattern
    const json& sigs = db["sigs"]; const json& anchors = db.value("anchors", json::array());
    for (size_t i = 0; i < sigs.size(); ++i) {
        ScanReq q; if (!parse_pat(sigs[i]["pattern"].get<std::string>(), q.pat)) q.pat = { 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC };
        q.keep = 64; q.cap = 65; reqs.push_back(q); owner.push_back({ 0, (int)i });
    }
    for (size_t i = 0; i < anchors.size(); ++i) {
        const json pats = anchors[i].value("patterns", json::array());
        for (size_t k = 0; k < pats.size() && k < 16; ++k) {
            ScanReq q; if (!parse_pat(pats[k]["pat"].get<std::string>(), q.pat)) continue;
            q.keep = 2; q.cap = 65; reqs.push_back(q); owner.push_back({ 1, (int)(i * 16 + k) });
        }
    }
    std::vector<ScanRes> res;
    PosHook hk = fm.hook();
    scan_multi(img, reqs, res, fm.strAt.empty() ? nullptr : &hk, true);
    std::vector<ScanRes> sigRes(sigs.size()); std::map<int, ScanRes> ancRes;
    for (size_t k = 0; k < owner.size(); ++k) { if (owner[k].first == 0) sigRes[owner[k].second] = res[k]; else ancRes[owner[k].second] = res[k]; }

    // ---- layouts verdict
    int64_t itemShift = -1; std::string itemWhy;
    for (auto it = layouts.begin(); it != layouts.end(); ++it) {
        const std::string st = it.key(); const json& L = it.value();
        if (!L.contains("fields") || L["fields"].empty()) continue;
        const std::vector<std::string> R = usable_refs(L["fields"].begin().value(), o);
        std::string ref; for (auto& r : R) { bool all = true; for (auto f = L["fields"].begin(); f != L["fields"].end(); ++f) if (!f.value().contains(r)) all = false; if (all) { ref = r; break; } }
        json lv = { {"ok", false} };
        if (ref.empty()) { lv["why"] = "no reference build for this struct"; out["layouts"][st] = lv; continue; }
        const std::string from = L.value("shift_from", "");
        int64_t shiftFromRef = from.empty() ? -1 : L["fields"][from][ref].get<int64_t>();
        // remap (2026-11-26, game 1.0.0.3840): the struct may move field by field - it passes when every listed field is
        // found by name; the trainer then translates its 3479 offsets through "map" (heal_fo). Fields from shift_from on
        // must still move as one block (itemdef_shift users).
        const bool remap = L.value("remap", false);
        int64_t delta = 0; bool deltaSet = false; std::string bad; json fv = json::object(); json map = json::array(); int moved = 0;
        for (auto f = L["fields"].begin(); f != L["fields"].end(); ++f) {
            const int64_t want = f.value()[ref].get<int64_t>(); const int64_t got = fm.offset_of(img, st + "." + f.key());
            fv[f.key()] = { {"ref", hx(want)}, {"now", got < 0 ? json("not found") : json(hx(got))} };
            if (got < 0) { bad += " " + f.key() + " not found;"; continue; }
            if (remap) {
                const int64_t base = f.value().value("1.0.0.3479", want);   // the trainer's offsets are written for 3479
                map.push_back({ base, got, f.value().value("size", (int64_t)1), f.key() });   // [3479 offset, live offset, size, name]
                if (got != want) ++moved;
            }
            if (!from.empty() && want >= shiftFromRef) {
                if (!deltaSet) { delta = got - want; deltaSet = true; }
                if (got - want != delta) bad += " " + f.key() + " moved differently;";
            } else if (got != want && !remap) bad += " " + f.key() + " " + hx(want) + "->" + hx(got) + ";";
        }
        lv["fields"] = fv; lv["ref"] = ref;
        if (remap) { lv["map"] = map; lv["remap"] = true; }
        if (bad.empty()) {
            lv["ok"] = true;
            if (remap && moved) lv["why_remap"] = std::to_string(moved) + " field(s) moved - offsets are translated by name";
            if (!from.empty()) {
                const int64_t refShift = L.value("itemdef_shift", json::object()).value(ref, (int64_t)0);
                lv["block_shift"] = delta; lv["itemdef_shift"] = refShift + delta;
                if (st == "ItemInfo") itemShift = refShift + delta;
                lv["why"] = delta ? "fields from " + from + " moved " + (delta > 0 ? "+" : "") + std::to_string(delta) + " as one block (vs " + ref + ")" : "identical to " + ref;
            } else lv["why"] = "identical to " + ref;
        } else { lv["why"] = "struct layout changed:" + bad; if (st == "ItemInfo") itemWhy = lv["why"]; }
        out["layouts"][st] = lv;
    }
    out["itemdef_shift"] = itemShift >= 0 ? json(itemShift) : json(nullptr);
    // tolerance for ItemInfo users (inventory functions): displacement +delta from the shift field on
    Tolerance tolItem;
    if (layouts.contains("ItemInfo") && out["layouts"].contains("ItemInfo") && out["layouts"]["ItemInfo"].value("ok", false)) {
        const json& lv = out["layouts"]["ItemInfo"]; const std::string ref = lv["ref"];
        tolItem.delta = lv.value("block_shift", (int64_t)0);
        tolItem.lo = layouts["ItemInfo"]["fields"][layouts["ItemInfo"].value("shift_from", "")][ref].get<int64_t>();
        tolItem.hi = layouts["ItemInfo"].value("row", (int64_t)0x280);
    }
    const json layoutDeps = db.value("gate_layout_deps", json::object());

    // ---- sig verdicts
    std::map<std::string, size_t> firstHitByName;   // name -> rva (for call_to checks)
    int healed = 0, off = 0;
    for (size_t i = 0; i < sigs.size(); ++i) {
        const json& s = sigs[i]; const ScanRes& r = sigRes[i];
        json e = { {"pattern", s["pattern"]}, {"names", s.value("names", json::array())}, {"count", r.count >= 65 ? json("64+") : json(r.count)} };
        std::string why; int verdict = -1; std::string refUsed;
        // layout dependency
        std::string depFail;
        for (auto d = layoutDeps.begin(); d != layoutDeps.end(); ++d)
            if (has_prefix_any(s.value("names", json::array()), d.value()) && !(out["layouts"].contains(d.key()) && out["layouts"][d.key()].value("ok", false)))
                depFail = d.key() + " layout not verified";
        const std::vector<std::string> R = usable_refs(s["refs"], o);
        if (R.empty()) why = "never recorded on a verified build";
        else {
            const json& ref0 = s["refs"][R[0]]; refUsed = R[0];
            int rc = ref0.value("count", -1);
            const int nc = r.count;
            // the count must equal the count on a verified build; the newest one first, older verified builds too
            // (e.g. stat_commit: scrambled on 3479, plain again on 3527 exactly as verified on 3462)
            if (rc != nc && !(rc >= 65 && nc >= 65)) for (auto& rv : R) { const int c = s["refs"][rv].value("count", -1); if (c == nc) { rc = c; refUsed = rv; break; } }
            e["ref_count"] = rc >= 65 ? json("64+") : json(rc);
            const bool ownHook = s["pattern"].get<std::string>().rfind("E9 ?? ?? ?? ??", 0) == 0;
            if (!depFail.empty()) why = depFail;
            else if (rc >= 65 && nc >= 65) { verdict = V_SAME; why = "generic helper fragment (64+ hits on both builds)"; }
            else if (ownHook && nc == 0) { verdict = V_SAME; why = "own-hook helper: no natural hits, matches only our own hook jump after a reload"; }
            else if (rc != nc) why = "hit count " + std::to_string(nc) + " (verified builds had " + std::to_string(ref0.value("count", -1)) + ")";
            else if (nc == 0) { verdict = V_SAME; why = "no hits on either build (nothing to resolve)"; }
            else if (nc == 1) {
                const std::vector<uint8_t> cur = read_vec(img, r.hits[0], 128);
                std::string best = "no fingerprint recorded"; const bool tolerant = has_prefix_any(s.value("names", json::array()), db.value("layout_tolerant", json::array()));
                for (auto& rv : R) {
                    const json& rr = s["refs"][rv]; if (rr.value("count", -1) != 1 || !rr.contains("bytes")) continue;
                    Cmp c = compare_code(from_hex(rr["bytes"]), cur, rr.value("skip", 0), o.max_ins, tolerant ? &tolItem : nullptr);
                    if (c.verdict == V_SAME || c.verdict == V_LAYOUT) { verdict = c.verdict; refUsed = rv; why = c.verdict == V_SAME ? "same code as " + rv + " (" + std::to_string(c.ins) + " instructions)" : c.why + " vs " + rv; break; }
                    best = c.why + " (vs " + rv + ")";
                }
                if (verdict < 0) why = best;
                e["rva"] = hx(r.hits[0]);
            } else {
                std::vector<uint64_t> cur; for (size_t h : r.hits) cur.push_back(shape_hash(img, h, 6)); std::sort(cur.begin(), cur.end());
                for (auto& rv : R) {
                    const json& rr = s["refs"][rv]; if (rr.value("count", -1) != nc || !rr.contains("shapes")) continue;
                    std::vector<uint64_t> ref; for (auto& x : rr["shapes"]) ref.push_back(unhx(x)); std::sort(ref.begin(), ref.end());
                    if (ref == cur) { verdict = V_SAME; refUsed = rv; why = std::to_string(nc) + " hits, same shapes as " + rv; break; }
                    why = std::to_string(nc) + " hits but their code differs from " + rv;
                }
                if (verdict < 0 && why.empty()) why = "no shapes recorded";
            }
        }
        e["healed"] = verdict == V_SAME || verdict == V_LAYOUT; e["why"] = why; if (!refUsed.empty()) e["ref"] = refUsed;
        if (e["healed"]) { ++healed; out["allow_patterns"].push_back(s["pattern"]); if (r.count == 1) for (auto& n : s.value("names", json::array())) firstHitByName[n.get<std::string>()] = r.hits[0]; }
        else ++off;
        out["sigs"].push_back(e);
    }
    say("[heal] patterns: " + std::to_string(healed) + " healed, " + std::to_string(off) + " off");

    // ---- anchors
    std::vector<std::string> rttiNames; for (auto& a : anchors) if (a.value("kind", "") == "vtable") rttiNames.push_back(a["rtti"]);
    std::map<std::string, std::vector<size_t>> vts; if (!rttiNames.empty()) vts = rtti_vtables(img, rttiNames);
    std::map<std::string, size_t> got;
    for (int pass = 0; pass < 2; ++pass)   // "rip" anchors depend on others: second pass
    for (size_t i = 0; i < anchors.size(); ++i) {
        const json& a = anchors[i]; const std::string id = a["id"], kind = a.value("kind", "code");
        if ((kind == "rip") != (pass == 1)) continue;
        json v = { {"ok", false}, {"kind", kind} }; std::string why; size_t at = 0; bool okA = false;
        const std::vector<std::string> R = usable_refs(a.value("refs", json::object()), o);
        if (kind == "vtable") {
            auto it = vts.find(a["rtti"].get<std::string>());
            if (it == vts.end() || it->second.empty()) why = "RTTI type not found";
            else if (it->second.size() != 1) why = std::to_string(it->second.size()) + " vtables for this RTTI type";
            else { at = it->second[0]; okA = true; why = "RTTI " + a["rtti"].get<std::string>(); }
        } else if (kind == "rip") {
            auto f = got.find(a.value("from", ""));
            if (f == got.end()) why = "depends on " + a.value("from", "") + " (not healed)";
            else {
                uint8_t b[16] = {}; Ins in; const size_t ia = f->second + a.value("at", 0);
                if (!img.read(ia, b, 16) || !decode(b, 16, in) || !ins_target(in, ia, at)) why = "no rip-relative instruction at " + a.value("from", "") + "+" + hx(a.value("at", 0));
                else { okA = true; why = "decoded from " + a.value("from", "") + "+" + hx(a.value("at", 0)); }
            }
        } else {   // code / global: patterns
            std::set<size_t> cands; std::string pw; int uniq = 0;
            const json pats = a.value("patterns", json::array());
            for (size_t k = 0; k < pats.size() && k < 16; ++k) {
                auto rit = ancRes.find((int)(i * 16 + k)); if (rit == ancRes.end()) continue;
                const int want = a.value("count", 1), pick = a.value("pick", 0);   // twin functions: pick by order, gap must match
                if (rit->second.count != want || (int)rit->second.hits.size() <= pick) { pw += " pattern" + std::to_string(k) + ":" + std::to_string(rit->second.count) + " hits (want " + std::to_string(want) + ");"; continue; }
                if (want == 2 && !R.empty() && a["refs"][R[0]].contains("gap") && (int64_t)(rit->second.hits[1] - rit->second.hits[0]) != a["refs"][R[0]]["gap"].get<int64_t>()) { pw += " pattern" + std::to_string(k) + ": twin gap changed;"; continue; }
                ++uniq; size_t ins = rit->second.hits[pick] + pats[k].value("delta", 0);
                size_t gt = 0; if (kind == "global") { uint8_t b[16] = {}; Ins in; if (!img.read(ins, b, 16) || !decode(b, 16, in) || !in.rip || !ins_target(in, ins, gt)) { pw += " pattern" + std::to_string(k) + ": no rip operand;"; continue; } }
                if (kind == "global") {   // the referencing instruction and the next ones must look like the recorded site
                    bool rec = false, same = false; std::string sw;
                    for (auto& rv : R) {
                        const json sites = a["refs"][rv].value("sites", json::object()); const std::string kk = std::to_string(k);
                        if (!sites.contains(kk)) continue; rec = true;
                        Cmp c = compare_code(from_hex(sites[kk]), read_vec(img, ins, 128), 0, 8, nullptr);
                        if (c.verdict == V_SAME) { same = true; break; } sw = c.why;
                    }
                    if (rec && !same) { pw += " pattern" + std::to_string(k) + " site differs: " + sw + ";"; continue; }
                }
                if (kind == "global") { cands.insert(gt); v["site"] = hx(ins); } else cands.insert(ins);
            }
            if (cands.size() == 1) { at = *cands.begin(); okA = true; why = std::to_string(uniq) + " unique pattern(s) agree"; }
            else if (cands.empty()) why = "no unique pattern hit:" + pw;
            else why = "patterns disagree (" + std::to_string(cands.size()) + " places)";
            if (okA && kind == "code") {   // fingerprint at the anchor
                const std::vector<uint8_t> cur = read_vec(img, at + a.value("start", 0), 128); std::string best = "no fingerprint";
                bool same = false;
                for (auto& rv : R) {
                    const json& rr = a["refs"][rv]; if (!rr.contains("bytes")) continue;
                    Cmp c = compare_code(from_hex(rr["bytes"]), cur, rr.value("skip", 0), a.value("max_ins", o.max_ins), nullptr);
                    if (c.verdict == V_SAME) { same = true; why += ", same code as " + rv; break; }
                    // 2026-12-17: same code where only TLS slot constants moved by exactly the shift measured on this build is
                    // the same function (patterns already heal on this verdict; anchors refused it: ride in town, pets on 4090)
                    if (c.verdict == V_LAYOUT) { same = true; why += ", " + c.why + " vs " + rv; break; }
                    best = c.why + " (vs " + rv + ")";
                }
                if (!same) { okA = false; why = best; }
            }
            if (okA && a.contains("expect")) {
                const std::vector<uint8_t> ex = from_hex(a["expect"]); const std::vector<uint8_t> cur = read_vec(img, at, ex.size());
                if (cur != ex) { okA = false; why = "expected bytes " + a["expect"].get<std::string>() + " not at the anchor"; }
            }
            if (okA && a.contains("call_to")) {
                const std::string cn = a["call_to"]; auto c = firstHitByName.find(cn); uint8_t b[16] = {}; Ins in; size_t t = 0; const size_t ca = at - 5;
                if (c == firstHitByName.end()) { okA = false; why = "depends on " + cn + " (not healed)"; }
                else if (!img.read(ca, b, 16) || !decode(b, 16, in) || in.op != 0xE8 || !ins_target(in, ca, t) || t != c->second) { okA = false; why = "the call before is not " + cn; }
                else why += ", call before -> " + cn;
            }
        }
        if (okA && a.contains("data_section") && img.is_exec(at)) { okA = false; why = "target is in code, expected data"; }
        v["ok"] = okA; v["why"] = why; if (okA) { v["rva"] = hx(at); got[id] = at; }
        out["anchors"][id] = v;
    }
    int aok = 0; for (auto& kv : out["anchors"].items()) if (kv.value()["ok"]) ++aok;
    say("[heal] anchors: " + std::to_string(aok) + " of " + std::to_string(anchors.size()) + " healed");

    // ---- features
    for (auto& f : db.value("features", json::array())) {
        json fe = { {"id", f["id"]}, {"label", f["label"]} }; std::vector<std::string> reasons;
        for (auto& n : f.value("sigs", json::array())) {
            bool any = false, okN = false, allZero = true; std::string w;
            for (auto& e : out["sigs"]) if (name_in(e["names"], n) || name_in(e["names"], "kSig_" + n.get<std::string>())) { any = true; if (e["healed"] && e["count"] != json(0)) okN = true; else if (w.empty() && !e["healed"]) w = e["why"];
                if (!e["healed"] || e["count"] != json(0)) allZero = false; }
            // 2026-12-17: every variant has no hits here AND had none on the verified build it was compared with: that build
            // worked without this pattern (3840+ read the tables another way), so it cannot be what turns the feature off
            if (any && !okN && allZero) okN = true;
            if (any && !okN && w.empty()) w = "no verified variant finds it on this build";
            if (!any) reasons.push_back(n.get<std::string>() + ": not verified on the previous build");
            else if (!okN) reasons.push_back(n.get<std::string>() + ": " + w);
        }
        for (auto& n : f.value("anchors", json::array())) { const json& av = out["anchors"].value(n.get<std::string>(), json::object()); if (!av.value("ok", false)) reasons.push_back(n.get<std::string>() + ": " + av.value("why", "no anchor")); }
        for (auto& n : f.value("layouts", json::array())) { const json& lv = out["layouts"].value(n.get<std::string>(), json::object()); if (!lv.value("ok", false)) reasons.push_back(n.get<std::string>() + ": " + lv.value("why", "layout not checked")); }
        fe["healed"] = reasons.empty(); fe["reasons"] = reasons;
        if (f.value("quiet", false)) fe["quiet"] = true;   // research / unfinished: never in the on-screen message
        out["features"].push_back(fe);
    }
    return out;
}

} // namespace heal
