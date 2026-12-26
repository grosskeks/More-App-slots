// vise_more_tiles - more phone app tiles for VISE on Larp (core 1.0.1, game 1.0.2.1)
//
// Limits in vise_core.dll 1.0.1 that this plugin raises (in-memory only):
//   * app registry: 32 entries x 0x38 at context+0x1568. The 33rd custom tile
//     fails app_add with out_of_memory. -> relocated to a 64-entry buffer.
//   * stock-screen clone collision in app_add: a second tile cloning a stock
//     screen already used by another tile is rejected. -> both `je` NOPed.
// The home grid itself is untouched: it already pages (multipage, page_size
// = the game's 16-slot grid), so tiles past the first page appear on later
// home-screen pages. Total supported custom tiles: 64.
//
// Safety: every patch site is byte-verified against the expected instruction
// for this exact core build before anything is written. If any registry site
// mismatches (different core build), the whole registry relocation is aborted
// and logged; the stock-collision NOP applies only on a unique pattern hit
// whose two jumps share one in-module target. Patches are in-memory only and
// vanish when the process exits. The stub page and buffers are intentionally
// leaked for the same reason (live code jumps into them).

#include <vise.hpp>

#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

vise::Host session(nullptr);
vise_handle_t tick{};

constexpr uint32_t kEntrySize = 0x38;
constexpr uint32_t kNumEntries = 64;
constexpr uint32_t kRegistryBytes = kNumEntries * kEntrySize; // 0xE00
constexpr uint32_t kOldRegistryBytes = 0x700;
constexpr uint32_t kMemsetRva = 0x2A8F30; // memset(dst=rcx, val=dl(0), size=r8)

uint8_t* g_core = nullptr;
uint8_t* g_registry = nullptr;  // 64 registry entries (0x38 each)
uint8_t* g_snapbuf = nullptr;   // snapshot builder scratch buffer B (0xE00)
uint8_t* g_stubs = nullptr;     // executable stub page near the core module
SIZE_T g_stub_used = 0;

bool g_done = false;
bool g_gave_up = false;
int g_retries = 0;

void mini_log(const std::string& msg)
{
    if (session)
        session.log(VISE_LOG_INFO, "[vise_more_tiles] " + msg);
}

bool write_bytes(uint8_t* dst, const uint8_t* src, SIZE_T len)
{
    DWORD old_protect = 0;
    if (!::VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &old_protect))
        return false;
    std::memcpy(dst, src, len);
    DWORD restore = 0;
    ::VirtualProtect(dst, len, old_protect, &restore);
    ::FlushInstructionCache(::GetCurrentProcess(), dst, len);
    return true;
}

bool bytes_match(const uint8_t* p, const uint8_t* exp, SIZE_T len)
{
    return std::memcmp(p, exp, len) == 0;
}

// mov dst64, imm64  -> 10 bytes
SIZE_T emit_mov_imm64(uint8_t* out, int reg, uint64_t imm)
{
    out[0] = static_cast<uint8_t>(0x48 | (reg >= 8 ? 0x01 : 0x00)); // REX.W (+B)
    out[1] = static_cast<uint8_t>(0xB8 + (reg & 7));
    std::memcpy(out + 2, &imm, 8);
    return 10;
}

// jmp rel32 -> 5 bytes; caller must have checked the range fits.
SIZE_T emit_jmp_rel32(uint8_t* out, const uint8_t* at, const uint8_t* target)
{
    const int64_t disp = (target - at) - 5;
    out[0] = 0xE9;
    const int32_t d32 = static_cast<int32_t>(disp);
    std::memcpy(out + 1, &d32, 4);
    return 5;
}

bool rel32_fits(const uint8_t* at, const uint8_t* target)
{
    const int64_t disp = (target - at) - 5;
    return disp >= INT32_MIN && disp <= INT32_MAX;
}

uint8_t* alloc_stub(SIZE_T want)
{
    want = (want + 15) & ~SIZE_T{15};
    if (!g_stubs || g_stub_used + want > 0x1000)
        return nullptr;
    uint8_t* p = g_stubs + g_stub_used;
    g_stub_used += want;
    return p;
}

