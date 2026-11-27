// Crimson Bridge - true ground height at any world x/z ("[ground]"), hand-written client module (hot-reloadable). RipXic 11/02:
// the map-marker teleport must land him EXACTLY on the ground; far pins read y = 0 and the old estimate (highest place nearby)
// once put him 1.6 km too high. Research: analysis\groundheight\REPORT.md (read-only, exe 1.0.0.3479).
//
// The game ships its whole terrain heightmap (the files its own terrain streamer game+0x37E4800 loads), chunk 0015:
//   leveldata/rootlevel/terrain/height16f/terrain_<tx>_<tz>_height_h   DDS 512x512 L16 (+mips), 1024 x 1024 m per sector (2 m grid)
//   leveldata/rootlevel/terrain/heighttable/sector_<tx>_<tz>            xml, ChaCha20 (comp 0x30): _heightOffset, _heightRange
//   ground_y = _heightOffset + _heightRange * raw / 65535, tx = floor(x / 1024), tz = floor(z / 1024), WORLD coordinates.
//   Tile layout: column u -> +x, row 0 = the +z (north) edge; u = fx * 511, v = (1 - fz) * 511 (fx, fz = 0..1 inside the tile).
//   DDS header +0x20 = stored size of mip 0: 0x80000 = raw, smaller = LZ4 block of that size at +128 (99 of 813 tiles).
//   Decryption key/nonce from Jenkins lookup3(lowercase "sector_x_z.xml", 0xC5EDE) (method: UltimateCameraMod wiki).
// Verified read-only: RipXic standing 639.09 vs terrain 639.04; a map pin with height 610.5 vs 610.64; 240 nexus statues median +0.6 m.
// TERRAIN ONLY: buildings / rocks / bridges / Abyss islands are not in it (places.cpp handles those cases).
//
// Reads only the game's own archive files (pak::ReadEntryRaw, read-only, under the pak mutex). No game memory is touched.
// The chunk 0015 file list (8.7 MB pamt, ~369k entries) is loaded once on a worker thread (ground_init); until then
// ground_terrain_y() returns false (callers fall back), so the game thread never waits on it.
// Doorways: ENGINE.CALL ground.height {x, z, local} | ground.check (player y vs terrain under him) | ground.status.
#include "common.h"
#include "trinity/game/teleport.h"
#include "trinity/game/pak.h"
#include <mutex>
#include <atomic>
#include <thread>
#include <map>
#include <vector>
#include <string>
#include <cmath>
#include <cstring>
#include <algorithm>

namespace trinity::game { bool CbWorldOrigin(float* xyz); }

