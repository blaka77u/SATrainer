// SA Trainer for GTA San Andreas Android 2.11.311 (single-player only)
// Loader: AML (Android Mod Loader). UI: Dear ImGui (GLES3 backend).
// Build: Android NDK, link AML headers + imgui. Assumed ABI: armeabi-v7a.
//
// !!! Everything marked [VERIFY] depends on the exact build of libGTASA.so.
// !!! Check symbol names (nm -D libGTASA.so) and struct offsets in IDA/Ghidra.

#include <mod/amlmod.h>
#include <mod/logger.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <cmath>
#include <vector>
#include <string>
#include "imgui.h"
#include "imgui_impl_opengl3.h"

MYMODCFG(net.local.satrainer, SA Trainer, 1.0, me)

// ---------------------------------------------------------------- OFFSETS [VERIFY]
static const int OFF_MATRIX   = 0x14;   // CPlaceable::m_matrix (ptr); pos = matrix+0x30, else this+4
static const int OFF_HEALTH   = 0x540;  // CPed::m_fHealth
static const int OFF_ROT_CUR  = 0x55C;  // CPed::m_fCurrentRotation
static const int OFF_ROT_TGT  = 0x560;  // CPed::m_fAimingRotation
static const int OFF_PEDTYPE  = 0x598;  // CPed::m_nPedType
static const int PED_SIZE     = 0x7C4;  // sizeof(CPed) in pool
static const int OFF_MONEY    = 0xB8;   // CPlayerInfo::m_nMoney
static const int PLAYERINFO_SZ= 0x190;  // sizeof(CPlayerInfo)
// ------------------------------------------------------------------------------

struct CVector { float x, y, z; };
struct PadState { short lsx, lsy, rsx, rsy, l1, l2, r1, r2, up, dn, lt, rt,
                        start, select, sq, tri, cross, circle; };
struct CPool { uint8_t* objects; uint8_t* flags; int size; };

static uintptr_t hGTASA;
static void* (*FindPlayerPed)(int);
static void* (*FindPlayerWanted)(int);
static void  (*SetWantedLevel)(void*, int);
static int   (*GiveWeapon)(void*, int, unsigned, bool);
static void  (*ClearWeapons)(void*);
static void  (*RequestModel)(int, int);
static void  (*LoadAllModels)(bool);
static void  (*LoadScene)(const CVector&);
static void* (*CreateCar)(int, CVector, bool);
static void* (*AddPed)(int, unsigned, const CVector&, bool);
static void  (*SetModelIndex)(void*, unsigned);
static float (*FindGroundZ)(float, float);
static bool  (*CalcScreen)(const CVector&, CVector*, float*, float*, bool, bool);
static PadState* (*GetPad)(int);
static CPool** pPedPool;
static uint8_t* pPlayers;                 // CWorld::Players
static int *pHours, *pMinutes;            // CClock
static int *pForcedWeather;               // CWeather::ForcedWeatherType
static int (*aeglSwap)(EGLDisplay, EGLSurface);
static bool imguiReady = false;

#define SYM(v, n) *(void**)&v = (void*)aml->GetSym((void*)hGTASA, n)

// ---------------------------------------------------------------- state
static bool menuOpen = false, mapOpen = false;
static bool godMode = false, esp = false, aim = false, aimFire = false, freezeTime = false;
static int  aimMode = 0;  // 0 = all, 1 = police, 2 = threat
static int  frozenH = 12;

static CVector* PosOf(void* e) {
    uint8_t* m = *(uint8_t**)((uint8_t*)e + OFF_MATRIX);
    return m ? (CVector*)(m + 0x30) : (CVector*)((uint8_t*)e + 4);
}
static float& F(void* e, int off) { return *(float*)((uint8_t*)e + off); }

