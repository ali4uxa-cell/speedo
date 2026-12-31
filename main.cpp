#include <mod/amlmod.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <dlfcn.h>
#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include "zvuk.h"

MYMOD(my.gtasa.speedo, MySpeedo, 1.11, Me)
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
static int*  RsGlobal;

static const CRGBA BLACK = {0,0,0,255};
static const CRGBA WHITE = {255,255,255,255},
                   GLASS = {28,28,32,150}, RIM = {222,222,224,240}, RED = {220,30,30,255},
                   TRACK = {130,130,129,255}, YELLOW = {255,210,60,255};

// журнал загрузки: по нему видно, почему мод не заработал
#define LOG_PATH "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/speedo_log.txt"
static void Log(const char* msg, const char* mode = "a")
{
    FILE* f = fopen(LOG_PATH, mode);
    if (!f) return;
    fprintf(f, "%s\n", msg);
    fclose(f);
}
static float btnX[3], btnY, btnR;
// место блока по горизонтали: центр спидометра стоит на 76% ширины экрана
#define BLOCK_X(w, h) ((w) * 0.76f + (h) * 0.02f)

// какой транспорт: спрашиваем у самой игры по номеру модели
typedef int (*ModelCheck)(int);
static ModelCheck IsBike, IsBmx, IsQuad, IsBoat, IsCar, IsMonster, IsPlane, IsHeli;
static bool Is(ModelCheck f, int model) { return f && (f(model) & 0xFF); }
static bool hasLock = true;      // есть двери: нужна кнопка замка
static bool bare = false;         // самолёт, вертолёт, лодка, велик: без кнопок и их значков
static bool hasSignals = false;   // есть поворотники и аварийка

// единицы скорости: 0 = м/с, 1 = км/ч. Выбор хранится в файле
#define UNIT_PATH "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/speedo_units.txt"
static int unitKmh = 0;
static float UnitDiv() { return unitKmh ? 1.0f : 3.6f; }
static const char* UnitName() { return unitKmh ? "KM/H" : "M/S"; }

static void LoadUnit()
{
    FILE* f = fopen(UNIT_PATH, "r");
    if (!f) return;
    unitKmh = fgetc(f) == '1';
    fclose(f);
}

static void UnitChanged(int, int value, void*)
{
    unitKmh = value != 0;
    FILE* f = fopen(UNIT_PATH, "w");
    if (!f) return;
    fputc(unitKmh ? '1' : '0', f);
    fclose(f);
}

// объявление на случай, если amlmod.h его не подключает (сама функция лежит в aml/mod)
void* GetInterface(const char* szInterfaceName);

// из SAUtils нужна одна функция; первые три объявлены только чтобы она стояла на своём месте
// (порядок взят из официального isautils.h)
struct SAUtilsMenu
{
    virtual uintptr_t IsFLALoaded() = 0;
    virtual int AddSettingsItem() = 0;
    virtual int ValueOfSettingsItem(int) = 0;
    virtual int AddClickableItem(unsigned char tab, const char* name, int init, int min, int max,
                                 const char** names, void (*changed)(int, int, void*)) = 0;
};

static void AddMenuItem()
{
    static bool done = false;
    if (done) return;
    done = true;
    SAUtilsMenu* menu = (SAUtilsMenu*)GetInterface("SAUtils");
    if (!menu) { Log("меню: SAUtils не найден"); return; }
    static const char* names[2] = { "m/s", "km/h" };
    menu->AddClickableItem(5, "Speedometer Units", unitKmh, 0, 1, names, UnitChanged);    // 5 = Mods Settings
    Log("меню: переключатель добавлен");
}
static double drawnAt = 0.0;    // когда кнопки рисовались в последний раз

static double Now()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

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

static const CRGBA ZONE = {187,50,44,255};   // красная зона круга
static const float OX[8] = {-1, 1, 0, 0, -0.7f, 0.7f, -0.7f, 0.7f};
static const float OY[8] = { 0, 0,-1, 1, -0.7f,-0.7f,  0.7f, 0.7f};

// ---------- свои буквы и цифры, как на образце ----------
struct Pen { float x, y, w, h, t, grow; const CRGBA* c; };   // коробка буквы и толщина штриха

// полоса для глитча: рисуется только часть между clipTop и clipBot, сдвинутая на clipDx
static float clipTop = -1e9f, clipBot = 1e9f, clipDx = 0.0f;

struct Pt { float x, y; };

static int Cut(const Pt* in, int n, Pt* out, float edge, float side)
{
    int m = 0;
    for (int i = 0; i < n; ++i)
    {
        Pt a = in[i], b = in[(i + 1) % n];
        float da = (a.y - edge) * side, db = (b.y - edge) * side;
        if (da >= 0) out[m++] = a;
        if ((da >= 0) != (db >= 0))
        {
            float t = da / (da - db);
            out[m++] = {a.x + (b.x - a.x) * t, edge};
        }
    }
    return m;
}

// четырёхугольник штриха, точки по кругу: a, b, c, d
static void Quad(Pt a, Pt b, Pt c, Pt d, const CRGBA& col)
{
    if (clipTop < -1e8f) { Poly(a.x,a.y, b.x,b.y, d.x,d.y, c.x,c.y, col); return; }
    Pt q[4] = {a, b, c, d}, t[8], r[12];
    int n = Cut(q, 4, t, clipTop, 1.0f);
    n = Cut(t, n, r, clipBot, -1.0f);
    for (int i = 1; i + 1 < n; ++i)
        Poly(r[0].x + clipDx, r[0].y,  r[i].x + clipDx, r[i].y,
             r[i+1].x + clipDx, r[i+1].y,  r[i+1].x + clipDx, r[i+1].y, col);
}

// ломаная в долях коробки: пары x,y от 0 до 1; не больше 20 точек.
// Углы сводятся «на ус», поэтому нет ни щелей, ни зубцов
static void Line(const Pen& p, const float* v, int n)
{
    float half = p.t * 0.5f + p.grow;
    float x[20], y[20], ox[20], oy[20];
    if (n > 20) n = 20;
    for (int i = 0; i < n; ++i)
    {
        x[i] = p.x + p.t*0.5f + v[i*2]   * (p.w - p.t);
        y[i] = p.y + p.t*0.5f + v[i*2+1] * (p.h - p.t);
    }
    bool closed = n > 2 && fabsf(x[0]-x[n-1]) < 0.5f && fabsf(y[0]-y[n-1]) < 0.5f;

    // направление отрезка от точки i к следующей
    auto dir = [&](int i, float& dx, float& dy)
    {
        dx = x[i+1] - x[i];  dy = y[i+1] - y[i];
        float len = sqrtf(dx*dx + dy*dy);
        if (len < 0.001f) { dx = 1; dy = 0; return; }
        dx /= len;  dy /= len;
    };
    for (int i = 0; i < n; ++i)
    {
        float ax, ay, bx, by;                       // входящий и выходящий отрезки
        dir(i > 0 ? i-1 : (closed ? n-2 : 0), ax, ay);
        dir(i < n-1 ? i : (closed ? 0 : n-2), bx, by);
        float nx = -ay - by, ny = ax + bx;          // сумма нормалей
        float len = sqrtf(nx*nx + ny*ny);
        if (len < 0.001f) { nx = -ay; ny = ax; len = 1; }
        nx /= len;  ny /= len;
        float k = nx * -ay + ny * ax;               // косинус половины поворота
        float m = half / fmaxf(k, 0.72f);
        ox[i] = nx * m;  oy[i] = ny * m;
        if (!closed && (i == 0 || i == n-1))        // ровные концы
        {
            float e = i == 0 ? -half : half;
            x[i] += (i == 0 ? bx : ax) * e;
            y[i] += (i == 0 ? by : ay) * e;
        }
    }
    for (int i = 0; i + 1 < n; ++i)
        Quad({x[i]+ox[i], y[i]+oy[i]}, {x[i+1]+ox[i+1], y[i+1]+oy[i+1]},
             {x[i+1]-ox[i+1], y[i+1]-oy[i+1]}, {x[i]-ox[i], y[i]-oy[i]}, *p.c);
}

// дуга овала с центром (cx,cy) и радиусами (rx,ry) в долях коробки
static void Oval(const Pen& p, float cx, float cy, float rx, float ry, float a0, float a1)
{
    float v[38];
    for (int i = 0; i <= 18; ++i)
    {
        float a = (a0 + (a1 - a0) * i / 18.0f) * 0.0174533f;
        v[i*2] = cx + cosf(a)*rx;  v[i*2+1] = cy + sinf(a)*ry;
    }
    Line(p, v, 19);
}

#define L(...) do { static const float v[] = {__VA_ARGS__}; Line(p, v, sizeof(v)/sizeof(float)/2); } while (0)
static void Glyph(const Pen& p, char ch)
{
    switch (ch)
    {
    case '0': Oval(p, .5f,.5f,.5f,.5f, 0,360); break;
    case '1': L(0,.2f, .75f,0, .75f,1); break;
    case '2': Oval(p, .5f,.28f,.48f,.28f, 180,390); L(.916f,.42f, .02f,1, 1,1); break;
    case '3': Oval(p, .48f,.25f,.44f,.25f, 200,450); Oval(p, .5f,.73f,.5f,.27f, 270,520); break;
    case '4': L(.72f,1, .72f,0, 0,.7f, 1,.7f); break;
    case '5': L(.9f,0, .14f,0, .08f,.46f); Oval(p, .48f,.69f,.52f,.31f, 228,500); break;
    case '6': L(.78f,0, .1f,.55f); Oval(p, .5f,.69f,.5f,.31f, 0,360); break;
    case '7': L(0,0, 1,0, .3f,1); break;
    case '8': Oval(p, .5f,.25f,.42f,.25f, 0,360); Oval(p, .5f,.73f,.5f,.27f, 0,360); break;
    case '9': Oval(p, .5f,.31f,.5f,.31f, 0,360); L(.9f,.45f, .22f,1); break;
    case 'N': L(0,1, 0,0, 1,1, 1,0); break;
    case 'R': L(0,1, 0,0, .55f,0); Oval(p, .55f,.27f,.45f,.27f, 270,450); L(.55f,.54f, 0,.54f); L(.5f,.54f, 1,1); break;
    case 'S': Oval(p, .5f,.26f,.47f,.26f, 340,90); Oval(p, .5f,.74f,.5f,.26f, 270,520); break;
    case 'K': L(0,0, 0,1); L(.95f,0, 0,.6f); L(.32f,.4f, 1,1); break;
    case 'M': L(0,1, .08f,0, .5f,.72f, .92f,0, 1,1); break;
    case '/': L(0,1, 1,0); break;
    case 'H': L(0,0, 0,1); L(1,0, 1,1); L(0,.5f, 1,.5f); break;
    }
}
#undef L

