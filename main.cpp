#include <mod/amlmod.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <elf.h>

MYMOD(my.gtasa.speedo, MySpeedo, 0.2, Me)
NEEDGAME(com.rockstargames.gtasa)

struct CRGBA { uint8_t r, g, b, a; };

// смещения CVehicle для 32-битной 2.00
#define V_SPEED      0x48
#define V_FLAGS      0x42C   // бит 4: двигатель включён
#define V_FLAGS5     0x431   // бит 1: двигатель не работает
#define V_DRIVER     0x464
#define V_LIGHTS     0x4AC   // биты 3-4: 1 = выкл, 2 = вкл
#define V_GEAR       0x4BC
#define V_DOORLOCK   0x4FC   // 1 = открыто, 2 = закрыто
#define AT(T, off) (*(T*)((uintptr_t)veh + (off)))

static void  (*HudDraw_orig)();
static void  (*Touch_orig)(int, int, int, int);
static void* (*FindPlayerVehicle)(int, bool);
static void* (*FindPlayerPed)(int);
static void  (*Poly)(float,float,float,float,float,float,float,float,const CRGBA&);
static void  (*RenderState)(int, void*);
static void  (*AsciiToGxtChar)(const char*, uint16_t*);
static void  (*PrintString)(float, float, uint16_t*);
static void  (*SetScale)(float);
static void  (*SetColor)(CRGBA*);     // игра ждёт цвет по указателю
static void  (*SetFontStyle)(uint8_t);
static void  (*SetOrientation)(uint8_t);
static void  (*SetProportional)(uint8_t);
static void  (*SetEdge)(int8_t);
static void  (*RenderFontBuffer)();
static int*  RsGlobal;

static const CRGBA WHITE = {255,255,255,255}, GREY = {150,155,170,230},
                   DARK = {20,20,30,170}, RED = {220,30,30,255},
                   BLUE = {40,174,228,255}, YELLOW = {255,210,60,255};

// журнал шагов для поиска вылета
#define LOG_PATH "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/speedo_log.txt"
static void Log(const char* msg, const char* mode = "a")
{
    FILE* f = fopen(LOG_PATH, mode);
    if (!f) return;
    fprintf(f, "%s\n", msg);
    fclose(f);
}
static bool traced = false;   // первый кадр в машине уже записан
#define STEP(msg) do { if (!traced) Log(msg); } while (0)

static float btnX[3], btnY, btnR;
static bool  visible = false;   // кнопки активны только пока нарисованы

// кусок кольца; углы в градусах по часовой стрелке от оси X
static void Arc(float cx, float cy, float r0, float r1, float a0, float a1, const CRGBA& c)
{
    int n = (int)(fabsf(a1 - a0) / 10.0f) + 1;
    for (int i = 0; i < n; ++i)
    {
        float p = (a0 + (a1 - a0) * i / n) * 0.0174533f;
        float q = (a0 + (a1 - a0) * (i + 1) / n) * 0.0174533f;
        Poly(cx + cosf(p)*r1, cy + sinf(p)*r1,  cx + cosf(q)*r1, cy + sinf(q)*r1,
             cx + cosf(p)*r0, cy + sinf(p)*r0,  cx + cosf(q)*r0, cy + sinf(q)*r0, c);
    }
}

static void Rect(float x1, float y1, float x2, float y2, const CRGBA& c)
{
    Poly(x1, y2, x2, y2, x1, y1, x2, y1, c);
}

static void Text(const char* s, float x, float y, float scale)
{
    uint16_t gxt[32] = {0};
    AsciiToGxtChar(s, gxt);
    SetScale(scale);
    PrintString(x, y, gxt);
}

// машина, за рулём которой сидит игрок; иначе nullptr
static void* MyVehicle()
{
    void* veh = FindPlayerVehicle(-1, false);
    if (!veh || AT(void*, V_DRIVER) != FindPlayerPed(-1)) return nullptr;
    return veh;
}