// Allocate the stub page within rel32 range of the core module.
bool alloc_stub_page()
{
    const SIZE_T page = 0x1000;
    auto try_at = [&](void* addr) -> uint8_t* {
        void* m = ::VirtualAlloc(addr, page, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        return static_cast<uint8_t*>(m);
    };
    uint8_t* p = try_at(nullptr);
    if (p && rel32_fits(p, g_core) && rel32_fits(g_core, p))
    {
        g_stubs = p;
        return true;
    }
    if (p)
        ::VirtualFree(p, 0, MEM_RELEASE);
    for (uint64_t step = 1; step <= 16; ++step)
    {
        const uint64_t off = step * 0x10000000ULL;
        for (int dir = -1; dir <= 1; dir += 2)
        {
            void* hint = reinterpret_cast<void*>(
                reinterpret_cast<uintptr_t>(g_core) + dir * static_cast<int64_t>(off));
            p = try_at(hint);
            if (p && rel32_fits(p, g_core) && rel32_fits(g_core, p))
            {
                g_stubs = p;
                return true;
            }
            if (p)
                ::VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    return false;
}

struct Site {
    uint32_t rva;
    uint8_t dst;        // register 0..15 for mov imm64 stubs; 0xFF = fill-clear stub
    uint8_t extra_dst;  // second mov in stub (0xFF = none)
    uint8_t len;
    uint8_t exp[8];
};

// Registry base sites: lea/add dst, [ctx+0x1568]. extra_dst used only at
// 0x129E0D, where the loop end lives in r8 (loaded from ctx+0x1C68 earlier in
// the block, after its last other use); the stub also sets r8 = buffer end.
const Site kRegistrySites[] = {
    {0x15DB3, 3, 0xFF, 7, {0x48, 0x8D, 0x9F, 0x68, 0x15, 0x00, 0x00}},
    {0xEB1EB, 0, 0xFF, 7, {0x48, 0x8D, 0x87, 0x68, 0x15, 0x00, 0x00}},
    {0xEB3E5, 0, 0xFF, 7, {0x48, 0x8D, 0x86, 0x68, 0x15, 0x00, 0x00}},
    {0xEB4FA, 1, 0xFF, 7, {0x48, 0x8D, 0x8F, 0x68, 0x15, 0x00, 0x00}},
    {0xEF444, 8, 0xFF, 7, {0x4D, 0x8D, 0x87, 0x68, 0x15, 0x00, 0x00}},
    {0x106C50, 1, 0xFF, 7, {0x48, 0x8D, 0x8F, 0x68, 0x15, 0x00, 0x00}},
    {0x109FD5, 1, 0xFF, 7, {0x49, 0x8D, 0x8E, 0x68, 0x15, 0x00, 0x00}},
    {0x12274E, 0, 0xFF, 7, {0x48, 0x8D, 0x86, 0x68, 0x15, 0x00, 0x00}},
    {0x123058, 0, 0xFF, 7, {0x48, 0x8D, 0x87, 0x68, 0x15, 0x00, 0x00}},
    {0x123AF4, 0, 0xFF, 7, {0x49, 0x8D, 0x85, 0x68, 0x15, 0x00, 0x00}},
    {0x125BFE, 1, 0xFF, 7, {0x48, 0x81, 0xC1, 0x68, 0x15, 0x00, 0x00}},
    {0x125EBA, 10, 0xFF, 7, {0x4C, 0x8D, 0x93, 0x68, 0x15, 0x00, 0x00}},
    {0x127395, 1, 0xFF, 7, {0x49, 0x8D, 0x8E, 0x68, 0x15, 0x00, 0x00}},
    {0x12766A, 0, 0xFF, 7, {0x49, 0x8D, 0x86, 0x68, 0x15, 0x00, 0x00}},
    {0x129E0D, 0, 8, 7, {0x49, 0x8D, 0x85, 0x68, 0x15, 0x00, 0x00}},
    {0x12DCBE, 1, 0xFF, 7, {0x48, 0x81, 0xC1, 0x68, 0x15, 0x00, 0x00}},
    {0x131B8F, 1, 0xFF, 7, {0x48, 0x81, 0xC1, 0x68, 0x15, 0x00, 0x00}},
    {0x12F45E, 0, 0xFF, 8, {0x49, 0x8D, 0x84, 0x24, 0x68, 0x15, 0x00, 0x00}},
};

// Snapshot builder scratch buffer B (stack [rbp+0xE90], 0x700 bytes) sites.
const Site kSnapSites[] = {
    {0x12364D, 1, 0xFF, 7, {0x48, 0x8D, 0x8D, 0x90, 0x0E, 0x00, 0x00}},
    {0x123B07, 1, 0xFF, 7, {0x48, 0x8D, 0x8D, 0x90, 0x0E, 0x00, 0x00}},
    {0x123E7D, 3, 0xFF, 7, {0x48, 0x8D, 0x9D, 0x90, 0x0E, 0x00, 0x00}},
};

// Clear-all sites: call fill32 (unrolled zero-template copy of 32 entries).
// Replaced with a memset(0, 0xE00) tail-jump (templates at both sites are
// all-zero: built from a zeroed register).
const Site kFillSites[] = {
    {0x106C5C, 0xFF, 0xFF, 5, {0xE8, 0xEF, 0x53, 0xFF, 0xFF}},
    {0x109FE4, 0xFF, 0xFF, 5, {0xE8, 0x67, 0x20, 0xFF, 0xFF}},
};

// Registry end-pointer sites: lea dst, [base + 0x700] -> [base + 0xE00].
const uint32_t kEndSites[] = {
    0xEB1F2, 0xEB3EC, 0xEB501, 0xEF44B, 0x122758, 0x12305F, 0x123AFB,
    0x125C05, 0x125EC4, 0x12739C, 0x127671, 0x12DCC5, 0x131B96, 0x12F466,
};

// memset size sites: mov r8d, 0x700 -> mov r8d, 0xE00 (registry init,
// snapshot B memset, snapshot destination memset).
const uint32_t kSizeSites[] = {0x15DBC, 0x123647, 0x123B7B};

constexpr uint32_t kCapSite = 0x123B20; // cmp r15, 0x20 -> cmp r15, 0x40

bool verify_all_sites(std::string& why)
{
    auto check = [&](const Site* sites, SIZE_T n, const char* what) -> bool {
        for (SIZE_T i = 0; i < n; ++i)
        {
            if (!bytes_match(g_core + sites[i].rva, sites[i].exp, sites[i].len))
            {
                why = std::string(what) + " site RVA " + std::to_string(sites[i].rva) +
                      " does not match (different core build?)";
                return false;
            }
        }
        return true;
    };
    if (!check(kRegistrySites, std::size(kRegistrySites), "registry"))
        return false;
    if (!check(kSnapSites, std::size(kSnapSites), "snapshot"))
        return false;
    if (!check(kFillSites, std::size(kFillSites), "fill-clear"))
        return false;
    for (uint32_t rva : kEndSites)
    {
        const uint8_t* p = g_core + rva;
        int32_t disp = 0;
        std::memcpy(&disp, p + 3, 4);
        if (p[1] != 0x8D || disp != static_cast<int32_t>(kOldRegistryBytes))
        {
            why = "end-pointer site RVA " + std::to_string(rva) + " mismatch";
            return false;
        }
    }
    for (uint32_t rva : kSizeSites)
    {
        const uint8_t* p = g_core + rva;
        uint32_t imm = 0;
        std::memcpy(&imm, p + 2, 4);
        if (p[0] != 0x41 || p[1] != 0xB8 || imm != kOldRegistryBytes)
        {
            why = "memset-size site RVA " + std::to_string(rva) + " mismatch";
            return false;
        }
    }
    const uint8_t cap_exp[4] = {0x49, 0x83, 0xFF, 0x20};
    if (!bytes_match(g_core + kCapSite, cap_exp, 4))
    {
        why = "snapshot cap site mismatch";
        return false;
    }
    return true;
}

bool apply_stub_site(const Site& s, uint8_t* buf)
{
    uint8_t* stub = alloc_stub(32);
    if (!stub)
        return false;
    uint8_t* w = stub;
    if (s.dst == 0xFF)
    {
        // fill-clear: xor edx,edx ; mov r8d, 0xE00 ; jmp memset (tail)
        *w++ = 0x33; *w++ = 0xD2;
        *w++ = 0x41; *w++ = 0xB8;
        uint32_t sz = kRegistryBytes;
        std::memcpy(w, &sz, 4);
        w += 4;
        if (!rel32_fits(w, g_core + kMemsetRva))
            return false;
        w += emit_jmp_rel32(w, w, g_core + kMemsetRva);
    }
    else
    {
        w += emit_mov_imm64(w, s.dst, reinterpret_cast<uint64_t>(buf));
        if (s.extra_dst != 0xFF)
        {
            const uint64_t end = reinterpret_cast<uint64_t>(buf) + kRegistryBytes;
            w += emit_mov_imm64(w, s.extra_dst, end);
        }
        uint8_t* back = g_core + s.rva + s.len;
        if (!rel32_fits(w, back) || !rel32_fits(g_core + s.rva, stub))
            return false;
        w += emit_jmp_rel32(w, w, back);
    }
    for (uint8_t* q = stub; q < w; ++q)
        ;
    // Site: jmp stub ; nop pad to original length.
    uint8_t patch[8];
    patch[0] = 0xE9;
    const int32_t disp = static_cast<int32_t>((stub - (g_core + s.rva)) - 5);
    std::memcpy(patch + 1, &disp, 4);
    for (int i = 5; i < s.len; ++i)
        patch[i] = 0x90;
    return write_bytes(g_core + s.rva, patch, s.len);
}

bool patch_stock_collision()
{
    // Pattern from app_add (core 1.0.1): two `je reject` sharing one target.
    static const uint8_t kPattern[30] = {
        0x44, 0x39, 0x78, 0x24, 0x0F, 0x84, 0, 0, 0, 0,
        0x44, 0x38, 0x68, 0x33, 0x74, 0x0A,
        0x44, 0x39, 0x78, 0x28, 0x0F, 0x84, 0, 0, 0, 0,
        0x48, 0x83, 0xC0, 0x38,
    };
    const uint8_t wild[] = {6, 7, 8, 9, 22, 23, 24, 25};
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_core);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_core + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* text = nullptr;
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
    {
        const auto* cand = reinterpret_cast<const IMAGE_SECTION_HEADER*>(
            reinterpret_cast<const uint8_t*>(&nt->OptionalHeader) +
            nt->FileHeader.SizeOfOptionalHeader + i * sizeof(IMAGE_SECTION_HEADER));
        if (std::memcmp(cand->Name, ".text", 5) == 0)
        {
            text = cand;
            break;
        }
    }
    if (!text)
        return false;
    const uint8_t* begin = g_core + text->VirtualAddress;
    const SIZE_T size = text->Misc.VirtualSize;
    const uint8_t* found = nullptr;
    int hits = 0;
    for (SIZE_T i = 0; i + sizeof(kPattern) <= size; ++i)
    {
        bool ok = true;
        for (SIZE_T j = 0; j < sizeof(kPattern); ++j)
        {
            bool is_wild = false;
            for (uint8_t w8 : wild)
                if (j == w8) { is_wild = true; break; }
            if (!is_wild && begin[i + j] != kPattern[j]) { ok = false; break; }
        }
        if (ok) { found = begin + i; ++hits; }
    }
    if (hits != 1 || !found)
    {
        mini_log("stock-collision pattern found " + std::to_string(hits) +
                 " time(s); collision patch skipped");
        return false;
    }
    int32_t rel1 = 0, rel2 = 0;
    std::memcpy(&rel1, found + 6, 4);
    std::memcpy(&rel2, found + 22, 4);
    const uint8_t* t1 = found + 4 + 6 + rel1;
    const uint8_t* t2 = found + 20 + 6 + rel2;
    if (t1 != t2 || t1 < g_core || t1 >= g_core + nt->OptionalHeader.SizeOfImage)
    {
        mini_log("stock-collision jumps do not share one in-module target; skipped");
        return false;
    }
    uint8_t nops[6] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    uint8_t* je1 = const_cast<uint8_t*>(found + 4);
    uint8_t* je2 = const_cast<uint8_t*>(found + 20);
    if (!write_bytes(je1, nops, 6) || !write_bytes(je2, nops, 6))
        return false;
    char buf[160];
    std::snprintf(buf, sizeof(buf),
                  "stock-clone collision check NOPed at vise_core RVA 0x%llX; "
                  "multiple tiles may share a stock screen",
                  static_cast<unsigned long long>(found - g_core));
    mini_log(buf);
    return true;
}

// Returns: 1 patched (registry group and/or stock), 0 core not loaded yet,
// -1 core present but nothing safe to patch (logged).
int try_patch()
{
    HMODULE core_mod = ::GetModuleHandleW(L"vise_core.dll");
    if (!core_mod)
        return 0;
    g_core = reinterpret_cast<uint8_t*>(core_mod);

    const bool stock_ok = patch_stock_collision();

    std::string why;
    if (!verify_all_sites(why))
    {
        mini_log("registry patch aborted: " + why + "; tiles unchanged");
        return stock_ok ? 1 : -1;
    }

    g_registry = static_cast<uint8_t*>(::VirtualAlloc(
        nullptr, kRegistryBytes + 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_snapbuf = static_cast<uint8_t*>(::VirtualAlloc(
        nullptr, kRegistryBytes + 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_registry || !g_snapbuf || !alloc_stub_page())
    {
        mini_log("could not allocate registry/stub memory; registry unchanged");
        return stock_ok ? 1 : -1;
    }

    for (const Site& s : kRegistrySites)
        if (!apply_stub_site(s, g_registry))
        {
            mini_log("registry stub site RVA " + std::to_string(s.rva) + " failed; aborting");
            return stock_ok ? 1 : -1;
        }
    for (const Site& s : kSnapSites)
        if (!apply_stub_site(s, g_snapbuf))
        {
            mini_log("snapshot stub site RVA " + std::to_string(s.rva) + " failed; aborting");
            return stock_ok ? 1 : -1;
        }
    for (const Site& s : kFillSites)
        if (!apply_stub_site(s, g_registry))
        {
            mini_log("fill-clear site RVA " + std::to_string(s.rva) + " failed; aborting");
            return stock_ok ? 1 : -1;
        }

    // End pointers: +0x700 -> +0xE00.
    for (uint32_t rva : kEndSites)
    {
        uint32_t v = kRegistryBytes;
        if (!write_bytes(g_core + rva + 3, reinterpret_cast<uint8_t*>(&v), 4))
            return -1;
    }
    // Memset sizes: 0x700 -> 0xE00.
    for (uint32_t rva : kSizeSites)
    {
        uint32_t v = kRegistryBytes;
        if (!write_bytes(g_core + rva + 2, reinterpret_cast<uint8_t*>(&v), 4))
            return -1;
    }
    // Snapshot kept-count cap: 0x20 -> 0x40.
    uint8_t cap = static_cast<uint8_t>(kNumEntries);
    if (!write_bytes(g_core + kCapSite + 3, &cap, 1))
        return -1;

    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "phone tile capacity raised: registry relocated to %u entries "
                  "(%u in core), snapshot scratch likewise; grid multipage "
                  "shows tiles past the first page on later pages",
                  kNumEntries, kNumEntries * kEntrySize);
    mini_log(buf);
    return 1;
}

void VISE_CALL on_tick(void*, double)
{
    if (g_done || g_gave_up)
        return;
    const int r = try_patch();
    if (r > 0)
    {
        g_done = true;
        if (session.unregister_tick(tick) == VISE_OK)
            tick = {};
        return;
    }
    if (r < 0)
    {
        g_gave_up = true;
        return;
    }
    if (++g_retries == 1)
        mini_log("waiting for vise_core.dll");
    if (g_retries >= 600)
    {
        mini_log("vise_core.dll never appeared (offline host?); nothing to patch");
        g_gave_up = true;
    }
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    if (const auto status = api.check(); status != VISE_OK)
        return status;
    if (session)
        return VISE_ERR_ALREADY_REGISTERED;
    if (!host->unregister_tick || !api.has_capability("script_tick"))
        return VISE_ERR_NOT_SUPPORTED;
    if (const auto status = vise::fill_info(info, "vise_more_tiles", "1.0.0", "vise-more-tiles");
        status != VISE_OK)
        return status;

    session = api;

    const int r = try_patch();
    if (r > 0)
        g_done = true;
    else if (r < 0)
        g_gave_up = true;

    if (!g_done && !g_gave_up)
    {
        if (const auto status = api.register_tick(on_tick, nullptr, &tick); status != VISE_OK)
        {
            session = vise::Host(nullptr);
            return status;
        }
    }
    session.log(VISE_LOG_INFO, "[vise_more_tiles] loaded");
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    if (session.get() != host)
        return;
    if (tick.id != 0 || tick.generation != 0)
        session.unregister_tick(tick);
    session.log(VISE_LOG_INFO,
                "[vise_more_tiles] unloaded (in-memory tile patches stay until process exit)");
    session = vise::Host(nullptr);
    tick = {};
    g_done = false;
    g_gave_up = false;
    g_retries = 0;
}
