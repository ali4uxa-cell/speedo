#include <mod/amlmod.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

MYMOD(my.gtasa.speedo, MySpeedo, 0.2, Me)
NEEDGAME(com.rockstargames.gtasa)

struct CRGBA { uint8_t r, g, b, a; };

// смещения CVehicle для 32-битной 2.00
#define V_SPEED      0x48
#define V_FLAGS      0x42C   // бит 4: двигатель включён
#define V_FLAGS5     0x431   // бит 1: двигатель не работает
#define V_DRIVER     0x464
#define V_LIGHTS     0x4B2   // биты 3-4: 1 = выкл, 2 = вкл
#define V_GEAR       0x4C0
#define V_HEALTH     0x4CC   // 1000 = целая машина
#define V_DOORLOCK   0x508   // 1 = открыто, 2 = закрыто
#define AT(T, off) (*(T*)((uintptr_t)veh + (off)))

static void  (*HudDraw_orig)();
static void  (*Touch_orig)(int, int, int, int);
static void* (*FindPlayerVehicle)(int, bool);
static void* (*FindPlayerPed)(int);
static void  (*Poly)(float,float,float,float,float,float,float,float,const CRGBA&);
static void  (*RenderState)(int, void*);
static void  (*RenderStateGet)(int, void*);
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

static const CRGBA BLACK = {0,0,0,255};
static const CRGBA WHITE = {255,255,255,255}, GREY = {230,232,238,235},
                   GLASS = {125,128,135,105}, RIM = {215,218,225,215}, RED = {220,30,30,255},
                   TRACK = {128,130,130,235}, YELLOW = {255,210,60,255};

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
static void Band(float cx, float cy, float r0, float r1, float a0, float a1, int n, const CRGBA& c)
{
    for (int i = 0; i < n; ++i)
    {
        float p = (a0 + (a1 - a0) * i / n) * 0.0174533f;
        float q = (a0 + (a1 - a0) * (i + 1) / n) * 0.0174533f;
        Poly(cx + cosf(p)*r1, cy + sinf(p)*r1,  cx + cosf(q)*r1, cy + sinf(q)*r1,
             cx + cosf(p)*r0, cy + sinf(p)*r0,  cx + cosf(q)*r0, cy + sinf(q)*r0, c);
    }
}

static void Arc(float cx, float cy, float r0, float r1, float a0, float a1, const CRGBA& c)
{
    // число кусочков по длине дуги: большие круги гладкие, мелкие значки дешёвые
    int n = (int)(fabsf(a1 - a0) * 0.0174533f * r1 / 8.0f) + 4;
    Band(cx, cy, r0, r1, a0, a1, n, c);
    if (r1 < 40.0f) return;
    // мягкий край у больших кругов, чтобы не было «лесенки»
    CRGBA soft = c;
    soft.a = (uint8_t)(c.a * 2 / 5);
    Band(cx, cy, r1, r1 + 1.3f, a0, a1, n, soft);
    if (r0 > 40.0f) Band(cx, cy, r0 - 1.3f, r0, a0, a1, n, soft);
}

static void Rect(float x1, float y1, float x2, float y2, const CRGBA& c)
{
    Poly(x1, y2, x2, y2, x1, y1, x2, y1, c);
}

static float outline = 2.0f;   // толщина обводки в пикселях
static const float OX[8] = {-1, 1, 0, 0, -0.7f, 0.7f, -0.7f, 0.7f};
static const float OY[8] = { 0, 0,-1, 1, -0.7f,-0.7f,  0.7f, 0.7f};

static void Text(const char* s, float x, float y, float scale)
{
    uint16_t gxt[32] = {0};
    AsciiToGxtChar(s, gxt);
    SetScale(scale);
    CRGBA black = BLACK;
    SetColor(&black);
    for (int i = 0; i < 8; ++i) PrintString(x + OX[i]*outline, y + OY[i]*outline, gxt);
    RenderFontBuffer();
    CRGBA white = WHITE;
    SetColor(&white);
    PrintString(x, y, gxt);
    RenderFontBuffer();
}

// машина, за рулём которой сидит игрок; иначе nullptr
static void* MyVehicle()
{
    void* veh = FindPlayerVehicle(-1, false);
    if (!veh || AT(void*, V_DRIVER) != FindPlayerPed(-1)) return nullptr;
    return veh;
}


// чтение памяти без вылета: по неверному адресу просто вернёт false
static bool SafeRead(uintptr_t addr, void* out, size_t size)
{
    static int fd = open("/proc/self/mem", O_RDONLY);
    if (fd < 0 || addr < 0x10000) return false;
    return pread64(fd, out, size, (off64_t)addr) == (ssize_t)size;
}