static void HudDraw_hook()
{
    static bool entered = false;
    if (!entered) Log("hud: до игры");
    HudDraw_orig();
    if (!entered) { Log("hud: после игры"); entered = true; }
    visible = false;

    void* veh = MyVehicle();
    if (!veh) return;
    STEP("1 машина найдена");

    float w = (float)RsGlobal[1], h = (float)RsGlobal[2];
    float* v = (float*)((uintptr_t)veh + V_SPEED);
    float kmh = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]) * 180.0f;
    int gear = AT(uint8_t, V_GEAR);

    bool engine = !(AT(uint8_t, V_FLAGS5) & 0x02);
    bool locked = AT(int, V_DOORLOCK) == 2;
    bool lights = ((AT(uint8_t, V_LIGHTS) >> 3) & 3) == 2;

    STEP("2 данные машины прочитаны");
    RenderState(1, nullptr);      // без текстуры
    RenderState(12, (void*)1);    // прозрачность

    STEP("3 настройки рисования");
    // круг
    float cx = w * 0.72f, cy = h * 0.76f, R = h * 0.11f;
    Arc(cx, cy, R*0.76f, R*1.04f, 130, 410, DARK);
    Arc(cx, cy, R*0.80f, R,       132, 370, GREY);
    Arc(cx, cy, R*0.80f, R,       370, 408, RED);
    float part = fminf(kmh / 240.0f, 1.0f);
    if (part > 0.0f) Arc(cx, cy, R*0.80f, R, 132, 132 + 276*part, BLUE);

    STEP("4 круг нарисован");
    // кнопки
    btnR = h * 0.055f;
    btnY = h * 0.91f;
    for (int i = 0; i < 3; ++i)
    {
        btnX[i] = w * 0.30f + i * btnR * 2.5f;
        Arc(btnX[i], btnY, 0, btnR, 0, 360, DARK);
        Arc(btnX[i], btnY, btnR*0.92f, btnR, 0, 360, WHITE);
    }

    float s = btnR * 0.5f;
    // замок
    const CRGBA& lc = locked ? RED : WHITE;
    float x = btnX[0], y = btnY;
    Rect(x - s*0.7f, y - s*0.1f, x + s*0.7f, y + s*0.8f, lc);
    Arc(x, y - s*0.25f, s*0.3f, s*0.5f, 180, 360, lc);
    Rect(x - s*0.5f, y - s*0.25f, x - s*0.3f, y, lc);
    if (locked) Rect(x + s*0.3f, y - s*0.25f, x + s*0.5f, y, lc);
    // двигатель
    const CRGBA& ec = engine ? WHITE : RED;
    x = btnX[1];
    Arc(x, y, s*0.55f, s*0.78f, -55, 235, ec);
    Rect(x - s*0.11f, y - s, x + s*0.11f, y - s*0.1f, ec);
    // фары
    const CRGBA& fc = lights ? YELLOW : WHITE;
    x = btnX[2];
    for (int i = -1; i <= 1; ++i)
        Rect(x - s*0.9f, y + i*s*0.45f - s*0.09f, x - s*0.1f, y + i*s*0.45f + s*0.09f, fc);
    Arc(x + s*0.15f, y, s*0.5f, s*0.7f, -90, 90, fc);
    Rect(x + s*0.05f, y - s*0.7f, x + s*0.22f, y + s*0.7f, fc);

    STEP("5 кнопки нарисованы");
    // текст
    char buf[16];
    SetProportional(1);
    SetFontStyle(1);
    SetOrientation(0);
    SetEdge(2);
    CRGBA textColor = WHITE;
    SetColor(&textColor);
    STEP("6 шрифт настроен");
    snprintf(buf, sizeof(buf), "%d", (int)kmh);
    Text(buf, cx, cy - R*0.5f, h / 600.0f);
    if (kmh < 1.0f)     snprintf(buf, sizeof(buf), "N");
    else if (gear == 0) snprintf(buf, sizeof(buf), "R");
    else                snprintf(buf, sizeof(buf), "%d", gear);
    Text(buf, cx, cy + R*0.1f, h / 800.0f);
    Text("KM/H", cx, cy + R*0.6f, h / 1000.0f);
    STEP("7 текст добавлен");
    RenderFontBuffer();
    STEP("8 кадр готов");
    traced = true;

    visible = true;
}

static void Touch_hook(int type, int finger, int x, int y)
{
    Touch_orig(type, finger, x, y);
    if (type != 2 || !visible) return;   // 2 = нажатие

    void* veh = MyVehicle();
    if (!veh) return;

    for (int i = 0; i < 3; ++i)
    {
        float dx = x - btnX[i], dy = y - btnY;
        if (dx*dx + dy*dy > btnR*btnR) continue;

        if (i == 0)
            AT(int, V_DOORLOCK) = AT(int, V_DOORLOCK) == 2 ? 1 : 2;
        else if (i == 1)
        {
            bool broken = AT(uint8_t, V_FLAGS5) & 0x02;
            if (broken) { AT(uint8_t, V_FLAGS5) &= ~0x02; AT(uint8_t, V_FLAGS) |= 0x10; }
            else        { AT(uint8_t, V_FLAGS5) |= 0x02;  AT(uint8_t, V_FLAGS) &= ~0x10; }
        }
        else
        {
            int now = (AT(uint8_t, V_LIGHTS) >> 3) & 3;
            int next = now == 2 ? 1 : 2;
            AT(uint8_t, V_LIGHTS) = (AT(uint8_t, V_LIGHTS) & ~0x18) | (next << 3);
        }
    }
}

