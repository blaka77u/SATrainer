// SA Trainer (arm64, no AML). Loaded because libGame.so gets "libSATrainer.so" as a NEEDED dependency.
// Single-player only. Offsets that differ per build are auto-detected at runtime (see Debug tab).
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include "imgui.h"
#include "imgui_impl_opengl3.h"

extern "C" void* A64HookFunction(void* const symbol, void* const replace, void** result);

// ------------------------------------------------------------------ log (also shown in Debug tab)
static pthread_mutex_t g_lm = PTHREAD_MUTEX_INITIALIZER;
static std::vector<std::string> g_lines;
static void Log(const char* fmt, ...) {
    char b[256]; va_list a; va_start(a, fmt); vsnprintf(b, sizeof b, fmt, a); va_end(a);
    __android_log_print(ANDROID_LOG_INFO, "SATrainer", "%s", b);
    if (FILE* f = fopen("/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/satrainer.log", "a")) { fprintf(f, "%s\n", b); fclose(f); }
    pthread_mutex_lock(&g_lm); g_lines.push_back(b);
    if (g_lines.size() > 90) g_lines.erase(g_lines.begin());
    pthread_mutex_unlock(&g_lm);
}

// ------------------------------------------------------------------ safe memory probe
static int g_pipe[2] = {-1, -1};
static bool Readable(const void* p, size_t n) {
    if ((uintptr_t)p < 0x10000 || n > 64 || g_pipe[1] < 0) return false;
    ssize_t w = write(g_pipe[1], p, n);
    if (w < 0) return false;
    char tmp[64]; ssize_t r = read(g_pipe[0], tmp, w); (void)r;
    return true;
}

// ------------------------------------------------------------------ libGame.so symbol table
static size_t GnuHashCount(uintptr_t gh) {
    const uint32_t* h = (const uint32_t*)gh;
    uint32_t nb = h[0], symoff = h[1], bloomsz = h[2];
    const uint64_t* bloom = (const uint64_t*)(h + 4);
    const uint32_t* buckets = (const uint32_t*)(bloom + bloomsz);
    const uint32_t* chain = buckets + nb;
    uint32_t last = 0;
    for (uint32_t i = 0; i < nb; i++) if (buckets[i] > last) last = buckets[i];
    if (last < symoff) return symoff;
    while (!(chain[last - symoff] & 1)) last++;
    return last + 1;
}
struct Lib { uintptr_t base = 0, end = 0; const Elf64_Sym* sym = nullptr; const char* str = nullptr; size_t strsz = 0, n = 0; };
static Lib L;

static int PhdrCb(struct dl_phdr_info* info, size_t, void*) {
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libGame.so")) return 0;
    Lib t; t.base = info->dlpi_addr;
    const Elf64_Dyn* dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const Elf64_Phdr& ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD) { uintptr_t e = info->dlpi_addr + ph.p_vaddr + ph.p_memsz; if (e > t.end) t.end = e; }
        else if (ph.p_type == PT_DYNAMIC) dyn = (const Elf64_Dyn*)(info->dlpi_addr + ph.p_vaddr);
    }
    if (!dyn) return 0;
    uintptr_t hash = 0, gnuhash = 0, symtab = 0, strtab = 0;
    auto fix = [&](uintptr_t v) { return v < t.base ? t.base + v : v; };
    for (; dyn->d_tag != DT_NULL; dyn++) {
        switch (dyn->d_tag) {
            case DT_SYMTAB: symtab = fix(dyn->d_un.d_ptr); break;
            case DT_STRTAB: strtab = fix(dyn->d_un.d_ptr); break;
            case DT_STRSZ:  t.strsz = dyn->d_un.d_val; break;
            case DT_HASH:   hash = fix(dyn->d_un.d_ptr); break;
            case DT_GNU_HASH: gnuhash = fix(dyn->d_un.d_ptr); break;
        }
    }
    if (!symtab || !strtab || !t.strsz) return 0;
    t.sym = (const Elf64_Sym*)symtab; t.str = (const char*)strtab;
    if (hash && Readable((void*)hash, 8)) t.n = ((uint32_t*)hash)[1];
    else if (gnuhash && Readable((void*)gnuhash, 16)) t.n = GnuHashCount(gnuhash);
    else if (strtab > symtab) t.n = (strtab - symtab) / sizeof(Elf64_Sym);
    if (t.n > 300000) t.n = 300000;
    L = t; return 1;
}