// ширина буквы относительно высоты
static float Wide(char ch)
{
    switch (ch)
    {
    case '0': return 0.84f;  case '1': return 0.42f;  case '/': return 0.55f;
    case 'N': return 0.95f;  case 'M': return 1.10f;  case 'K': case 'H': return 0.80f;
    default:  return 0.68f;
    }
}

// надпись по центру (cx,cy): h - высота букв, t - штрих, o - чёрная обводка
static void Label(const char* s, float cx, float cy, float h, float t, float o, const CRGBA& color)
{
    float gap = t*0.55f + o*0.6f, total = -gap;
    for (const char* c = s; *c; ++c) total += Wide(*c)*h + gap;
    for (int pass = 0; pass < 2; ++pass)          // сначала вся обводка, потом буквы
    {
        float x = cx - total*0.5f;
        for (const char* c = s; *c; ++c)
        {
            Pen p = {x, cy - h*0.5f, Wide(*c)*h, h, t, pass ? 0.0f : o, pass ? &color : &BLACK};
            Glyph(p, *c);
            x += p.w + gap;
        }
    }
}

// треснутое число: полоски разъезжаются рывками; k от 1 (сразу после удара) до 0
static void GlitchLabel(const char* str, float cx, float cy, float h, float t, float o,
                        const CRGBA& color, float k, double now)
{
    float top = cy - h*0.5f - o - 2.0f;
    float part = (h + 2.0f*o + 4.0f) / 5.0f;
    float gap = fmaxf(1.0f, h * 0.035f) * k;          // щель-трещина
    unsigned frame = (unsigned)(now * 18.0);           // новый рывок 18 раз в секунду
    for (int i = 0; i < 5; ++i)
    {
        unsigned n = (frame * 5u + i + 1u) * 2654435761u;
        float rnd = ((n >> 16) & 255) / 127.5f - 1.0f;   // от -1 до 1
        clipTop = top + i*part + gap*0.5f;
        clipBot = top + (i + 1)*part - gap*0.5f;
        clipDx = rnd * h * 0.22f * k;
        Label(str, cx, cy, h, t, o, color);
    }
    clipTop = -1e9f; clipBot = 1e9f; clipDx = 0.0f;
}

// последнее, что было на экране: нужно, чтобы показать удар после вылета с мотоцикла
static double hitUntil = 0.0, seenTime = 0.0;
static bool   pendingHit = false;   // игра сообщила об ударе или попадании
static float  seenKmh = 0.0f, seenX = 0.0f, seenY = 0.0f, seenR = 0.0f;
static int    hitKind = 0;   // 0 стена или машина, 1 пешеход, 2 столб, забор и прочие предметы

static float Clamp01(float);

static void HitNumber(int kmh, float cx, float cy, float R, double now)
{
    static const CRGBA HITS[3] = {{255,150,30,255}, {255,60,90,255}, {255,230,60,255}};
    const CRGBA& HIT = HITS[hitKind];
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", (int)(kmh / UnitDiv()));
    float k = Clamp01((float)((hitUntil - now) / 0.8));
    GlitchLabel(buf, cx, cy - R*0.085f, R*0.378f, R*0.085f, R*0.045f, HIT, k, now);
}

// машина, за рулём которой сидит игрок; иначе nullptr
static void* MyVehicle()
{
    void* veh = FindPlayerVehicle(-1, false);
    if (!veh || AT(void*, V_DRIVER) != FindPlayerPed(-1)) return nullptr;
    return veh;
}


// замок. Значение 2 в игре закрывает двери для всех, и для самого игрока тоже,
// поэтому рядом с машиной пешком игрока дверь на время открывается
static void*     lockCar  = nullptr;   // последняя машина игрока
static uintptr_t lockType = 0;         // её тип: вдруг на этом месте уже другой объект
static bool      unlocked = true;      // замок открыт, пока игрок его не закроет
static int16_t   lockModel = 0;        // и модель
static bool SafeRead(uintptr_t addr, void* out, size_t size);

// машина замка ещё та же: после загрузки сохранения её память может быть освобождена
static bool LockAlive()
{
    uintptr_t type = 0;
    int16_t model = 0;
    return lockCar && SafeRead((uintptr_t)lockCar, &type, sizeof(type)) && type == lockType &&
           SafeRead((uintptr_t)lockCar + 0x26, &model, sizeof(model)) && model == lockModel;
}

static const float* Pos(const void* e)
{
    uintptr_t m = *(const uintptr_t*)((uintptr_t)e + 0x14);
    return (const float*)(m ? m + 0x30 : (uintptr_t)e + 0x04);
}

static void SetLock(void* veh, bool lock)
{
    int& d = *(int*)((uintptr_t)veh + V_DOORLOCK);
    if (d >= 0 && d <= 2) d = lock ? 2 : 1;      // особые замки миссий не трогаем
}

static void UpdateLock(void* mine)
{
    if (mine)
    {
        int16_t model = *(int16_t*)((uintptr_t)mine + 0x26);
        if (mine != lockCar || model != lockModel)
        {
            if (mine != lockCar && LockAlive()) SetLock(lockCar, false);
            lockCar = mine;
            lockModel = model;
            lockType = *(uintptr_t*)mine;
            unlocked = true;
        }
        SetLock(mine, !unlocked);
        return;
    }
    void* ped = FindPlayerPed(-1);
    if (!ped || !LockAlive()) return;
    const float* a = Pos(ped);
    const float* b = Pos(lockCar);
    float dx = a[0]-b[0], dy = a[1]-b[1], dz = a[2]-b[2];
    bool near = dx*dx + dy*dy + dz*dz < 6.0f*6.0f;
    SetLock(lockCar, !unlocked && !near);
}

