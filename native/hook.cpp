#include "hook.hpp"

#include <windows.h>
#include <intrin.h>
#include <psapi.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace vmp {

namespace {

struct NativeContext {
    uint64_t* args;
    uint64_t* ret;
    int32_t argc;
    int32_t retc;
};
using Handler = void (*)(NativeContext*);

constexpr uint32_t kKnownBuild = 1794606036; // Xbox Series 1.0.2.1 (the image's time stamp)
constexpr uint64_t kPlayerPedId = 0x6471F11FF69D8A77ull, kGetFrameCount = 0x030EFF3E882056A7ull, kThisThread = 0x9410969FAAADA3CBull;
// Where PLAYER_PED_ID's handler is in 1.0.2.1: used only when another hook already
// replaced its first bytes, so the scan below cannot read its id.
constexpr size_t kPlayerPedIdRva = 0x4504480;

uint8_t* g_base = nullptr;
uint32_t g_build = 0;
std::unordered_map<uint64_t, void*> g_natives;
std::atomic<bool> g_ready{false};
void (*g_on_frame)() = nullptr;
std::wstring g_dir;
FILE* g_log = nullptr;
CRITICAL_SECTION g_log_lock;
DWORD g_tick_thread = 0;

IMAGE_NT_HEADERS64* nt_of(uint8_t* base) {
    return reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
}

// The layer maps the title as <layer>-image-<hash>.dll; it is also the module whose
// debug record names game_scarlett_master.pdb. The game is by far the largest of them.
bool names_game_pdb(uint8_t* base) {
    static const char kPdb[] = "game_scarlett_master.pdb";
    __try {
        auto nt = nt_of(base);
        DWORD size = nt->OptionalHeader.SizeOfImage;
        auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        if (!dir.VirtualAddress || uint64_t(dir.VirtualAddress) + dir.Size > size) return false;
        auto e = reinterpret_cast<IMAGE_DEBUG_DIRECTORY*>(base + dir.VirtualAddress);
        for (DWORD i = 0; i < dir.Size / sizeof(IMAGE_DEBUG_DIRECTORY); i++, e++) {
            DWORD rva = e->AddressOfRawData, n = e->SizeOfData;
            if (e->Type != IMAGE_DEBUG_TYPE_CODEVIEW || !rva || n <= 24 || uint64_t(rva) + n > size || memcmp(base + rva, "RSDS", 4) != 0) continue;
            auto path = reinterpret_cast<const char*>(base + rva + 24);
            size_t len = strnlen(path, n - 24);
            if (len >= sizeof(kPdb) - 1 && _stricmp(path + len - (sizeof(kPdb) - 1), kPdb) == 0) return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

uint8_t* find_game_image() {
    static const wchar_t* const prefixes[] = {L"larp-image-", L"victory-image-", L"darner-image-"};
    HMODULE mods[1024];
    DWORD need = 0;
    if (!EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) return nullptr;
    uint8_t* best = nullptr;
    DWORD best_size = 0;
    for (DWORD i = 0; i < std::min<DWORD>(need / sizeof(HMODULE), 1024); i++) {
        auto base = reinterpret_cast<uint8_t*>(mods[i]);
        wchar_t name[MAX_PATH];
        if (!GetModuleBaseNameW(GetCurrentProcess(), mods[i], name, MAX_PATH)) continue;
        bool known = names_game_pdb(base);
        for (const wchar_t* p : prefixes) known = known || _wcsnicmp(name, p, wcslen(p)) == 0;
        if (!known) continue;
        DWORD size = nt_of(base)->OptionalHeader.SizeOfImage;
        if (size > best_size) best = base, best_size = size;
    }
    return best_size >= (64u << 20) ? best : nullptr; // smaller: only the title's own DLLs are mapped so far
}

// Every native handler opens with `cmp dword [rcx+10h], 0` (argc) and a `js` to a cold
// block that writes the handler's own 64-bit id with `mov r64, imm64`. Reading the id
// back binds every native without a table of addresses.
size_t scan_natives() {
    auto nt = nt_of(g_base);
    auto& pd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    auto funcs = reinterpret_cast<RUNTIME_FUNCTION*>(g_base + pd.VirtualAddress);
    size_t count = pd.Size / sizeof(RUNTIME_FUNCTION);
    uint32_t t0 = 0, t1 = 0;
    auto sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (memcmp(sec[i].Name, ".text", 6) == 0) t0 = sec[i].VirtualAddress, t1 = t0 + sec[i].Misc.VirtualSize;
    if (!t1) return 0;
    std::unordered_map<uint64_t, int> seen;
    for (size_t i = 0; i < count; i++) {
        uint32_t begin = funcs[i].BeginAddress, end = funcs[i].EndAddress;
        if (begin < t0 || end > t1 || end - begin < 0x10) continue;
        uint8_t* f = g_base + begin;
        uint32_t len = std::min<uint32_t>(end - begin, 0x50);
        for (uint32_t o = 0; o + 4 <= len; o++) {
            if (f[o] != 0x83 || f[o + 1] != 0x79 || f[o + 2] != 0x10 || f[o + 3] != 0x00) continue;
            uint8_t* tgt = nullptr;
            for (uint32_t k = o + 4; k < o + 16 && k + 6 <= end - begin; k++) {
                if (f[k] == 0x78) { tgt = f + k + 2 + static_cast<int8_t>(f[k + 1]); break; }
                if (f[k] == 0x0F && f[k + 1] == 0x88) { tgt = f + k + 6 + *reinterpret_cast<int32_t*>(f + k + 2); break; }
            }
            if (!tgt || tgt < g_base + t0 || tgt + 24 > g_base + t1) break;
            for (int k = 0; k < 14; k++) {
                if ((tgt[k] == 0x48 || tgt[k] == 0x49) && tgt[k + 1] >= 0xB8 && tgt[k + 1] <= 0xBF) {
                    uint64_t id = *reinterpret_cast<uint64_t*>(tgt + k + 2);
                    if (++seen[id] == 1) g_natives[id] = f;
                    else g_natives.erase(id); // two handlers claim it: never bind
                    break;
                }
            }
            break;
        }
    }
    return g_natives.size();
}

// --- the tick ---------------------------------------------------------------
// Nearly every game script calls PLAYER_PED_ID each frame, on worker threads. Its
// handler is detoured and our frame function runs there once per game frame, always
// under the same game script thread (entity flags are keyed by the script thread that
// set them). The thread chosen is the one that calls on the most frames.
Handler g_orig_player_ped = nullptr, g_frame_count = nullptr, g_this_thread = nullptr;
std::atomic<bool> g_ticking{false};
int64_t g_last_frame = -1, g_elect_start = -1, g_chosen = -1, g_chosen_seen = 0;
struct Seen { int64_t id, frames, last; };
Seen g_seen[64];
int g_seen_n = 0;

int64_t call_int(Handler h) {
    uint64_t ret[4] = {};
    NativeContext ctx{nullptr, ret, 0, 1};
    h(&ctx);
    return static_cast<int64_t>(static_cast<int32_t>(ret[0]));
}

bool elected(int64_t frame, int64_t thread) {
    if (g_chosen >= 0) {
        if (thread == g_chosen) { g_chosen_seen = frame; return true; }
        if (frame - g_chosen_seen < 90) return false;
        log("game script thread %lld stopped: choosing another", static_cast<long long>(g_chosen));
        g_chosen = -1;
        g_elect_start = -1;
    }
    if (g_elect_start < 0) { g_elect_start = frame; g_seen_n = 0; }
    int at = -1;
    for (int i = 0; i < g_seen_n; i++) if (g_seen[i].id == thread) at = i;
    if (at < 0) { if (g_seen_n < 64) g_seen[g_seen_n++] = {thread, 1, frame}; }
    else if (g_seen[at].last != frame) { g_seen[at].frames++; g_seen[at].last = frame; }
    if (frame - g_elect_start < 60 || g_seen_n == 0) return false;
    int best = 0;
    for (int i = 1; i < g_seen_n; i++)
        if (g_seen[i].frames > g_seen[best].frames || (g_seen[i].frames == g_seen[best].frames && g_seen[i].id < g_seen[best].id)) best = i;
    g_chosen = g_seen[best].id;
    g_chosen_seen = frame;
    log("frames run in game script thread %lld (%d threads seen)", static_cast<long long>(g_chosen), g_seen_n);
    return g_chosen == thread;
}

// Each stage of the tick says so the first time it is reached: if the game dies in here,
// the last line of the log names the stage.
void stage(int n, const char* what, long long v = 0) {
    static bool said[8] = {};
    if (n < 8 && !said[n]) { said[n] = true; log("tick stage %d: %s (%lld)", n, what, v); }
}

bool g_fault_off = false; // the plugin is switched off: the frame function is not called again
bool g_off_pending = false; // a native the plugin cannot do without faulted: off after this frame
bool g_cleaning = false;    // the clean-up after that is running: natives answer again, but none that the plugin went off for
std::unordered_map<uint64_t, int> g_faults; // by native: how often it faulted
uint64_t g_last_fault = 0;
// The natives everything else stands on: "missing" from one of them would be read as an
// answer (every entity gone, nothing deleted, us at 0,0,0). One fault and the plugin goes off.
bool is_core(uint64_t id) {
    static const uint64_t kCore[] = {kPlayerPedId, native::kEntityExists, 0x6C660BB25792A0F9ull /* GET_ENTITY_COORDS */,
                                     native::kDeleteEntity, 0xF7D1A79123E63D77ull /* SET_ENTITY_AS_MISSION_ENTITY */,
                                     0xE2DA35F466854298ull /* IS_PED_IN_ANY_VEHICLE */, 0xE5D157829F6B52FEull /* GET_VEHICLE_PED_IS_USING */};
    return std::find(std::begin(kCore), std::end(kCore), id) != std::end(kCore);
}
const char* g_off_why = "";
void (*g_on_off)() = nullptr;
bool (*g_after_off)() = nullptr; // frames after that, while it says there is something left to undo
int g_after_left = 1200;
uint32_t g_generation = 0; // counts natives dropped (native_exists answers change)

// What we catch: the faults a wrong argument or a stale handle makes. Anything else (a stack
// overflow, a breakpoint, the C++ runtime's own) is the game's or the debugger's: passed on.
bool ours(DWORD code, bool cxx = false) {
    return code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION || code == EXCEPTION_PRIV_INSTRUCTION ||
           code == EXCEPTION_IN_PAGE_ERROR || code == EXCEPTION_INT_DIVIDE_BY_ZERO || code == EXCEPTION_DATATYPE_MISALIGNMENT ||
           (cxx && code == 0xE06D7363u); // a C++ exception of ours (an allocation that failed): only from our own frame function
}

void run_off_handler() {
    if (!g_on_off) return;
    __try { g_on_off(); } __except (ours(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { log("switching off faulted: some of what the plugin did in the game may stay"); }
}

// Switched off for good: the plugin's own clean-up runs once, on this (the tick) thread.
void switch_off(const char* why) {
    if (g_fault_off) return;
    g_fault_off = true;
    log("the plugin is off until the game restarts: %s", why);
    g_tick_thread = GetCurrentThreadId();
    g_cleaning = true; // (calls have answered nothing since the fault: without this the clean-up's would too)
    run_off_handler();
    g_cleaning = false;
}

// Frames after the plugin went off: what it had asked the game for and was not done yet (a ped
// being made) is waited for and removed, for twenty seconds at most.
void after_off() {
    if (g_after_left <= 0 || !g_after_off) return;
    --g_after_left;
    g_cleaning = true;
    __try { if (!g_after_off()) g_after_left = 0; } __except (ours(GetExceptionCode(), true) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { g_after_left = 0; }
    g_cleaning = false;
}

void tick_guarded() {
    if (g_fault_off && g_after_left <= 0) return;
    static int faults = 0, in_a_row = 0;
    volatile bool ran = false; // (read by the handler: kept in memory)
    __try {
        stage(0, "the tick native was called, reading the frame counter");
        int64_t frame = call_int(g_frame_count);
        stage(1, "frame counter read, frame", frame);
        if (frame == g_last_frame) return;
        int64_t thread = call_int(g_this_thread);
        stage(2, "script thread id read, id", thread);
        if (thread <= 0 || !elected(frame, thread)) return;
        g_last_frame = frame;
        g_tick_thread = GetCurrentThreadId();
        if (g_fault_off) { after_off(); g_tick_thread = 0; return; }
        stage(3, "first frame function call, frame", frame);
        ran = true;
        g_on_frame();
        stage(4, "first frame function returned");
        in_a_row = 0;
    } __except (ours(GetExceptionCode(), true) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        if (faults++ < 10) log("frame faulted (0x%08lX)", GetExceptionCode());
        if (ran && ++in_a_row >= 300) { g_off_why = "300 frames in a row faulted"; switch_off(g_off_why); }; // (a fault now and then over hours is not counted up)
    }
    if (g_off_pending) switch_off(g_off_why);
    g_tick_thread = 0;
}

std::atomic<bool> g_detached{false}; // the DLL is being unloaded: the detour only passes calls on
void* g_hook_target = nullptr;

void hk_player_ped_id(NativeContext* ctx) {
    bool idle = false;
    if (!g_detached.load(std::memory_order_acquire) && ctx->argc >= 0 && g_ticking.compare_exchange_strong(idle, true)) {
        tick_guarded();
        g_ticking = false;
        stage(5, "passing the first call on to the game");
        g_orig_player_ped(ctx);
        stage(6, "the game's handler returned");
        return;
    }
    g_orig_player_ped(ctx);
}

// SET_TIME_SCALE (one float). See hook.hpp. A script calls it on its own thread: atomics.
Handler g_orig_scale = nullptr;
void* g_scale_target = nullptr;
bool g_want_scale = false;
std::atomic<bool> g_scale_held{false};
std::atomic<float> g_scale_asked{1.0f};
void hk_time_scale(NativeContext* ctx) {
    float asked = 1.0f;
    if (ctx->argc < 1 || g_detached.load(std::memory_order_acquire)) { g_orig_scale(ctx); return; }
    memcpy(&asked, ctx->args, sizeof asked);
    if (asked >= 0.0f && asked <= 10.0f) g_scale_asked = asked;
    if (!g_scale_held) { g_orig_scale(ctx); return; }
    uint64_t one[2] = {};
    const float normal = 1.0f;
    memcpy(one, &normal, sizeof normal);
    NativeContext ours_{one, ctx->ret, 1, ctx->retc};
    g_orig_scale(&ours_);
}
void hook_time_scale() {
    auto it = g_natives.find(native::kSetTimeScale);
    if (it == g_natives.end()) return;
    void* target = it->second;
    MH_STATUS st = MH_CreateHook(target, reinterpret_cast<void*>(&hk_time_scale), reinterpret_cast<void**>(&g_orig_scale));
    if (st == MH_OK) {
        it->second = reinterpret_cast<void*>(g_orig_scale); // our own calls skip it
        st = MH_EnableHook(target);
        if (st != MH_OK) { it->second = target; MH_RemoveHook(target); }
    }
    if (st == MH_OK) g_scale_target = target;
    log(st == MH_OK ? "listening to what speed the game's scripts ask for" : "the game's speed cannot be listened to (%s): after a session it stays at normal", MH_StatusToString(st));
}

int call_handler(void* handler, NativeContext* ctx) {
    __try {
        reinterpret_cast<Handler>(handler)(ctx);
        return 0;
    } __except (ours(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return static_cast<int>(GetExceptionCode());
    }
}

DWORD WINAPI start_thread(void*) {
    for (int i = 0; !(g_base = find_game_image()); i++) {
        if (i == 6000) { log("no game image after 10 minutes: staying off"); return 0; }
        Sleep(100);
    }
    g_build = nt_of(g_base)->FileHeader.TimeDateStamp;
    log("game image at %p, build %u%s", g_base, g_build, g_build == kKnownBuild ? " (Xbox Series 1.0.2.1)" : " (unknown build)");
    // Another hook library on the same native (ViceHook) must finish first: it reads the
    // handler's first bytes, which our detour replaces. Ours works on top of its jump.
    wchar_t other[MAX_PATH];
    swprintf(other, MAX_PATH, L"%ls\\ViceHook.dll", g_dir.c_str());
    if (GetModuleHandleW(L"ViceHook.dll") || GetFileAttributesW(other) != INVALID_FILE_ATTRIBUTES) {
        uint8_t* f = g_build == kKnownBuild ? g_base + kPlayerPedIdRva : nullptr;
        for (int i = 0; f && i < 300 && *f != 0xE9; i++) Sleep(100);
        log(f && *f == 0xE9 ? "ViceHook is on the tick native: hooking after it" : "ViceHook did not hook within 30 s: going first");
    }
    size_t bound = scan_natives();
    log("natives bound: %zu", bound);
    auto frames = g_natives.find(kGetFrameCount), thread = g_natives.find(kThisThread);
    void* target = nullptr;
    if (auto it = g_natives.find(kPlayerPedId); it != g_natives.end()) target = it->second;
    else if (g_build == kKnownBuild) target = g_base + kPlayerPedIdRva;
    if (!target || frames == g_natives.end() || thread == g_natives.end()) { log("tick natives missing: staying off"); return 0; }
    g_frame_count = reinterpret_cast<Handler>(frames->second);
    g_this_thread = reinterpret_cast<Handler>(thread->second);
    MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) { log("MinHook did not start (%s)", MH_StatusToString(st)); return 0; }
    if (g_want_scale) hook_time_scale(); // (before any frame of ours runs: it changes g_natives)
    st = MH_CreateHook(target, reinterpret_cast<void*>(&hk_player_ped_id), reinterpret_cast<void**>(&g_orig_player_ped));
    if (st == MH_OK) g_natives[kPlayerPedId] = reinterpret_cast<void*>(g_orig_player_ped); // our own calls skip our detour (set before the game can run it)
    if (st == MH_OK) st = MH_EnableHook(target);
    if (st == MH_OK) g_hook_target = target;
    if (st != MH_OK) { log("hooking the tick failed (%s)", MH_StatusToString(st)); return 0; }
    log("tick on PLAYER_PED_ID at game+0x%llX", static_cast<unsigned long long>(static_cast<uint8_t*>(target) - g_base));
    g_ready = true;
    return 0;
}

// --- async ped creation -------------------------------------------------------
// A create native returns a task. The call needs the token the *calling* script program
// uses for the game's ped-create task type, and the task must be held strongly until it
// is done or the script runtime reclaims it. Addresses below are for 1.0.2.1 only.
constexpr size_t kPinRva = 0x381A110, kUnpinRva = 0x205D410;
constexpr uint64_t kPedTask = 0x50C400F33D4A0D55ull, kCreatePed = 0x84FAC91ED5FE7B56ull;
constexpr uint64_t kVehicleTask = 0xB160382E3F59FF92ull, kCreateVehicle = 0xE964952958DEF7B3ull;
int g_slot = -1;

bool readable(uint64_t p, size_t n) {
    MEMORY_BASIC_INFORMATION mi;
    if (p < 0x10000 || p + n < p) return false;
    for (uint64_t q = p & ~0xFFFull; q < p + n; q += 0x1000)
        if (!VirtualQuery(reinterpret_cast<void*>(q), &mi, sizeof(mi)) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & 0xEE))
            return false;
    return true;
}
bool rd(uint64_t p, void* out, size_t n) {
    if (!readable(p, n)) return false;
    __try {
        memcpy(out, reinterpret_cast<void*>(p), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool in_game(uint64_t p) {
    return p >= reinterpret_cast<uint64_t>(g_base) && p < reinterpret_cast<uint64_t>(g_base) + nt_of(g_base)->OptionalHeader.SizeOfImage;
}
uint8_t* block_at(int slot) {
    uint64_t b = 0;
    return rd(__readgsqword(0x58) + uint64_t(slot) * 8, &b, 8) ? reinterpret_cast<uint8_t*>(b) : nullptr;
}
uint64_t call_ctx(uint64_t fn, uint64_t ctx) {
    __try {
        return reinterpret_cast<uint64_t (*)(uint64_t)>(fn)(ctx);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
// The script program current on this thread, through TLS slot `slot`; 0 when that slot is not the game's.
uint64_t program_via(int slot) {
    uint8_t* blk = block_at(slot);
    uint64_t ctx = 0, vt = 0, f4 = 0;
    if (!blk || !rd(reinterpret_cast<uint64_t>(blk) + 0x1478, &ctx, 8) || !ctx || !rd(ctx, &vt, 8) || !in_game(vt) || !rd(vt + 0x20, &f4, 8) || !in_game(f4)) return 0;
    uint64_t prog = call_ctx(f4, ctx);
    uint32_t count = 0;
    uint64_t tab = 0;
    if (!prog || !rd(prog + 0x144, &count, 4) || count == 0 || !rd(prog + 0x148, &tab, 8) || !readable(tab, 24)) return 0;
    return prog;
}
uint64_t script_program() {
    if (g_slot >= 0) if (uint64_t p = program_via(g_slot)) return p;
    for (int k = 0; k < 128; ++k)
        if (uint64_t p = program_via(k)) {
            if (k != g_slot) log("the game's TLS slot is %d", k);
            g_slot = k;
            return p;
        }
    return 0;
}
// This program's token for a task type: type ranges are 24-byte entries {module, ?, first, end} at
// program+0x148 (count at +0x144); a module's 136-byte type records are at [module+0x30], hash at +0x10.
uint32_t token_for(uint64_t type_hash) {
    static uint64_t cached_progs[2] = {}; // one per task type: ped, vehicle
    static uint32_t cached_tokens[2] = {};
    uint64_t& cached_prog = cached_progs[type_hash == kPedTask ? 0 : 1];
    uint32_t& cached_token = cached_tokens[type_hash == kPedTask ? 0 : 1];
    uint64_t prog = script_program(), tab = 0;
    if (prog && prog == cached_prog) return cached_token;
    uint32_t count = 0;
    if (!prog || !rd(prog + 0x148, &tab, 8) || !rd(prog + 0x144, &count, 4)) return 0;
    static uint8_t buf[136 * 4096];
    for (uint32_t i = 0; i < count && i < 64; i++) {
        struct { uint64_t mod, x; uint32_t base, end; } e;
        uint64_t recs = 0;
        if (!rd(tab + i * 24ull, &e, 24) || !rd(e.mod + 0x30, &recs, 8)) continue;
        for (uint32_t first = e.base; first < e.end; first += 4096) {
            uint32_t n = e.end - first < 4096 ? e.end - first : 4096;
            if (!rd(recs + (first - e.base) * 136ull, buf, n * 136ull)) break;
            for (uint32_t k = 0; k < n; k++)
                if (*reinterpret_cast<uint64_t*>(buf + k * 136 + 0x10) == type_hash) {
                    cached_prog = prog;
                    cached_token = first + k;
                    return cached_token;
                }
        }
    }
    return 0;
}
DWORD engine_call(size_t rva, void* a, void* b) {
    __try {
        reinterpret_cast<void (*)(void*, void*)>(g_base + rva)(a, b);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
}
// Where a strong handle points now (the collector moves objects).
uint64_t resolve_strong(uint32_t handle) {
    __try {
        uint8_t* blk = g_slot >= 0 ? block_at(g_slot) : nullptr;
        if (!blk) return 0;
        auto ctx = *reinterpret_cast<uint8_t**>(blk + 0x1470);
        uint64_t slots = *reinterpret_cast<uint64_t*>(ctx + 0x1610);
        uint32_t stride = *reinterpret_cast<uint32_t*>(ctx + 0x161C);
        uint64_t v = 0;
        if (!rd(slots + ((handle >> 4) & 0xFFFFFF) * static_cast<uint64_t>(stride), &v, 8)) return 0;
        return v & 0x00FFFFFFFFFFFFFFull;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

} // namespace

void log(const char* fmt, ...) {
    if (!g_log) return;
    EnterCriticalSection(&g_log_lock);
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_log_lock);
}

void start(void* module, void (*on_frame)(), bool hook, bool scale) {
    g_want_scale = scale;
    InitializeCriticalSection(&g_log_lock);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(static_cast<HMODULE>(module), path, MAX_PATH);
    g_dir = path;
    g_dir.erase(g_dir.find_last_of(L"\\/"));
    g_log = _wfopen((g_dir + L"\\vicemp.log").c_str(), L"w");
    g_on_frame = on_frame;
    if (!hook) return;
    // Never unloaded: the tick detour, the keep-alive and overlay threads all run our code. A
    // FreeLibrary from anyone would pull it from under them, so the module is pinned.
    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&start), &pinned))
        log("could not pin the module (%lu): unloading it would crash the game", GetLastError());
    log("vicemp native hook starting");
    CloseHandle(CreateThread(nullptr, 0, start_thread, nullptr, 0, nullptr));
}

bool ready() { return g_ready; }
void hold_time_scale(bool on) { g_scale_held = on; }
bool time_scale_asked(float& scale) { scale = g_scale_asked; return g_scale_target != nullptr; }
bool time_scale_hooked() { return g_scale_target != nullptr; }
bool native_exists(uint64_t id) { return g_natives.count(id) != 0; }
uint32_t natives_generation() { return g_generation; }
bool switched_off() { return g_fault_off; }
bool going_off() { return g_fault_off || g_off_pending; }
int native_faults(uint64_t id) { auto it = g_faults.find(id); return it == g_faults.end() ? 0 : it->second; }
int faults_total() { int n = 0; for (const auto& [id, c] : g_faults) n += c; return n; }
uint64_t last_fault() { return g_last_fault; }
const char* off_reason() { return g_off_why; }
bool attempt(void (*step)(), const char* what) {
    __try { step(); return true; } __except (ours(GetExceptionCode(), true) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        log("%s faulted (0x%08lX): going on with the rest", what, GetExceptionCode());
        return false;
    }
}
// Called from DllMain's detach. From then on the detour only passes the game's calls on (no
// frame runs again). `unloading`: a FreeLibrary (not the process ending), so the other threads
// still run and the hook can be taken out as well. At process exit it is left: MinHook would
// suspend threads under the loader lock, and the code it jumps to stays mapped until the end.
void stop(bool unloading) {
    g_detached.store(true, std::memory_order_release);
    if (unloading && g_hook_target) { MH_DisableHook(g_hook_target); g_hook_target = nullptr; }
    if (unloading && g_scale_target) { MH_DisableHook(g_scale_target); g_scale_target = nullptr; }
}
void set_off_handler(void (*on_off)(), bool (*after)()) { g_on_off = on_off; g_after_off = after; }
uint32_t game_build() { return g_build; }

uint64_t* call(uint64_t id, const uint64_t* args, int argc) {
    static uint64_t in[32], ret[16];
    memset(ret, 0, sizeof(ret));
    if (GetCurrentThreadId() != g_tick_thread) return ret; // only from the frame function
    if (g_off_pending && !g_cleaning) return ret; // a native it cannot do without faulted this frame: nothing more is asked of the game
    if (g_cleaning && is_core(id) && native_faults(id)) return ret; // the clean-up does without the one that failed
    auto it = g_natives.find(id);
    if (it == g_natives.end()) return ret;
    memset(in, 0, sizeof(in)); // what a native reads past what it is given is nothing, not the last call's
    memcpy(in, args, sizeof(uint64_t) * static_cast<size_t>(argc));
    NativeContext ctx{in, ret, argc, 4};
    if (int code = call_handler(it->second, &ctx)) {
        memset(ret, 0, sizeof(ret));
        static int said = 0;
        const int n = ++g_faults[id];
        g_last_fault = id;
        const bool core = is_core(id);
        if (said++ < 20) log("native 0x%016llX faulted (0x%08X)%s", static_cast<unsigned long long>(id), code, g_cleaning ? " in the clean-up" :
                             core ? ": the plugin cannot work without it" : n >= 3 ? ": three times, it is not called again" : "");
        if (g_cleaning) return ret; // it is off already: the next step of the clean-up goes on
        if (core) { g_off_pending = true; g_off_why = "a native it cannot do without faulted"; }
        else if (n >= 3) { g_natives.erase(id); ++g_generation; } // not this build's after all: later calls answer nothing, and the plugin asks again what it has
    }
    return ret;
}

bool read_mem(uint64_t address, void* out, size_t n) { return rd(address, out, n); }

int nearby(uint64_t native_id, Entity ped, Entity* out, int cap) {
    alignas(16) uint64_t buf[8] = {}; // the game writes this 16 bytes at a time
    uint64_t cells[4] = {ped.a, ped.b, reinterpret_cast<uint64_t>(buf), static_cast<uint64_t>(-1)};
    call(native_id, cells, native_id == native::kNearbyPeds ? 4 : 3);
    uint64_t array = buf[0], count = 0;
    if (!array || !rd(array + 16, &count, 8) || count > 512) return -1;
    int n = 0;
    for (uint64_t i = 0; i < count && n < cap; ++i) {
        Entity e;
        if (!rd(array + 0x28 + i * 16, &e, 16)) return -1;
        if (e.valid()) out[n++] = e;
    }
    return n;
}

namespace {
// Tasks that ran past their time: still pinned, looked at once a frame (spawn_reap).
SpawnTask g_stalled[kMaxStalled];
int g_stalled_n = 0;

bool spawn_begin(uint64_t create, uint64_t task_type, const char* what, uint64_t* cells, SpawnTask& task) {
    task = SpawnTask{};
    if (going_off()) return false; // switching off: nothing new is begun
    if (g_stalled_n >= kMaxStalled) { // the game is not finishing what it was asked for: asking for more would only pile up
        static bool said = false;
        if (!said) { said = true; log("spawn: %d creations never finished; nothing new is made until one does", g_stalled_n); }
        return false;
    }
    static bool said_build = false, said_token[2] = {};
    if (g_build != kKnownBuild) { if (!said_build) log("spawn: only build 1.0.2.1 is known"); said_build = true; return false; }
    uint32_t token = token_for(task_type);
    bool& said = said_token[task_type == kPedTask ? 0 : 1];
    if (!token) { if (!said) log("spawn: no %s task type in this script program", what); said = true; return false; }
    cells[13] = token;
    uint64_t t = call(create, cells, 14)[0];
    if (!readable(t, 0x40) || engine_call(kPinRva, task.holder, reinterpret_cast<void*>(t)) || !static_cast<uint32_t>(task.holder[0])) {
        log("spawn: the create native gave no %s task that could be held", what);
        return false;
    }
    task.active = true;
    return true;
}
} // namespace

bool spawn_ped_begin(uint64_t model_key, Vector3 pos, float heading, SpawnTask& task) {
    // As the game's own calls: model, position, heading, true, false, true, (unread), 0, -15793149, true, {0, 0}, type token.
    uint64_t cells[14] = {model_key, 0, 0, 0, 1, 0, 1, 0, 0, static_cast<uint32_t>(-15793149), 1, 0, 0, 0};
    memcpy(&cells[1], &pos, 16);
    memcpy(&cells[3], &heading, 4);
    return spawn_begin(kCreatePed, kPedTask, "ped", cells, task);
}

bool spawn_vehicle_begin(uint64_t model_key, Vector3 pos, float heading, SpawnTask& task) {
    // The cells Kerosene's spawn passes for a vehicle: model, two zeros, -1 in the high half,
    // position, heading, 0x1000100, two zeros, -1.0f in the high half, two zeros, type token.
    uint64_t cells[14] = {model_key, 0, 0, 0xFFFFFFFF00000000ull, 0, 0, 0, 0x01000100, 0, 0, 0xBF80000000000000ull, 0, 0, 0};
    memcpy(&cells[4], &pos, 16);
    cells[5] &= 0xFFFFFFFFull; // z only: the vector's fourth float is not part of it
    memcpy(&cells[6], &heading, 4);
    return spawn_begin(kCreateVehicle, kVehicleTask, "vehicle", cells, task);
}

int spawn_poll(SpawnTask& task, Entity& out) {
    if (!task.active) return -1;
    // Task: status byte at +0x12 (3 running, 5 done), error at +0x20, the entity at +0x28.
    uint64_t q[8] = {};
    uint64_t at = resolve_strong(static_cast<uint32_t>(task.holder[0]));
    if (at && rd(at, q, sizeof(q)) && ((q[2] >> 16) & 0xFF) == 5) {
        engine_call(kUnpinRva, task.holder, nullptr); // only once done: an early release corrupts the heap
        task.active = false;
        if (q[4]) { log("spawn: the game refused it"); return -1; }
        memcpy(&out, &q[5], sizeof(Entity));
        return out.valid() ? 1 : -1;
    }
    if (!task.since_ms) task.since_ms = GetTickCount64();
    if (GetTickCount64() - task.since_ms > 10'000) { // stays pinned: releasing a running task corrupts the heap. Set aside until it is done
        if (g_stalled_n < kMaxStalled) g_stalled[g_stalled_n++] = task;
        task.active = false;
        log("spawn: not done after 10 s (%d set aside)", g_stalled_n);
        return -1;
    }
    return 0;
}

int spawn_stalled() { return g_stalled_n; }
bool can_spawn(bool vehicle) { return g_build == kKnownBuild && native_exists(vehicle ? kCreateVehicle : kCreatePed); }

bool spawn_reap(Entity& out) {
    out = Entity{};
    for (int i = 0; i < g_stalled_n; ++i) {
        SpawnTask& task = g_stalled[i];
        uint64_t q[8] = {};
        uint64_t at = resolve_strong(static_cast<uint32_t>(task.holder[0]));
        if (at && (!rd(at, q, sizeof(q)) || ((q[2] >> 16) & 0xFF) != 5)) continue; // still running
        if (at) { engine_call(kUnpinRva, task.holder, nullptr); if (!q[4]) memcpy(&out, &q[5], sizeof(Entity)); }
        // (not there any more: the game let the task go itself, and there is nothing of it to hold or to free)
        g_stalled[i] = g_stalled[--g_stalled_n];
        log("spawn: a late creation finished (%d still set aside)", g_stalled_n);
        return true;
    }
    return false;
}

} // namespace vmp