namespace wb {
using trinity::game::Teleport;

struct GroundSample { float y = 0, ymax = 0; int tx = 0, tz = 0; float off = 0, range = 0; };

namespace {
constexpr int kChunk = 15;
constexpr const char* kDirHeight = "leveldata/rootlevel/terrain/height16f";
constexpr const char* kDirTable = "leveldata/rootlevel/terrain/heighttable";
constexpr int kPx = 512;
constexpr float kTile = 1024.0f;
constexpr size_t kMaxTiles = 4;

std::mutex g_gm;                       // tile + params cache
std::atomic<int> g_warm{0};            // 0 not started, 1 loading the file list, 2 ready, 3 failed
std::string g_warmErr;
int g_warmMs = 0;
struct Tile { int tx, tz; std::vector<uint16_t> h; uint64_t used; };
std::vector<Tile> g_tiles;
uint64_t g_useCtr = 0;
struct Params { bool ok; float off, range; std::string why; };
std::map<std::pair<int, int>, Params> g_params;
std::atomic<int> g_reads{0}, g_hits{0}, g_fails{0};
std::string g_lastErr;

// ---- Jenkins lookup3 hashlittle (byte-wise, little-endian) + ChaCha20 (RFC 7539 layout, counter = nonce word 0)
inline uint32_t rot(uint32_t x, int k) { return (x << k) | (x >> (32 - k)); }
uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint32_t lookup3(const uint8_t* k, size_t n, uint32_t init) {
    uint32_t a, b, c; a = b = c = 0xDEADBEEFu + (uint32_t)n + init;
    while (n > 12) {
        a += rd32(k); b += rd32(k + 4); c += rd32(k + 8);
        a -= c; a ^= rot(c, 4); c += b;  b -= a; b ^= rot(a, 6); a += c;  c -= b; c ^= rot(b, 8); b += a;
        a -= c; a ^= rot(c, 16); c += b; b -= a; b ^= rot(a, 19); a += c; c -= b; c ^= rot(b, 4); b += a;
        n -= 12; k += 12;
    }
    if (n == 0) return c;
    uint8_t t[12]{}; memcpy(t, k, n);
    a += rd32(t); b += rd32(t + 4); c += rd32(t + 8);
    c ^= b; c -= rot(b, 14); a ^= c; a -= rot(c, 11); b ^= a; b -= rot(a, 25);
    c ^= b; c -= rot(b, 16); a ^= c; a -= rot(c, 4);  b ^= a; b -= rot(a, 14); c ^= b; c -= rot(b, 24);
    return c;
}
void chacha20_xor(const uint32_t key[8], const uint32_t nonce[4], uint8_t* d, size_t n) {
    uint32_t ctr = nonce[0];
    for (size_t blk = 0; blk < n; blk += 64, ++ctr) {
        uint32_t s[16] = { 0x61707865u, 0x3320646Eu, 0x79622D32u, 0x6B206574u, key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
                           ctr, nonce[1], nonce[2], nonce[3] };
        uint32_t x[16]; memcpy(x, s, sizeof x);
        auto qr = [&](int A, int B, int C, int D) {
            x[A] += x[B]; x[D] = rot(x[D] ^ x[A], 16); x[C] += x[D]; x[B] = rot(x[B] ^ x[C], 12);
            x[A] += x[B]; x[D] = rot(x[D] ^ x[A], 8);  x[C] += x[D]; x[B] = rot(x[B] ^ x[C], 7);
        };
        for (int r = 0; r < 10; ++r) { qr(0, 4, 8, 12); qr(1, 5, 9, 13); qr(2, 6, 10, 14); qr(3, 7, 11, 15); qr(0, 5, 10, 15); qr(1, 6, 11, 12); qr(2, 7, 8, 13); qr(3, 4, 9, 14); }
        uint8_t ks[64]; for (int i = 0; i < 16; ++i) { const uint32_t v = x[i] + s[i]; memcpy(ks + 4 * i, &v, 4); }
        for (size_t i = 0; i < 64 && blk + i < n; ++i) d[blk + i] ^= ks[i];
    }
}
void pa_decrypt(const std::string& lowerName, std::vector<uint8_t>& d) {
    const uint32_t seed = lookup3(reinterpret_cast<const uint8_t*>(lowerName.data()), lowerName.size(), 0x000C5EDEu);
    const uint32_t nonce[4] = { seed, seed, seed, seed };
    const uint32_t kb = seed ^ 0x60616263u;
    static const uint32_t dx[8] = { 0, 0x0A0A0A0Au, 0x0C0C0C0Cu, 0x06060606u, 0x0E0E0E0Eu, 0x0A0A0A0Au, 0x06060606u, 0x02020202u };
    uint32_t key[8]; for (int i = 0; i < 8; ++i) key[i] = kb ^ dx[i];
    chacha20_xor(key, nonce, d.data(), d.size());
}
// ---- LZ4 block (no frame), exact output size
bool lz4_block(const uint8_t* src, size_t sn, uint8_t* dst, size_t dn) {
    size_t s = 0, d = 0;
    while (s < sn) {
        const uint8_t tok = src[s++];
        size_t lit = tok >> 4;
        if (lit == 15) { uint8_t b; do { if (s >= sn) return false; b = src[s++]; lit += b; } while (b == 255); }
        if (s + lit > sn || d + lit > dn) return false;
        memcpy(dst + d, src + s, lit); s += lit; d += lit;
        if (s >= sn) break;
        if (s + 2 > sn) return false;
        const size_t off = (size_t)src[s] | ((size_t)src[s + 1] << 8); s += 2;
        if (off == 0 || off > d) return false;
        size_t ml = tok & 15;
        if (ml == 15) { uint8_t b; do { if (s >= sn) return false; b = src[s++]; ml += b; } while (b == 255); }
        ml += 4; if (d + ml > dn) return false;
        for (size_t k = 0; k < ml; ++k) dst[d + k] = dst[d - off + k];
        d += ml;
    }
    return d == dn;
}
std::string tile_name(int tx, int tz) { return "terrain_" + std::to_string(tx) + "_" + std::to_string(tz) + "_height_h"; }
std::string sector_name(int tx, int tz) { return "sector_" + std::to_string(tx) + "_" + std::to_string(tz); }

// number after "<name>=\"" (attribute form) or after the '>' of "<name ...>" (element form)
bool xml_num(const std::string& s, const char* name, float* v) {
    const size_t p = s.find(name); if (p == std::string::npos) return false;
    size_t q = p + strlen(name);
    if (q < s.size() && s[q] == '=') q += 2; else { q = s.find('>', q); if (q == std::string::npos) return false; ++q; }
    if (q >= s.size()) return false;
    char* e = nullptr; const float f = strtof(s.c_str() + q, &e);
    if (e == s.c_str() + q || !std::isfinite(f)) return false;
    *v = f; return true;
}
// g_gm held
Params& params(int tx, int tz) {
    auto it = g_params.find({ tx, tz });
    if (it != g_params.end()) return it->second;
    Params P{ false, 0, 0, "" };
    std::vector<uint8_t> raw; uint32_t comp = 0, usize = 0;
    const std::string nm = sector_name(tx, tz);
    if (!trinity::game::pak::ReadEntryRaw(kChunk, kDirTable, nm.c_str(), raw, &comp, &usize)) P.why = "no heighttable sector " + nm + " (outside the terrain)";
    else if ((comp & 0x0F) != 0 || raw.size() != usize || raw.size() < 16 || raw.size() > 65536) P.why = "heighttable " + nm + ": unexpected storage (comp " + std::to_string(comp) + ")";
    else {
        if (comp & 0x30) pa_decrypt(nm + ".xml", raw);
        size_t b = (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) ? 3 : 0;
        const std::string s(reinterpret_cast<const char*>(raw.data()), raw.size());
        float off = 0, range = 0;
        if (raw.size() <= b || s[b] != '<' || s.find("TerrainHeightTableData") == std::string::npos) P.why = "heighttable " + nm + ": decrypt failed (not the expected xml)";
        else if (!xml_num(s, "_heightOffset", &off) || !xml_num(s, "_heightRange", &range)) P.why = "heighttable " + nm + ": no height fields";
        else if (!(range > 0.0f && range < 20000.0f && fabsf(off) < 20000.0f)) P.why = "heighttable " + nm + ": implausible values";
        else { P.ok = true; P.off = off; P.range = range; }
    }
    return g_params.emplace(std::make_pair(tx, tz), P).first->second;
}
// g_gm held
const Tile* tile(int tx, int tz, std::string* why) {
    for (auto& t : g_tiles) if (t.tx == tx && t.tz == tz) { t.used = ++g_useCtr; ++g_hits; return &t; }
    std::vector<uint8_t> raw; uint32_t comp = 0, usize = 0;
    const std::string nm = tile_name(tx, tz);
    ++g_reads;
    if (!trinity::game::pak::ReadEntryRaw(kChunk, kDirHeight, nm.c_str(), raw, &comp, &usize)) { *why = "no height tile " + nm; return nullptr; }
    if (comp & 0x30) { *why = nm + " is encrypted (unexpected)"; return nullptr; }
    uint32_t w = 0, h = 0, pff = 0, bits = 0, c0 = 0;
    if (raw.size() < 128 || memcmp(raw.data(), "DDS ", 4) != 0) { *why = nm + ": not a DDS"; return nullptr; }
    memcpy(&h, &raw[12], 4); memcpy(&w, &raw[16], 4); memcpy(&c0, &raw[0x20], 4); memcpy(&pff, &raw[0x50], 4); memcpy(&bits, &raw[0x58], 4);
    if (w != kPx || h != kPx || !(pff & 0x20000) || bits != 16) { *why = nm + ": unexpected format (" + std::to_string(w) + "x" + std::to_string(h) + ", flags " + std::to_string(pff) + ", bits " + std::to_string(bits) + ")"; return nullptr; }
    Tile T{ tx, tz, std::vector<uint16_t>(kPx * kPx), ++g_useCtr };
    const size_t mip0 = (size_t)kPx * kPx * 2;
    if (c0 == mip0 && raw.size() >= 128 + mip0) memcpy(T.h.data(), raw.data() + 128, mip0);
    else if (c0 > 0 && c0 < mip0 && raw.size() >= 128 + (size_t)c0) {
        if (!lz4_block(raw.data() + 128, c0, reinterpret_cast<uint8_t*>(T.h.data()), mip0)) { *why = nm + ": LZ4 mip 0 failed"; return nullptr; }
    } else { *why = nm + ": bad mip 0 size " + std::to_string(c0); return nullptr; }
    if (g_tiles.size() >= kMaxTiles) {
        auto lru = std::min_element(g_tiles.begin(), g_tiles.end(), [](const Tile& a, const Tile& b) { return a.used < b.used; });
        *lru = std::move(T); return &*lru;
    }
    g_tiles.push_back(std::move(T)); return &g_tiles.back();
}
void warm_run() {
    const DWORD t0 = GetTickCount();
    std::vector<uint8_t> raw; uint32_t comp = 0;
    // builds the chunk 0015 manifest + both directory indexes (the slow part), under the pak mutex
    const bool a = trinity::game::pak::ReadEntryRaw(kChunk, kDirTable, "sector_-11_-5", raw, &comp, nullptr);
    const bool b = trinity::game::pak::ReadEntryRaw(kChunk, kDirHeight, "terrain_-11_-5_height_h", raw, &comp, nullptr);
    g_warmMs = (int)(GetTickCount() - t0);
    if (a && b) { g_warm = 2; log("[ground] terrain file list ready in %d ms (chunk 0015 heighttable + height16f)", g_warmMs); }
    else { g_warmErr = std::string("terrain files not found (") + (a ? "" : "heighttable ") + (b ? "" : "height16f") + ") - marker teleport keeps the old height estimate"; g_warm = 3; log("[ground] %s", g_warmErr.c_str()); }
}
bool warm_seh() { __try { warm_run(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
void warm_start() {
    int z = 0;
    if (g_warm.compare_exchange_strong(z, 1)) std::thread([] { if (!warm_seh()) { g_warmErr = "exception while reading the file list"; g_warm = 3; } }).detach();
}
bool origin(float o[3]) { return trinity::game::CbWorldOrigin(o) && std::isfinite(o[0]) && std::isfinite(o[2]) && fabsf(o[0]) < 100000 && fabsf(o[2]) < 100000; }
}  // namespace

void ground_init() {
    std::thread([] { Sleep(4000); warm_start(); }).detach();
}

// Terrain height (WORLD x/z). y = bilinear, ymax = highest of the 4 surrounding samples (never under the ground on slopes).
// Returns false (why set) when the file list is still loading, outside the terrain, or any check fails -> callers fall back.
bool ground_terrain_y(float wx, float wz, GroundSample* out, std::string* why) {
    std::string w_; if (!why) why = &w_;
    if (!std::isfinite(wx) || !std::isfinite(wz) || fabsf(wx) > 200000 || fabsf(wz) > 200000) { *why = "bad coordinates"; return false; }
    const int st = g_warm.load();
    if (st == 0) { warm_start(); *why = "terrain file list not loaded yet (started now)"; return false; }
    if (st == 1) { *why = "terrain file list still loading"; return false; }
    if (st == 3) { *why = g_warmErr; return false; }
    const int tx = (int)floorf(wx / kTile), tz = (int)floorf(wz / kTile);
    std::lock_guard<std::mutex> lk(g_gm);
    const Params& P = params(tx, tz);
    if (!P.ok) { *why = P.why; ++g_fails; g_lastErr = *why; return false; }
    const Tile* T = tile(tx, tz, why);
    if (!T) { ++g_fails; g_lastErr = *why; return false; }
    const float fx = (wx - tx * kTile) / kTile, fz = (wz - tz * kTile) / kTile;
    const float u = std::clamp(fx * (kPx - 1), 0.0f, (float)(kPx - 1)), v = std::clamp((1.0f - fz) * (kPx - 1), 0.0f, (float)(kPx - 1));
    const int u0 = std::min(kPx - 2, (int)u), v0 = std::min(kPx - 2, (int)v);
    const float du = u - u0, dv = v - v0;
    const float a = T->h[v0 * kPx + u0], b = T->h[v0 * kPx + u0 + 1], c = T->h[(v0 + 1) * kPx + u0], d = T->h[(v0 + 1) * kPx + u0 + 1];
    const float r = a * (1 - du) * (1 - dv) + b * du * (1 - dv) + c * (1 - du) * dv + d * du * dv;
    const float rmax = std::max(std::max(a, b), std::max(c, d));
    const float k = P.range / 65535.0f;
    out->y = P.off + k * r; out->ymax = P.off + k * rmax; out->tx = tx; out->tz = tz; out->off = P.off; out->range = P.range;
    if (!std::isfinite(out->y) || out->y < -1000 || out->y > 6000) { *why = "implausible height"; return false; }
    return true;
}

static json sample_json(const GroundSample& g) {
    return { {"y", g.y}, {"ymax", g.ymax}, {"tile", { g.tx, g.tz }}, {"height_offset", g.off}, {"height_range", g.range} };
}

json ground_call(const std::string& fn, const json& a) {
    if (fn == "ground.status") {
        if (g_warm.load() == 0) warm_start();
        std::lock_guard<std::mutex> lk(g_gm);
        json tiles = json::array(); for (auto& t : g_tiles) tiles.push_back({ t.tx, t.tz });
        static const char* st[] = { "not started", "loading the file list", "ready", "failed" };
        return ok({ {"state", st[std::clamp(g_warm.load(), 0, 3)]}, {"warm_ms", g_warmMs}, {"error", g_warmErr}, {"cached_tiles", tiles},
                    {"sectors_known", g_params.size()}, {"tile_reads", g_reads.load()}, {"tile_hits", g_hits.load()}, {"fails", g_fails.load()}, {"last_error", g_lastErr},
                    {"source", "chunk 0015 leveldata/rootlevel/terrain height16f + heighttable (the game's own terrain heightmap, read-only)"} });
    }
    if (fn == "ground.height") {
        float x = a.value("x", NAN), z = a.value("z", NAN);
        if (!std::isfinite(x) || !std::isfinite(z)) return fail("BAD_ARG", "give {x, z} (WORLD; local:true for the teleport.position frame)");
        if (a.value("local", false)) { float o[3]; if (!origin(o)) return fail("NO_FRAME", "world origin not resolved"); x += o[0]; z += o[2]; }
        GroundSample g; std::string why;
        if (!ground_terrain_y(x, z, &g, &why)) return fail("NOT_READY", why);
        json j = sample_json(g); j["world_xz"] = { x, z };
        return ok(j, "terrain only (buildings, rocks, bridges and Abyss islands are not in the heightmap)");
    }
    if (fn == "ground.check") {
        float o[3], l[3];
        if (!origin(o)) return fail("NO_FRAME", "world origin not resolved");
        if (!Teleport::GetLastPosition(&l[0], &l[1], &l[2])) return fail("NOT_READY", "no player position yet");
        const float wx = l[0] + o[0], wy = l[1] + o[1], wz = l[2] + o[2];
        GroundSample g; std::string why;
        if (!ground_terrain_y(wx, wz, &g, &why)) return fail("NOT_READY", why);
        json j = sample_json(g);
        j["player_world"] = { wx, wy, wz }; j["player_minus_terrain"] = wy - g.y;
        const float d = wy - g.y;
        j["verdict"] = fabsf(d) < 0.35f ? "matches (standing on terrain)" : d > 0 ? "above the terrain (structure, rock, stairs, mounted, jumping or the Abyss)" : "below the terrain (cave / interior)";
        log("[ground] check: player world (%.2f, %.2f, %.2f) terrain %.2f (ymax %.2f) diff %+.2f", wx, wy, wz, g.y, g.ymax, d);
        return ok(j);
    }
    return fail("NOT_FOUND", "no ground call '" + fn + "'");
}
}  // namespace wb