// ---------------------------------------------------------------- features
static void Spawn(int model, bool ped) {
    void* p = FindPlayerPed(-1); if (!p) return;
    RequestModel(model, 2); LoadAllModels(false);
    CVector pos = *PosOf(p); pos.x += 3.f; pos.y += 3.f; pos.z += 1.f;
    if (ped) AddPed(4, model, pos, false); else CreateCar(model, pos, false);
}
static void Teleport(float x, float y) {
    void* p = FindPlayerPed(-1); if (!p) return;
    CVector v{x, y, 100.f}; LoadScene(v);
    v.z = FindGroundZ(x, y) + 1.f;
    *PosOf(p) = v;
}
static void SetTime(int h) { *pHours = h; *pMinutes = 0; }
static void Weather(int id) { *pForcedWeather = id; }
static void AddMoney(int n) {
    *(int*)(pPlayers + OFF_MONEY) += n;       // Players[0]
}
static void Stars(int n) { if (void* w = FindPlayerWanted(-1)) SetWantedLevel(w, n); }
static void Weapon(int id, int ammo) { if (void* p = FindPlayerPed(-1)) { RequestModel(id, 2); LoadAllModels(false); GiveWeapon(p, id, ammo, true); } }
static void Skin(int id) { if (void* p = FindPlayerPed(-1)) { RequestModel(id, 2); LoadAllModels(false); SetModelIndex(p, id); } }

// [TODO] Missions: set the story-progress globals in CTheScripts::ScriptSpace.
// Indices differ per build, so they must be taken from the main.scm of 2.11.311.
static void PassAllMissions() { LOGW("PassAllMissions: global var table not filled in"); }

static bool Wanted(void* ped) {
    if (!ped || F(ped, OFF_HEALTH) <= 0.f) return false;
    int t = *(int*)((uint8_t*)ped + OFF_PEDTYPE);
    if (t <= 3) return false;                 // player
    if (aimMode == 1) return t == 6;                     // police
    if (aimMode == 2) return t >= 7 && t != 6; // gangs/criminals
    return true;
}
template <class Fn> static void ForEachPed(Fn fn) {
    CPool* pool = *pPedPool; void* me = FindPlayerPed(-1);
    for (int i = 0; i < pool->size; i++) {
        if (pool->flags[i] & 0x80) continue;
        void* p = pool->objects + (size_t)i * PED_SIZE;
        if (p != me) fn(p);
    }
}
static void Tick() {
    void* me = FindPlayerPed(-1); if (!me) return;
    if (godMode) F(me, OFF_HEALTH) = 200.f;
    if (freezeTime) SetTime(frozenH);
    if (aim) {
        CVector a = *PosOf(me); void* best = nullptr; float bd = 1e9f;
        ForEachPed([&](void* p) {
            if (!Wanted(p)) return;
            CVector b = *PosOf(p);
            float d = hypotf(b.x - a.x, b.y - a.y);
            if (d < bd && d < 60.f) { bd = d; best = p; }
        });
        if (best) {
            CVector b = *PosOf(best);
            float h = atan2f(-(b.x - a.x), b.y - a.y);
            F(me, OFF_ROT_CUR) = h; F(me, OFF_ROT_TGT) = h;
            if (aimFire) { PadState* pd = GetPad(0); pd->r1 = 255; pd->circle = 255; }
        }
    }
}
static void DrawEsp() {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ForEachPed([&](void* p) {
        if (F(p, OFF_HEALTH) <= 0.f) return;
        CVector w = *PosOf(p), s; float sw, sh;
        if (!CalcScreen(w, &s, &sw, &sh, true, true)) return;
        int t = *(int*)((uint8_t*)p + OFF_PEDTYPE);
        ImU32 c = t == 6 ? IM_COL32(60, 120, 255, 255) : t >= 7 ? IM_COL32(255, 60, 60, 255) : IM_COL32(255, 255, 255, 255);
        float bh = sh * 3.f, bw = bh * 0.5f;
        dl->AddRect({s.x - bw / 2, s.y - bh / 2}, {s.x + bw / 2, s.y + bh / 2}, c, 0, 0, 2.f);
        dl->AddLine({ds.x / 2, ds.y}, {s.x, s.y + bh / 2}, c, 1.f);
    });
}

// ---------------------------------------------------------------- UI
static bool Toggle(const char* name, bool& v) {
    ImGui::PushStyleColor(ImGuiCol_Button, v ? ImVec4(0.1f, 0.6f, 0.2f, 1) : ImVec4(0.55f, 0.15f, 0.15f, 1));
    bool hit = ImGui::Button(name, ImVec2(-1, 0)); ImGui::PopStyleColor();
    if (hit) v = !v; return hit;
}
static bool Btn(const char* n) { return ImGui::Button(n, ImVec2(-1, 0)); }