// настоящие скорости переключения из настроек машины (handling)
static bool ReadGears(void* veh, float out[6])
{
    for (int off = 0x384; off <= 0x390; off += 4)
    {
        uint32_t handling = 0;
        float g[6][3];   // [передача][макс, вверх, вниз]
        if (!SafeRead((uintptr_t)veh + off, &handling, 4) || (handling & 3)) continue;
        if (!SafeRead(handling + 0x2C, g, sizeof(g))) continue;
        bool good = true;
        for (int i = 1; i <= 4; ++i)
            if (!(g[i][1] > 0.05f && g[i][1] < 3.0f && g[i][2] < g[i][1] &&
                  (i == 1 || g[i][1] >= g[i-1][1]))) good = false;
        if (!good || !(g[4][1] > g[1][1] * 1.5f)) continue;
        for (int i = 0; i < 6; ++i)
            out[i] = (g[i][1] > 0.05f && g[i][1] < 3.0f) ? g[i][1] * 180.0f : 0.0f;
        return true;
    }
    return false;
}

// скорость (км/ч), на которой кончается передача
static float ShiftSpeed(void* veh, int gear, float kmh)
{
    static const float DEF[6] = {35, 52, 103, 150, 190, 220};   // запасные, [0] = задняя
    static float shift[6];
    static void* car = nullptr;
    static int lastGear = 0;
    static float lastKmh = 0;
    static bool real = false;

    if (veh != car)
    {
        car = veh;
        float g[6];
        real = ReadGears(veh, g);
        for (int i = 0; i < 6; ++i) shift[i] = (real && g[i] > 10.0f) ? g[i] : DEF[i];
        lastGear = gear;
        lastKmh = kmh;
        char info[160];
        snprintf(info, sizeof(info), "передачи (%s): %.0f %.0f %.0f %.0f %.0f", real ? "из игры" : "запасные",
                 shift[1], shift[2], shift[3], shift[4], shift[5]);
        Log(info);
    }
    // если настройки не прочитались, запоминаем переключения сами
    if (!real && lastGear >= 1 && lastGear < 5 && gear == lastGear + 1 && lastKmh > 15.0f)
        shift[lastGear] = lastKmh;
    lastGear = gear;
    lastKmh = kmh;

    return shift[gear < 0 || gear > 5 ? 5 : gear];
}

// двигатель заглушен: техника плавно катится и не может разогнаться
static void* engineOff = nullptr;   // машина с заглушенным двигателем
static float coast = 0.0f;          // наибольшая разрешённая скорость
static double coastTime = 0.0;

static double Now()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

static void Coast(float* v)
{
    double now = Now();
    float dt = (float)(now - coastTime);
    coastTime = now;
    if (dt > 0.05f) dt = 0.05f;              // после паузы без скачка

    float speed = sqrtf(v[0]*v[0] + v[1]*v[1]);
    if (speed < coast) coast = speed;        // тормоз и удары замедляют как обычно
    // чем быстрее едет, тем сильнее сопротивление: на 100 км/ч -12 в секунду, на малой около -5
    coast -= dt * (5.0f + coast * 180.0f * 0.07f) / 180.0f;
    if (coast < 0.0f) coast = 0.0f;
    if (speed > coast && speed > 0.0f)
    {
        float k = coast / speed;
        v[0] *= k; v[1] *= k;
    }
}

// значки под кругом; если задан shade, все части рисуются этим цветом (обводка)
static void Icons(float cx, float iy, float q, float R, bool lights, bool locked, bool engine, const CRGBA* shade)
{
    const CRGBA& w  = shade ? *shade : WHITE;
    const CRGBA& lamp = shade ? *shade : (lights ? YELLOW : GREY);
    const CRGBA& li = shade ? *shade : (locked ? RED : WHITE);
    const CRGBA& ei = shade ? *shade : (engine ? WHITE : RED);

    float ix = cx - R*0.62f;                       // машина
    Rect(ix - q*0.6f, iy - q*1.1f, ix + q*0.6f, iy - q*0.55f, w);
    Rect(ix - q*1.1f, iy - q*0.55f, ix + q*1.1f, iy + q*0.1f, w);
    ix = cx - R*0.21f;                             // фары
    Rect(ix - q*1.1f, iy - q*0.8f, ix - q*0.1f, iy + q*0.8f, lamp);
    for (int i = -1; i <= 1; ++i)
        Rect(ix + q*0.15f, iy + i*q*0.6f - q*0.13f, ix + q*1.1f, iy + i*q*0.6f + q*0.13f, w);
    ix = cx + R*0.21f;                             // замок
    Rect(ix - q*0.8f, iy - q*0.1f, ix + q*0.8f, iy + q*0.9f, li);
    Arc(ix, iy - q*0.35f, q*0.35f, q*0.6f, 180, 360, li);
    Rect(ix - q*0.6f, iy - q*0.35f, ix - q*0.35f, iy, li);
    if (locked) Rect(ix + q*0.35f, iy - q*0.35f, ix + q*0.6f, iy, li);
    ix = cx + R*0.62f;                             // двигатель
    Arc(ix, iy, q*0.65f, q*0.95f, -55, 235, ei);
    Rect(ix - q*0.14f, iy - q*1.2f, ix + q*0.14f, iy - q*0.1f, ei);
}