// чтение памяти без вылета: по неверному адресу просто вернёт false
static bool SafeRead(uintptr_t addr, void* out, size_t size)
{
    // через трубу: на неверном адресе write вернёт ошибку, а /proc/self/mem не нужен
    static int fd[2];
    static bool ready = pipe(fd) == 0;
    if (!ready || addr < 0x10000 || size > 512) return false;
    ssize_t n = write(fd[1], (const void*)addr, size);
    if (n <= 0) return false;
    return read(fd[0], out, (size_t)n) == n && (size_t)n == size;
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
static int16_t engineModel = 0;     // её модель
static float coast = 0.0f;          // наибольшая разрешённая скорость
static double coastTime = 0.0;

// запуск двигателя: пока идёт звук, машина трясётся
static void*  startCar = nullptr;
static double startTime = 0.0, startLen = 0.0;
static bool   startOk = true;     // false: неудачная попытка
static int    startFails = 0;     // неудач подряд, не больше двух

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

// анимация замка: 0 - закрыт, 1 - открыт
static float lockT = 0.0f;

static float LockLift()     // дужка поднимается плавно
{
    return lockT * lockT * (3.0f - 2.0f * lockT);
}

static CRGBA LockColor()    // закрытый красный, открытый белый
{
    return { (uint8_t)(RED.r + (WHITE.r - RED.r) * lockT),
             (uint8_t)(RED.g + (WHITE.g - RED.g) * lockT),
             (uint8_t)(RED.b + (WHITE.b - RED.b) * lockT), 255 };
}

// положение анимации двигателя и фар (0..1), общее для кнопок и мини значков
static float es = 1.0f, ls = 0.0f;

static void Animate(bool lights, bool engine)
{
    // двигатель и фары идут к нужному состоянию за 0.3 с
    static double last = 0.0;
    double t = Now();
    float dt = (float)(t - last);
    last = t;
    float et = engine ? 1.0f : 0.0f, lt = lights ? 1.0f : 0.0f;
    if (dt > 0.3f) { es = et; ls = lt; }          // только что сели: без анимации
    float step = fminf(dt, 0.05f) / 0.3f;
    es = es < et ? fminf(es + step, et) : fmaxf(es - step, et);
    ls = ls < lt ? fminf(ls + step, lt) : fmaxf(ls - step, lt);
}

// значки под кругом, формы сняты с образца по пикселям (u = R/78);
// если задан shade, все части рисуются этим цветом (обводка)
static float Smooth(float);

static CRGBA Mix(const CRGBA&, const CRGBA&, float, float);

static void Icons(float cx, float iy, float R, bool lights,
                  const CRGBA& car, const CRGBA* shade)
{
    static const CRGBA OFF  = {100,101,103,255};   // погашенные фары и полоски
    static const CRGBA DARK = {38,38,40,255};      // двигатель заглушен
    const CRGBA& cc    = shade ? *shade : car;
    const CRGBA& lamp  = shade ? *shade : (lights ? WHITE : OFF);
    const CRGBA& lines = shade ? *shade : OFF;
    const CRGBA  li    = shade ? *shade : LockColor();
    const float  e     = Smooth(es);
    const CRGBA  ei    = shade ? *shade : Mix(DARK, WHITE, e, 1.0f);
    float u = R / 78.0f;
    auto Box = [&](float x, float x1, float y1, float x2, float y2, const CRGBA& c)
    { Rect(x + x1*u, iy + y1*u, x + x2*u, iy + y2*u, c); };

    float x = cx - (bare || !hasLock ? 0.0f : 51.0f)*u;    // машина: крыша трапецией и корпус
    Poly(x - 5.2f*u, iy - 3.1f*u,  x + 5.2f*u, iy - 3.1f*u,
         x - 4.3f*u, iy - 6.1f*u,  x + 4.3f*u, iy - 6.1f*u, cc);
    Box(x, -8.0f, -3.1f, 8.0f, 0.9f, cc);
    if (bare) return;
    if (!hasLock) iy -= R*0.43f;   // у мотоциклов и багги фара и двигатель стоят под передачей

    x = cx - 17.5f*u;           // фары
    Box(x, -10.5f, -6.1f, -0.5f, 5.9f, lamp);
    for (int i = 0; i < 3; ++i)
        Box(x, 0.5f, -4.1f + i*4.0f, 10.5f, -2.2f + i*4.0f, lines);

    if (hasLock)
    {
        x = cx + 17.5f*u;                              // замок: дужка со скошенными углами
        Box(x, -5.5f, -0.8f, 5.5f, 5.9f, li);
        float up = -2.0f * LockLift();                // у открытого дужка поднята
        Box(x, -2.5f, -6.1f + up, 2.5f, -4.4f + up, li);
        for (int s = -1; s <= 1; s += 2)
        {
            float leg = s > 0 ? -0.7f - 2.3f * LockLift() : -0.7f;   // правый конец выходит из корпуса
            Box(x, s < 0 ? -4.5f : 2.8f, -4.6f + up, s < 0 ? -2.8f : 4.5f, leg, li);
            float top = iy + (up - 6.1f)*u, side = iy + (up - 4.6f)*u;
            Poly(x + s*4.5f*u, side,  x + s*2.5f*u, side,  x + s*2.5f*u, top,  x + s*2.5f*u, top, li);
        }
    }

    x = cx + (hasLock ? 52.5f : 17.5f)*u;          // включатель: маленький ключ
    {
        float m = 13.0f*u, a = 45.0f*e * 0.0174533f, co = cosf(a), si = sinf(a);
        auto part = [&](float x1, float y1, float x2, float y2)
        {
            float px[4] = {x1, x2, x1, x2}, py[4] = {y2, y2, y1, y1}, X[4], Y[4];
            for (int i = 0; i < 4; ++i)
            {
                X[i] = x + m * (px[i]*co - py[i]*si);
                Y[i] = iy + m * (px[i]*si + py[i]*co);
            }
            Poly(X[0], Y[0], X[1], Y[1], X[2], Y[2], X[3], Y[3], ei);
        };
        Arc(x + m*0.30f*si, iy - m*0.30f*co, m*0.10f, m*0.24f, 0, 360, ei);
        part(-0.07f, -0.09f, 0.07f, 0.54f);
        part(0.0f,  0.27f, 0.23f,  0.35f);
        part(0.0f,  0.44f, 0.19f,  0.52f);
    }
}

// угловатые цифры под машиной, как на образце (h = 8, ширина 6.4, в долях u = R/78)
static void SmallNumber(const char* s, float cx, float cy, float R, const CRGBA& color)
{
    static const float D0[] = {.3f,0, .7f,0, 1,.2f, 1,.8f, .7f,1, .3f,1, 0,.8f, 0,.2f, .3f,0};
    static const float D1[] = {.15f,.22f, .6f,0, .6f,1};
    static const float D2[] = {0,.2f, .3f,0, .7f,0, 1,.2f, 1,.35f, 0,1, 1,1};
    static const float D3[] = {0,.15f, .3f,0, .75f,0, 1,.2f, 1,.32f, .7f,.5f, 1,.68f, 1,.8f, .75f,1, .3f,1, 0,.85f};
    static const float D3M[] = {.35f,.5f, .7f,.5f};
    static const float D4[] = {.72f,1, .72f,0, 0,.68f, 1,.68f};
    static const float D5[] = {.95f,0, .05f,0, .05f,.45f, .7f,.45f, 1,.65f, 1,.8f, .7f,1, .25f,1, 0,.85f};
    static const float D6[] = {.85f,0, .35f,0, 0,.3f, 0,.8f, .3f,1, .7f,1, 1,.8f, 1,.68f, .7f,.48f, 0,.52f};
    static const float D7[] = {0,0, 1,0, .35f,1};
    static const float D8[] = {.3f,.5f, .05f,.32f, .05f,.18f, .3f,0, .7f,0, .95f,.18f, .95f,.32f, .7f,.5f,
                               1,.7f, 1,.82f, .7f,1, .3f,1, 0,.82f, 0,.7f, .3f,.5f, .7f,.5f};
    static const float D9[] = {1,.48f, .3f,.52f, 0,.32f, 0,.2f, .3f,0, .7f,0, 1,.2f, 1,.7f, .65f,1, .15f,1};
    static const float* const D[10] = {D0, D1, D2, D3, D4, D5, D6, D7, D8, D9};
    static const int N[10] = {9, 3, 7, 11, 4, 9, 10, 3, 16, 10};

    float u = R / 78.0f, w = 6.4f*u, h = 8.0f*u, step = w + 1.8f*u;
    int len = 0;
    while (s[len]) ++len;
    for (int pass = 0; pass < 2; ++pass)           // сначала обводка, потом цифры
    {
        float x = cx - (len*step - 1.8f*u) * 0.5f;
        for (int i = 0; i < len; ++i, x += step)
        {
            int d = s[i] - '0';
            if (d < 0 || d > 9) continue;
            Pen p = {x, cy - h*0.5f, w, h, 1.9f*u, pass ? 0.0f : u, pass ? &color : &BLACK};
            Line(p, D[d], N[d]);
            if (d == 3) Line(p, D3M, 2);
        }
    }
}

// ---------- минималистичная анимация: элементы вырастают на месте ----------
static float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

static CRGBA Mix(const CRGBA& a, const CRGBA& b, float t, float alpha)
{
    CRGBA c = a;
    c.r = (uint8_t)(a.r + (b.r - a.r) * t);
    c.g = (uint8_t)(a.g + (b.g - a.g) * t);
    c.b = (uint8_t)(a.b + (b.b - a.b) * t);
    c.a = (uint8_t)(255 * alpha);
    return c;
}

static float Smooth(float t) { return t * t * (3.0f - 2.0f * t); }

static double keyTurned = -10.0;     // когда ключом завели

// угол ключа по часовой: 0 стоит (заглушен), 45 заведён, при запуске проворот до 90 и пружина назад
static float KeyAngle(float s)
{
    float t = (float)(Now() - keyTurned);
    if (s <= 0.0f || t < 0.0f || t > 1.25f) return 45.0f * s;
    if (t < 0.35f) return 90.0f * Smooth(t / 0.35f);
    if (t < 1.0f)  return 90.0f + ((int)(t * 30.0f) % 2 ? 7.0f : -7.0f);   // стартер крутит
    return 90.0f - 45.0f * Smooth((t - 1.0f) / 0.25f);
}

static void EngineIcon(float x, float y, float r, float s)
{
    const CRGBA off = {200, 12, 30, 255};
    CRGBA c = Mix(off, WHITE, s, 1.0f);
    float a = KeyAngle(s) * 0.0174533f, co = cosf(a), si = sinf(a);
    float k = (float)(Now() - keyTurned);
    if (s > 0.0f && k >= 0.35f && k < 1.0f)         // стартер: весь ключ дрожит
    {
        int n = (int)(k * 30.0f);
        x += r * (n % 2 ? 0.07f : -0.07f);
        y += r * (n % 4 < 2 ? 0.04f : -0.04f);
    }
    // прямоугольник ключа в долях кнопки; ключ нарисован стоя, головкой вверх
    auto part = [&](float x1, float y1, float x2, float y2)
    {
        float px[4] = {x1, x2, x1, x2}, py[4] = {y2, y2, y1, y1}, X[4], Y[4];
        for (int i = 0; i < 4; ++i)
        {
            X[i] = x + r * (px[i]*co - py[i]*si);
            Y[i] = y + r * (px[i]*si + py[i]*co);
        }
        Poly(X[0], Y[0], X[1], Y[1], X[2], Y[2], X[3], Y[3], c);
    };
    Arc(x + r*0.30f*si, y - r*0.30f*co, r*0.10f, r*0.24f, 0, 360, c);    // головка
    part(-0.07f, -0.09f, 0.07f, 0.54f);      // стержень
    part(0.0f,  0.27f, 0.23f,  0.35f);      // зубцы
    part(0.0f,  0.44f, 0.19f,  0.52f);
}

// s: 0 = выключены, 1 = включены; лучи вырастают из фары
static void HeadIcon(float x, float y, float r, float s)
{
    CRGBA c = Mix(WHITE, YELLOW, s, 1.0f);
    Rect(x + r*0.09f, y - r*0.37f, x + r*0.23f, y + r*0.37f, c);
    Arc(x + r*0.22f, y, r*0.23f, r*0.37f, -90, 90, c);
    for (int i = -1; i <= 1; ++i)
    {
        float len = r * ((i == 0 ? 0.72f : 0.54f) - 0.05f) * s;
        if (len < r*0.02f) continue;
        float x1 = x - r*0.05f, yy = y + i*r*0.24f;
        Rect(x1 - len, yy - r*0.055f, x1, yy + r*0.055f, c);
    }
}

// значки на кнопках; все размеры в долях радиуса кнопки
static void ButtonIcons()
{
    float r = btnR, y = btnY;
    if (hasLock)
    {
        const CRGBA lc = LockColor();
        float x = btnX[0], lift = LockLift();
        float up = r*0.17f * lift;
        Rect(x - r*0.29f, y - r*0.07f, x + r*0.29f, y + r*0.31f, lc);
        Arc(x, y - r*0.13f - up, r*0.115f, r*0.195f, 180, 360, lc);
        Rect(x - r*0.195f, y - r*0.13f - up, x - r*0.115f, y - r*0.06f, lc);
        Rect(x + r*0.115f, y - r*0.13f - up, x + r*0.195f, y - r*(0.06f + 0.18f*lift), lc);
    }
    EngineIcon(btnX[1], y, r, Smooth(es));
    HeadIcon(btnX[2], y, r, Smooth(ls));
}

// ---------- поворотники и аварийка ----------
// игра своих поворотников не имеет: огни рисуются её же «коронами» по углам техники
static void  (*Corona)(unsigned, void*, unsigned char, unsigned char, unsigned char, unsigned char,
                       const float*, float, float, void*, unsigned char, unsigned char, unsigned char,
                       unsigned char, float, bool, float, bool, float, bool, bool);
static void** CoronaTex;
static float* (*GetColModel)(void*);     // в начале модели столкновений лежит габаритная коробка

static void*   sigCar = nullptr;
static int16_t sigModel = 0;
static int     sigMode = 0;              // 0 выкл, 1 левый, 2 правый, 3 аварийка
static double  sigStart = 0.0;
static float   sigX[3], sigY[3], sigR[3];   // кнопки: левый, правый, аварийка

// щелчки берём из звуков меню самой игры
#define SND_TICK 4          // номер звука; если щелчок не тот, менять здесь
static void (*FrontSound)(void*, int, float, float);
static void*  Audio;

// один цикл 0.75 с: плавно загорается, держится, плавно гаснет, пауза
static float Phase() { return (float)fmod(Now() - sigStart, 0.70); }
static float Ease(float v) { v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); return v * v * (3.0f - 2.0f * v); }
static float Fade()     // яркость 0..1
{
    float t = Phase();
    return Ease(t / 0.05f) * (1.0f - Ease((t - 0.31f) / 0.08f));
}
static bool  Lit()   { return Phase() < 0.35f; }      // для щелчков

// свой проигрыватель на OpenSL ES, библиотека берётся на ходу (без правки сборки)
// два проигрывателя: щелчки поворотников не обрывают звуки замка и фар
static SLAndroidSimpleBufferQueueItf clickQueue, lockQueue, engineQueue;