// shortest symbol that contains `a` (and `b`, without `ex`)
static void* FindSym(const char* a, const char* b = nullptr, const char* ex = nullptr, size_t* size = nullptr) {
    const Elf64_Sym* best = nullptr; size_t bl = (size_t)1 << 30;
    for (size_t i = 1; i < L.n; i++) {
        const Elf64_Sym& s = L.sym[i];
        if (!s.st_value || s.st_shndx == SHN_UNDEF || s.st_name == 0 || s.st_name >= L.strsz) continue;
        int ty = ELF64_ST_TYPE(s.st_info); if (ty != STT_FUNC && ty != STT_OBJECT) continue;
        if (L.str[s.st_name - 1] != 0) continue;   // must start at the beginning of a string
        const char* nm = L.str + s.st_name;
        if (!strstr(nm, a)) continue;
        if (b && !strstr(nm, b)) continue;
        if (ex && strstr(nm, ex)) continue;
        size_t l = strlen(nm); if (l < bl) { bl = l; best = &s; }
    }
    if (!best) return nullptr;
    if (size) *size = best->st_size;
    return (void*)(L.base + best->st_value);
}
static void* R(const char* a, const char* b = nullptr, const char* ex = nullptr, size_t* size = nullptr, bool fn = true) {
    void* p = FindSym(a, b, ex, size);
    uintptr_t v = (uintptr_t)p;
    if (p && (v < L.base || v >= L.end || (fn && (v & 3)))) { Log("BAD  %s -> %lx", b ? b : a, (unsigned long)v); p = nullptr; }
    else Log("%s %s", p ? "ok  " : "MISS", b ? b : a);
    return p;
}

// ------------------------------------------------------------------ game types / functions
struct CVector { float x, y, z; };
struct PadState { short lsx, lsy, rsx, rsy, l1, l2, r1, r2, up, dn, lt, rt, start, sel, sq, tri, cross, circle; };
struct CPool { uint8_t* objects; uint8_t* flags; int size; };

static void* (*FindPlayerPed)(int);
static void* (*FindPlayerWanted)(int);
static void (*SetWanted)(void*, int);
static int (*GiveWeapon)(void*, int, unsigned, bool);
static void (*ClearWeapons)(void*);
static void (*RequestModel)(int, int);
static void (*LoadAllModels)(bool);
static void (*LoadScene)(const CVector*);
static void* (*CreateCar)(int, CVector, bool);
static void* (*AddPed)(int, unsigned, const CVector*, bool);
static void (*SetModelIndex)(void*, unsigned);
static float (*FindGroundZ)(float, float);
static bool (*CalcScreen)(const CVector*, CVector*, float*, float*, bool, bool);
static PadState* (*GetPad)(int);
static PadState* (*orig_GetPad)(int);
static void* (*GetPedByRef)(int);
static void (*CheatMoney)();
static void (*CheatHealth)();
static void** ppPool;
static uint8_t* pPlayers;
static uint8_t *pHours, *pMinutes;
static int16_t* pWeather;

static inline uint8_t* B(void* p) { return (uint8_t*)p; }
static bool SaneVec(const float* v) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]) &&
           fabsf(v[0]) < 20000 && fabsf(v[1]) < 20000 && fabsf(v[2]) < 5000;
}
// CPlaceable (arm64): vtable 0, placement pos +8, matrix ptr +0x18. CMatrix pos +0x30, top(forward) +0x10
static float* PosPtr(void* e) {
    uintptr_t m = *(uintptr_t*)(B(e) + 0x18);
    if (m > 0x100000 && Readable((void*)(m + 0x30), 12)) { float* p = (float*)(m + 0x30); if (SaneVec(p)) return p; }
    float* q = (float*)(B(e) + 8); return SaneVec(q) ? q : nullptr;
}
static bool Fwd(void* e, float* dx, float* dy) {
    uintptr_t m = *(uintptr_t*)(B(e) + 0x18);
    if (m > 0x100000 && Readable((void*)(m + 0x10), 8)) { *dx = *(float*)(m + 0x10); *dy = *(float*)(m + 0x14); return true; }
    return false;
}
static void* Player() {
    if (!FindPlayerPed) return nullptr;
    void* p = FindPlayerPed(-1);
    return Readable(p, 0x40) ? p : nullptr;
}

