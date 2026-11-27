// Crimson Bridge - self-heal engine (no game dependencies).
// Used by src/heal.cpp inside the DLL (live game image, read-only) and by tools/healtest (exe on disk / memory dumps),
// so the offline test runs exactly the code the trainer runs at game start.
//
// What it does on a game build the trainer has not seen:
//  * one pass over the code: every pattern that was verified on the last verified build (bin\heal_db.json "sigs") and
//    every self-locating anchor ("anchors") is counted; a pattern heals only if its hit count equals the recorded count
//    AND the code at the hit has the same shape as a recorded fingerprint (instruction lengths/opcodes/ModRM/struct
//    offsets/constants identical; only RIP-relative displacements and relative branch targets may differ). Multi-hit
//    patterns compare the multiset of their hit shapes.
//  * StaticInfo struct layouts are read from the game's own deserializer ("<Struct>Ã¬ÂËœ <field>" strings + the lea of the
//    field address right before), so the ItemInfo field shift (itemdef_shift) and other struct offsets are verified
//    from code, not guessed.
//  * vtables are found by their RTTI type name; data globals through the RIP-relative instruction that references them.
// Nothing here writes anything.
#pragma once
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <unordered_map>
#include <algorithm>
#include <functional>
#include "json.hpp"
#include "../third_party/minhook-master/src/hde/hde64.h"