static bool SoundInit()
{
    void* lib = dlopen("libOpenSLES.so", RTLD_NOW);
    if (!lib) return false;
    typedef SLresult (*Create)(SLObjectItf*, SLuint32, const SLEngineOption*, SLuint32,
                               const SLInterfaceID*, const SLboolean*);
    Create create = (Create)dlsym(lib, "slCreateEngine");
    SLInterfaceID* idEngine = (SLInterfaceID*)dlsym(lib, "SL_IID_ENGINE");
    SLInterfaceID* idPlay   = (SLInterfaceID*)dlsym(lib, "SL_IID_PLAY");
    SLInterfaceID* idQueue  = (SLInterfaceID*)dlsym(lib, "SL_IID_ANDROIDSIMPLEBUFFERQUEUE");
    if (!create || !idEngine || !idPlay || !idQueue) return false;

    SLObjectItf engineObj, mix;
    SLEngineItf engine;
    if (create(&engineObj, 0, nullptr, 0, nullptr, nullptr) != SL_RESULT_SUCCESS ||
        (*engineObj)->Realize(engineObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS ||
        (*engineObj)->GetInterface(engineObj, *idEngine, &engine) != SL_RESULT_SUCCESS ||
        (*engine)->CreateOutputMix(engine, &mix, 0, nullptr, nullptr) != SL_RESULT_SUCCESS ||
        (*mix)->Realize(mix, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) return false;

    SLDataLocator_AndroidSimpleBufferQueue from = { SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 2 };
    SLDataFormat_PCM pcm = { SL_DATAFORMAT_PCM, 1, SL_SAMPLINGRATE_22_05,
                             SL_PCMSAMPLEFORMAT_FIXED_16, SL_PCMSAMPLEFORMAT_FIXED_16,
                             SL_SPEAKER_FRONT_CENTER, SL_BYTEORDER_LITTLEENDIAN };
    SLDataSource source = { &from, &pcm };
    SLDataLocator_OutputMix to = { SL_DATALOCATOR_OUTPUTMIX, mix };
    SLDataSink sink = { &to, nullptr };
    const SLInterfaceID need[1] = { *idQueue };
    const SLboolean yes[1] = { SL_BOOLEAN_TRUE };
    SLAndroidSimpleBufferQueueItf* queues[3] = { &clickQueue, &lockQueue, &engineQueue };
    for (int i = 0; i < 3; ++i)
    {
        SLObjectItf player;
        SLPlayItf play;
        if ((*engine)->CreateAudioPlayer(engine, &player, &source, &sink, 1, need, yes) != SL_RESULT_SUCCESS ||
            (*player)->Realize(player, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS ||
            (*player)->GetInterface(player, *idPlay, &play) != SL_RESULT_SUCCESS ||
            (*player)->GetInterface(player, *idQueue, queues[i]) != SL_RESULT_SUCCESS ||
            (*play)->SetPlayState(play, SL_PLAYSTATE_PLAYING) != SL_RESULT_SUCCESS) return false;
    }
    return true;
}

// свой звук запускается один раз, при первом щелчке
static bool SoundReady()
{
    // static-инициализация выполняется ровно один раз, даже если касание и отрисовка в разных потоках
    static const bool ready = []
    {
        bool ok = SoundInit();
        Log(ok ? "звук: щелчки из записи" : "звук: игровой");
        return ok;
    }();
    return ready;
}

static void Play(SLAndroidSimpleBufferQueueItf queue, const int16_t* data, size_t bytes)
{
    (*queue)->Clear(queue);
    (*queue)->Enqueue(queue, data, bytes);
}

// замок: один из двух звуков наугад
static void LockSound()
{
    if (!SoundReady()) { if (FrontSound) FrontSound(Audio, SND_TICK, 0.0f, 1.0f); return; }
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    unsigned mix = (unsigned)t.tv_nsec * 2654435761u;
    if (mix >> 31) Play(lockQueue, LOCK_A, sizeof(LOCK_A));
    else           Play(lockQueue, LOCK_B, sizeof(LOCK_B));
}

// "тик" при загорании, "так" при гашении; у аварийки свои
static void ClickSound()
{
    static bool was = false;
    static double start = 0.0;
    if (start != sigStart) { start = sigStart; was = false; }   // новое включение: первый "тик" не теряется
    bool lit = sigMode != 0 && Lit();
    if (sigMode && lit != was)
    {
        const int16_t* data = sigMode == 3 ? (lit ? HAZ_TIK : HAZ_TAK) : (lit ? TURN_TIK : TURN_TAK);
        size_t bytes = sigMode == 3 ? (lit ? sizeof(HAZ_TIK)  : sizeof(HAZ_TAK))
                                    : (lit ? sizeof(TURN_TIK) : sizeof(TURN_TAK));
        if (SoundReady()) Play(clickQueue, data, bytes);
        else if (FrontSound) FrontSound(Audio, SND_TICK, 0.0f, lit ? 1.0f : 0.8f);
    }
    was = lit;
}

static void** ModelInfos;   // список описаний всех моделей игры

// настоящие точки фар (out[0..2]) и задних огней (out[3..5]) из модели, справа от центра
static bool LampDummies(int16_t model, float out[6])
{
    uintptr_t info = 0;
    if (!ModelInfos || model < 0 || model >= 20000 ||
        !SafeRead((uintptr_t)(ModelInfos + model), &info, sizeof(info))) return false;
    for (int off = 0x30; off <= 0x90; off += 4)
    {
        uintptr_t st = 0;
        float d[6];
        if (!SafeRead(info + off, &st, sizeof(st)) || (st & 3) || !SafeRead(st, d, sizeof(d))) continue;
        if (!(d[0] >= 0.0f && d[0] < 3.0f && d[1] > 0.3f && d[1] < 10.0f && fabsf(d[2]) < 3.0f &&
              d[3] >= 0.0f && d[3] < 3.0f && d[4] < -0.3f && d[4] > -10.0f && fabsf(d[5]) < 3.0f)) continue;
        for (int i = 0; i < 6; ++i) out[i] = d[i];
        return true;
    }
    return false;
}

static uintptr_t TheCam;            // камера игры
static bool lampsInLoop = false;    // огни ставит игровой цикл, а не HUD

// видно ли огонь с места камеры: корона рисуется поверх кузова своей машины, поэтому прячем сами
static bool LampSeen(void* car, const float pos[3], bool front)
{
    uintptr_t mc = 0, mv = 0;
    float c[16], v[16];
    if (!TheCam || !SafeRead(TheCam + 0x14, &mc, sizeof(mc)) || !SafeRead((uintptr_t)car + 0x14, &mv, sizeof(mv)) ||
        !SafeRead(mc, c, sizeof(c)) || !SafeRead(mv, v, sizeof(v))) return true;
    float dx = c[12] - v[12], dy = c[13] - v[13], dz = c[14] - v[14];
    float lx = dx*v[0] + dy*v[1] + dz*v[2];             // камера: вправо от машины
    float ly = dx*v[4] + dy*v[5] + dz*v[6];             // и вперёд
    if (lx * (pos[0] < 0 ? -1.0f : 1.0f) > fabsf(pos[0])) return true;    // смотрим с этого борта
    return front ? ly > pos[1] : ly < pos[1];
}

static uintptr_t sigType = 0;       // тип объекта машины с сигналом

// машина ещё та же самая: после загрузки сохранения её память может быть уже освобождена
static bool SigAlive()
{
    uintptr_t type = 0;
    int16_t model = 0;
    return SafeRead((uintptr_t)sigCar, &type, sizeof(type)) && type == sigType &&
           SafeRead((uintptr_t)sigCar + 0x26, &model, sizeof(model)) && model == sigModel;
}

static void DrawLamps();

// поворотник сам гаснет после поворота: набрали угол в сторону сигнала и выровнялись
static void AutoCancel()
{
    static double start = 0.0, last = 0.0, turning = 0.0;
    static float heading = 0.0f, total = 0.0f;
    uintptr_t m = 0;
    float v[8];
    if ((sigMode != 1 && sigMode != 2) ||          // аварийку не трогаем
        !SafeRead((uintptr_t)sigCar + 0x14, &m, sizeof(m)) || !SafeRead(m, v, sizeof(v))) return;
    float now_h = atan2f(-v[4], v[5]);             // растёт при повороте влево
    double now = Now();
    if (start != sigStart) { start = sigStart; last = turning = now; heading = now_h; total = 0.0f; return; }
    float d = now_h - heading;
    if (d >  3.14159265f) d -= 6.2831853f;
    if (d < -3.14159265f) d += 6.2831853f;
    float dt = (float)(now - last);
    heading = now_h;
    last = now;
    if (dt <= 0.0f) return;
    total += sigMode == 1 ? d : -d;
    if (total < 0.0f) total = 0.0f;                // вильнули в другую сторону: счёт заново
    if (fabsf(d) / dt > 0.2f) turning = now;       // ещё крутим руль
    if (total > 0.8f && now - turning > 0.4) sigMode = 0;     // повернули больше 45° и выровнялись
}

static void Lamps(void* mine)
{
    // другая техника, в том числе новая на месте удалённой старой: всё выключено
    if (mine && (mine != sigCar || *(int16_t*)((uintptr_t)mine + 0x26) != sigModel))
    {
        sigCar = mine;
        sigModel = *(int16_t*)((uintptr_t)mine + 0x26);
        sigType = *(uintptr_t*)mine;
        sigMode = 0;
    }
    if (!sigMode || !sigCar) return;
    // после выхода остаётся мигать только аварийка
    if (!mine && sigMode != 3) { sigMode = 0; return; }
    if (!SigAlive()) { sigMode = 0; return; }
    if (mine) { AutoCancel(); if (!sigMode) return; }
    if (mine) ClickSound();                 // щёлкает, пока сидишь внутри
    if (!lampsInLoop) DrawLamps();          // запасной путь, если игровой цикл не перехвачен
}

static void DrawLamps()
{
    if (!sigMode || !sigCar || !SigAlive()) return;
    if (!Corona || !CoronaTex || !CoronaTex[0]) return;

    float box[6] = {-0.9f, -2.2f, -0.4f, 0.9f, 2.2f, 0.8f};     // запасные размеры
    float got[6];
    float* col = GetColModel ? GetColModel(sigCar) : nullptr;
    if (col && SafeRead((uintptr_t)col, got, sizeof(got)) &&
        got[3] > 0.1f && got[3] < 5.0f && got[4] > 0.3f && got[4] < 12.0f && got[1] < -0.3f)
        for (int i = 0; i < 6; ++i) box[i] = got[i];

    float k = Fade();
    if (k <= 0.01f) return;
    // сначала фары самой модели, если не нашлись: углы габаритной коробки
    float x = fmaxf(box[3] * 0.85f, 0.22f);
    float lamp[6] = {x, box[4] * 0.95f, 0.0f,  x, box[1] * 0.95f, 0.0f};
    bool exact = LampDummies(sigModel, lamp);
    static int16_t loggedModel = -1;
    if (loggedModel != sigModel)
    {
        loggedModel = sigModel;
        char line[96];
        snprintf(line, sizeof(line), "огни: модель %d, %s", (int)sigModel,
                 exact ? "по фарам модели" : "по габаритам");
        Log(line);
    }
    float size = box[3] < 0.6f ? 0.18f : 0.3f;                  // у мотоцикла огни меньше
    for (int i = 0; i < 4; ++i)
    {
        bool left = (i & 1) == 0;
        if (sigMode == 1 && !left) continue;
        if (sigMode == 2 && left) continue;
        const float* d = lamp + (i < 2 ? 0 : 3);
        float side = fmaxf(d[0], 0.15f);                     // у мотоцикла фара одна, по центру
        float pos[3] = { left ? -side : side, d[1] + (i < 2 ? 0.05f : -0.05f), d[2] };   // чуть перед стеклом
        if (!LampSeen(sigCar, pos, i < 2)) continue;
        Corona(0x53500000u + i, sigCar, 255, 140, 0, (unsigned char)(255 * k), pos, size, 150.0f,
               CoronaTex[0], 0, 0, 0, 0, 0.0f, false, 1.5f, false, 15.0f, false, false);
    }
}

static void SignalButtons(float w, float h, float cx)
{
    float mid = BLOCK_X(w, h) - h * 0.145f;
    sigX[0] = mid;                 sigY[0] = h * 0.795f; sigR[0] = h * 0.034f;   // над замком
    sigX[1] = mid + h * 0.25f;     sigY[1] = h * 0.795f; sigR[1] = h * 0.034f;   // над фарами
    sigX[2] = cx;                  sigY[2] = h * 0.799f; sigR[2] = h * 0.018f;   // аварийка внизу круга, под передачей
    float fade = Fade();
    float fill = Ease(Phase() / 0.22f);          // сколько стрелки уже заполнено
    for (int i = 0; i < 3; ++i)
    {
        float x = sigX[i], y = sigY[i], r = sigR[i];
        // тот же фон, что у нижних кнопок: тёмный прозрачный круг и тонкая светлая обводка
        Arc(x, y, 0,        r*0.925f, 0, 360, GLASS);
        Arc(x, y, r*0.925f, r,        0, 360, RIM);
        bool on = i == 2 ? sigMode == 3 : (sigMode == i + 1 || sigMode == 3);
        if (i < 2)
        {
            // выключен: стрелка целая; поворотник: плавно заполняется от хвоста к острию; аварийка: вся
            float part = (on && sigMode != 3) ? fill : 1.0f;
            float alpha = !on ? 1.0f : (sigMode == 3 ? fade : 1.0f - Ease((Phase() - 0.45f) / 0.15f));
            if (part <= 0.01f || alpha <= 0.01f) continue;
            CRGBA body = YELLOW, edge = BLACK;
            body.a = (uint8_t)(255 * alpha);
            edge.a = (uint8_t)(255 * alpha * alpha);
            float d = i == 0 ? -1.0f : 1.0f, o = fmaxf(1.0f, r*0.055f);
            float front = -0.46f + 1.02f * part;          // докуда дошла заливка, в долях радиуса
            for (int p = 0; p <= 8; ++p)          // 8 раз чёрным со сдвигом, потом сама стрелка
            {
                const CRGBA& col = p < 8 ? edge : body;
                float ax = x + (p < 8 ? OX[p]*o : 0.0f), ay = y + (p < 8 ? OY[p]*o : 0.0f);
                float tail = ax - d*r*0.46f, neck = ax + d*r*0.02f;
                float end = ax + d*r*fminf(front, 0.02f);
                Rect(fminf(tail, end), ay - r*0.11f, fmaxf(tail, end), ay + r*0.11f, col);
                if (front > 0.02f)                // наконечник, обрезанный по краю заливки
                {
                    float cut = ax + d*r*front;
                    float hh = r*0.34f * (0.56f - front) / 0.54f;
                    Poly(neck, ay - r*0.34f,  cut, ay - hh,  neck, ay + r*0.34f,  cut, ay + hh, col);
                }
            }
        }
        else                                       // треугольник аварийки плавно мигает
        {
            CRGBA c = on ? YELLOW : RED;
            if (on) c.a = (uint8_t)(255 * fade);
            if (c.a < 3) continue;
            static const float TRI[] = {.5f,0, 1,1, 0,1, .5f,0};
            Pen p = {x - r*0.55f, y - r*0.55f, r*1.1f, r*0.95f, r*0.15f, 0.0f, &c};
            Line(p, TRI, 4);
        }
    }
}

// true, если нажатие пришлось на поворотник или аварийку
static bool SignalTouch(float x, float y)
{
    // расстояние до ближайшей нижней кнопки: в общем месте выигрывает та, что ближе
    float best = 1e18f;
    for (int k = 0; k < 3; ++k)
    {
        float dx = x - btnX[k], dy = y - btnY;
        best = fminf(best, dx*dx + dy*dy);
    }
    int hit = -1;
    for (int i = 0; i < 3; ++i)
    {
        float dx = x - sigX[i], dy = y - sigY[i];
        float d = dx*dx + dy*dy;
        float zone = sigR[i] * (i == 2 ? 3.6f : 2.4f);   // зона намного больше самой кнопки
        if (d <= zone*zone && d < best) { best = d; hit = i; }
    }
    if (hit < 0) return false;
    sigMode = sigMode == hit + 1 ? 0 : hit + 1;     // повторное нажатие выключает
    sigStart = Now();
    return true;
}

static void* noTailBike = nullptr;   // мотоцикл игрока с включённой фарой
static uintptr_t gameBase = 0;
static void (*Flare_orig)(unsigned, void*, unsigned char, unsigned char, unsigned char, unsigned char,
                          const float*, float, float, unsigned char, unsigned char, unsigned char,
                          unsigned char, unsigned char, float, bool, float, bool, float, bool, bool);
// красный огонь, который ставит отрисовка мотоцикла игрока, не пропускаем
static void Flare_hook(unsigned id, void* who, unsigned char r, unsigned char g, unsigned char b, unsigned char a,
                       const float* pos, float size, float range, unsigned char t1, unsigned char t2,
                       unsigned char t3, unsigned char t4, unsigned char t5, float angle, bool b1, float nearClip,
                       bool b2, float speed, bool b3, bool b4)
{
    uintptr_t from = (uintptr_t)__builtin_return_address(0) - gameBase;
    if (noTailBike && from > 0x565800 && from < 0x565A00 && r > 0 && g < r/2 && b < r/2 &&
        (who == noTailBike || id - (unsigned)(uintptr_t)noTailBike < 64u))
        return;
    Flare_orig(id, who, r, g, b, a, pos, size, range, t1, t2, t3, t4, t5, angle, b1, nearClip, b2, speed, b3, b4);
}

// задний фонарь рисуется красной короной: у мотоцикла игрока её не пропускаем
static decltype(Corona) Corona_orig;
static void Corona_hook(unsigned id, void* who, unsigned char r, unsigned char g, unsigned char b, unsigned char a,
                        const float* pos, float size, float range, void* tex, unsigned char t1, unsigned char t2,
                        unsigned char t3, unsigned char t4, float angle, bool b1, float nearClip,
                        bool b2, float speed, bool b3, bool b4)
{
    if (noTailBike && r > 0 && g < r/2 && b < r/2 &&
        (who == noTailBike || id - (unsigned)(uintptr_t)noTailBike < 64u))
        a = 0;      // корона остаётся, но невидимая: уже горящая тоже гаснет
    Corona_orig(id, who, r, g, b, a, pos, size, range, tex, t1, t2, t3, t4, angle, b1, nearClip, b2, speed, b3, b4);
}

// горят ли фары сейчас: по кнопке (2 вкл, 1 выкл) или их включила сама игра
static bool LightsOn(void* veh)
{
    int mode = (AT(uint8_t, V_LIGHTS) >> 3) & 3;
    return mode == 2 || (mode != 1 && (AT(uint8_t, V_FLAGS) & 0x40));
}

// занос: машина смотрит не туда, куда едет (больше 15 градусов)
static bool Drifting(void* veh, const float* v)
{
    uintptr_t m = 0;
    float mat[8];                       // право (0..2), вперёд (4..6)
    if (!SafeRead((uintptr_t)veh + 0x14, &m, sizeof(m)) || !SafeRead(m, mat, sizeof(mat))) return false;
    float speed = sqrtf(v[0]*v[0] + v[1]*v[1]);
    float len = sqrtf(mat[4]*mat[4] + mat[5]*mat[5]);
    if (speed * 180.0f < 8.0f || len < 0.1f) return false;
    return fabsf(v[0]*mat[4] + v[1]*mat[5]) / (speed * len) < 0.966f;
}

// резкая потеря скорости по земле за 0.12 с. Тормоз столько не снимает, а столб снимает
static bool Slammed(void* veh, float kmh, double now)
{
    static void* car = nullptr;
    static float speed[24];
    static double when[24];
    static int at = 0;
    if (veh != car) { car = veh; for (double& t : when) t = 0.0; }
    float before = 0.0f;
    for (int i = 0; i < 24; ++i)
        if (now - when[i] <= 0.12) before = fmaxf(before, speed[i]);
    bool hit = before > 12.0f && before - kmh > 7.0f;
    if (hit) for (double& t : when) t = 0.0;     // один удар считается один раз
    speed[at] = kmh;
    when[at] = now;
    at = (at + 1) % 24;
    return hit;
}

// 4. здоровье вместе с бронёй водителя: пули часто попадают в него, а не в кузов
static float DriverHealth()
{
    uintptr_t ped = (uintptr_t)FindPlayerPed(-1);
    float v[3];                             // здоровье, максимум, броня
    if (!ped || !SafeRead(ped + 0x544, v, sizeof(v)) ||
        !(v[1] >= 50.0f && v[1] <= 1000.0f && v[0] >= 0.0f && v[0] <= v[1] + 1.0f && v[2] >= 0.0f && v[2] <= 1000.0f))
        return -1.0f;
    return v[0] + v[2];
}

// громкость неудачной попытки: вторая половина плавно сходит на нет
static float FailGain(size_t i, size_t count)
{
    size_t fade = count / 2;
    if (i >= count) return 0.0f;
    return i + fade < count ? 1.0f : (float)(count - i) / (float)fade;
}

// тряска повторяет громкость записи запуска; в конце звука двигатель заводится
static void StartUpdate(void* veh)
{
    if (!startCar) return;
    if (veh != startCar || engineOff != veh)      // вышел из машины: попытка отменяется
    {
        startCar = nullptr;
        if (SoundReady()) (*engineQueue)->Clear(engineQueue);
        return;
    }
    double t = Now() - startTime;
    if (t >= startLen)
    {
        startCar = nullptr;
        if (startOk) { engineOff = nullptr; AT(uint8_t, V_FLAGS) |= 0x10; }
        return;
    }
    // запись: моно, 16 бит, 22050 Гц
    size_t total = sizeof(ENG_ON) / sizeof(int16_t), from = (size_t)(t * 22050.0);
    float sum = 0.0f;
    size_t n = 0;
    for (size_t i = from; i < from + 1024 && i < total; ++i, ++n) sum += (float)ENG_ON[i] * (float)ENG_ON[i];
    float level = n ? fminf(sqrtf(sum / (float)n) / 8000.0f, 1.0f) : 0.0f;
    if (!startOk) level *= FailGain(from, (size_t)(startLen * 22050.0));     // тряска стихает вместе со звуком
    uintptr_t matrix = AT(uintptr_t, 0x14);
    if (!matrix) return;
    const float* forward = (const float*)(matrix + 0x10);
    float* turn = (float*)((uintptr_t)veh + 0x54);        // скорость вращения
    int kind = *(int16_t*)((uintptr_t)veh + 0x26);
    float push = (Is(IsBike, kind) ? 0.0025f : 0.006f) * level * sinf((float)t * 6.2831853f * 12.0f);
    for (int i = 0; i < 3; ++i) turn[i] += forward[i] * push;
}

// тряска и неудачный запуск: машины, грузовики, багги, квадроциклы, мотоциклы, скутеры
static bool StartsHard(void* veh)
{
    int model = *(int16_t*)((uintptr_t)veh + 0x26);
    if (model == 485 || model == 583 || model == 531) return false;    // аэропортные и трактор
    if (model == 441 || model == 564 || model == 594) return false;    // игрушки на пульте
    if (model == 464 || model == 465 || model == 501) return false;    // радиомодели самолёта и вертолётов
    return Is(IsCar, model) || Is(IsMonster, model) || Is(IsQuad, model) ||
           Is(IsBike, model);                                         // мотоциклы и скутеры
}

static void StartEngine(void* veh)
{
    if (!StartsHard(veh))           // остальной транспорт заводится сразу, как раньше
    {
        engineOff = nullptr;
        AT(uint8_t, V_FLAGS) |= 0x10;
        keyTurned = Now();
        if (SoundReady()) Play(engineQueue, ENG_ON, sizeof(ENG_ON));
        return;
    }
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned mix = (unsigned)ts.tv_nsec * 2654435761u;
    startOk = startFails >= 2 || (mix >> 16) % 100 >= 35;      // 35% что не заведётся
    startFails = startOk ? 0 : startFails + 1;
    size_t bytes = sizeof(ENG_ON);
    if (!startOk) bytes = (bytes * 45 / 100) & ~(size_t)1;     // только начало записи
    startCar = veh;
    startTime = keyTurned = Now();
    startLen = (double)bytes / 44100.0;
    static int16_t failed[sizeof(ENG_ON) / sizeof(int16_t)];
    const int16_t* sound = ENG_ON;
    if (!startOk)
    {
        size_t count = bytes / sizeof(int16_t);
        for (size_t i = 0; i < count; ++i) failed[i] = (int16_t)(ENG_ON[i] * FailGain(i, count));
        sound = failed;
    }
    if (SoundReady()) Play(engineQueue, sound, bytes);
}

// 3. вышел: фары гаснут, поворотники и аварийка остаются. Сел обратно: фары как были
static void ParkLights(void* mine)
{
    static void* inside = nullptr;
    static void* parked = nullptr;
    static int before = 0;
    if (mine)
    {
        if (mine == parked) { *(uint8_t*)((uintptr_t)mine + V_LIGHTS) = (*(uint8_t*)((uintptr_t)mine + V_LIGHTS) & ~0x18) | before; }
        parked = nullptr;
        inside = mine;
        return;
    }
    if (!inside) return;
    char line[64];                          // отметки для поиска вылета
    snprintf(line, sizeof(line), "выход: сигнал %d, свет %d", sigMode, (*(uint8_t*)((uintptr_t)inside + V_LIGHTS) >> 3) & 3);
    Log(line);
    uintptr_t type = 0;
    if (inside == lockCar && SafeRead((uintptr_t)inside, &type, sizeof(type)) && type == lockType)
    {
        before = *(uint8_t*)((uintptr_t)inside + V_LIGHTS) & 0x18;
        *(uint8_t*)((uintptr_t)inside + V_LIGHTS) = (*(uint8_t*)((uintptr_t)inside + V_LIGHTS) & ~0x18) | (1 << 3);
        parked = inside;
        Log("выход: фары погашены");
    }
    inside = nullptr;
}

// спидометр прячется, пока игра сама выключает HUD или радар и в катсценах
static bool* pDisplayHud;     // false = скрипт выключил HUD
static bool* pNoRadar;        // true  = скрипт выключил радар
static bool* pCutscene;       // true  = идёт катсцена
static bool Hidden()
{
    bool hudOff   = pDisplayHud && !*pDisplayHud;
    bool radarOff = pNoRadar && *pNoRadar;
    bool cutscene = pCutscene && *pCutscene;
    // в лог пишем только изменения, чтобы проверить покраску и тюнинг
    static int last = -1;
    int now = hudOff | (radarOff << 1) | (cutscene << 2);
    if (now != last)
    {
        char msg[64];
        snprintf(msg, sizeof(msg), "hide: hud %d, radar %d, cutscene %d", hudOff, radarOff, cutscene);
        Log(msg);
        last = now;
    }
    return now != 0;
}

static void HudDraw_hook()
{
    HudDraw_orig();

    void* veh = MyVehicle();
    UpdateLock(veh);
    AddMenuItem();
    bool bike = false;
    if (veh)
    {
        int model = *(int16_t*)((uintptr_t)veh + 0x26);
        bike = Is(IsBike, model);
        hasLock = !(bike || Is(IsBmx, model) || Is(IsQuad, model) || Is(IsBoat, model));
        // поворотники только у машин; если проверки не нашлись, оставляем как было
        hasSignals = false;      // поворотников и аварийки нет ни у кого
        bare = Is(IsPlane, model) || Is(IsHeli, model) || Is(IsBoat, model) || Is(IsBmx, model) || model == 432;   // 432 = танк Rhino
        // багги и самоделки: панель как у мотоцикла
        // 424 BF Injection, 568 Bandito, 571 Kart, 539 Vortex
        // открытый и аэропортовый: 457 Caddy, 485 Baggage, 530 Forklift, 531 Tractor,
        // 532 Combine, 572 Mower, 583 Tug
        static const int OPEN[] = {424, 568, 571, 539, 457, 485, 530, 531, 532, 572, 583, 449, 537, 538};
        for (int id : OPEN) if (model == id) hasLock = hasSignals = false;
        if (bare) hasSignals = false;
        if (!hasSignals) sigMode = 0;
    }          // к этому моменту все моды уже загружены
    SoundReady();           // звук запускается заранее, а не в момент первого нажатия
    StartUpdate(veh);
    ParkLights(veh);        // вышел: фары гаснут, сел обратно: как были
    Lamps(veh);
    if (!veh)
    {
        double t = Now();
        // удар прямо перед вылетом: число досвечивается. Просто спрыгнул - ничего
        if (t < hitUntil && seenR > 0.0f && !Hidden())
        {
            // те же настройки графики, что и у спидометра, иначе число рисуется с чужой текстурой
            void* tex = nullptr;
            void* alpha = nullptr;
            RenderStateGet(1, &tex);
            RenderStateGet(12, &alpha);
            RenderState(1, nullptr);
            RenderState(12, (void*)1);
            HitNumber((int)seenKmh, seenX, seenY, seenR, t);
            RenderState(1, tex);
            RenderState(12, alpha);
        }
        seenTime = 0.0;
        return;
    }

    float w = (float)RsGlobal[1], h = (float)RsGlobal[2];
    float* v = (float*)((uintptr_t)veh + V_SPEED);
    float kmh = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]) * 180.0f;
    int gear = AT(uint8_t, V_GEAR);

    if (engineOff == veh && *(int16_t*)((uintptr_t)veh + 0x26) != engineModel) engineOff = nullptr;
    bool engine = engineOff != veh;
    if (!engine)
    {
        Coast((float*)((uintptr_t)veh + V_SPEED));
        // скорость берём уже после остановки, мелкое дрожание не показываем
        kmh = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]) * 180.0f;
        if (kmh < 2.0f) { kmh = 0.0f; v[0] = 0.0f; v[1] = 0.0f; }
        AT(uint8_t, V_FLAGS) &= ~0x10;
    }
    bool lights = LightsOn(veh);
    if (bike) noTailBike = veh;               // у мотоцикла горит только передняя фара
    else if (noTailBike == veh) noTailBike = nullptr;

    // спрятан: дальше только рисование; drawnAt = 0 сразу выключает кнопки
    if (Hidden()) { drawnAt = 0.0; return; }

    // запоминаем настройки графики, чтобы вернуть их другим модам
    void* oldTexture = nullptr;
    void* oldAlpha = nullptr;
    RenderStateGet(1, &oldTexture);
    RenderStateGet(12, &oldAlpha);
    RenderState(1, nullptr);      // без текстуры
    RenderState(12, (void*)1);    // прозрачность

    // круг: чёрная обводка, серое кольцо, красная зона
    float cx = BLOCK_X(w, h) - h * 0.02f;    // ровно над средней кнопкой
    float cy = h * (bare ? 0.835f : 0.71f), R = h * 0.08976f;   // без кнопок круг опускается к стрелкам
    Arc(cx, cy, R*0.725f, R*1.065f, 120, 420, BLACK);
    Arc(cx, cy, R*0.78f,  R,        120, 390, TRACK);
    Arc(cx, cy, R*0.78f,  R,        390, 420, ZONE);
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
    Arc(cx, cy, R*0.78f, R, 120, 120 + fmaxf(1.8f, 300*shown), WHITE);

    // значки под кругом: сначала чёрная обводка, потом сами значки
    // замок открывается и закрывается плавно, за 0.3 секунды
    static void* animCar = nullptr;
    static double animTime = 0.0;
    float goal = unlocked ? 1.0f : 0.0f;
    float step = fminf((float)(now - animTime), 0.05f) * 3.3f;
    animTime = now;
    if (veh != animCar) { animCar = veh; lockT = goal; }      // в новой машине без анимации
    else if (lockT < goal) lockT = fminf(goal, lockT + step);
    else                   lockT = fmaxf(goal, lockT - step);

    float iy = cy + R*(bare ? 0.93f : 1.36f);   // без кнопок значок машины стоит под передачей

    // значок машины и прочность под кругом оранжевые; после удара на время краснеют
    static const CRGBA ORANGE = {255,188,50,255};
    float health = AT(float, V_HEALTH);
    static void* hurtCar = nullptr;
    static float lastHealth = 0.0f;
    static double hurtUntil = 0.0;
    if (veh != hurtCar) { hurtCar = veh; hurtUntil = 0.0; }
    else if (health < lastHealth - 5.0f) hurtUntil = now + 1.2;
    lastHealth = health;
    const CRGBA& carColor = now < hurtUntil ? RED : ORANGE;
    Animate(lights, engine);
    float o = fmaxf(1.0f, R * 0.015f);
    for (int i = 0; i < 8; ++i)
        Icons(cx + OX[i]*o, iy + OY[i]*o, R, lights, carColor, &BLACK);
    Icons(cx, iy, R, lights, carColor, nullptr);
    // кнопки
    btnR = h * 0.050f;
    btnY = h * 0.91f;
    for (int i = 0; !bare && i < 3; ++i)
    {
        btnX[i] = BLOCK_X(w, h) - h * 0.145f + i * btnR * 2.5f;   // в 1 мм от стрелок
        // без замка две кнопки встают по центру под спидометром
        if (!hasLock) btnX[i] = i == 0 ? -100000.0f : btnX[i] - 1.25f * btnR;
        if (i == 0 && !hasLock) continue;
        Arc(btnX[i], btnY, 0,          btnR*0.925f, 0, 360, GLASS);   // тёмный прозрачный круг
        Arc(btnX[i], btnY, btnR*0.925f, btnR,       0, 360, RIM);     // тонкая белая обводка
    }

    if (!bare) ButtonIcons();
    if (hasSignals) SignalButtons(w, h, cx);

    // текст
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", (int)(kmh / UnitDiv()));
    // удар: машину резко толкнуло или у неё убыла прочность, число скорости оранжевое и трескается
    static void* hitCar = nullptr;
    static float lastV[3], lastHp = 0.0f, lastDriver = -1.0f;
    static double hitTime = 0.0;
    float driver = DriverHealth();      // попадание в водителя тоже удар
    if (veh != hitCar || now - hitTime > 0.3) { hitCar = veh; hitUntil = 0.0; }
    else
    {
        float less = bike ? 1.05f : 1.0f;    // на мотоцикле чувствительность на 5% ниже
        int vm = *(int16_t*)((uintptr_t)veh + 0x26);
        bool air = Is(IsPlane, vm) || Is(IsHeli, vm);
        float before = sqrtf(lastV[0]*lastV[0] + lastV[1]*lastV[1]) * 180.0f;
        // эффект только при уроне: занос и резкое торможение не считаются
        if (health < lastHp - 0.5f*less || (driver >= 0.0f && driver < lastDriver - 0.5f))
        {
            hitUntil = now + 0.8;
            hitKind = 0;
        }
        // кулаки и оружие: по водителю или по машине, даже если здоровье не убыло
        if (pendingHit) { hitUntil = now + 0.8; hitKind = 0; }
        // столкновение со стеной, столбом, машиной, человеком: сила и направление из самой игры.
        // Толчок почти вертикальный (дорога, приземление) не считается: тормоз и занос не мешают
        static float lastImpact = 0.0f;
        float impact = AT(float, 0xDC), mass = AT(float, 0x90), upward = AT(float, 0xEC);
        if (impact != lastImpact && AT(void*, 0xE0) && mass > 1.0f && fabsf(upward) < 0.7f &&
            impact / mass * 180.0f > 0.5f * less)
        {
            if (now >= hitUntil) hitKind = 0;
            hitUntil = now + 0.8;
        }
        lastImpact = impact;
        // пешеходы и предметы почти не толкают машину: берём то, что игра записала при касании
        static void* lastEnt = nullptr;
        static double entTime = 0.0;
        void* ent = AT(void*, 0xE0);
        uint8_t type = 0;
        // касание само эффект не включает, а только выбирает цвет, если уже есть урон
        if (now < hitUntil && fmaxf(kmh, before) > 12.0f * less && AT(float, 0xDC) > 0.0f && ent &&
            (ent != lastEnt || now - entTime > 1.0) &&
            SafeRead((uintptr_t)ent + 0x3A, &type, 1) && ((type & 7) == 3 || (type & 7) == 4 || (type & 7) == 5 || (air && (type & 7) == 2)))   // 5 = ещё не сломанный столб
        {
            lastEnt = ent;
            entTime = now;
            hitKind = (type & 7) == 3 ? 1 : 0;     // пешеход розовый, столб оранжевый
        }
    }
    lastV[0] = v[0]; lastV[1] = v[1]; lastV[2] = v[2];
    pendingHit = false;
    lastHp = health;
    lastDriver = driver;
    hitTime = now;
    seenKmh = kmh; seenTime = now; seenX = cx; seenY = cy; seenR = R;
    if (now < hitUntil) HitNumber((int)kmh, cx, cy, R, now);
    else Label(buf, cx, cy - R*0.085f, R*0.378f, R*0.085f, R*0.045f, WHITE);
    if (kmh < 1.0f)     snprintf(buf, sizeof(buf), "N");
    else if (gear == 0) snprintf(buf, sizeof(buf), "R");
    else                snprintf(buf, sizeof(buf), "%d", gear);
    // при переключении новая цифра вспыхивает красным и становится белой
    static void* labelCar = nullptr;
    static int lastLabel = -1;
    static double redUntil = 0.0;
    int label = kmh < 1.0f ? -1 : gear;
    if (veh != labelCar) { labelCar = veh; redUntil = 0.0; }
    else if (label != lastLabel) redUntil = now + 0.40;
    lastLabel = label;
    float fade = (float)((redUntil - now) / 0.15);       // последние 0.15 с красный уходит
    fade = fade < 0.0f ? 0.0f : (fade > 1.0f ? 1.0f : fade);
    CRGBA gearColor = {255, (uint8_t)(255 - 225*fade), (uint8_t)(255 - 225*fade), 255};

    Label(buf, cx, cy + R*0.60f, R*0.18f, R*0.042f, R*0.032f, gearColor);
    Label(UnitName(), cx, cy + R*0.32f, R*0.15f, R*0.038f, R*0.028f, WHITE);
    int hp = (int)(health / 10.0f);
    if (hp < 0) hp = 0;
    if (hp > 100) hp = 100;
    snprintf(buf, sizeof(buf), "%d", hp);
    SmallNumber(buf, cx - R*(bare || !hasLock ? 0.0f : 0.654f), cy + R*(bare ? 1.006f : 1.436f), R, carColor);
    RenderState(1, oldTexture);
    RenderState(12, oldAlpha);

    drawnAt = Now();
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