// значки на кнопках; если задан shade, рисуются этим цветом (обводка)
static void ButtonIcons(float dx, float dy, bool lights, bool locked, bool engine, const CRGBA* shade)
{
    float s = btnR * 0.5f, y = btnY + dy;
    // замок
    const CRGBA& lc = shade ? *shade : (locked ? RED : WHITE);
    float x = btnX[0] + dx;
    Rect(x - s*0.7f, y - s*0.1f, x + s*0.7f, y + s*0.8f, lc);
    Arc(x, y - s*0.25f, s*0.3f, s*0.5f, 180, 360, lc);
    Rect(x - s*0.5f, y - s*0.25f, x - s*0.3f, y, lc);
    if (locked) Rect(x + s*0.3f, y - s*0.25f, x + s*0.5f, y, lc);
    // двигатель
    const CRGBA& ec = shade ? *shade : (engine ? WHITE : RED);
    x = btnX[1] + dx;
    Arc(x, y, s*0.55f, s*0.78f, -55, 235, ec);
    Rect(x - s*0.11f, y - s, x + s*0.11f, y - s*0.1f, ec);
    // фары
    const CRGBA& fc = shade ? *shade : (lights ? YELLOW : WHITE);
    x = btnX[2] + dx;
    for (int i = -1; i <= 1; ++i)
        Rect(x - s*0.9f, y + i*s*0.45f - s*0.09f, x - s*0.1f, y + i*s*0.45f + s*0.09f, fc);
    Arc(x + s*0.15f, y, s*0.5f, s*0.7f, -90, 90, fc);
    Rect(x + s*0.05f, y - s*0.7f, x + s*0.22f, y + s*0.7f, fc);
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

    bool engine = engineOff != veh;
    if (!engine)
    {
        Coast((float*)((uintptr_t)veh + V_SPEED));
        // скорость берём уже после остановки, мелкое дрожание не показываем
        kmh = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]) * 180.0f;
        if (kmh < 2.0f) { kmh = 0.0f; v[0] = 0.0f; v[1] = 0.0f; }
        AT(uint8_t, V_FLAGS) &= ~0x10;
    }
    bool locked = AT(int, V_DOORLOCK) == 2;
    bool lights = ((AT(uint8_t, V_LIGHTS) >> 3) & 3) == 2;

    STEP("2 данные машины прочитаны");
    // запоминаем настройки графики, чтобы вернуть их другим модам
    void* oldTexture = nullptr;
    void* oldAlpha = nullptr;
    RenderStateGet(1, &oldTexture);
    RenderStateGet(12, &oldAlpha);
    RenderState(1, nullptr);      // без текстуры
    RenderState(12, (void*)1);    // прозрачность

    STEP("3 настройки рисования");
    // круг: чёрная обводка, серое кольцо, красная зона
    float cx = w * 0.295f + h * 0.042f * 2.75f;   // над средней кнопкой
    float cy = h * 0.73f, R = h * 0.0935f;
    Arc(cx, cy, R*0.72f, R*1.06f, 119, 421, BLACK);
    Arc(cx, cy, R*0.77f, R,       121, 388, TRACK);
    Arc(cx, cy, R*0.77f, R,       388, 419, RED);
    // полоска как тахометр: на каждой передаче доходит до красного поля
    float part = kmh / ShiftSpeed(veh, gear, kmh) * 0.93f;
    // до переключения полоска не касается красной: у края она только подползает
    if (part > 0.78f) part = 0.78f + 0.09f * (1.0f - expf(-(part - 0.78f) / 0.09f));
    // стрелка тахометра не прыгает: при переключении плавно откатывается
    static float shown = 0.0f;
    static double shownTime = 0.0;
    double now = Now();
    // в красную зону полоска заходит ровно тогда, когда игра переключает передачу вверх
    static void* shiftCar = nullptr;
    static int prevGear = 0;
    static double flashUntil = 0.0;
    if (veh != shiftCar) { shiftCar = veh; flashUntil = 0.0; }
    else if (prevGear >= 1 && gear == prevGear + 1 && kmh > 15.0f) flashUntil = now + 0.11;
    prevGear = gear;
    bool flash = now < flashUntil;
    if (flash) part = 0.98f;
    float dt = (float)(now - shownTime);
    shownTime = now;
    if (dt > 0.05f) dt = 0.05f;
    float rate = flash ? 40.0f : (part < shown ? 13.0f : 18.0f);   // откат от красной быстрый
    shown += (part - shown) * (1.0f - expf(-dt * rate));
    // на нуле видна белая риска в начале
    Arc(cx, cy, R*0.77f, R, 121, 121 + fmaxf(2.5f, 298*shown), WHITE);

    // значки под кругом: сначала чёрная обводка, потом сами значки
    float iy = cy + R*1.22f, q = R*0.11f;
    float o = fmaxf(1.5f, h * 0.0022f);
    for (int i = 4; i < 8; ++i)
        Icons(cx + OX[i]*o*1.4f, iy + OY[i]*o*1.4f, q, R, lights, locked, engine, &BLACK);
    Icons(cx, iy, q, R, lights, locked, engine, nullptr);
    STEP("4 круг нарисован");
    // кнопки
    btnR = h * 0.042f;
    btnY = h * 0.91f;
    for (int i = 0; i < 3; ++i)
    {
        btnX[i] = w * 0.295f + i * btnR * 2.75f;
        Arc(btnX[i], btnY, 0,           btnR*0.90f, 0, 360, GLASS);   // прозрачно-серый круг
        Arc(btnX[i], btnY, btnR*0.90f,  btnR,       0, 360, RIM);     // светлая обводка
        Arc(btnX[i], btnY, btnR,        btnR*1.09f, 0, 360, BLACK);   // чёрный край
    }

    for (int i = 4; i < 8; ++i)
        ButtonIcons(OX[i]*o*1.4f, OY[i]*o*1.4f, lights, locked, engine, &BLACK);
    ButtonIcons(0, 0, lights, locked, engine, nullptr);

    STEP("5 кнопки нарисованы");
    // текст
    char buf[16];
    SetProportional(1);
    SetFontStyle(1);
    SetOrientation(0);
    SetEdge(0);
    outline = fmaxf(1.5f, h * 0.0022f);
    STEP("6 шрифт настроен");
    snprintf(buf, sizeof(buf), "%d", (int)kmh);
    Text(buf, cx, cy - R*0.3f, h / 382.0f);
    if (kmh < 1.0f)     snprintf(buf, sizeof(buf), "N");
    else if (gear == 0) snprintf(buf, sizeof(buf), "R");
    else                snprintf(buf, sizeof(buf), "%d", gear);
    Text(buf, cx, cy + R*0.42f, h / 718.0f);
    Text("KM/H", cx, cy + R*0.82f, h / 891.0f);
    int hp = (int)(AT(float, V_HEALTH) / 10.0f);
    if (hp < 0) hp = 0;
    if (hp > 100) hp = 100;
    snprintf(buf, sizeof(buf), "%d", hp);
    Text(buf, cx - R*0.62f, cy + R*1.22f + R*0.02f, h / 1136.0f);
    STEP("7 текст добавлен");
    STEP("8 кадр готов");
    traced = true;
    RenderState(1, oldTexture);
    RenderState(12, oldAlpha);

    // раз в 300 кадров отмечаем в логе, что спидометр ещё работает
    static unsigned frames = 0;
    if (++frames % 300 == 0)
    {
        char alive[64];
        snprintf(alive, sizeof(alive), "жив: кадр %u", frames);
        Log(alive);
    }

    visible = true;
}

