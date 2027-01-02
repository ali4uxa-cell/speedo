#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <mod/interface.h>
#include "isautils.h"

MYMODCFG(net.speedo.drawdist, DrawDist, 1.2, speedo)
NEEDGAME(com.rockstargames.gtasa)

static float g_dist = 1.8f;   // дальность объектов
static float g_far  = 1.3f;   // дальность горизонта и тумана
static int   g_mem  = 256;    // память стриминга, МБ

// уровни для меню
static const char* g_levelNames[] = { "Normal x1.0", "Low x1.4", "Medium x1.8", "High x2.4", "Max x3.0" };
static const float g_levelDist[]  = { 1.0f, 1.4f, 1.8f, 2.4f, 3.0f };
static const float g_levelFar[]   = { 1.0f, 1.15f, 1.3f, 1.6f, 2.0f };
static int g_level = 2;

// что уже увеличивали: чтобы не умножить то же значение второй раз
struct Seen { float in, out; };
static Seen g_farSeen[4], g_fogSeen[4];

static float Scale(Seen* s, float d)
{
    for (int i = 0; i < 4; i++) if (d == s[i].out) return d;
    for (int i = 3; i > 0; i--) s[i] = s[i-1];
    s[0].in = d;
    s[0].out = d * g_far;
    return s[0].out;
}

static void ApplyLevel(int level)
{
    g_level = level < 0 ? 0 : (level > 4 ? 4 : level);
    g_dist = g_levelDist[g_level];
    g_far  = g_levelFar[g_level];
    for (int i = 0; i < 4; i++) g_farSeen[i] = g_fogSeen[i] = Seen{ 0.0f, 0.0f };
}

static void OnLevelChanged(int oldVal, int newVal, void* data)
{
    ApplyLevel(newVal);
    cfg->Bind("Level", 2, "Draw")->SetInt(g_level);
    cfg->Save();
}

static float* ms_lodDistScale = nullptr;
static unsigned int* ms_memoryAvailable = nullptr;

static float Clamp(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

DECL_HOOKv(ConstructRenderList)
{
    if (ms_memoryAvailable && g_level > 0)
    {
        unsigned int need = (unsigned int)g_mem * 1024u * 1024u;
        if (*ms_memoryAvailable < need) *ms_memoryAvailable = need;
    }
    // умножаем ползунок игры только на время сбора списка; Normal = как в игре
    const float saved = *ms_lodDistScale;
    *ms_lodDistScale = saved * g_dist;
    ConstructRenderList();
    *ms_lodDistScale = saved;
}

DECL_HOOK(void*, SetFarClip, void* camera, float farClip)
{
    // мелкие камеры (тени, отражения) не трогаем
    if (farClip > 100.0f) farClip = Scale(g_farSeen, farClip);
    return SetFarClip(camera, farClip);
}

DECL_HOOK(void*, SetFog, void* camera, float fog)
{
    if (fog > 0.0f) fog = Scale(g_fogSeen, fog);
    return SetFog(camera, fog);
}

ON_MOD_LOAD()
{
    logger->SetTag("DrawDist");

    ApplyLevel(cfg->GetInt("Level", 2, "Draw"));
    g_mem  = (int)Clamp((float)cfg->GetInt("StreamingMB", 256, "Draw"), 50.0f, 512.0f);
    cfg->Save();

    void* game = aml->GetLibHandle("libGTASA.so");
    if (!game) { logger->Error("libGTASA.so not found"); return; }

    ms_lodDistScale = (float*)aml->GetSym(game, "_ZN9CRenderer15ms_lodDistScaleE");
    ms_memoryAvailable = (unsigned int*)aml->GetSym(game, "_ZN10CStreaming18ms_memoryAvailableE");
    uintptr_t render = aml->GetSym(game, "_ZN9CRenderer19ConstructRenderListEv");
    uintptr_t farSym = aml->GetSym(game, "_Z23RwCameraSetFarClipPlaneP8RwCameraf");
    uintptr_t fogSym = aml->GetSym(game, "_Z22RwCameraSetFogDistanceP8RwCameraf");

    if (ms_lodDistScale && render) HOOK(ConstructRenderList, render);
    else logger->Error("draw distance symbols not found");

    if (farSym) HOOK(SetFarClip, farSym);
    else logger->Error("far clip symbol not found");

    if (fogSym) HOOK(SetFog, fogSym);
    else logger->Error("fog symbol not found");

    logger->Info("loaded: level %d, mem %d MB", g_level, g_mem);
}

// пункт меню добавляем, когда SAUtils уже точно загружен
extern "C" void OnAllModsLoaded()
{
    ISAUtils* sautils = (ISAUtils*)GetInterface("SAUtils");
    if (!sautils) { logger->Error("SAUtils not found, no menu item"); return; }

    sautils->AddClickableItem(SetType_Mods, "Draw Distance", g_level, 0, 4,
                              g_levelNames, OnLevelChanged);
}