// заглушенный двигатель не слушается газа: ни разгона, ни пробуксовки
static int (*Accel_orig)(void*, void*);
static int Accel_hook(void* pad, void* ped)
{
    int value = Accel_orig(pad, ped);
    if (engineOff && MyVehicle() == engineOff) return 0;
    return value;
}

// фары: свой звук на включение и на выключение
static void LightSound(bool on)
{
    if (!SoundReady()) { if (FrontSound) FrontSound(Audio, SND_TICK, 0.0f, on ? 1.0f : 0.8f); return; }
    if (on) Play(lockQueue, LIGHT_ON, sizeof(LIGHT_ON));
    else    Play(lockQueue, LIGHT_OFF, sizeof(LIGHT_OFF));
}

// двигатель: запуск и затухание из одной записи
static void EngineSound(bool on)
{
    if (!SoundReady()) return;
    if (on) Play(engineQueue, ENG_ON, sizeof(ENG_ON));
    else    Play(engineQueue, ENG_OFF, sizeof(ENG_OFF));
}

// урон по машине игрока. Последние аргументы передаются как есть, словами
static void (*VehDamage_orig)(void*, void*, int, uint32_t, uint32_t, uint32_t, uint32_t);
static void VehDamage_hook(void* veh, void* from, int weapon, uint32_t dmg, uint32_t a, uint32_t b, uint32_t c)
{
    if (veh && veh == MyVehicle()) pendingHit = true;
    VehDamage_orig(veh, from, weapon, dmg, a, b, c);
}

