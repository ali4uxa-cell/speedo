#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <mod/interface.h>
#include "isautils.h"

MYMODCFG(net.speedo.drawdist, DrawDist, 1.0, speedo)
NEEDGAME(com.rockstargames.gtasa)

static float g_dist = 1.8f;   // дальность объектов
static float g_far  = 1.3f;   // дальность горизонта
static int   g_mem  = 256;    // память стриминга, МБ

// уровни для меню
static const char* g_levelNames[] = { "Normal x1.0", "Low x1.4", "Medium x1.8", "High x2.4", "Max x3.0" };
static const float g_levelDist[]  = { 1.0f, 1.4f, 1.8f, 2.4f, 3.0f };
static const float g_levelFar[]   = { 1.0f, 1.15f, 1.3f, 1.6f, 2.0f };
static int g_level = 2;

static void ApplyLevel(int level)
{
    g_level = level < 0 ? 0 : (level > 4 ? 4 : level);
    g_dist = g_levelDist[g_level];
    g_far  = g_levelFar[g_level];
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
    // игра сама перезаписывает это значение, поэтому ставим каждый кадр
    // на NORMAL не вмешиваемся: работает ползунок самой игры
    if (g_level > 0) *ms_lodDistScale = g_dist;

    if (ms_memoryAvailable)
    {
        unsigned int need = (unsigned int)g_mem * 1024u * 1024u;
        if (*ms_memoryAvailable < need) *ms_memoryAvailable = need;
    }
    ConstructRenderList();
}

DECL_HOOK(void*, SetFarClip, void* camera, float farClip)
{
    // мелкие камеры (тени, отражения) не трогаем
    if (farClip > 100.0f) farClip *= g_far;
    return SetFarClip(camera, farClip);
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

    if (ms_lodDistScale && render) HOOK(ConstructRenderList, render);
    else logger->Error("draw distance symbols not found");

    if (farSym) HOOK(SetFarClip, farSym);
    else logger->Error("far clip symbol not found");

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