// звук мотора: пока двигатель заглушен, игра не должна его проигрывать
static void (*CancelEngineSound)(void*, short);
static void (*PlayerEngine_orig)(void*, void*);
static void (*DummyEngine_orig)(void*, void*);

static bool Muted(void* audio)
{
    // звуковой блок лежит внутри самой машины
    if (!engineOff || (uintptr_t)audio - (uintptr_t)engineOff >= 0x600) return false;
    for (short i = 0; i < 12; ++i) CancelEngineSound(audio, i);
    return true;
}

static void PlayerEngine_hook(void* audio, void* params)
{
    if (!Muted(audio)) PlayerEngine_orig(audio, params);
}

static void DummyEngine_hook(void* audio, void* params)
{
    if (!Muted(audio)) DummyEngine_orig(audio, params);
}

static void Touch_hook(int type, int finger, int x, int y)
{
    Touch_orig(type, finger, x, y);
    if (type != 2 || !visible) return;   // 2 = нажатие

    void* veh = MyVehicle();
    if (!veh) return;

    // ближайшая кнопка; зона нажатия заметно больше самого круга
    int i = -1;
    float best = btnR * btnR * 2.56f;
    for (int k = 0; k < 3; ++k)
    {
        float dx = x - btnX[k], dy = y - btnY;
        float d = dx*dx + dy*dy;
        if (d <= best) { best = d; i = k; }
    }
    if (i >= 0)
    {
        if (i == 0)
            AT(int, V_DOORLOCK) = AT(int, V_DOORLOCK) == 2 ? 1 : 2;
        else if (i == 1)
        {
            if (engineOff == veh) { engineOff = nullptr; AT(uint8_t, V_FLAGS) |= 0x10; }
            else
            {
                float* v = (float*)((uintptr_t)veh + V_SPEED);
                engineOff = veh;
                coast = sqrtf(v[0]*v[0] + v[1]*v[1]);
                coastTime = Now();
                AT(uint8_t, V_FLAGS) &= ~0x10;
            }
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
// Адреса взяты из этой libGTASA.so (32 бит, 2.00).
#define ADDR_HUD_DRAW   0x43A3FC   // сама CHud::Draw
#define SLOT_HUD_DRAW   0x6737EC   // ячейка с её адресом
#define SLOT_TOUCH      0x675DE4   // ячейка с адресом AND_TouchEvent
#define SLOT_PLAYER_ENGINE 0x670948   // звук мотора машины игрока
#define SLOT_DUMMY_ENGINE  0x67179C   // звук мотора без водителя
static bool HookSlot(uintptr_t slot, void* hook, void** orig)
{
    uintptr_t page = slot & ~(uintptr_t)0xFFF;
    if (mprotect((void*)page, 0x1000, PROT_READ | PROT_WRITE) != 0) return false;
    if (!*(void**)slot) return false;
    *orig = *(void**)slot;
    *(void**)slot = hook;
    return true;
}

ON_MOD_LOAD()
{
    Log("load: старт v26", "w");
    void* game = aml->GetLibHandle("libGTASA.so");
    if (!game) return;

    bool ok = true;
    #define SYM(var, name) do { *(uintptr_t*)&var = aml->GetSym(game, name); if (!var) { ok = false; Log(name); } } while (0)
    SYM(FindPlayerVehicle, "_Z17FindPlayerVehicleib");
    SYM(FindPlayerPed,     "_Z13FindPlayerPedi");
    SYM(Poly,              "_ZN9CSprite2d13Draw2DPolygonEffffffffRK5CRGBA");
    SYM(RenderState,       "_Z16RwRenderStateSet13RwRenderStatePv");
    SYM(RenderStateGet,    "_Z16RwRenderStateGet13RwRenderStatePv");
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

    uintptr_t draw = aml->GetSym(game, "_ZN4CHud4DrawEv");
    if (!draw) { Log("load: CHud::Draw не найдена"); return; }
    // начало библиотеки в памяти считаем по самой функции
    uintptr_t base = (draw & ~(uintptr_t)1) - ADDR_HUD_DRAW;

    char info[128];
    snprintf(info, sizeof(info), "base %08x, getlib %08x, slot %08x, draw %08x",
             (unsigned)base, (unsigned)aml->GetLib("libGTASA.so"),
             (unsigned)*(uintptr_t*)(base + SLOT_HUD_DRAW), (unsigned)draw);
    Log(info);

    if (!HookSlot(base + SLOT_HUD_DRAW, (void*)HudDraw_hook, (void**)&HudDraw_orig))
    {
        Log("load: не удалось подменить вызов");
        return;
    }
    if (!HookSlot(base + SLOT_TOUCH, (void*)Touch_hook, (void**)&Touch_orig))
        Log("load: кнопки не подключены");
    *(uintptr_t*)&CancelEngineSound = aml->GetSym(game, "_ZN21CAEVehicleAudioEntity24CancelVehicleEngineSoundEs");
    if (!CancelEngineSound ||
        !HookSlot(base + SLOT_PLAYER_ENGINE, (void*)PlayerEngine_hook, (void**)&PlayerEngine_orig) ||
        !HookSlot(base + SLOT_DUMMY_ENGINE, (void*)DummyEngine_hook, (void**)&DummyEngine_orig))
        Log("load: звук не подключен");
    Log("load: готово");
}