// удар по кузову. При обычных столкновениях игра зовёт это с силой 0, их ловит HudDraw
typedef void (*BodyDamage)(void*, uint32_t, uint32_t, void*, void*, void*, int);
static BodyDamage CarBody_orig, BikeBody_orig;
static void CarBody_hook(void* veh, uint32_t force, uint32_t piece, void* from, void* pos, void* normal, int weapon)
{
    if (force && veh == MyVehicle()) pendingHit = true;
    CarBody_orig(veh, force, piece, from, pos, normal, weapon);
}
static void BikeBody_hook(void* veh, uint32_t force, uint32_t piece, void* from, void* pos, void* normal, int weapon)
{
    if (force && veh == MyVehicle()) pendingHit = true;
    BikeBody_orig(veh, force, piece, from, pos, normal, weapon);
}

// любое столкновение машины игрока: стена, столб, забор, предмет, человек, другая машина.
// Нормаль почти вверх (дорога, приземление) и еле заметные касания не считаются
static void Touched(void* a, void* b, const float* colPoint, const float* impulse)
{
    void* mine = MyVehicle();
    if (!mine || (a != mine && b != mine)) return;
    float mass = *(float*)((uintptr_t)mine + 0x90);
    if (fabsf(colPoint[6]) < 0.7f && mass > 1.0f && fabsf(*impulse) / mass * 180.0f > 0.3f) pendingHit = true;
}