// ------------------------------------------------------------------ state
static bool g_ready = false, g_cal = false, g_imgui = false;
static bool menuOpen = true, mapOpen = false;
static bool god = false, esp = false, aim = false, aimAuto = false, freezeT = false;
static int aimMode = 0, frozenH = 12;
static bool g_fireHeld = false, g_firing = false;
static int g_hp = -1, g_rot = -1, g_pedSize = 0;
static int g_moneyIn = 0, g_moneyOff = -1;
static std::vector<int> g_mc;
static int g_touchCount = 0, g_lastT[5] = {0};
static int g_codeDown = 0, g_codeUp = 1, g_codeMove = 2;
static volatile float g_tx = 0, g_ty = 0;
static volatile bool g_swallow = false;
static double g_lastEvt = -10; static float g_lastF[4] = {0};
static bool g_selDebug = true;
static float g_rect[8][4]; static int g_nr = 0;
static void (*orig_touch)(int, int, int, int, int, float, float, float, float);
static EGLBoolean (*orig_swap)(EGLDisplay, EGLSurface);

static bool InUi(int x, int y) {
    for (int i = 0; i < g_nr; i++)
        if (x > g_rect[i][0] - 12 && x < g_rect[i][2] + 12 && y > g_rect[i][1] - 12 && y < g_rect[i][3] + 12) return true;
    return false;
}
static void TrackRect() {
    if (g_nr >= 8) return;
    ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    g_rect[g_nr][0] = p.x; g_rect[g_nr][1] = p.y; g_rect[g_nr][2] = p.x + s.x; g_rect[g_nr][3] = p.y + s.y; g_nr++;
}

// ------------------------------------------------------------------ calibration (offsets differ per build)
static void DetectPedSize(void* me) {
    CPool* pl = (CPool*)*ppPool;
    if (!Readable(pl, 24) || pl->size <= 0 || pl->size > 3000) { Log("pool invalid"); return; }
    uintptr_t off = (uintptr_t)me - (uintptr_t)pl->objects; int best = 0, bs = -1;
    for (int s = 0x600; s <= 0x1400; s += 8) {
        if (off % s) continue;
        if ((int)(off / s) >= pl->size) continue;
        int sc = 0;
        for (int i = 0; i < pl->size; i++) {
            if (pl->flags[i] & 0x80) continue;
            void* o = pl->objects + (size_t)i * s;
            if (!Readable(o, 16)) continue;
            uintptr_t vt = *(uintptr_t*)o; if (vt >= L.base && vt < L.end) sc++;
        }
        if (sc > bs) { bs = sc; best = s; }
    }
    g_pedSize = best; Log("ped size guess 0x%x (score %d)", best, bs);
}
static void Calibrate(void* me) {
    g_cal = true;
    for (int o = 0x300; o < 0xA00; o += 4) {   // health, maxHealth, armour are consecutive floats
        float* f = (float*)(B(me) + o);
        if (std::isfinite(f[0]) && std::isfinite(f[1]) && std::isfinite(f[2]) &&
            f[0] > 0 && f[1] >= 99.9f && f[1] <= 3000 && f[0] <= f[1] + 0.1f && f[2] >= 0 && f[2] <= 100) { g_hp = o; break; }
    }
    Log("health off: %s0x%x", g_hp < 0 ? "NOT FOUND " : "", g_hp < 0 ? 0 : g_hp);
    float fx, fy;
    if (g_hp >= 0 && Fwd(me, &fx, &fy)) {
        float h = atan2f(-fx, fy);
        for (int o = g_hp + 0x10; o <= g_hp + 0x30; o += 4) {
            float a = *(float*)(B(me) + o), b = *(float*)(B(me) + o + 4);
            if (fabsf(a - h) < 0.02f && fabsf(b - h) < 0.02f) { g_rot = o; break; }
        }
        if (g_rot < 0) { g_rot = g_hp + 0x1C; Log("rotation off GUESS 0x%x", g_rot); }
        else Log("rotation off: 0x%x", g_rot);
    }
    Log("player model idx (0x2E): %d", *(uint16_t*)(B(me) + 0x2E));
    if (ppPool && !GetPedByRef) DetectPedSize(me);
}

