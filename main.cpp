#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <mod/interface.h>
#include "isautils.h"
#include <stdint.h>

MYMODCFG(net.speedo.drawdist, DrawDist, 1.3, speedo)
NEEDGAME(com.rockstargames.gtasa)

static float g_dist = 1.0f;   // дальность объектов
static float g_far  = 1.0f;   // дальность горизонта

// уровни для меню
static const char* g_levelNames[] = { "Normal", "Low x1.2", "Medium x1.4" };
static const float g_levelDist[]  = { 1.0f, 1.2f, 1.4f };
static const float g_levelFar[]   = { 1.0f, 1.0f, 1.1f };
static int g_level = 0;

static void ApplyLevel(int level)
{
    g_level = level < 0 ? 0 : (level > 2 ? 2 : level);
    g_dist = g_levelDist[g_level];
    g_far = g_levelFar[g_level];
}

static void OnLevelChanged(int oldVal, int newVal, void* data)
{
    ApplyLevel(newVal);
    cfg->Bind("SafeLevel", 0, "Draw")->SetInt(g_level);
    cfg->Save();
}

static float* ms_lodDistScale = nullptr;

// после загрузки и телепорта даём карте прогрузиться: дальность как в игре
#define PAUSE_FRAMES 300
static void* (*FindPed)(int);
static int g_pause = PAUSE_FRAMES;

static void WatchTeleport()
{
    static float oldX, oldY;
    uint8_t* ped = FindPed ? (uint8_t*)FindPed(-1) : nullptr;
    if (!ped) { g_pause = PAUSE_FRAMES; return; }
    float* m = *(float**)(ped + 0x14);
    float* pos = m ? m + 12 : (float*)(ped + 4);
    float dx = pos[0] - oldX, dy = pos[1] - oldY;
    oldX = pos[0]; oldY = pos[1];
    // больше 50 м за один кадр можно переместиться только телепортом
    if (dx*dx + dy*dy > 50.0f * 50.0f) g_pause = PAUSE_FRAMES;
    else if (g_pause > 0) g_pause--;
}

DECL_HOOKv(ConstructRenderList)
{
    // игра сама перезаписывает это значение, поэтому ставим каждый кадр
    // на NORMAL не вмешиваемся: работает ползунок самой игры
    WatchTeleport();
    if (g_level > 0 && g_pause == 0) *ms_lodDistScale = g_dist;
    ConstructRenderList();
}

DECL_HOOK(void*, SetFarClip, void* camera, float farClip)
{
    // мелкие камеры (тени, отражения) не трогаем
    if (farClip > 100.0f && g_pause == 0)
    {
        // потолок: если игра вернёт уже увеличенное значение,
        // оно не будет расти без конца
        float wanted = farClip * g_far;
        float limit = farClip > 3000.0f ? farClip : 3000.0f;
        farClip = wanted < limit ? wanted : limit;
    }
    return SetFarClip(camera, farClip);
}

ON_MOD_LOAD()
{
    logger->SetTag("DrawDist");

    ApplyLevel(cfg->Bind("SafeLevel", 0, "Draw")->GetInt());
    cfg->Save();

    void* game = aml->GetLibHandle("libGTASA.so");
    if (!game) { logger->Error("libGTASA.so not found"); return; }

    ms_lodDistScale = (float*)aml->GetSym(game, "_ZN9CRenderer15ms_lodDistScaleE");
    *(void**)&FindPed = (void*)aml->GetSym(game, "_Z13FindPlayerPedi");
    uintptr_t render = aml->GetSym(game, "_ZN9CRenderer19ConstructRenderListEv");
    uintptr_t farSym = aml->GetSym(game, "_Z23RwCameraSetFarClipPlaneP8RwCameraf");

    if (ms_lodDistScale && render) HOOK(ConstructRenderList, render);
    else logger->Error("draw distance symbols not found");

    if (farSym) HOOK(SetFarClip, farSym);
    else logger->Error("far clip symbol not found");

    logger->Info("loaded: level %d", g_level);
}

// пункт меню добавляем, когда SAUtils уже точно загружен
extern "C" void OnAllModsLoaded()
{
    ISAUtils* sautils = (ISAUtils*)GetInterface("SAUtils");
    if (!sautils) { logger->Error("SAUtils not found, no menu item"); return; }

    sautils->AddClickableItem(SetType_Mods, "Draw Distance", g_level, 0, 2,
                              g_levelNames, OnLevelChanged);
}