typedef int (*Solid)(void*, void*, float*, float*);
typedef int (*Both)(void*, void*, float*, float*, float*);
typedef int (*Alt)(void*, void*, float*, float*, void*, void*);
static Solid Apply_orig, Soft_orig;
static Both  ApplyBoth_orig, SoftBoth_orig;
static Alt   ApplyAlt_orig;
static int Apply_hook(void* me, void* other, float* cp, float* imp)
{
    int r = Apply_orig(me, other, cp, imp);
    if (r & 0xFF) Touched(me, other, cp, imp);
    return r;
}
static int Soft_hook(void* me, void* other, float* cp, float* imp)
{
    int r = Soft_orig(me, other, cp, imp);
    if (r & 0xFF) Touched(me, other, cp, imp);
    return r;
}
static int ApplyBoth_hook(void* me, void* other, float* cp, float* imp, float* imp2)
{
    int r = ApplyBoth_orig(me, other, cp, imp, imp2);
    if (r & 0xFF) Touched(me, other, cp, imp);
    return r;
}
static int SoftBoth_hook(void* me, void* other, float* cp, float* imp, float* imp2)
{
    int r = SoftBoth_orig(me, other, cp, imp, imp2);
    if (r & 0xFF) Touched(me, other, cp, imp);
    return r;
}
static int ApplyAlt_hook(void* me, void* other, float* cp, float* imp, void* v1, void* v2)
{
    int r = ApplyAlt_orig(me, other, cp, imp, v1, v2);
    if (r & 0xFF) Touched(me, other, cp, imp);
    return r;
}

// ломающиеся столбы и заборы: игра сообщает предмету, кто его ударил
static void (*Object_orig)(void*, uint32_t, void*, void*, void*, int);
static void Object_hook(void* object, uint32_t force, void* pos, void* normal, void* from, int weapon)
{
    if (from && from == MyVehicle()) pendingHit = true;
    Object_orig(object, force, pos, normal, from, weapon);
}

static void HookByName(void* game, const char* name, void* hook, void** orig)
{
    void* f = (void*)aml->GetSym(game, name);
    if (f) aml->Hook(f, hook, orig);
    else Log(name);          // в журнале видно, чего не нашлось
}