// ------------------------------------------------------------------ ped iteration
template <class Fn> static void ForEachPed(Fn fn) {
    if (!ppPool) return;
    CPool* pl = (CPool*)*ppPool; void* me = Player();
    if (!Readable(pl, 24) || pl->size <= 0 || pl->size > 3000 || !Readable(pl->flags, 1)) return;
    for (int i = 0; i < pl->size; i++) {
        uint8_t fl = pl->flags[i]; if (fl & 0x80) continue;
        void* p = nullptr;
        if (GetPedByRef) p = GetPedByRef((i << 8) | (fl & 0x7F));
        else if (g_pedSize) p = pl->objects + (size_t)i * g_pedSize;
        if (!p || p == me || !Readable(p, 0x40)) continue;
        fn(p);
    }
}
static int ModelOf(void* p) { return *(uint16_t*)(B(p) + 0x2E); }
static bool IsCop(int m) { return (m >= 265 && m <= 267) || (m >= 280 && m <= 288); }
static bool IsThreat(int m) { return (m >= 102 && m <= 127) || (m >= 173 && m <= 175) || (m >= 247 && m <= 250) || (m >= 28 && m <= 30); }
static bool Alive(void* p) { return g_hp < 0 || *(float*)(B(p) + g_hp) > 0.f; }
static bool Match(void* p) {
    if (!Alive(p)) return false; int m = ModelOf(p);
    if (aimMode == 1) return IsCop(m);
    if (aimMode == 2) return IsThreat(m);
    return true;
}