namespace heal {
using json = nlohmann::json;

inline std::string hx(uint64_t v) { char b[32]; snprintf(b, sizeof b, "0x%llX", (unsigned long long)v); return b; }
inline uint64_t unhx(const json& j) {
    if (j.is_number_unsigned() || j.is_number_integer()) return j.get<uint64_t>();
    if (j.is_string()) return std::strtoull(j.get<std::string>().c_str(), nullptr, 0);
    return 0;
}
inline std::string to_hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef"; std::string s; s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}
inline std::vector<uint8_t> from_hex(const std::string& s) {
    std::vector<uint8_t> v; v.reserve(s.size() / 2);
    auto nib = [](char c) { return c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0'; };
    for (size_t i = 0; i + 1 < s.size(); i += 2) v.push_back((uint8_t)(nib(s[i]) << 4 | nib(s[i + 1])));
    return v;
}
inline bool parse_pat(const std::string& s, std::vector<int>& out) {
    out.clear(); std::string tok;
    auto flush = [&]() -> bool {
        if (tok.empty()) return true;
        if (tok[0] == '?') out.push_back(-1);
        else { char* e = nullptr; long v = strtol(tok.c_str(), &e, 16); if (*e || v < 0 || v > 255) return false; out.push_back((int)v); }
        tok.clear(); return true;
    };
    for (char c : s) { if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { if (!flush()) return false; } else tok += c; }
    return flush() && !out.empty();
}
inline std::string norm_pat(const std::string& p) {
    std::vector<int> v; if (!parse_pat(p, v)) return p;
    std::string s; char b[4];
    for (int x : v) { if (!s.empty()) s += ' '; if (x < 0) s += "??"; else { snprintf(b, sizeof b, "%02X", x); s += b; } }
    return s;
}

// ------------------------------------------------------------------ image
struct Range { size_t rva = 0, len = 0; bool exec = false; const uint8_t* ptr = nullptr; };
struct Image {
    uintptr_t base = 0;               // absolute address of rva 0 as pointers inside the image see it
    size_t size = 0;                  // SizeOfImage
    std::vector<Range> ranges;        // readable parts, sorted by rva, adjacent same-kind parts merged
    bool (*copy)(const void* src, void* dst, size_t n) = nullptr;   // in-process: SEH-safe copy
    const Range* find(size_t rva) const {
        size_t lo = 0, hi = ranges.size();
        while (lo < hi) { size_t m = (lo + hi) / 2; if (ranges[m].rva + ranges[m].len <= rva) lo = m + 1; else hi = m; }
        return lo < ranges.size() && ranges[lo].rva <= rva ? &ranges[lo] : nullptr;
    }
    bool read(size_t rva, void* out, size_t n) const {
        const Range* r = find(rva);
        if (!r || rva + n > r->rva + r->len) {   // may straddle two merged ranges of different kinds
            uint8_t* o = (uint8_t*)out; size_t done = 0;
            while (done < n) { const Range* q = find(rva + done); if (!q) return false; size_t k = std::min(n - done, q->rva + q->len - (rva + done));
                const uint8_t* p = q->ptr + (rva + done - q->rva); if (copy) { if (!copy(p, o + done, k)) return false; } else memcpy(o + done, p, k); done += k; }
            return true;
        }
        const uint8_t* p = r->ptr + (rva - r->rva);
        if (copy) return copy(p, out, n);
        memcpy(out, p, n); return true;
    }
    bool is_exec(size_t rva) const { const Range* r = find(rva); return r && r->exec; }
    template <class T> bool rd(size_t rva, T& v) const { return read(rva, &v, sizeof v); }
    void finish() {   // sort + merge adjacent ranges of the same kind
        std::sort(ranges.begin(), ranges.end(), [](const Range& a, const Range& b) { return a.rva < b.rva; });
        std::vector<Range> m;
        for (auto& r : ranges) {
            if (!m.empty() && m.back().exec == r.exec && m.back().rva + m.back().len == r.rva && m.back().ptr + m.back().len == r.ptr) m.back().len += r.len;
            else m.push_back(r);
        }
        ranges.swap(m);
    }
};

// ------------------------------------------------------------------ instructions (HDE64)
struct Ins {
    int len = 0; bool rip = false, rel = false, modrm = false, rexw = false, rexr = false, rexb = false;
    int disp_off = 0, disp_sz = 0, imm_off = 0, imm_sz = 0;
    int64_t disp = 0; uint64_t imm = 0;
    uint8_t op = 0, op2 = 0, mod = 0, reg = 0, rm = 0, sib_base = 0;
    uint8_t b[16] = {};
};
inline bool decode(const uint8_t* code, size_t avail, Ins& o) {
    if (avail < 1) return false;
    uint8_t buf[16] = {}; memcpy(buf, code, std::min<size_t>(avail, 16));
    hde64s hs; unsigned n = hde64_disasm(buf, &hs);
    if (!n || n > 15 || (hs.flags & F_ERROR) || n > avail) return false;
    o = Ins(); o.len = (int)n; memcpy(o.b, buf, n);
    o.imm_sz = ((hs.flags & F_IMM8) ? 1 : 0) + ((hs.flags & F_IMM16) ? 2 : 0) + ((hs.flags & F_IMM32) ? 4 : 0) + ((hs.flags & F_IMM64) ? 8 : 0);
    o.disp_sz = (hs.flags & F_DISP8) ? 1 : (hs.flags & F_DISP16) ? 2 : (hs.flags & F_DISP32) ? 4 : 0;
    o.imm_off = (int)n - o.imm_sz; o.disp_off = o.imm_off - o.disp_sz;
    o.modrm = (hs.flags & F_MODRM) != 0; o.mod = hs.modrm_mod; o.reg = hs.modrm_reg; o.rm = hs.modrm_rm; o.sib_base = hs.sib_base;
    o.rexw = hs.rex_w != 0; o.rexr = hs.rex_r != 0; o.rexb = hs.rex_b != 0;
    o.op = hs.opcode; o.op2 = hs.opcode2;
    o.rip = o.modrm && o.mod == 0 && o.rm == 5 && o.disp_sz == 4;
    o.rel = (hs.flags & F_RELATIVE) != 0;
    if (o.disp_sz == 1) o.disp = (int8_t)hs.disp.disp8; else if (o.disp_sz == 2) o.disp = (int16_t)hs.disp.disp16; else if (o.disp_sz == 4) o.disp = (int32_t)hs.disp.disp32;
    if (o.imm_sz) { uint64_t v = 0; memcpy(&v, buf + o.imm_off, std::min(o.imm_sz, 8)); o.imm = v; }
    return true;
}
// relative branch / call target, or rip-relative target (address of next instruction + disp)
inline bool ins_target(const Ins& i, size_t at, size_t& out) {
    if (i.rip) { out = (size_t)((int64_t)at + i.len + i.disp); return true; }
    if (i.rel) { int64_t d = i.imm_sz == 1 ? (int8_t)i.imm : i.imm_sz == 2 ? (int16_t)i.imm : (int32_t)i.imm; out = (size_t)((int64_t)at + i.len + d); return true; }
    return false;
}
// masked bytes of one instruction for a pattern: rip disp32 and relative branch operands become ??
inline void ins_mask(const Ins& i, std::vector<int>& out) {
    for (int k = 0; k < i.len; ++k) {
        bool m = (i.rip && k >= i.disp_off && k < i.disp_off + 4) || (i.rel && k >= i.imm_off && k < i.imm_off + i.imm_sz);
        out.push_back(m ? -1 : i.b[k]);
    }
}
inline std::string pat_text(const std::vector<int>& v) {
    std::string s; char b[4];
    for (int x : v) { if (!s.empty()) s += ' '; if (x < 0) s += "??"; else { snprintf(b, sizeof b, "%02X", x); s += b; } }
    return s;
}

// ------------------------------------------------------------------ code shape compare
// TLS slot shift of the build being healed vs the verified references (all had realm flag 510). 0 = rule off (tools / old builds).
inline int64_t g_tls_shift = 0;
struct Tolerance { int64_t delta = 0, lo = 0, hi = 0; bool on() const { return delta != 0; } };
enum { V_SAME = 0, V_LAYOUT = 1, V_DIFF = 2, V_UNREADABLE = 3 };
struct Cmp { int verdict = V_UNREADABLE; int ins = 0; std::string why; };
// ref/cur: bytes from the match start. skip > 0: the reference had our own hook over its first bytes, so compare from the
// first instruction boundary >= skip (found by decoding cur). max_ins instructions or until ret/int3.
inline Cmp compare_code(const std::vector<uint8_t>& ref, const std::vector<uint8_t>& cur, int skip, int max_ins, const Tolerance* tol) {
    Cmp r; size_t o = 0; Ins a, b;
    while ((int)o < skip) { if (!decode(cur.data() + o, cur.size() - o, b)) { r.why = "undecodable start"; return r; } o += b.len; }
    std::vector<std::pair<int64_t, int64_t>> dd; int n = 0, tlsMoved = 0;
    while (n < max_ins && o + 16 <= ref.size() && o + 16 <= cur.size()) {
        bool ga = decode(ref.data() + o, ref.size() - o, a), gb = decode(cur.data() + o, cur.size() - o, b);
        char w[200];
        if (!ga || !gb) { if (n >= 4 && !ga && !gb) break; r.verdict = V_DIFF; snprintf(w, sizeof w, "instruction %d (+0x%zX) does not decode", n, o); r.why = w; r.ins = n; return r; }
        if (a.len != b.len) { r.verdict = V_DIFF; snprintf(w, sizeof w, "instruction %d (+0x%zX): length %d vs %d", n, o, a.len, b.len); r.why = w; r.ins = n; return r; }
        for (int k = 0; k < a.len; ++k) {
            const bool inDisp = a.disp_sz && k >= a.disp_off && k < a.disp_off + a.disp_sz, inImm = a.imm_sz && k >= a.imm_off;
            if (inDisp || inImm) continue;
            if (a.b[k] != b.b[k]) { r.verdict = V_DIFF; snprintf(w, sizeof w, "instruction %d (+0x%zX): opcode/operand bytes differ (%s vs %s)", n, o, to_hex(a.b, a.len).c_str(), to_hex(b.b, b.len).c_str()); r.why = w; r.ins = n; return r; }
        }
        if (a.disp_sz && !a.rip && a.disp != b.disp) dd.push_back({ a.disp, b.disp });
        if (a.imm_sz && !a.rel && a.imm != b.imm) {
            // 2026-11-26: the game's per-thread TLS block grew (3840: realm flag 510 -> 526, server flag 491 -> 507, scratch 0x250 ->
            // 0x260). A constant in the TLS slot range may differ ONLY by exactly the shift measured from this build's code.
            const int64_t sh = g_tls_shift;
            if (sh != 0 && (int64_t)a.imm >= 0x1C0 && (int64_t)a.imm <= 0x2A0 && (int64_t)b.imm - (int64_t)a.imm == sh) { ++tlsMoved; ++n; o += a.len; continue; }
            r.verdict = V_DIFF; snprintf(w, sizeof w, "instruction %d (+0x%zX): constant 0x%llX -> 0x%llX", n, o, (unsigned long long)a.imm, (unsigned long long)b.imm); r.why = w; r.ins = n; return r; }
        ++n; o += a.len;
        if (a.op == 0xCC || ((a.op == 0xC3 || a.op == 0xC2) && (o >= ref.size() || ref[o] == 0xCC))) break;   // end of function (ret + int3 padding); early returns are compared through
    }
    r.ins = n;
    if (n < 3) { r.verdict = V_UNREADABLE; r.why = "too little code to compare"; return r; }
    if (dd.empty() && tlsMoved) { char w[96]; snprintf(w, sizeof w, "same code, %d TLS slot constant(s) moved by exactly the measured shift %+lld", tlsMoved, (long long)g_tls_shift); r.verdict = V_LAYOUT; r.why = w; return r; }
    if (dd.empty()) { r.verdict = V_SAME; return r; }
    std::string s = "struct offsets differ:";
    bool tolOk = tol && tol->on();
    for (auto& d : dd) { char w[64]; snprintf(w, sizeof w, " +0x%llX->+0x%llX", (unsigned long long)d.first, (unsigned long long)d.second); s += w;
        if (!(tolOk && d.second - d.first == tol->delta && d.first >= tol->lo && d.first < tol->hi)) tolOk = false; }
    r.why = s;
    r.verdict = tolOk ? V_LAYOUT : V_DIFF;
    if (tolOk) r.why += " (exactly the detected ItemInfo field shift)";
    return r;
}
// short shape hash of the first n instructions (multi-hit patterns compare the sorted list of these)
inline uint64_t shape_hash(const Image& img, size_t rva, int n) {
    uint8_t buf[160] = {}; if (!img.read(rva, buf, sizeof buf)) return 0;
    uint64_t h = 1469598103934665603ull; size_t o = 0; Ins i;
    for (int k = 0; k < n && o + 16 <= sizeof buf; ++k) {
        if (!decode(buf + o, sizeof buf - o, i)) { h ^= 0xDEAD; break; }
        std::vector<int> m; ins_mask(i, m);
        for (int x : m) { h ^= (uint64_t)(x + 1); h *= 1099511628211ull; }
        o += i.len;
    }
    return h;
}

// ------------------------------------------------------------------ one-pass multi-pattern scan
struct ScanReq { std::vector<int> pat; int key_off = -1; int keep = 1; int cap = 65; };
struct ScanRes { int count = 0; std::vector<size_t> hits; };
inline int pick_key(const std::vector<int>& p) {
    static const uint16_t common[] = { 0x8948, 0x8B48, 0x8D48, 0x5C89, 0x245C, 0x0824, 0x1024, 0x1824, 0x2024, 0x0000, 0xCCCC, 0x5641, 0x5741,
        0x5655, 0x5756, 0x4157, 0x5441, 0x5541, 0x8B4C, 0x058B, 0x0D8B, 0xFFFF, 0x8348, 0xEC83, 0x2444, 0x244C, 0x2454, 0x2474, 0x247C, 0x246C,
        0xC48B, 0x8949, 0x8B49, 0x5441 };
    int first = -1;
    for (size_t k = 0; k + 1 < p.size(); ++k) {
        if (p[k] < 0 || p[k + 1] < 0) continue;
        if (first < 0) first = (int)k;
        const uint16_t key = (uint16_t)(p[k] | (p[k + 1] << 8)); bool c = false;
        for (auto x : common) if (x == key) { c = true; break; }
        if (!c) return (int)k;
    }
    return first;
}
// optional per-position hook for the same pass (lea-rip xrefs of the layout strings)
using PosHook = std::function<void(const uint8_t* p, size_t avail, size_t rva)>;
inline void scan_multi(const Image& img, std::vector<ScanReq>& reqs, std::vector<ScanRes>& res, const PosHook* leaHook = nullptr, bool exec_only = true) {
    res.assign(reqs.size(), ScanRes());
    std::vector<int> head(65536, -1), next(reqs.size(), -1), slow;
    for (size_t i = 0; i < reqs.size(); ++i) {
        auto& q = reqs[i]; if (q.key_off < 0) q.key_off = pick_key(q.pat);
        if (q.key_off < 0) { slow.push_back((int)i); continue; }
        const uint16_t k = (uint16_t)(q.pat[q.key_off] | (q.pat[q.key_off + 1] << 8));
        next[i] = head[k]; head[k] = (int)i;
    }
    for (auto& r : img.ranges) {
        if (exec_only && !r.exec) continue;
        const uint8_t* p = r.ptr; const size_t n = r.len;
        if (n < 2) continue;
        for (size_t i = 0; i + 1 < n; ++i) {
            if (leaHook && (p[i] == 0x48 || p[i] == 0x4C) && p[i + 1] == 0x8D && i + 7 <= n && (p[i + 2] & 0xC7) == 0x05) (*leaHook)(p + i, n - i, r.rva + i);
            int h = head[(uint16_t)(p[i] | (p[i + 1] << 8))];
            for (; h >= 0; h = next[h]) {
                const auto& q = reqs[h];
                if (i < (size_t)q.key_off) continue;
                const size_t s = i - q.key_off; const size_t L = q.pat.size();
                if (s + L > n) continue;
                size_t k = 0; for (; k < L; ++k) if (q.pat[k] >= 0 && p[s + k] != (uint8_t)q.pat[k]) break;
                if (k != L) continue;
                auto& o = res[h];
                if (o.count < q.cap) { ++o.count; if ((int)o.hits.size() < q.keep) o.hits.push_back(r.rva + s); }
            }
        }
        for (int si : slow) {   // patterns without two fixed bytes in a row (rare): plain loop
            const auto& q = reqs[si]; const size_t L = q.pat.size(); if (n < L) continue;
            for (size_t s = 0; s + L <= n; ++s) {
                size_t k = 0; for (; k < L; ++k) if (q.pat[k] >= 0 && p[s + k] != (uint8_t)q.pat[k]) break;
                if (k == L) { auto& o = res[si]; if (o.count < q.cap) { ++o.count; if ((int)o.hits.size() < q.keep) o.hits.push_back(r.rva + s); } }
            }
        }
    }
}

// find byte strings anywhere (all ranges), up to max hits each
inline std::vector<size_t> find_bytes(const Image& img, const std::string& s, int max = 8, bool exec_too = true) {
    std::vector<size_t> out; if (s.empty()) return out;
    for (auto& r : img.ranges) {
        if (!exec_too && r.exec) continue;
        const uint8_t* p = r.ptr; size_t i = 0;
        while (i + s.size() <= r.len) {
            const void* f = memchr(p + i, (uint8_t)s[0], r.len - s.size() - i + 1); if (!f) break;
            size_t pos = (const uint8_t*)f - p;
            if (memcmp(p + pos, s.data(), s.size()) == 0) { out.push_back(r.rva + pos); if ((int)out.size() >= max) return out; }
            i = pos + 1;
        }
    }
    return out;
}

// ------------------------------------------------------------------ RTTI (MSVC x64): type name -> vtable rva
inline std::map<std::string, std::vector<size_t>> rtti_vtables(const Image& img, const std::vector<std::string>& names) {
    std::map<std::string, std::vector<size_t>> out;
    std::map<uint32_t, std::string> tdOf;                 // type descriptor rva -> name
    for (auto& n : names) for (size_t s : find_bytes(img, n + std::string(1, '\0'), 4)) if (s >= 0x10) tdOf[(uint32_t)(s - 0x10)] = n;
    std::map<size_t, std::string> colOf;                  // COL rva -> name
    for (auto& r : img.ranges) {
        if (r.len < 24) continue;
        size_t a0 = (4 - (r.rva & 3)) & 3;
        for (size_t i = a0; i + 12 <= r.len; i += 4) {
            uint32_t v; memcpy(&v, r.ptr + i, 4); auto it = tdOf.find(v); if (it == tdOf.end()) continue;
            const size_t col = r.rva + i - 12; uint32_t sig = 0, off = 0, self = 0;
            if (!img.rd(col, sig) || !img.rd(col + 4, off) || !img.rd(col + 20, self)) continue;
            if (sig == 1 && off == 0 && self == col) colOf[col] = it->second;
        }
    }
    if (colOf.empty()) return out;
    std::unordered_map<uint64_t, std::string> ptrOf; for (auto& kv : colOf) ptrOf[(uint64_t)img.base + kv.first] = kv.second;
    for (auto& r : img.ranges) {
        size_t a0 = (8 - (r.rva & 7)) & 7;
        for (size_t i = a0; i + 8 <= r.len; i += 8) {
            uint64_t v; memcpy(&v, r.ptr + i, 8); if (v < img.base || v >= img.base + img.size) continue;
            auto it = ptrOf.find(v); if (it != ptrOf.end()) out[it->second].push_back(r.rva + i + 8);
        }
    }
    return out;
}

// ------------------------------------------------------------------ StaticInfo field map from the deserializer
// strings "<Struct>\xEC\x9D\x98 <field>..." ; the code does lea rdx,[reg+offset] shortly before lea r?,[rip+string].
inline std::string field_string(const std::string& st, const std::string& f) { return st + "\xEC\x9D\x98 " + f; }
struct FieldMap {
    std::map<size_t, std::string> strAt;             // string rva -> "Struct.field"
    std::map<std::string, std::vector<size_t>> xrefs; // "Struct.field" -> lea instruction rvas
    void find_strings(const Image& img, const std::vector<std::pair<std::string, std::string>>& fields) {
        for (auto& sf : fields) {
            const std::string s = field_string(sf.first, sf.second);
            for (size_t at : find_bytes(img, s, 6)) {
                uint8_t pre = 1, nx = 0; img.rd(at - 1, pre); img.rd(at + s.size(), nx);
                const bool ident = (nx >= '0' && nx <= '9') || (nx >= 'A' && nx <= 'Z') || (nx >= 'a' && nx <= 'z') || nx == '_';
                if (pre == 0 && !ident) strAt[at] = sf.first + "." + sf.second;
            }
        }
    }
    PosHook hook() {
        return [this](const uint8_t* p, size_t avail, size_t rva) {
            if (avail < 7) return; int32_t d; memcpy(&d, p + 3, 4); const size_t t = (size_t)((int64_t)rva + 7 + d);
            auto it = strAt.find(t); if (it != strAt.end()) { auto& v = xrefs[it->second]; if (v.size() < 8) v.push_back(rva); }
        };
    }
    static int64_t offset_before(const Image& img, size_t x) {
        uint8_t buf[0x48 + 16] = {}; if (x < 0x40 || !img.read(x - 0x40, buf, sizeof buf)) return -1;
        int64_t last = -1; size_t o = 0; Ins i;
        while (o < 0x40) {
            if (!decode(buf + o, sizeof buf - o, i)) { ++o; continue; }
            const int base = (i.rm == 4 ? i.sib_base : i.rm) + (i.rexb ? 8 : 0);
            const bool okBase = base == 3 || base == 5 || base == 6 || base == 7 || base >= 12;
            if (i.op == 0x8D && i.modrm && i.rexw && !i.rexr && i.reg == 2 && (i.mod == 1 || i.mod == 2) && okBase) last = i.disp;
            if (i.op == 0x8B && i.modrm && i.rexw && !i.rexr && i.reg == 2 && i.mod == 3 && okBase) last = 0;
            if (i.op == 0x89 && i.modrm && i.rexw && !i.rexb && i.rm == 2 && i.mod == 3) { const int src = i.reg + (i.rexr ? 8 : 0); if (src == 3 || src == 5 || src == 6 || src == 7 || src >= 12) last = 0; }
            o += i.len;
        }
        return last;
    }
    // majority offset over the xrefs of one field (-1 = not found)
    int64_t offset_of(const Image& img, const std::string& key) const {
        auto it = xrefs.find(key); if (it == xrefs.end()) return -1;
        std::map<int64_t, int> votes; for (size_t x : it->second) { int64_t v = offset_before(img, x); if (v >= 0) ++votes[v]; }
        int64_t best = -1; int bn = 0; for (auto& kv : votes) if (kv.second > bn) { best = kv.first; bn = kv.second; }
        return best;
    }
};

// ------------------------------------------------------------------ rip-relative references to data globals (recorder)
inline std::map<size_t, std::vector<size_t>> rip_xrefs(const Image& img, const std::set<size_t>& targets, int maxEach = 48) {
    std::map<size_t, std::vector<size_t>> out; if (targets.empty()) return out;
    const size_t lo = *targets.begin(), hi = *targets.rbegin();
    for (auto& r : img.ranges) {
        if (!r.exec || r.len < 8) continue;
        const uint8_t* p = r.ptr;
        for (size_t i = 0; i + 4 <= r.len; ++i) {
            int32_t d; memcpy(&d, p + i, 4);
            const int64_t t0 = (int64_t)(r.rva + i) + 4 + d;
            if (t0 + 4 < (int64_t)lo || t0 > (int64_t)hi) continue;
            for (int st = 7; st >= 2; --st) {           // instruction start before the disp32 (longest = keeps REX/VEX prefixes)
                if (i < (size_t)st) continue;
                Ins in; if (!decode(p + i - st, r.len - (i - st), in) || !in.rip || in.disp_off != st) continue;
                const uint8_t f0 = p[i - st], f1 = st > 2 ? p[i - st + 1] : 0;   // two REX bytes in a row: the first belongs to the previous instruction
                if (st > 2 && f0 >= 0x40 && f0 <= 0x4F && f1 >= 0x40 && f1 <= 0x4F) continue;
                const size_t t = (size_t)((int64_t)(r.rva + i - st) + in.len + in.disp);
                if (targets.count(t)) { auto& v = out[t]; if ((int)v.size() < maxEach) v.push_back(r.rva + i - st); }
                break;
            }
        }
    }
    return out;
}

// forward pattern candidates from an instruction start (masked), at instruction boundaries, 10..64 bytes
inline std::vector<std::vector<int>> forward_candidates(const Image& img, size_t start) {
    std::vector<std::vector<int>> out; uint8_t buf[96] = {}; if (!img.read(start, buf, sizeof buf)) return out;
    std::vector<int> acc; size_t o = 0; Ins i;
    while (o + 16 <= sizeof buf && acc.size() < 64) {
        if (!decode(buf + o, sizeof buf - o, i)) break;
        ins_mask(i, acc); o += i.len;
        int fixed = 0; for (int x : acc) if (x >= 0) ++fixed;
        if (acc.size() >= 10 && fixed >= 8) out.push_back(acc);
        if (i.op == 0xC3 || i.op == 0xCC) break;
    }
    return out;
}

} // namespace heal