// удар кулаком, холодным оружием или пуля по самому игроку
static int (*PedDamage_orig)(void*, void*, int, int, int, int);
static int PedDamage_hook(void* ped, void* from, int weapon, int dmg, int piece, int dir)
{
    if (ped && ped == FindPlayerPed(-1)) pendingHit = true;
    return PedDamage_orig(ped, from, weapon, dmg, piece, dir);
}

static void Touch_hook(int type, int finger, int x, int y)
{
    Touch_orig(type, finger, x, y);
    // 2 = нажатие; в паузе и меню спидометр не рисуется, и кнопки молчат
    if (type != 2 || Now() - drawnAt > 0.5) return;
    if (x < btnX[hasLock ? 0 : 1] - btnR * (y > btnY - btnR*1.5f ? 1.15f : 1.7f)) return;   // левее уже стрелки управления
    if (x > btnX[2] + btnR * 1.2f) return;   // правее уже педали газа и тормоза

    void* veh = MyVehicle();
    if (!veh || bare) return;
    if (hasSignals && SignalTouch((float)x, (float)y)) return;

    // ближайшая кнопка; зона нажатия заметно больше самого круга
    int i = -1;
    float best = btnR * btnR * 4.84f;          // 2.2 радиуса
    for (int k = 0; k < 3; ++k)
    {
        float dx = x - btnX[k], dy = y - btnY;
        float d = dx*dx + dy*dy;
        if (d <= best) { best = d; i = k; }
    }
    if (i >= 0)
    {
        if (i == 0)
        {
            unlocked = !unlocked;
            LockSound();             // сам замок применится в ближайшем кадре
        }
        else if (i == 1)
        {
            if (engineOff == veh) { if (startCar != veh) StartEngine(veh); }   // пока крутит стартер, нажатия не считаются
            else
            {
                float* v = (float*)((uintptr_t)veh + V_SPEED);
                engineOff = veh;
                EngineSound(false);
                engineModel = *(int16_t*)((uintptr_t)veh + 0x26);
                coast = sqrtf(v[0]*v[0] + v[1]*v[1]);
                coastTime = Now();
                AT(uint8_t, V_FLAGS) &= ~0x10;
            }
        }
        else
        {
            int next = LightsOn(veh) ? 1 : 2;
            AT(uint8_t, V_LIGHTS) = (AT(uint8_t, V_LIGHTS) & ~0x18) | (next << 3);
            LightSound(next == 2);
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
static void (*Coronas_orig)();
static void Coronas_hook()
{
    DrawLamps();            // до обновления корон: положение берётся из этого же кадра
    Coronas_orig();
}

static bool HookSlot(uintptr_t slot, void* hook, void** orig)
{
    uintptr_t page = slot & ~(uintptr_t)0xFFF;
    if (mprotect((void*)page, 0x1000, PROT_READ | PROT_WRITE) != 0) return false;
    if (!*(void**)slot) return false;
    *orig = *(void**)slot;
    *(void**)slot = hook;
    return true;
}

// проверка: файл speedo_test.txt. 1 = без перехвата огней игры, 2 = мод выключен целиком
#define TEST_PATH "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/speedo_test.txt"
static int TestMode()
{
    FILE* f = fopen(TEST_PATH, "r");
    if (!f) return 0;
    int c = fgetc(f);
    fclose(f);
    return c == '1' ? 1 : (c == '2' ? 2 : 0);
}

ON_MOD_LOAD()
{
    Log("load: старт v111", "w");
    LoadUnit();
    int test = TestMode();
    if (test == 2) { Log("проверка 2: мод выключен"); return; }
    if (test == 1) Log("проверка 1: огни игры не перехватываются");
    void* game = aml->GetLibHandle("libGTASA.so");
    if (!game) return;

    bool ok = true;
    #define SYM(var, name) do { var = (decltype(var))aml->GetSym(game, name); if (!var) { ok = false; Log(name); } } while (0)
    SYM(FindPlayerVehicle, "_Z17FindPlayerVehicleib");
    SYM(FindPlayerPed,     "_Z13FindPlayerPedi");
    SYM(Poly,              "_ZN9CSprite2d13Draw2DPolygonEffffffffRK5CRGBA");
    SYM(RenderState,       "_Z16RwRenderStateSet13RwRenderStatePv");
    SYM(RenderStateGet,    "_Z16RwRenderStateGet13RwRenderStatePv");
    SYM(RsGlobal,          "RsGlobal");

    if (!ok) { Log("load: функции не найдены"); return; }

    // необязательные: если какой-то не найдётся, спидометр всё равно работает
    pDisplayHud = (bool*)aml->GetSym(game, "_ZN11CTheScripts11bDisplayHudE");
    pNoRadar    = (bool*)aml->GetSym(game, "_ZN4CHud23bScriptDontDisplayRadarE");
    pCutscene   = (bool*)aml->GetSym(game, "_ZN12CCutsceneMgr10ms_runningE");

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
    SYM(IsBike,    "_ZN10CModelInfo11IsBikeModelEi");
    SYM(IsBmx,     "_ZN10CModelInfo10IsBmxModelEi");
    SYM(IsQuad,    "_ZN10CModelInfo15IsQuadBikeModelEi");
    SYM(IsBoat,    "_ZN10CModelInfo11IsBoatModelEi");
    SYM(IsCar,     "_ZN10CModelInfo10IsCarModelEi");
    SYM(IsMonster, "_ZN10CModelInfo19IsMonsterTruckModelEi");
    SYM(IsPlane,   "_ZN10CModelInfo12IsPlaneModelEi");
    SYM(IsHeli,    "_ZN10CModelInfo11IsHeliModelEi");
    gameBase = base;
    if (test != 1 && !HookSlot(base + 0x66E5B0, (void*)Flare_hook, (void**)&Flare_orig))
        Log("load: задний фонарь мотоцикла не подключен");
    CancelEngineSound = (decltype(CancelEngineSound))aml->GetSym(game, "_ZN21CAEVehicleAudioEntity24CancelVehicleEngineSoundEs");
    if (!CancelEngineSound ||
        !HookSlot(base + SLOT_PLAYER_ENGINE, (void*)PlayerEngine_hook, (void**)&PlayerEngine_orig) ||
        !HookSlot(base + SLOT_DUMMY_ENGINE, (void*)DummyEngine_hook, (void**)&DummyEngine_orig))
        Log("load: звук не подключен");
    Corona = (decltype(Corona))aml->GetSym(game, "_ZN8CCoronas14RegisterCoronaEjP7CEntityhhhhRK7CVectorffP9RwTexturehhhhfbfbfbb");
    CoronaTex = (void**)aml->GetSym(game, "gpCoronaTexture");
    GetColModel = (decltype(GetColModel))aml->GetSym(game, "_ZN7CEntity11GetColModelEv");
    if (!Corona || !CoronaTex) Log("load: огни поворотников не подключены");
    if (Corona && test != 1) aml->Hook((void*)Corona, (void*)Corona_hook, (void**)&Corona_orig);
    void* accel = (void*)aml->GetSym(game, "_ZN4CPad13GetAccelerateEv");
    if (!accel) accel = (void*)aml->GetSym(game, "_ZN4CPad13GetAccelerateEP4CPed");
    if (accel) aml->Hook(accel, (void*)Accel_hook, (void**)&Accel_orig);
    Log(accel ? "газ: перехвачен" : "газ: функция не найдена");
    ModelInfos = (void**)aml->GetSym(game, "_ZN10CModelInfo16ms_modelInfoPtrsE");
    TheCam = (uintptr_t)aml->GetSym(game, "TheCamera");
    void* update = (void*)aml->GetSym(game, "_ZN8CCoronas6UpdateEv");
    if (update && test != 1) aml->Hook(update, (void*)Coronas_hook, (void**)&Coronas_orig);
    lampsInLoop = Coronas_orig != nullptr;
    Log(lampsInLoop ? "огни: из игрового цикла" : "огни: из HUD");
    if (!GetColModel) Log("load: размеры техники не читаются, огни по запасным");
    FrontSound = (decltype(FrontSound))aml->GetSym(game, "_ZN12CAudioEngine24ReportFrontendAudioEventEiff");
    Audio = (void*)aml->GetSym(game, "AudioEngine");
    if (!FrontSound || !Audio) { FrontSound = nullptr; Log("load: щелчки поворотников не подключены"); }
    HookByName(game, "_ZN9CPhysical14ApplyCollisionEP7CEntityR9CColPointRf", (void*)Apply_hook, (void**)&Apply_orig);
    HookByName(game, "_ZN9CPhysical14ApplyCollisionEPS_R9CColPointRfS3_", (void*)ApplyBoth_hook, (void**)&ApplyBoth_orig);
    HookByName(game, "_ZN9CPhysical17ApplyCollisionAltEP7CEntityR9CColPointRfR7CVectorS6_", (void*)ApplyAlt_hook, (void**)&ApplyAlt_orig);
    HookByName(game, "_ZN9CPhysical18ApplySoftCollisionEP7CEntityR9CColPointRf", (void*)Soft_hook, (void**)&Soft_orig);
    HookByName(game, "_ZN9CPhysical18ApplySoftCollisionEPS_R9CColPointRfS3_", (void*)SoftBoth_hook, (void**)&SoftBoth_orig);
    HookByName(game, "_ZN7CObject12ObjectDamageEfP7CVectorS1_P7CEntity11eWeaponType", (void*)Object_hook, (void**)&Object_orig);
    void* vd = (void*)aml->GetSym(game, "_ZN8CVehicle13InflictDamageEP7CEntity11eWeaponTypef7CVector");
    if (vd) aml->Hook(vd, (void*)VehDamage_hook, (void**)&VehDamage_orig);
    void* car = (void*)aml->GetSym(game, "_ZN11CAutomobile13VehicleDamageEftP7CEntityP7CVectorS3_11eWeaponType");
    if (car) aml->Hook(car, (void*)CarBody_hook, (void**)&CarBody_orig);
    void* moto = (void*)aml->GetSym(game, "_ZN5CBike13VehicleDamageEftP7CEntityP7CVectorS3_11eWeaponType");
    if (moto) aml->Hook(moto, (void*)BikeBody_hook, (void**)&BikeBody_orig);
    Log(vd ? "урон машине: перехвачен" : "урон машине: функция не найдена");
    void* pd = (void*)aml->GetSym(game, "_ZN7CWeapon19GenerateDamageEventEP4CPedP7CEntity11eWeaponTypei14ePedPieceTypesi");
    if (pd) aml->Hook(pd, (void*)PedDamage_hook, (void**)&PedDamage_orig);
    Log(pd ? "урон игроку: перехвачен" : "урон игроку: функция не найдена");
    Log("load: готово");
}