// ------------------------------------------------------------------ features
static void SetPos(void* e, float x, float y, float z) {
    uintptr_t m = *(uintptr_t*)(B(e) + 0x18);
    if (m > 0x100000 && Readable((void*)(m + 0x30), 12)) { float* p = (float*)(m + 0x30); p[0] = x; p[1] = y; p[2] = z; }
    float* q = (float*)(B(e) + 8); q[0] = x; q[1] = y; q[2] = z;
}
static void Spawn(int model, bool ped) {
    void* me = Player(); if (!me) return; float* p = PosPtr(me); if (!p) return;
    if (!RequestModel || !LoadAllModels) return;
    RequestModel(model, 2); LoadAllModels(false);
    float dx = 0, dy = 1; Fwd(me, &dx, &dy);
    CVector v{p[0] + dx * 5.f, p[1] + dy * 5.f, p[2] + 1.f};
    if (ped) { if (AddPed) AddPed(4, model, &v, false); } else if (CreateCar) CreateCar(model, v, false);
}
static void Teleport(float x, float y) {
    void* me = Player(); if (!me) return;
    CVector v{x, y, 100.f}; if (LoadScene) LoadScene(&v);
    float z = FindGroundZ ? FindGroundZ(x, y) : 30.f; if (z < -90 || z > 1500) z = 30.f;
    SetPos(me, x, y, z + 1.f);
}
static void AddMoney(int n) {
    if (g_moneyOff >= 0 && pPlayers) *(int*)(pPlayers + g_moneyOff) += n; else if (CheatMoney) CheatMoney();
}
static void ScanMoney() {
    if (!pPlayers) return;
    if (g_mc.empty()) { for (int o = 0; o < 0x400; o += 4) if (*(int*)(pPlayers + o) == g_moneyIn) g_mc.push_back(o); }
    else { std::vector<int> n; for (int o : g_mc) if (*(int*)(pPlayers + o) == g_moneyIn) n.push_back(o); g_mc = n; }
    g_moneyOff = g_mc.empty() ? -1 : g_mc.front();
    Log("money scan: %d hits, using 0x%x", (int)g_mc.size(), g_moneyOff < 0 ? 0 : g_moneyOff);
}
static void Weapon(int id, int ammo) {
    void* me = Player(); if (!me || !GiveWeapon) return;
    if (RequestModel && LoadAllModels) { RequestModel(id, 2); LoadAllModels(false); }
    GiveWeapon(me, id, ammo, true);
}
static void Skin(int id) {
    void* me = Player(); if (!me || !SetModelIndex) return;
    RequestModel(id, 2); LoadAllModels(false); SetModelIndex(me, id);
}
static void Tick(void* me) {
    static int fr = 0; fr++;
    if (god) { if (g_hp >= 0) { float* h = (float*)(B(me) + g_hp); h[0] = h[1]; } else if (CheatHealth && fr % 20 == 0) CheatHealth(); }
    if (freezeT && pHours) { *pHours = (uint8_t)frozenH; *pMinutes = 0; }
    g_firing = false;
    if (aim && g_rot >= 0) {
        float* a = PosPtr(me); if (!a) return;
        void* best = nullptr; float bd = 60.f, bx = 0, by = 0;
        ForEachPed([&](void* p) {
            if (!Match(p)) return; float* b = PosPtr(p); if (!b) return;
            float d = hypotf(b[0] - a[0], b[1] - a[1]);
            if (d < bd) { bd = d; best = p; bx = b[0] - a[0]; by = b[1] - a[1]; }
        });
        if (best) {
            float h = atan2f(-bx, by);
            *(float*)(B(me) + g_rot) = h; *(float*)(B(me) + g_rot + 4) = h;
            g_firing = aimAuto || g_fireHeld;
        }
    }
}
static PadState* hk_GetPad(int i) {
    PadState* p = orig_GetPad(i);
    if (p && i == 0 && g_firing) { p->r1 = 255; p->circle = 255; }
    return p;
}
static void DrawEsp() {
    if (!CalcScreen) return;
    ImDrawList* dl = ImGui::GetBackgroundDrawList(); ImVec2 ds = ImGui::GetIO().DisplaySize;
    ForEachPed([&](void* p) {
        if (!Alive(p)) return; float* w = PosPtr(p); if (!w) return;
        CVector pos{w[0], w[1], w[2]}, s; float sw = 0, sh = 0;
        if (!CalcScreen(&pos, &s, &sw, &sh, true, true)) return;
        int m = ModelOf(p);
        ImU32 c = IsCop(m) ? IM_COL32(70, 130, 255, 255) : IsThreat(m) ? IM_COL32(255, 60, 60, 255) : IM_COL32(255, 255, 255, 255);
        float bh = sh * 1.9f, bw = bh * 0.45f;
        dl->AddRect(ImVec2(s.x - bw / 2, s.y - bh / 2), ImVec2(s.x + bw / 2, s.y + bh / 2), c, 0, 0, 2.f);
        dl->AddLine(ImVec2(ds.x / 2, ds.y), ImVec2(s.x, s.y + bh / 2), c, 1.f);
    });
}

// ------------------------------------------------------------------ UI
static void Toggle(const char* name, bool& v) {
    ImGui::PushStyleColor(ImGuiCol_Button, v ? ImVec4(0.10f, 0.60f, 0.20f, 1) : ImVec4(0.55f, 0.15f, 0.15f, 1));
    if (ImGui::Button(name, ImVec2(-1, 0))) v = !v;
    ImGui::PopStyleColor();
}
static bool Btn(const char* n) { return ImGui::Button(n, ImVec2(-1, 0)); }

static void DrawMap() {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(ds.y * 0.92f, ds.y * 0.92f), ImGuiCond_Once);
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.30f, ds.y * 0.04f), ImGuiCond_Once);
    if (!ImGui::Begin("Map: tap to teleport", &mapOpen)) { ImGui::End(); return; }
    ImVec2 p = ImGui::GetCursorScreenPos(), sz = ImGui::GetContentRegionAvail();
    float side = fminf(sz.x, sz.y); ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + side, p.y + side), IM_COL32(30, 60, 90, 255));
    for (int i = 1; i < 6; i++) {
        float o = side * i / 6;
        dl->AddLine(ImVec2(p.x + o, p.y), ImVec2(p.x + o, p.y + side), IM_COL32(255, 255, 255, 40));
        dl->AddLine(ImVec2(p.x, p.y + o), ImVec2(p.x + side, p.y + o), IM_COL32(255, 255, 255, 40));
    }
    if (void* me = Player()) if (float* v = PosPtr(me))
        dl->AddCircleFilled(ImVec2(p.x + (v[0] + 3000) / 6000 * side, p.y + (3000 - v[1]) / 6000 * side), 8, IM_COL32(255, 220, 0, 255));
    ImGui::InvisibleButton("mapbtn", ImVec2(side, side));
    if (ImGui::IsItemClicked()) {
        ImVec2 m = ImGui::GetIO().MousePos;
        Teleport((m.x - p.x) / side * 6000 - 3000, 3000 - (m.y - p.y) / side * 6000);
    }
    TrackRect(); ImGui::End();
}