static void DrawMap() {
    ImGui::SetNextWindowSize({ImGui::GetIO().DisplaySize.y * 0.9f, ImGui::GetIO().DisplaySize.y * 0.9f}, ImGuiCond_Once);
    if (!ImGui::Begin("Map (tap = teleport)", &mapOpen)) { ImGui::End(); return; }
    ImVec2 p = ImGui::GetCursorScreenPos(), sz = ImGui::GetContentRegionAvail();
    float side = fminf(sz.x, sz.y);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, {p.x + side, p.y + side}, IM_COL32(30, 60, 90, 255));
    for (int i = 1; i < 6; i++) {                                  // grid 1000 units
        float o = side * i / 6;
        dl->AddLine({p.x + o, p.y}, {p.x + o, p.y + side}, IM_COL32(255, 255, 255, 40));
        dl->AddLine({p.x, p.y + o}, {p.x + side, p.y + o}, IM_COL32(255, 255, 255, 40));
    }
    // world: x -3000..3000 (left->right), y 3000..-3000 (top->bottom)
    if (void* me = FindPlayerPed(-1)) {
        CVector v = *PosOf(me);
        dl->AddCircleFilled({p.x + (v.x + 3000) / 6000 * side, p.y + (3000 - v.y) / 6000 * side}, 7, IM_COL32(255, 220, 0, 255));
    }
    ImGui::InvisibleButton("mapbtn", {side, side});
    if (ImGui::IsItemClicked()) {
        ImVec2 m = ImGui::GetIO().MousePos;
        Teleport((m.x - p.x) / side * 6000 - 3000, 3000 - (m.y - p.y) / side * 6000);
    }
    ImGui::End();
}