// Перехват через таблицу вызовов (GOT): код игры не переписывается,
// меняется только адрес, по которому игра вызывает функцию.
static int HookGot(uintptr_t base, const char* name, void* hook, void** orig)
{
    const Elf32_Ehdr* eh = (const Elf32_Ehdr*)base;
    const Elf32_Phdr* ph = (const Elf32_Phdr*)(base + eh->e_phoff);
    const Elf32_Dyn* dyn = nullptr;
    for (int i = 0; i < eh->e_phnum; ++i)
        if (ph[i].p_type == PT_DYNAMIC) dyn = (const Elf32_Dyn*)(base + ph[i].p_vaddr);
    if (!dyn) return 0;

    const Elf32_Sym* sym = nullptr;
    const char* str = nullptr;
    const Elf32_Rel* rel[2] = { nullptr, nullptr };
    size_t size[2] = { 0, 0 };
    for (; dyn->d_tag != DT_NULL; ++dyn)
    {
        switch (dyn->d_tag)
        {
            case DT_SYMTAB:   sym = (const Elf32_Sym*)(base + dyn->d_un.d_ptr); break;
            case DT_STRTAB:   str = (const char*)(base + dyn->d_un.d_ptr); break;
            case DT_JMPREL:   rel[0] = (const Elf32_Rel*)(base + dyn->d_un.d_ptr); break;
            case DT_PLTRELSZ: size[0] = dyn->d_un.d_val; break;
            case DT_REL:      rel[1] = (const Elf32_Rel*)(base + dyn->d_un.d_ptr); break;
            case DT_RELSZ:    size[1] = dyn->d_un.d_val; break;
        }
    }
    if (!sym || !str) return 0;

    int count = 0;
    for (int t = 0; t < 2; ++t)
    {
        if (!rel[t]) continue;
        for (size_t i = 0; i < size[t] / sizeof(Elf32_Rel); ++i)
        {
            unsigned type = ELF32_R_TYPE(rel[t][i].r_info);
            if (type != 21 && type != 22) continue;   // GLOB_DAT, JUMP_SLOT
            if (strcmp(str + sym[ELF32_R_SYM(rel[t][i].r_info)].st_name, name) != 0) continue;

            uintptr_t slot = base + rel[t][i].r_offset;
            aml->Unprot(slot, sizeof(void*));
            if (!count) *orig = *(void**)slot;
            *(void**)slot = hook;
            ++count;
        }
    }
    return count;
}

ON_MOD_LOAD()
{
    Log("load: старт", "w");
    void* game = aml->GetLibHandle("libGTASA.so");
    if (!game) return;

    bool ok = true;
    #define SYM(var, name) do { *(uintptr_t*)&var = aml->GetSym(game, name); if (!var) { ok = false; Log(name); } } while (0)
    SYM(FindPlayerVehicle, "_Z17FindPlayerVehicleib");
    SYM(FindPlayerPed,     "_Z13FindPlayerPedi");
    SYM(Poly,              "_ZN9CSprite2d13Draw2DPolygonEffffffffRK5CRGBA");
    SYM(RenderState,       "_Z16RwRenderStateSet13RwRenderStatePv");
    SYM(AsciiToGxtChar,    "_Z14AsciiToGxtCharPKcPt");
    SYM(PrintString,       "_ZN5CFont11PrintStringEffPt");
    SYM(SetScale,          "_ZN5CFont8SetScaleEf");
    SYM(SetColor,          "_ZN5CFont8SetColorE5CRGBA");
    SYM(SetFontStyle,      "_ZN5CFont12SetFontStyleEh");
    SYM(SetOrientation,    "_ZN5CFont14SetOrientationEh");
    SYM(SetProportional,   "_ZN5CFont15SetProportionalEh");
    SYM(SetEdge,           "_ZN5CFont7SetEdgeEa");
    SYM(RenderFontBuffer,  "_ZN5CFont16RenderFontBufferEv");
    SYM(RsGlobal,          "RsGlobal");

    if (!ok) { Log("load: функции не найдены"); return; }

    uintptr_t base = aml->GetLib("libGTASA.so");
    if (!base || !HookGot(base, "_ZN4CHud4DrawEv", (void*)HudDraw_hook, (void**)&HudDraw_orig))
    {
        Log("load: вызов CHud::Draw не найден");
        return;
    }
    // нажатия (Touch_hook) пока не подключаем: сначала проверяем спидометр
    Log("load: готово");
}