struct NI { const char* n; int id; };
static void DrawMenu() {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(ds.x * 0.45f, ds.y * 0.88f), ImGuiCond_Once);
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.02f, ds.y * 0.10f), ImGuiCond_Once);
    ImGui::Begin("SA Trainer", &menuOpen);
    if (ImGui::BeginTabBar("t")) {
        if (ImGui::BeginTabItem("Player")) {
            Toggle("Godmode", god);
            if (Btn("+ money $1,000,000")) AddMoney(1000000);
            if (Btn("Stars: 6")) { if (void* w = FindPlayerWanted ? FindPlayerWanted(-1) : nullptr) SetWanted(w, 6); }
            if (Btn("Stars: 0")) { if (void* w = FindPlayerWanted ? FindPlayerWanted(-1) : nullptr) SetWanted(w, 0); }
            if (Btn("Pass all missions (not implemented)")) Log("missions: not implemented");
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Spawn")) {
            static const NI cars[] = {{"Infernus", 411}, {"NRG-500", 522}, {"Hydra", 520}, {"Rhino", 432}, {"Sultan", 560}, {"Bullet", 541}, {"Sparrow", 469}};
            for (auto& c : cars) if (Btn(c.n)) Spawn(c.id, false);
            static const NI peds[] = {{"NPC Cop", 280}, {"NPC Army", 287}, {"NPC Ballas", 102}, {"NPC Grove", 105}};
            for (auto& c : peds) if (Btn(c.n)) Spawn(c.id, true);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Teleport")) {
            if (Btn("Open map")) mapOpen = true;
            if (Btn("Los Santos")) Teleport(2495.f, -1688.f);
            if (Btn("San Fierro")) Teleport(-2026.f, 156.f);
            if (Btn("Las Venturas")) Teleport(2035.f, 1303.f);
            if (Btn("Area 51")) Teleport(213.f, 1873.f);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("World")) {
            if (Btn("Day (12:00)")) { frozenH = 12; if (pHours) { *pHours = 12; *pMinutes = 0; } }
            if (Btn("Night (00:00)")) { frozenH = 0; if (pHours) { *pHours = 0; *pMinutes = 0; } }
            Toggle("Freeze time", freezeT);
            if (Btn("Sunny")) { if (pWeather) *pWeather = 1; }
            if (Btn("Rain")) { if (pWeather) *pWeather = 16; }
            if (Btn("Fog")) { if (pWeather) *pWeather = 9; }
            if (Btn("Sandstorm")) { if (pWeather) *pWeather = 19; }
            if (Btn("Reset weather")) { if (pWeather) *pWeather = -1; }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Weapons")) {
            static const NI w[] = {{"Desert Eagle", 24}, {"AK-47", 30}, {"M4", 31}, {"MP5", 29}, {"Sniper", 34}, {"RPG", 35}, {"Minigun", 38}};
            for (auto& x : w) if (Btn(x.n)) Weapon(x.id, 500);
            if (Btn("REMOVE ALL")) { if (void* me = Player()) if (ClearWeapons) ClearWeapons(me); }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Skins")) {
            static const NI s[] = {{"CJ", 0}, {"Cop", 280}, {"Army", 287}, {"Ballas", 102}, {"Grove", 105}, {"Hooker", 85}};
            for (auto& x : s) if (Btn(x.n)) Skin(x.id);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Aim/ESP")) {
            Toggle("ESP (through walls)", esp);
            Toggle("Auto-aim", aim);
            Toggle("Auto-fire", aimAuto);
            ImGui::RadioButton("All", &aimMode, 0); ImGui::SameLine();
            ImGui::RadioButton("Police", &aimMode, 1); ImGui::SameLine();
            ImGui::RadioButton("Threat", &aimMode, 2);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Debug", nullptr, g_selDebug ? ImGuiTabItemFlags_SetSelected : 0)) {
            ImGui::Text("touch #%d: %d %d %d %d %d", g_touchCount, g_lastT[0], g_lastT[1], g_lastT[2], g_lastT[3], g_lastT[4]);
            ImGui::Text("floats: %.1f %.1f %.1f %.1f", g_lastF[0], g_lastF[1], g_lastF[2], g_lastF[3]);
            ImGui::Separator();
            ImGui::InputInt("money on HUD", &g_moneyIn);
            if (Btn("Scan money")) ScanMoney();
            if (Btn("Reset money scan")) { g_mc.clear(); g_moneyOff = -1; }
            ImGui::Separator();
            ImGui::BeginChild("log", ImVec2(0, 0), true);
            pthread_mutex_lock(&g_lm);
            for (auto& s : g_lines) ImGui::TextWrapped("%s", s.c_str());
            pthread_mutex_unlock(&g_lm);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    g_selDebug = false;
    TrackRect(); ImGui::End();
}

static double Now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static void Frame(EGLDisplay d, EGLSurface s) {
    static double last = 0;
    if (!g_imgui) {
        ImGui::CreateContext(); ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr; io.FontGlobalScale = 2.2f;
        ImGui::GetStyle().ScaleAllSizes(2.2f);
        ImGui_ImplOpenGL3_Init("#version 300 es");
        g_imgui = true; last = Now(); Log("imgui ready");
    }
    EGLint w = 0, h = 0; eglQuerySurface(d, s, EGL_WIDTH, &w); eglQuerySurface(d, s, EGL_HEIGHT, &h);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)w, (float)h);
    double n = Now(); io.DeltaTime = (float)fmax(n - last, 1e-4); last = n;
    io.AddMousePosEvent(g_tx, g_ty);
    io.AddMouseButtonEvent(0, (n - g_lastEvt) < 0.15);
    ImGui_ImplOpenGL3_NewFrame(); ImGui::NewFrame();
    g_nr = 0;

    void* me = Player();
    if (me) {
        if (!g_cal) Calibrate(me);
        Tick(me);
        if (esp) DrawEsp();
    }
    ImVec2 ds = io.DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(10, 10)); ImGui::SetNextWindowBgAlpha(0.45f);
    ImGui::Begin("##fab", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
    if (ImGui::Button("MENU")) menuOpen = !menuOpen;
    TrackRect(); ImGui::End();
    if (aim) {
        ImGui::SetNextWindowPos(ImVec2(ds.x - 330, ds.y - 360)); ImGui::SetNextWindowBgAlpha(0.2f);
        ImGui::Begin("##fire", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
        ImGui::Button("FIRE", ImVec2(260, 260)); g_fireHeld = ImGui::IsItemActive();
        TrackRect(); ImGui::End();
    } else g_fireHeld = false;
    if (menuOpen) DrawMenu();
    if (mapOpen) DrawMap();
    ImGui::Render(); ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
}

static EGLBoolean hk_swap(EGLDisplay d, EGLSurface s) { Frame(d, s); return orig_swap(d, s); }

static void hk_touch(int a, int b, int c, int d, int e, float f0, float f1, float f2, float f3) {
    g_lastT[0] = a; g_lastT[1] = b; g_lastT[2] = c; g_lastT[3] = d; g_lastT[4] = e;
    g_lastF[0] = f0; g_lastF[1] = f1; g_lastF[2] = f2; g_lastF[3] = f3; g_touchCount++;
    if (g_touchCount <= 60) Log("touch %d %d %d %d %d | %.1f %.1f %.1f %.1f", a, b, c, d, e, f0, f1, f2, f3);
    if (g_imgui) {
        float x = (float)c, y = (float)d;                       // int coordinates
        if (fabsf(f0) > 1.f || fabsf(f1) > 1.f) { x = f0; y = f1; } // or float coordinates
        double now = Now();
        if (now - g_lastEvt > 0.25) g_swallow = InUi((int)x, (int)y);   // new touch burst
        g_lastEvt = now; g_tx = x; g_ty = y;
        if (g_swallow) return;
    }
    orig_touch(a, b, c, d, e, f0, f1, f2, f3);
}

// ------------------------------------------------------------------ startup
static void Hook(void* target, void* repl, void** orig, const char* name) {
    if (!target) { Log("hook skipped: %s", name); return; }
    A64HookFunction(target, repl, orig); Log("hooked %s", name);
}
static void* InitThread(void*) {
    pipe2(g_pipe, O_NONBLOCK);
    for (int i = 0; i < 1200 && !L.sym; i++) { dl_iterate_phdr(PhdrCb, nullptr); if (!L.sym) usleep(100000); }
    if (!L.sym) { Log("libGame.so not found"); return nullptr; }
    Log("libGame base %lx, %d dynsyms", (unsigned long)L.base, (int)L.n);
    usleep(3000000);

    *(void**)&FindPlayerPed = R("FindPlayerPed");
    *(void**)&FindPlayerWanted = R("FindPlayerWanted");
    *(void**)&SetWanted = R("CWanted", "SetWantedLevel", "NoDrop");
    *(void**)&GiveWeapon = R("CPed", "GiveWeapon");
    *(void**)&ClearWeapons = R("CPed", "ClearWeapons");
    *(void**)&RequestModel = R("CStreaming", "RequestModel");
    *(void**)&LoadAllModels = R("CStreaming", "LoadAllRequestedModels");
    *(void**)&LoadScene = R("CStreaming", "LoadScene", "Collision");
    *(void**)&CreateCar = R("CCarCtrl", "CreateCarForScript");
    *(void**)&AddPed = R("CPopulation", "AddPed", "InCar");
    *(void**)&SetModelIndex = R("CEntity", "SetModelIndex");
    *(void**)&FindGroundZ = R("CWorld", "FindGroundZForCoord");
    *(void**)&CalcScreen = R("CSprite", "CalcScreenCoors");
    *(void**)&GetPedByRef = R("CPools", "GetPed", "Ref");
    *(void**)&CheatMoney = R("CCheat", "MoneyArmourHealthCheat");
    *(void**)&CheatHealth = R("CCheat", "HealthCheat");
    ppPool = (void**)R("CPools", "ms_pPedPool", nullptr, nullptr, false);
    pPlayers = (uint8_t*)R("CWorld", "Players", nullptr, nullptr, false);
    pHours = (uint8_t*)R("CClock", "ms_nGameClockHours", nullptr, nullptr, false);
    pMinutes = (uint8_t*)R("CClock", "ms_nGameClockMinutes", nullptr, nullptr, false);
    pWeather = (int16_t*)R("CWeather", "ForcedWeatherType", nullptr, nullptr, false);
    size_t padSize = 0;
    *(void**)&GetPad = R("CPad", "GetPad", nullptr, &padSize);
    size_t touchSize = 0;
    void* touch = R("AND_TouchEvent", nullptr, nullptr, &touchSize);
    g_ready = true;

    void* egl = dlopen("libEGL.so", RTLD_NOW);
    void* swap = egl ? dlsym(egl, "eglSwapBuffers") : nullptr;
    Hook(swap, (void*)hk_swap, (void**)&orig_swap, "eglSwapBuffers");
    if (touch && touchSize >= 20) Hook(touch, (void*)hk_touch, (void**)&orig_touch, "AND_TouchEvent");
    else Log("AND_TouchEvent hook skipped (size %d)", (int)touchSize);
    if (GetPad && padSize >= 20) Hook((void*)GetPad, (void*)hk_GetPad, (void**)&orig_GetPad, "CPad::GetPad");
    else Log("GetPad hook skipped (size %d): auto-fire disabled", (int)padSize);
    return nullptr;
}
__attribute__((constructor)) static void Ctor() {
    pthread_t t; pthread_create(&t, nullptr, InitThread, nullptr); pthread_detach(t);
}