static void DrawMenu() {
    ImGui::SetNextWindowSize({ImGui::GetIO().DisplaySize.x * 0.45f, ImGui::GetIO().DisplaySize.y * 0.85f}, ImGuiCond_Once);
    ImGui::Begin("SA Trainer", &menuOpen);
    if (ImGui::BeginTabBar("t")) {
        if (ImGui::BeginTabItem("Player")) {
            Toggle("Godmode", godMode);
            if (Btn("+ money $1,000,000")) AddMoney(1000000);
            if (Btn("Stars +")) Stars(6);
            if (Btn("Stars -")) Stars(0);
            if (Btn("Pass all missions")) PassAllMissions();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Spawn")) {
            static const struct { const char* n; int id; } cars[] = {{"Infernus", 411}, {"NRG-500", 522}, {"Hydra", 520}, {"Rhino", 432}, {"Sultan", 560}, {"Bullet", 541}, {"Sparrow", 469}};
            for (auto& c : cars) if (Btn(c.n)) Spawn(c.id, false);
            static const struct { const char* n; int id; } peds[] = {{"Cop", 280}, {"Army", 287}, {"Ballas", 102}, {"Grove", 105}};
            for (auto& c : peds) if (Btn((std::string("NPC ") + c.n).c_str())) Spawn(c.id, true);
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
            if (Btn("Day (12:00)")) { frozenH = 12; SetTime(12); }
            if (Btn("Night (00:00)")) { frozenH = 0; SetTime(0); }
            Toggle("Freeze time", freezeTime);
            if (Btn("Sunny")) Weather(1);
            if (Btn("Rain")) Weather(16);
            if (Btn("Fog")) Weather(9);
            if (Btn("Sandstorm")) Weather(19);
            if (Btn("Reset weather")) Weather(-1);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Weapons")) {
            static const struct { const char* n; int id; } w[] = {{"Desert Eagle", 24}, {"AK-47", 30}, {"M4", 31}, {"MP5", 29}, {"Sniper", 34}, {"RPG", 35}, {"Minigun", 38}};
            for (auto& x : w) if (Btn(x.n)) Weapon(x.id, 500);
            if (Btn("REMOVE ALL")) if (void* p = FindPlayerPed(-1)) ClearWeapons(p);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Skins")) {
            static const struct { const char* n; int id; } s[] = {{"CJ", 0}, {"Cop", 280}, {"Army", 287}, {"Ballas", 102}, {"Grove", 105}, {"Hooker", 85}};
            for (auto& x : s) if (Btn(x.n)) Skin(x.id);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Aim/ESP")) {
            Toggle("ESP (through walls)", esp);
            Toggle("Auto-aim", aim);
            Toggle("Auto-fire", aimFire);
            ImGui::RadioButton("All", &aimMode, 0);
            ImGui::RadioButton("Police", &aimMode, 1);
            ImGui::RadioButton("Threat", &aimMode, 2);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

// ---------------------------------------------------------------- hooks
static int hkSwap(EGLDisplay d, EGLSurface s) {
    if (!imguiReady) {
        ImGui::CreateContext();
        ImGui_ImplOpenGL3_Init("#version 300 es");
        ImGuiIO& io = ImGui::GetIO();
        io.FontGlobalScale = 2.2f; io.IniFilename = nullptr;
        ImGui::GetStyle().ScaleAllSizes(2.2f);
        imguiReady = true;
    }
    EGLint w, h; eglQuerySurface(d, s, EGL_WIDTH, &w); eglQuerySurface(d, s, EGL_HEIGHT, &h);
    ImGui::GetIO().DisplaySize = {(float)w, (float)h};
    ImGui_ImplOpenGL3_NewFrame(); ImGui::NewFrame();

    Tick();
    if (esp) DrawEsp();
    ImGui::SetNextWindowPos({10, 10}); ImGui::SetNextWindowBgAlpha(0.4f);
    ImGui::Begin("##fab", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize);
    if (ImGui::Button("MENU")) menuOpen = !menuOpen;
    ImGui::End();
    if (menuOpen) DrawMenu();
    if (mapOpen) DrawMap();

    ImGui::Render(); ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    return aeglSwap(d, s);
}

// Touch -> ImGui mouse. Signature/name [VERIFY]: AND_TouchEvent in libGTASA.
static void (*aTouch)(int, int, int, int, int);
static void hkTouch(int type, int id, int x, int y, int extra) {
    if (imguiReady) {
        ImGuiIO& io = ImGui::GetIO();
        io.MousePos = {(float)x, (float)y};
        if (type == 1) io.MouseDown[0] = true;     // down
        if (type == 2) io.MouseDown[0] = false;    // up
        if (io.WantCaptureMouse) return;           // UI consumed the touch
    }
    aTouch(type, id, x, y, extra);
}

ON_MOD_PRELOAD() { logger->SetTag("SATrainer"); }
ON_MOD_LOAD() {
    hGTASA = (uintptr_t)aml->GetLibHandle("libGTASA.so");
    SYM(FindPlayerPed, "_Z13FindPlayerPedi");
    SYM(FindPlayerWanted, "_Z16FindPlayerWantedi");
    SYM(SetWantedLevel, "_ZN7CWanted14SetWantedLevelEi");
    SYM(GiveWeapon, "_ZN4CPed10GiveWeaponE11eWeaponTypejb");
    SYM(ClearWeapons, "_ZN4CPed12ClearWeaponsEv");
    SYM(RequestModel, "_ZN10CStreaming12RequestModelEii");
    SYM(LoadAllModels, "_ZN10CStreaming22LoadAllRequestedModelsEb");
    SYM(LoadScene, "_ZN10CStreaming9LoadSceneERK7CVector");
    SYM(CreateCar, "_ZN8CCarCtrl18CreateCarForScriptEi7CVectorb");
    SYM(AddPed, "_ZN11CPopulation6AddPedE8ePedTypejRK7CVectorb");
    SYM(SetModelIndex, "_ZN7CEntity13SetModelIndexEj");
    SYM(FindGroundZ, "_ZN6CWorld20FindGroundZForCoordEff");
    SYM(CalcScreen, "_ZN7CSprite15CalcScreenCoorsERK5RwV3dPS0_PfS3_bb");
    SYM(GetPad, "_ZN4CPad6GetPadEi");
    SYM(pPedPool, "_ZN6CPools13ms_pPedPoolE");
    SYM(pPlayers, "_ZN6CWorld7PlayersE");
    SYM(pHours, "_ZN6CClock18ms_nGameClockHoursE");
    SYM(pMinutes, "_ZN6CClock20ms_nGameClockMinutesE");
    SYM(pForcedWeather, "_ZN8CWeather17ForcedWeatherTypeE");
    aml->HookPLT((void*)eglSwapBuffers, (void*)hkSwap, (void**)&aeglSwap);
    void* t = (void*)aml->GetSym((void*)hGTASA, "_Z14AND_TouchEventiiiii");
    if (t) aml->Hook(t, (void*)hkTouch, (void**)&aTouch);
}
