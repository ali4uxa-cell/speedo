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

// какой транспорт: спрашиваем у самой игры по номеру модели
typedef int (*ModelCheck)(int);
static ModelCheck IsBike, IsBmx, IsQuad, IsBoat, IsCar, IsMonster, IsPlane, IsHeli;
static bool Is(ModelCheck f, int model) { return f && (f(model) & 0xFF); }
static bool hasLock = true;      // есть двери: нужна кнопка замка
static bool bare = false;         // самолёт, вертолёт, лодка, велик: без кнопок и их значков
static bool hasSignals = true;   // есть поворотники и аварийка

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

    x = cx + (hasLock ? 52.5f : 17.5f)*u;          // питание
    Band(x, iy + 0.4f*u, 5.4f*u, 7.6f*u, -60, 240, 20, ei);
    if (e > 0.02f) Box(x, -1.1f, -0.1f - 8.0f*e, 1.1f, -0.1f, ei);   // палочка растёт, как на кнопке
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

// s: 0 = заглушен, 1 = заведён; палочка вырастает вверх
static void EngineIcon(float x, float y, float r, float s)
{
    const CRGBA off = {200, 12, 30, 255};
    CRGBA c = Mix(off, WHITE, s, 1.0f);
    Arc(x, y, r*0.27f, r*0.38f, -52, 232, c);
    if (s > 0.02f) Rect(x - r*0.06f, y + r*(0.04f - 0.44f*s), x + r*0.06f, y + r*0.04f, c);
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
static SLAndroidSimpleBufferQueueItf clickQueue, lockQueue;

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
    SLAndroidSimpleBufferQueueItf* queues[2] = { &clickQueue, &lockQueue };
    for (int i = 0; i < 2; ++i)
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

// глушение мотора: мягкий выдох и щелчок. Звук лежит прямо здесь, 22050 Гц, моно
static const int16_t STOP_SOUND[] = {
    0,2,2,1,-1,-5,-8,-9,-1,16,41,58,51,11,-45,-86,
    -72,10,129,214,184,7,-269,-522,-606,-430,-24,468,845,949,742,327,
    -114,-425,-544,-526,-486,-511,-598,-660,-592,-347,18,380,621,702,680,651,
    672,704,635,370,-79,-562,-854,-795,-397,129,484,449,25,-548,-924,-846,
    -306,439,1008,1105,682,-38,-701,-1014,-901,-512,-106,119,138,77,109,309,
    595,778,684,272,-330,-900,-1235,-1249,-988,-562,-66,459,999,1494,1807,1763,
    1262,388,-571,-1225,-1264,-638,386,1339,1762,1436,476,-730,-1727,-2199,-2099,-1621,
    -1060,-657,-497,-513,-570,-556,-426,-191,125,522,1003,1539,2033,2336,2306,1889,
    1170,351,-330,-707,-756,-600,-435,-418,-583,-814,-907,-686,-116,636,1250,1377,
    816,-354,-1762,-2870,-3204,-2582,-1225,327,1474,1843,1483,816,392,548,1198,1861,
    1949,1141,-386,-2008,-2982,-2873,-1803,-378,678,968,651,317,567,1572,2893,3712,
    3339,1686,-604,-2489,-3129,-2394,-950,145,116,-1030,-2486,-3142,-2315,-232,2037,3204,
    2540,363,-2105,-3448,-2881,-724,1793,3268,2954,1175,-910,-2059,-1695,-223,1292,1866,
    1246,73,-566,99,1965,4040,5028,4122,1518,-1678,-4098,-4897,-4193,-2890,-2032,-2097,
    -2704,-2918,-1930,325,3039,4967,5177,3621,1176,-874,-1589,-887,483,1465,1368,257,
    -1164,-2081,-2120,-1570,-1124,-1339,-2188,-3016,-2951,-1499,1066,3787,5531,5628,4231,2180,
    486,-257,-146,211,186,-419,-1255,-1710,-1400,-503,291,229,-976,-2874,-4457,-4739,
    -3360,-859,1567,2718,2045,-28,-2340,-3607,-3103,-1000,1778,4085,5131,4806,3610,2271,
    1331,930,873,888,859,875,1080,1453,1707,1401,229,-1712,-3851,-5358,-5569,-4367,
    -2323,-455,259,-588,-2591,-4677,-5621,-4659,-1895,1717,4823,6312,5848,4005,1930,739,
    935,2190,3576,4136,3446,1858,280,-401,105,1259,1952,1169,-1354,-4838,-7766,-8635,
    -6786,-2819,1625,4651,5043,2854,-648,-3673,-4816,-3735,-1226,1303,2643,2411,1179,49,
    -40,1117,2894,4195,4107,2434,-166,-2501,-3443,-2495,-24,2911,5063,5530,4117,1355,
    -1788,-4343,-5719,-5872,-5213,-4327,-3655,-3278,-2921,-2152,-686,1380,3537,5061,5372,4362,
    2502,646,-379,-205,874,2047,2422,1525,-414,-2559,-3899,-3790,-2306,-201,1499,2048,
    1357,20,-1050,-1149,-168,1339,2461,2417,973,-1427,-3869,-5384,-5369,-3815,-1272,1423,
    3485,4462,4350,3523,2531,1849,1691,1932,2197,2040,1161,-453,-2530,-4628,-6317,-7295,
    -7404,-6549,-4632,-1598,2380,6708,10322,11962,10698,6508,544,-5146,-8423,-8045,-4339,849,
    4976,6009,3438,-1478,-6358,-8897,-7999,-4236,570,4367,5896,5178,3245,1367,294,-44,
    -252,-862,-1856,-2661,-2585,-1388,437,1898,2117,909,-1050,-2628,-2945,-1935,-391,570,
    284,-962,-2043,-1688,655,4330,7697,8970,7207,2881,-2306,-6264,-7529,-5923,-2511,1056,
    3415,4075,3471,2498,1889,1782,1720,1020,-728,-3325,-5958,-7527,-7127,-4491,-185,4501,
    7970,8900,6808,2353,-2800,-6590,-7433,-5004,-492,3868,5858,4420,296,-4265,-6657,-5334,
    -754,4744,8129,7317,2381,-4382,-9609,-10627,-6880,-211,6142,9281,8135,3918,-687,-3100,
    -2258,870,3948,4653,1999,-3135,-8500,-11662,-11222,-7417,-1896,3154,6014,6077,3916,848,
    -1720,-2843,-2283,-452,1868,3887,5095,5417,5144,4706,4356,3957,3020,1022,-2132,-5799,
    -8696,-9453,-7395,-3093,1700,4828,4846,1892,-2262,-5088,-4680,-887,4492,8624,9169,5609,
    -430,-6041,-8610,-7214,-3039,1370,3597,2669,-502,-3769,-5028,-3366,565,5064,8383,9568,
    8698,6501,3730,767,-2311,-5367,-7890,-9078,-8288,-5553,-1752,1742,3765,3953,2853,1468,
    567,227,-55,-793,-1909,-2608,-1871,703,4327,7194,7412,4188,-1494,-7209,-10317,-9406,
    -5082,405,4473,5680,4435,2543,1868,3021,4919,5530,3318,-1544,-7044,-10395,-9709,-5203,
    811,5210,5835,2712,-2030,-5466,-5602,-2491,1923,5105,5459,3202,66,-1899,-1615,451,
    2749,3770,3060,1466,477,1120,3181,5252,5593,3246,-1296,-6305,-9758,-10435,-8510,-5317,
    -2479,-975,-689,-677,78,1939,4346,6154,6335,4594,1567,-1495,-3342,-3297,-1521,1102,
    3372,4242,3216,535,-2868,-5662,-6592,-5025,-1336,3077,6276,6614,3567,-1874,-7544,-11054,
    -10928,-7320,-1900,3030,5719,5768,4134,2367,1574,1775,2034,1251,-917,-3660,-5402,-4787,
    -1603,2946,6850,8419,7253,4444,1872,1039,2158,4055,4954,3619,167,-3983,-6961,-7556,
    -5908,-3347,-1527,-1403,-2707,-4209,-4574,-3223,-659,1926,3478,3760,3450,3596,4810,6755,
    8273,8103,5715,1733,-2342,-4940,-5281,-3758,-1643,-304,-433,-1727,-3186,-3788,-3106,-1508,
    147,1072,995,245,-545,-863,-579,77,782,1371,1902,2499,3116,3446,3065,1744,
    -309,-2466,-3978,-4400,-3868,-3025,-2644,-3151,-4359,-5573,-6005,-5237,-3458,-1325,445,1501,
    2026,2578,3692,5512,7663,9416,10045,9148,6784,3390,-405,-3963,-6708,-8157,-7972,-6082,
    -2833,953,4136,5612,4741,1642,-2808,-7292,-10511,-11612,-10378,-7182,-2790,1857,5812,8249,
    8636,6951,3836,548,-1428,-1005,1902,6155,9754,10727,8113,2535,-3992,-9001,-10764,-9137,
    -5564,-2241,-885,-1817,-3858,-5108,-4143,-914,3175,6077,6299,3811,88,-2722,-3039,-748,
    2750,5381,5615,3350,-54,-2612,-2887,-817,2296,4612,4877,3152,723,-756,-351,1536,
    3389,3533,1252,-2638,-6135,-7153,-4769,119,5151,7692,6240,1274,-4944,-9498,-10288,-7058,
    -1463,3838,6542,5793,2479,-1389,-3792,-3707,-1498,1465,3659,4226,3328,1879,891,819,
    1318,1498,525,-1812,-4902,-7582,-8745,-7923,-5535,-2670,-505,298,-85,-786,-759,610,
    3132,5885,7701,7790,6178,3705,1585,761,1398,2797,3786,3369,1284,-1829,-4755,-6324,
    -6012,-4169,-1796,7,586,-31,-1297,-2564,-3485,-4115,-4696,-5279,-5493,-4665,-2255,1647,
    6118,9665,10905,9285,5437,937,-2445,-3610,-2637,-656,834,826,-649,-2586,-3610,-2789,
    -184,3167,5786,6494,4956,1766,-1939,-5052,-6942,-7570,-7283,-6480,-5387,-4051,-2492,-871,
    497,1303,1458,1215,1068,1474,2546,3921,4887,4755,3270,863,-1421,-2324,-945,2754,
    7755,12222,14150,12191,6336,-1861,-9716,-14384,-14035,-8717,-479,7390,11745,10952,5627,-1673,
    -7672,-9922,-7904,-3133,1763,4475,4144,1620,-1262,-2901,-2878,-2079,-1944,-3333,-5790,-7690,
    -7243,-3727,1823,6981,9198,7274,2159,-3436,-6442,-5068,217,6946,11960,13047,9983,4465,
    -970,-4332,-5089,-4149,-3026,-2799,-3521,-4370,-4383,-3210,-1388,25,184,-968,-2658,-3798,
    -3712,-2564,-1207,-555,-902,-1670,-1762,-339,2514,5668,7511,6892,3878,-150,-3181,-3657,
    -1382,2298,5164,5292,2114,-3197,-8244,-10540,-8725,-3245,3825,9698,12102,10240,5070,-1184,
    -6035,-7775,-6123,-2218,1990,4639,4730,2462,-987,-4092,-5671,-5350,-3584,-1317,516,1370,
    1189,252,-1071,-2489,-3769,-4640,-4738,-3716,-1490,1552,4574,6601,6998,5838,3906,2299,
    1819,2523,3717,4405,3935,2423,679,-326,-123,925,1856,1761,460,-1305,-2326,-1756,
    185,2184,2538,233,-4277,-9144,-12057,-11549,-7873,-2906,922,2042,643,-1496,-2170,-190,
    3787,7592,8856,6526,1633,-3172,-5101,-2823,2737,8903,12724,12579,8954,3974,38,-1610,
    -1493,-1373,-2973,-6741,-11453,-14866,-15000,-11290,-4912,1851,6790,8778,8072,5841,3297,1042,
    -1009,-3178,-5425,-7100,-7227,-5154,-1117,3675,7530,9076,7907,4724,913,-2156,-3705,-3714,
    -2673,-1171,397,1840,2984,3524,3084,1486,-966,-3448,-4922,-4673,-2764,-101,1979,2406,
    965,-1546,-3736,-4359,-3006,-342,2236,3347,2353,-288,-3255,-5032,-4677,-2284,1064,3825,
    4729,3361,331,-3031,-5280,-5477,-3543,-221,3319,6011,7299,7269,6442,5408,4486,3602,
    2439,744,-1406,-3545,-5013,-5308,-4384,-2710,-1051,-86,-73,-742,-1480,-1692,-1128,2,
    1178,1874,1852,1277,607,343,782,1891,3338,4640,5326,5079,3805,1666,-946,-3490,
    -5406,-6302,-6087,-4988,-3420,-1755,-150,1471,3228,5017,6378,6625,5235,2280,-1396,-4445,
    -5636,-4522,-1740,1269,3020,2789,986,-1147,-2353,-2173,-1243,-848,-1992,-4583,-7300,-8304,
    -6396,-1923,3208,6489,6240,2664,-2156,-5374,-5012,-1136,4117,7743,7591,3616,-2076,-6435,
    -7192,-4107,976,5273,6675,4881,1397,-1532,-2363,-1147,625,1115,-572,-3710,-6316,-6343,
    -2968,2799,8552,11703,10812,6278,71,-5283,-7899,-7272,-4287,-603,2180,3145,2237,73,
    -2430,-4408,-5265,-4798,-3232,-1180,532,1176,475,-1185,-2852,-3421,-2203,668,4230,7130,
    8272,7338,4892,2033,-162,-1112,-837,253,1705,3225,4643,5719,6038,5149,2909,-207,
    -3134,-4662,-4137,-1970,398,1174,-788,-5213,-10345,-13719,-13403,-9047,-2171,4503,8346,8071,
    4317,-708,-4333,-4671,-1444,3975,9257,12136,11334,6996,573,-5760,-9882,-10445,-7333,-1717,
    4330,8581,9493,6863,1949,-3040,-5929,-5586,-2478,1549,4203,3906,612,-4182,-8243,-9780,
    -8370,-5119,-1977,-617,-1499,-3646,-5246,-4725,-1670,2894,7043,8966,7914,4561,611,-2109,
    -2572,-992,1397,3096,3162,1696,-275,-1415,-840,1383,4270,6454,6935,5619,3363,1473,
    937,1810,3125,3408,1558,-2407,-7178,-10718,-11310,-8540,-3633,1078,3336,2149,-1666,-5920,
    -8243,-7386,-3867,381,3183,3386,1495,-718,-1380,281,3426,6133,6629,4464,867,-1943,
    -2110,706,5072,8606,9384,7061,3022,-524,-1926,-1074,624,1236,-376,-3764,-7140,-8506,
    -6932,-3163,835,3095,2850,942,-818,-924,767,2880,3392,1005,-3869,-9160,-12202,-11225,
    -6355,437,6403,9422,8975,6149,2808,504,-202,296,1256,2199,3117,4161,5151,5366,
    3873,243,-4863,-9704,-12188,-10973,-6278,102,5649,8350,7634,4479,692,-2166,-3534,-3880,
    -4077,-4612,-5199,-5044,-3556,-974,1580,2712,1658,-1105,-3991,-5146,-3530,421,4959,7944,
    7993,5204,1052,-2439,-3762,-2611,132,3034,4923,5408,4867,3992,3276,2746,2095,1035,
    -402,-1845,-2824,-3097,-2808,-2370,-2157,-2231,-2314,-2020,-1195,-118,591,344,-1008,-2977,
    -4592,-4876,-3360,-375,3058,5691,6618,5683,3518,1202,-259,-398,545,1799,2478,2035,
    516,-1491,-3182,-3940,-3624,-2570,-1335,-328,424,1244,2474,4106,5594,6052,4779,1810,
    -1861,-4628,-5065,-2781,1182,4735,5761,3296,-1830,-7298,-10464,-9777,-5683,-445,3046,2848,
    -936,-6190,-9913,-9853,-5729,638,6335,8918,7672,3870,-25,-1753,-414,3184,7116,9434,
    9156,6608,3074,25,-1577,-1585,-521,787,1557,1221,-512,-3605,-7582,-11465,-13933,-13770,
    -10472,-4696,1795,6781,8570,6838,2836,-1207,-3197,-2216,1051,4744,6841,6220,3172,-839,
    -4010,-5102,-3964,-1439,1198,2898,3240,2441,1080,-237,-1085,-1249,-683,508,2047,3490,
    4356,4352,3587,2576,1975,2158,2896,3380,2660,264,-3361,-6919,-8853,-8180,-5089,-928,
    2444,3607,2287,-542,-3239,-4387,-3509,-1213,1267,2814,3004,2214,1244,756,882,1233,
    1252,647,-379,-1252,-1374,-498,1128,2897,4150,4472,3818,2440,716,-1012,-2528,-3740,
    -4656,-5354,-5932,-6418,-6678,-6380,-5106,-2616,860,4517,7180,7826,6159,2900,-445,-2313,
    -1913,283,2740,3689,2153,-1427,-5349,-7533,-6654,-2883,2201,6451,8262,7311,4543,1470,
    -740,-1814,-2267,-2798,-3640,-4332,-4068,-2348,520,3475,5268,5211,3580,1402,-232,-879,
    -979,-1443,-2871,-4938,-6422,-5918,-2822,2058,6719,8951,7570,3153,-2182,-5863,-6209,-3286,
    1208,4924,6111,4451,1040,-2373,-4376,-4510,-3238,-1404,385,2019,3657,5278,6396,6218,
    4178,480,-3759,-6969,-7935,-6505,-3718,-1243,-418,-1457,-3314,-4299,-3115,289,4565,7615,
    7712,4467,-888,-6064,-8829,-8095,-4409,365,4020,5084,3509,609,-1665,-1759,685,4634,
    8160,9385,7421,2827,-2615,-6732,-7976,-6151,-2474,1066,2727,1894,-634,-3101,-3766,-1860,
    1976,6020,8369,7933,4967,872,-2599,-4275,-4094,-2975,-2143,-2338,-3395,-4428,-4461,-3107,
    -848,1244,2174,1648,271,-801,-561,1245,3946,6295,7154,6096,3605,800,-1148,-1571,
    -546,1231,2848,3586,3188,1874,181,-1285,-2070,-2027,-1368,-606,-374,-1152,-3008,-5479,
    -7697,-8764,-8197,-6215,-3683,-1694,-1011,-1667,-2970,-3902,-3708,-2289,-207,1708,2870,3225,
    3159,3100,3137,2956,2172,808,-443,-469,1572,5522,9971,12767,12109,7636,853,-5473,
    -8670,-7581,-3211,1775,4500,3432,-800,-5809,-8834,-8303,-4681,-132,2791,2632,-166,-3589,
    -5281,-3937,-49,4410,7145,6820,3761,-310,-3290,-3833,-1977,1049,3647,4771,4413,3419,
    2813,3087,3875,4201,3099,258,-3709,-7499,-9716,-9520,-7012,-3180,541,2868,3170,1678,
    -657,-2595,-3116,-1845,800,3790,5908,6283,4759,1971,-941,-2837,-3072,-1753,360,2241,
    3067,2552,997,-929,-2529,-3352,-3309,-2608,-1599,-615,112,504,638,726,1048,1817,
    3004,4243,4886,4276,2128,-1197,-4701,-7123,-7522,-5773,-2681,398,2231,2331,1162,-192,
    -710,-52,1249,2146,1761,-19,-2422,-4211,-4406,-2873,-419,1661,2300,1220,-971,-3179,
    -4433,-4346,-3180,-1535,67,1433,2631,3735,4605,4909,4369,3045,1403,87,-494,-455,
    -368,-847,-2033,-3353,-3776,-2447,649,4481,7385,7944,5810,1975,-1709,-3539,-2882,-512,
    1875,2663,1252,-1619,-4333,-5342,-4037,-1038,2216,4298,4504,3085,911,-1113,-2506,-3250,
    -3501,-3262,-2307,-442,2111,4562,5825,5129,2582,-719,-3189,-3632,-1978,594,2292,1744,
    -1159,-5133,-8190,-8756,-6543,-2680,1002,3065,3277,2661,2736,4455,7472,10231,10820,8093,
    2413,-4429,-10065,-12660,-11706,-8083,-3444,658,3393,4736,5097,4821,3943,2323,3,-2523,
    -4398,-4824,-3577,-1235,1039,2117,1522,-276,-2120,-2823,-1848,373,2686,3860,3292,1350,
    -830,-1971,-1349,796,3378,5001,4653,2190,-1603,-5384,-7836,-8197,-6502,-3466,-119,2621,
    4249,4741,4408,3654,2762,1808,738,-477,-1703,-2613,-2817,-2069,-460,1538,3221,3934,
    3366,1698,-477,-2427,-3599,-3838,-3380,-2650,-1993,-1496,-1002,-293,683,1715,2401,2396,
    1647,485,-507,-800,-209,973,2100,2491,1788,165,-1721,-3016,-3046,-1631,807,3395,
    5132,5280,3658,742,-2481,-4861,-5513,-4182,-1373,1816,4136,4707,3417,976,-1411,-2615,
    -2128,-296,1870,3238,3141,1722,-172,-1479,-1496,-256,1529,2900,3187,2355,943,-319,
    -987,-1149,-1308,-1978,-3264,-4713,-5547,-5147,-3485,-1213,658,1341,727,-524,-1374,-1028,
    565,2646,4069,3979,2341,4,-1759,-1980,-566,1609,3176,3022,930,-2287,-5210,-6565,
    -5887,-3728,-1311,154,110,-1116,-2587,-3337,-2936,-1680,-340,361,218,-342,-549,194,
    1895,3913,5306,5381,4110,2159,512,-91,434,1508,2283,2202,1370,495,426,1556,
    3476,5116,5319,3546,268,-3192,-5327,-5257,-3219,-451,1489,1578,-118,-2521,-4193,-4190,
    -2610,-514,733,310,-1540,-3626,-4497,-3302,-312,3218,5771,6423,5359,3707,2826,3441,
    5186,6799,6891,4809,1097,-2747,-5079,-5013,-2926,-248,1327,774,-1720,-4886,-7086,-7211,
    -5256,-2273,231,1122,209,-1705,-3306,-3481,-1887,908,3755,5497,5512,3941,1551,-673,
    -1973,-2095,-1313,-219,590,768,311,-513,-1373,-2065,-2623,-3258,-4178,-5376,-6521,-7027,
    -6312,-4117,-718,3094,6312,8123,8265,7095,5351,3732,2520,1495,173,-1769,-4158,-6292,
    -7288,-6598,-4399,-1584,653,1456,774,-595,-1443,-818,1438,4608,7489,9043,8918,7551,
    5825,4494,3747,3158,2035,-57,-2932,-5791,-7600,-7606,-5701,-2442,1232,4416,6531,7384,
    7040,5646,3362,431,-2721,-5474,-7165,-7361,-6074,-3787,-1259,791,1939,2119,1498,287,
    -1353,-3255,-5104,-6378,-6483,-5077,-2375,778,3207,3950,2794,443,-1796,-2704,-1803,364,
    2541,3476,2634,507,-1691,-2751,-2177,-460,1264,1957,1358,179,-325,816,3602,6914,
    9063,8726,5743,1293,-2671,-4448,-3490,-693,2098,3106,1577,-1820,-5381,-7297,-6631,-3794,
    -292,2105,2309,452,-2234,-4118,-4049,-1950,1181,3819,4712,3493,806,-2078,-3943,-4213,
    -3168,-1695,-749,-830,-1744,-2762,-3050,-2136,-154,2247,4247,5250,5122,4164,2878,1689,
    788,167,-217,-309,47,960,2288,3577,4201,3691,2054,-126,-1910,-2461,-1526,363,
    2095,2527,1092,-1859,-5173,-7436,-7651,-5711,-2430,876,3026,3479,2489,851,-572,-1275,
    -1268,-931,-694,-754,-984,-1068,-745,0,895,1523,1530,804,-479,-1932,-3109,-3659,
    -3416,-2430,-933,731,2209,3232,3692,3662,3333,2894,2421,1837,979,-242,-1715,-3096,
    -3936,-3906,-2980,-1471,124,1390,2198,2732,3297,4048,4809,5123,4528,2901,642,-1444,
    -2520,-2161,-610,1309,2600,2577,1200,-937,-2929,-4000,-3842,-2690,-1152,93,553,46,
    -1279,-3019,-4588,-5355,-4824,-2875,55,3005,4803,4616,2452,-672,-3103,-3354,-945,3187,
    7024,8438,6340,1353,-4389,-8283,-8585,-5316,-234,4128,5822,4466,1317,-1578,-2639,-1646,
    236,1313,518,-1833,-4185,-4703,-2479,1785,6038,7975,6336,1664,-3935,-7892,-8510,-5793,
    -1336,2610,4351,3540,1171,-1145,-2139,-1503,112,1654,2340,2049,1230,451,-29,-394,
    -1020,-2070,-3236,-3856,-3336,-1612,678,2475,2880,1705,-353,-2060,-2316,-793,1846,4282,
    5236,4163,1545,-1368,-3218,-3231,-1584,750,2563,3053,2222,803,-191,-51,1239,3007,
    4267,4251,2807,464,-1863,-3354,-3671,-3074,-2203,-1674,-1720,-2092,-2252,-1747,-519,1033,
    2293,2815,2621,2204,2205,2957,4166,4980,4428,2033,-1785,-5771,-8391,-8604,-6436,-3008,
    19,1316,569,-1382,-3056,-3194,-1495,1209,3437,3920,2354,-407,-2819,-3509,-2041,843,
    3654,4968,4188,1816,-889,-2641,-2810,-1693,-241,547,217,-921,-2025,-2230,-1153,907,
    3142,4643,4823,3636,1526,-812,-2711,-3725,-3710,-2808,-1392,33,960,1049,289,-939,
    -1989,-2224,-1355,358,2190,3282,3099,1737,-102,-1472,-1694,-734,780,1928,2024,1032,
    -403,-1322,-995,646,2955,4911,5662,4955,3223,1300,-61,-575,-510,-451,-906,-1992,
    -3388,-4559,-5087,-4903,-4284,-3634,-3205,-2937,-2528,-1673,-324,1214,2412,2808,2301,1250,
    322,157,1027,2667,4385,5377,5106,3555,1233,-1056,-2565,-2897,-2150,-827,394,940,
    546,-668,-2283,-3743,-4559,-4470,-3522,-2054,-578,389,513,-231,-1542,-2878,-3666,-3516,
    -2369,-521,1511,3199,4202,4467,4195,3705,3273,3040,3005,3082,3168,3155,2906,2236,
    966,-938,-3217,-5255,-6230,-5453,-2758,1249,5287,7860,7903,5320,1105,-3047,-5493,-5399,
    -3115,21,2374,2820,1280,-1301,-3504,-4192,-3076,-797,1484,2737,2569,1344,-114,-1043,
    -1123,-572,107,497,504,345,292,406,444,28,-1033,-2508,-3769,-4107,-3173,-1261,
    741,1770,1126,-1119,-4117,-6613,-7531,-6457,-3781,-454,2482,4356,5071,5012,4747,4696,
    4951,5300,5400,4981,3975,2532,931,-526,-1621,-2265,-2519,-2555,-2587,-2780,-3160,-3577,
    -3754,-3428,-2506,-1154,242,1261,1669,1555,1284,1276,1727,2450,2945,2687,1473,-383,
    -2147,-3026,-2610,-1146,534,1421,845,-1135,-3728,-5762,-6234,-4777,-1792,1765,4848,6751,
    7319,6867,5891,4771,3621,2347,845,-812,-2311,-3207,-3140,-2044,-238,1643,2867,2859,
    1424,-1158,-4205,-6828,-8216,-7899,-5897,-2698,928,4201,6573,7830,8033,7347,5901,3763,
    1065,-1840,-4323,-5650,-5333,-3500,-1012,808,779,-1477,-5186,-8641,-9956,-8023,-3168,2871,
    7686,9329,7252,2578,-2465,-5644,-5791,-3293,239,2909,3539,2221,122,-1275,-1056,641,
    2778,4072,3749,1964,-351,-2067,-2497,-1728,-484,364,312,-551,-1703,-2569,-2880,-2749,
    -2468,-2190,-1753,-783,984,3396,5828,7456,7722,6677,5000,3612,3140,3534,4092,3910,
    2471,25,-2487,-3966,-3802,-2277,-462,368,-548,-3008,-5916,-7845,-7782,-5629,-2223,1113,
    3220,3585,2449,536,-1368,-2747,-3423,-3434,-2858,-1762,-277,1283,2438,2730,2019,667,
    -559,-876,45,1797,3368,3668,2171,-696,-3681,-5310,-4682,-1982,1565,4310,5025,3533,
    763,-1779,-2831,-2020,-13,1912,2599,1627,-497,-2654,-3732,-3188,-1281,1113,2965,3552,
    2720,847,-1391,-3301,-4373,-4363,-3293,-1422,789,2756,3912,3909,2784,987,-767,-1813,
    -1827,-973,199,1060,1233,778,124,-215,37,750,1452,1607,945,-360,-1752,-2558,
    -2335,-1095,686,2287,3054,2688,1359,-372,-1798,-2343,-1796,-383,1317,2610,2952,2171,
    540,-1345,-2816,-3414,-3066,-2064,-867,169,975,1750,2760,4068,5379,6118,5730,4036,
    1430,-1214,-2925,-3087,-1754,375,2302,3196,2753,1259,-646,-2332,-3452,-3998,-4136,-3992,
    -3538,-2670,-1398,11,1082,1353,665,-693,-2101,-2928,-2886,-2189,-1411,-1123,-1541,-2389,
    -3083,-3114,-2375,-1240,-322,-69,-469,-1039,-1137,-381,1090,2688,3730,3873,3318,2658,
    2456,2823,3293,3092,1669,-861,-3641,-5462,-5426,-3484,-531,2031,3044,2220,300,-1366,
    -1590,-20,2645,5034,5861,4633,1929,-909,-2490,-2086,11,2685,4594,4841,3365,876,
    -1594,-3235,-3804,-3617,-3227,-3029,-3009,-2803,-1991,-445,1495,3132,3754,3030,1230,-861,
    -2307,-2476,-1362,407,1871,2219,1189,-793,-2828,-3979,-3735,-2237,-195,1485,2150,1689,
    549,-532,-916,-355,929,2417,3566,4051,3831,3058,1925,572,-901,-2333,-3436,-3856,
    -3350,-1983,-187,1375,2130,1893,981,45,-319,51,765,1080,369,-1443,-3734,-5439,
    -5610,-3956,-1059,1868,3586,3444,1701,-642,-2380,-2714,-1602,315,2151,3270,3574,3429,
    3312,3431,3565,3219,1983,-138,-2644,-4753,-5791,-5513,-4179,-2362,-617,773,1836,2726,
    3480,3896,3616,2375,251,-2260,-4416,-5544,-5346,-4021,-2135,-348,876,1403,1386,1103,
    794,583,498,524,638,787,872,773,438,-19,-304,-67,861,2270,3551,3934,
    2893,515,-2425,-4759,-5482,-4299,-1827,675,1948,1400,-558,-2715,-3702,-2735,-46,3221,
    5610,6088,4552,1817,-855,-2429,-2567,-1695,-653,-176,-518,-1409,-2316,-2819,-2835,-2584,
    -2349,-2222,-2018,-1431,-307,1161,2466,3052,2663,1552,397,-33,692,2416,4430,5807,
    5846,4388,1870,-903,-3119,-4257,-4213,-3218,-1660,86,1744,3117,4047,4404,4116,3227,
    1907,419,-967,-2052,-2727,-2955,-2731,-2062,-1001,312,1638,2685,3211,3117,2469,1439,
    192,-1186,-2677,-4219,-5594,-6412,-6236,-4822,-2327,646,3249,4737,4817,3777,2327,1217,
    838,1041,1267,926,-208,-1816,-3176,-3564,-2685,-873,1050,2187,2016,641,-1292,-2964,
    -3796,-3703,-3044,-2340,-1938,-1826,-1713,-1289,-490,400,909,668,-310,-1572,-2429,-2321,
    -1140,678,2362,3195,2891,1748,481,-152,238,1474,2908,3769,3565,2342,647,-765,
    -1331,-956,-58,667,612,-434,-2176,-3953,-5041,-4966,-3679,-1540,851,2883,4107,4319,
    3564,2091,298,-1334,-2348,-2450,-1645,-295,982,1564,1125,-160,-1644,-2484,-2064,-333,
    2124,4344,5450,5087,3582,1752,466,200,843,1829,2520,2574,2094,1481,1100,1011,
    935,497,-440,-1586,-2327,-2105,-823,982,2369,2500,1155,-1069,-3037,-3682,-2616,-379,
    1833,2816,2014,-178,-2647,-4170,-4068,-2508,-338,1441,2222,2035,1389,857,681,670,
    419,-314,-1366,-2225,-2373,-1672,-541,234,-49,-1568,-3815,-5832,-6715,-6099,-4336,-2277,
    -802,-362,-797,-1509,-1840,-1436,-382,931,2083,2839,3203,3286,3146,2715,1885,674,
    -672,-1732,-2107,-1651,-575,656,1569,1918,1774,1415,1103,907,692,272,-381,-1058,
    -1400,-1136,-301,733,1444,1462,801,-132,-785,-790,-191,589,1023,815,102,-628,
    -841,-281,867,2101,2911,3075,2762,2377,2254,2429,2625,2468,1782,746,-197,-641,
    -508,-145,-119,-829,-2187,-3577,-4168,-3401,-1377,1125,3014,3461,2348,333,-1520,-2327,
    -1846,-564,634,1016,426,-660,-1465,-1421,-530,641,1329,1073,35,-1077,-1443,-658,
    958,2488,2907,1688,-844,-3636,-5427,-5415,-3691,-1190,809,1367,371,-1428,-2858,-2973,
    -1573,696,2721,3526,2805,1058,-703,-1534,-1054,366,1864,2585,2173,952,-287,-761,
    -151,1205,2505,2928,2093,272,-1747,-3072,-3143,-1990,-176,1512,2440,2380,1525,321,
    -778,-1486,-1717,-1523,-1011,-318,364,765,579,-382,-2031,-3918,-5330,-5561,-4251,-1610,
    1592,4298,5584,5046,2965,191,-2202,-3332,-2819,-890,1741,4151,5514,5368,3742,1143,
    -1604,-3624,-4285,-3436,-1481,755,2361,2712,1755,39,-1537,-2157,-1482,172,1984,3024,
    2720,1139,-1038,-2850,-3501,-2731,-906,1176,2672,3053,2302,858,-633,-1626,-1899,-1599,
    -1129,-928,-1257,-2094,-3147,-4000,-4302,-3923,-3004,-1878,-899,-260,104,465,1123,2189,
    3468,4510,4827,4172,2714,1000,-301,-735,-290,615,1392,1636,1371,1017,1113,1930,
    3242,4397,4667,3688,1715,-457,-1897,-2022,-914,734,2004,2228,1316,-255,-1758,-2616,
    -2661,-2118,-1367,-676,-95,440,893,997,352,-1282,-3686,-6101,-7489,-7035,-4621,-977,
    2600,4850,5147,3763,1663,-59,-766,-554,-79,-69,-824,-2014,-2895,-2789,-1531,391,
    2100,2816,2283,883,-614,-1508,-1529,-932,-260,28,-164,-557,-721,-387,373,1202,
    1688,1625,1113,445,-110,-502,-897,-1513,-2405,-3349,-3933,-3797,-2873,-1465,-100,746,
    899,539,55,-218,-190,-15,74,-6,-105,72,729,1766,2769,3227,2851,1801,
    652,85,486,1683,3003,3642,3131,1636,-103,-1169,-977,393,2235,3602,3818,2826,
    1177,-304,-989,-755,3,668,771,239,-636,-1448,-1962,-2252,-2595,-3213,-4037,-4672,
    -4601,-3507,-1523,770,2596,3363,2956,1771,488,-293,-345,129,678,901,681,223,
    -110,-61,348,820,964,542,-363,-1376,-2017,-1955,-1185,-36,992,1475,1242,443,
    -552,-1335,-1633,-1393,-767,-13,625,987,1020,756,274,-322,-909,-1349,-1505,-1289,
    -707,109,932,1506,1657,1369,804,223,-144,-222,-135,-140,-469,-1161,-1983,-2511,
    -2330,-1286,383,2104,3214,3286,2364,958,-203,-549,22,1090,1929,1915,883,-759,
    -2242,-2832,-2234,-746,909,1975,2052,1282,215,-539,-672,-322,54,14,-564,-1374,
    -1852,-1528,-328,1333,2753,3292,2698,1212,-585,-2097,-2982,-3262,-3202,-3078,-2978,-2779,
    -2279,-1402,-308,640,1078,835,48,-911,-1627,-1847,-1572,-999,-356,242,840,1552,
    2416,3295,3896,3917,3211,1899,327,-1082,-2015,-2380,-2295,-1977,-1607,-1257,-909,-544,
    -206,-7,-50,-320,-641,-728,-332,603,1874,3066,3745,3667,2902,1822,921,584,
    905,1645,2355,2607,2203,1283,261,-363,-239,671,2065,3420,4192,4024,2864,955,
    -1266,-3322,-4829,-5571,-5512,-4768,-3562,-2183,-937,-86,224,26,-461,-898,-959,-480,
    445,1489,2222,2311,1686,591,-514,-1146,-1002,-83,1315,2733,3711,3944,3346,2050,
    344,-1400,-2815,-3608,-3654,-3044,-2089,-1228,-871,-1218,-2160,-3307,-4158,-4327,-3709,-2508,
    -1103,146,1063,1660,2036,2215,2085,1467,309,-1158,-2417,-2870,-2167,-465,1545,2921,
    2922,1416,-998,-3244,-4264,-3534,-1320,1454,3651,4427,3578,1543,-873,-2902,-4105,-4445,
    -4155,-3514,-2691,-1726,-631,508,1503,2134,2283,2018,1578,1260,1276,1665,2291,2931,
    3381,3521,3332,2867,2227,1550,1004,756,906,1398,1991,2318,2036,1015,-545,-2148,
    -3179,-3172,-2019,-22,2228,4097,5146,5256,4603,3519,2324,1214,242,-623,-1420,-2144,
    -2734,-3103,-3180,-2947,-2458,-1851,-1315,-1040,-1134,-1545,-2050,-2319,-2067,-1217,13,1176,
    1792,1602,728,-359,-1069,-1004,-182,953,1769,1785,942,-356,-1456,-1805,-1232,-22,
    1259,2072,2166,1659,908,277,-53,-134,-138,-193,-288,-294,-92,300,691,801,
    408,-525,-1835,-3233,-4434,-5245,-5575,-5396,-4715,-3585,-2176,-807,102,196,-623,-2076,
    -3555,-4359,-4009,-2482,-245,1951,3393,3706,2973,1648,319,-539,-723,-299,483,1325,
    1968,2251,2133,1697,1138,713,640,983,1593,2155,2347,2043,1416,890,908,1663,
    2932,4151,4690,4194,2797,1060,-325,-908,-704,-140,237,113,-408,-892,-878,-213,
    823,1665,1808,1139,30,-863,-985,-214,1046,2082,2266,1393,-210,-1874,-2935,-3053,
    -2333,-1213,-211,311,247,-294,-1115,-2013,-2825,-3398,-3586,-3291,-2535,-1499,-479,243,
    553,562,537,732,1213,1807,2200,2139,1600,821,168,-80,112,531,868,913,
    674,333,82,-40,-188,-581,-1304,-2167,-2752,-2635,-1664,-106,1436,2327,2236,1328,
    175,-556,-483,293,1248,1731,1326,59,-1640,-3180,-4110,-4290,-3877,-3147,-2310,-1420,
    -439,624,1623,2292,2401,1923,1107,390,175,608,1479,2312,2610,2121,986,-305,
    -1148,-1107,-137,1378,2779,3408,2885,1275,-927,-2990,-4220,-4233,-3095,-1288,482,1575,
    1659,828,-458,-1592,-2074,-1711,-671,621,1674,2128,1864,1008,-157,-1319,-2230,-2768,
    -2933,-2826,-2589,-2351,-2172,-2010,-1735,-1202,-348,731,1775,2458,2552,2067,1276,605,
    411,799,1559,2292,2640,2495,2048,1648,1560,1773,1996,1854,1161,85,-904,-1316,
    -955,-80,704,806,11,-1345,-2547,-2890,-2105,-523,1105,2039,1965,1163,308,46,
    612,1710,2730,3146,2832,2107,1475,1255,1356,1347,783,-429,-1892,-2898,-2861,-1705,
    30,1464,1860,1056,-446,-1787,-2257,-1720,-679,39,-193,-1413,-3015,-4090,-3927,-2410,
    -63,2227,3680,3955,3235,2021,804,-161,-894,-1527,-2113,-2536,-2587,-2138,-1281,-326,
    346,493,131,-482,-1015,-1248,-1187,-1025,-1007,-1276,-1809,-2443,-2984,-3300,-3341,-3118,
    -2642,-1927,-1015,-33,803,1264,1218,732,69,-418,-466,-34,666,1292,1547,1334,
    803,246,-62,-15,298,672,921,999,1019,1166,1559,2152,2723,2971,2677,1830,
    675,-373,-905,-702,141,1235,2038,2101,1280,-167,-1664,-2554,-2397,-1191,599,2236,
    3037,2682,1367,-295,-1565,-1915,-1255,63,1452,2382,2615,2263,1676,1225,1116,1323,
    1646,1844,1753,1348,722,37,-528,-816,-715,-204,606,1466,2041,2032,1332,108,
    -1229,-2189,-2427,-1904,-908,94,687,695,232,-403,-922,-1203,-1327,-1485,-1829,-2358,
    -2918,-3296,-3345,-3053,-2526,-1913,-1329,-824,-419,-146,-62,-202,-520,-865,-1036,-887,
    -430,159,635,827,750,594,597,873,1324,1687,1703,1295,631,31,-241,-154,
    69,102,-259,-932,-1586,-1851,-1582,-984,-509,-573,-1264,-2238,-2892,-2714,-1609,8,
    1431,2052,1716,795,-38,-223,360,1333,2054,2017,1148,-165,-1319,-1845,-1655,-1036,
    -418,-93,-49,-42,189,710,1323,1703,1624,1115,440,-76,-266,-210,-154,-305,
    -655,-970,-944,-443,367,1084,1303,885,68,-660,-849,-361,533,1321,1549,1101,
    259,-471,-663,-203,677,1581,2204,2506,2678,2962,3434,3924,4121,3789,2954,1921,
    1114,829,1072,1576,1992,2113,2001,1911,2083,2524,2947,2904,2047,372,-1727,-3616,
    -4710,-4752,-3923,-2737,-1783,-1453,-1789,-2502,-3146,-3344,-2965,-2176,-1363,-946,-1180,-2014,
    -3074,-3796,-3665,-2471,-459,1716,3242,3501,2366,283,-1932,-3474,-3924,-3422,-2531,-1894,
    -1852,-2279,-2703,-2644,-1952,-932,-165,-143,-938,-2116,-2974,-2951,-1969,-495,720,1081,
    486,-609,-1467,-1486,-543,958,2329,2978,2708,1771,684,-67,-253,73,696,1404,
    2086,2705,3207,3465,3319,2696,1705,623,-230,-680,-781,-766,-865,-1121,-1332,-1179,
    -457,739,2015,2875,3011,2501,1772,1352,1557,2299,3152,3626,3476,2854,2201,1948,
    2223,2748,3007,2579,1427,-29,-1124,-1296,-405,1187,2799,3755,3688,2653,1033,-681,
    -2106,-3063,-3557,-3688,-3577,-3331,-3047,-2803,-2627,-2463,-2186,-1676,-907,-10,777,1241,
    1327,1182,1048,1070,1146,946,129,-1364,-3140,-4452,-4567,-3219,-862,1455,2582,1872,
    -428,-3261,-5276,-5535,-4000,-1540,548,1231,260,-1757,-3746,-4760,-4447,-3139,-1554,-342,
    245,383,427,605,851,900,541,-169,-884,-1171,-796,101,1077,1641,1550,934,
    189,-289,-347,-120,111,171,119,200,620,1330,1987,2152,1594,508,-535,-898,
    -267,1128,2618,3475,3359,2518,1640,1407,2053,3198,4071,4002,2867,1205,-85,-285,
    698,2262,3449,3527,2427,774,-493,-707,121,1305,1897,1273,-486,-2621,-4124,-4307,
    -3174,-1388,125,699,254,-724,-1527,-1649,-1053,-128,592,762,400,-182,-619,-733,
    -619,-546,-746,-1249,-1864,-2307,-2392,-2131,-1718,-1384,-1260,-1316,-1415,-1438,-1367,-1283,
    -1273,-1322,-1281,-948,-205,863,1975,2768,2991,2633,1933,1241,832,766,877,893,
    609,12,-714,-1288,-1486,-1250,-714,-135,222,184,-284,-1084,-2017,-2841,-3321,-3288,
    -2704,-1690,-519,470,995,957,490,-85,-409,-240,437,1424,2411,3134,3476,3486,
    3305,3070,2844,2627,2403,2190,2041,1987,1979,1870,1482,723,-316,-1361,-2066,-2195,
    -1768,-1079,-562,-573,-1194,-2191,-3131,-3615,-3488,-2906,-2233,-1827,-1837,-2128,-2377,-2267,
    -1675,-740,224,910,1177,1113,957,946,1180,1591,2015,2324,2523,2744,3145,3773,
    4484,4968,4889,4056,2532,631,-1201,-2571,-3274,-3342,-2981,-2445,-1921,-1479,-1106,-778,
    -534,-478,-729,-1331,-2187,-3061,-3653,-3723,-3194,-2198,-1021,12,665,872,726,405,
    61,-248,-565,-949,-1387,-1737,-1765,-1252,-142,1382,2929,4040,4391,3942,2966,1925,
    1263,1201,1652,2279,2678,2581,1974,1085,254,-249,-348,-179,3,-34,-387,-970,
    -1577,-1985,-2059,-1801,-1338,-850,-493,-341,-370,-489,-586,-582,-463,-273,-90,22,
    50,36,57,165,355,549,643,568,351,116,21,161,492,830,940,671,
    57,-673,-1212,-1330,-1009,-450,47,264,191,17,-4,246,651,901,683,-94,
    -1198,-2157,-2510,-2071,-1050,44,692,642,48,-640,-960,-711,-71,529,697,322,
    -346,-867,-895,-415,236,575,276,-613,-1685,-2395,-2373,-1617,-465,621,1324,1608,
    1661,1695,1759,1700,1306,515,-454,-1172,-1239,-546,609,1657,2057,1597,511,-674,
    -1450,-1605,-1304,-923,-756,-814,-824,-463,367,1402,2135,2129,1330,152,-722,-736,
    204,1654,2884,3305,2824,1886,1192,1257,2074,3102,3578,2978,1330,-783,-2543,-3336,
    -3046,-2062,-998,-322,-136,-195,-155,155,612,884,676,-62,-1090,-2017,-2545,-2630,
    -2470,-2335,-2358,-2435,-2295,-1709,-674,526,1456,1750,1312,365,-672,-1401,-1616,-1358,
    -832,-274,166,446,584,596,474,205,-184,-628,-1047,-1399,-1695,-1958,-2153,-2149,
    -1765,-882,423,1851,2977,3452,3201,2468,1688,1238,1212,1383,1366,905,84,-669,
    -828,-102,1325,2835,3686,3421,2150,509,-669,-815,70,1425,2440,2508,1535,-47,
    -1553,-2436,-2561,-2220,-1905,-1990,-2529,-3260,-3809,-3921,-3595,-3041,-2515,-2153,-1913,-1653,
    -1267,-773,-295,41,224,376,671,1191,1844,2396,2618,2451,2071,1797,1893,2381,
    2984,3261,2857,1726,197,-1173,-1871,-1686,-810,266,1006,1077,483,-481,-1411,-1980,
    -2060,-1716,-1113,-412,294,966,1570,2043,2300,2279,1986,1509,983,532,215,15,
    -138,-314,-542,-795,-1013,-1127,-1095,-907,-589,-191,222,588,850,970,934,746,
    422,-18,-543,-1093,-1565,-1819,-1719,-1203,-335,676,1535,1968,1836,1199,291,-582,
    -1179,-1403,-1312,-1048,-745,-464,-203,52,263,330,141,-342,-1032,-1722,-2183,-2273,
    -2012,-1562,-1138,-891,-834,-861,-830,-659,-374,-80,120,195,188,170,160,94,
    -135,-576,-1125,-1519,-1433,-649,795,2569,4153,5044,4960,3948,2350,648,-720,-1496,
    -1631,-1250,-566,176,743,938,649,-95,-1086,-1967,-2355,-2020,-1024,264,1307,1653,
    1166,119,-926,-1402,-1027,31,1239,1956,1776,729,-728,-1949,-2415,-1980,-901,324,
    1236,1631,1621,1518,1619,2037,2653,3215,3498,3429,3107,2707,2353,2039,1648,1055,
    244,-644,-1370,-1708,-1577,-1086,-478,-10,156,8,-369,-873,-1456,-2131,-2907,-3717,
    -4384,-4672,-4404,-3577,-2408,-1268,-535,-425,-902,-1697,-2429,-2777,-2599,-1974,-1132,-342,
    203,456,506,523,678,1071,1689,2411,3046,3405,3382,3002,2423,1871,1534,1461,
    1537,1536,1259,667,-68,-632,-737,-297,492,1232,1521,1177,345,-576,-1154,-1164,
    -712,-161,92,-131,-694,-1234,-1414,-1160,-742,-621,-1165,-2380,-3849,-4922,-5053,-4111,
    -2452,-744,399,730,467,134,231,941,2045,3075,3601,3476,2898,2247,1844,1751,
    1771,1609,1096,318,-415,-769,-585,12,684,1072,992,531,-26,-360,-282,187,
    857,1477,1842,1842,1454,724,-243,-1267,-2093,-2451,-2165,-1264,-16,1153,1848,1889,
    1387,670,78,-236,-386,-653,-1266,-2208,-3169,-3691,-3427,-2355,-822,620,1502,1653,
    1269,759,498,628,1010,1359,1443,1225,868,600,553,674,762,609,130,-581,
    -1320,-1886,-2185,-2243,-2149,-1975,-1733,-1404,-995,-580,-264,-110,-75,-26,176,553,
    954,1118,833,85,-886,-1696,-2022,-1792,-1220,-672,-436,-536,-727,-666,-166,652,
    1407,1691,1346,595,-62,-153,469,1500,2341,2447,1661,335,-856,-1289,-743,487,
    1768,2492,2411,1732,948,508,549,844,982,658,-126,-1075,-1793,-2045,-1887,-1601,
    -1469,-1563,-1685,-1507,-818,282,1394,2028,1902,1133,200,-309,-46,891,1993,2598,
    2262,1008,-670,-2044,-2505,-1853,-378,1298,2513,2848,2281,1136,-92,-982,-1346,-1274,
    -1045,-966,-1204,-1700,-2193,-2346,-1917,-900,437,1655,2328,2246,1518,530,-238,-445,
    -43,709,1391,1637,1308,529,-405,-1209,-1732,-1995,-2115,-2190,-2230,-2172,-1959,-1607,
    -1212,-872,-607,-321,129,802,1573,2140,2170,1505,296,-1024,-1948,-2156,-1688,-916,
    -320,-196,-491,-852,-878,-403,358,926,857,59,-1091,-1914,-1799,-577,1346,3166,
    4095,3778,2479,928,-68,-52,870,2126,3006,3035,2190,855,-424,-1232,-1444,-1212,
    -804,-430,-148,93,351,610,777,757,538,217,-59,-194,-208,-222,-368,-680,
    -1050,-1278,-1197,-776,-156,431,787,848,700,491,320,174,-48,-432,-952,-1450,
    -1719,-1633,-1248,-784,-499,-524,-761,-921,-698,28,1082,2036,2422,1976,793,-696,
    -1919,-2419,-2049,-1009,281,1388,2036,2175,1927,1475,968,480,36,-346,-649,-862,
    -1009,-1150,-1340,-1568,-1734,-1688,-1322,-671,66,600,704,352,-231,-688,-716,-263,
    413,870,720,-133,-1408,-2561,-3057,-2649,-1505,-122,940,1339,1097,549,116,52,
    322,658,762,510,41,-327,-308,182,964,1710,2138,2176,1973,1776,1742,1823,
    1806,1467,762,-111,-806,-1036,-773,-279,40,-96,-646,-1227,-1322,-605,828,2453,
    3558,3628,2629,1040,-388,-1027,-687,307,1328,1794,1484,617,-313,-844,-799,-360,
    79,169,-201,-860,-1487,-1810,-1754,-1442,-1078,-798,-597,-372,-36,376,709,770,
    467,-117,-769,-1261,-1488,-1518,-1518,-1623,-1821,-1954,-1832,-1385,-758,-257,-171,-587,
    -1302,-1918,-2065,-1640,-897,-329,-388,-1204,-2462,-3530,-3775,-2909,-1166,781,2142,2390,
    1523,57,-1229,-1676,-1047,378,1968,3047,3211,2480,1253,90,-543,-460,218,1176,
    2062,2644,2862,2793,2571,2303,2038,1792,1585,1470,1512,1747,2137,2555,2833,2837,
    2534,2017,1461,1037,820,757,697,479,27,-605,-1252,-1722,-1886,-1742,-1400,-1022,
    -745,-623,-630,-700,-775,-837,-905,-1004,-1140,-1293,-1437,-1553,-1638,-1691,-1690,-1589,
    -1337,-926,-415,64,371,418,224,-84,-345,-446,-384,-263,-223,-345,-594,-837,
    -924,-787,-500,-242,-206,-485,-1006,-1563,-1908,-1876,-1453,-780,-77,447,679,624,
    385,118,-17,87,462,1034,1629,2022,2026,1579,806,-17,-579,-685,-374,90,
    354,170,-453,-1237,-1786,-1809,-1302,-555,8,91,-293,-811,-998,-538,528,1801,
    2727,2902,2294,1259,344,-15,283,982,1634,1869,1590,991,412,122,173,410,
    602,607,460,331,393,698,1138,1516,1667,1554,1267,937,644,364,17,-442,
    -960,-1391,-1586,-1502,-1246,-1025,-1012,-1231,-1531,-1679,-1511,-1058,-537,-236,-330,-759,
    -1251,-1462,-1180,-442,473,1209,1509,1355,949,586,482,668,990,1209,1132,702,
    4,-784,-1481,-1948,-2124,-2022,-1730,-1389,-1167,-1199,-1513,-1991,-2395,-2474,-2100,-1369,
    -581,-102,-158,-699,-1395,-1802,-1604,-786,354,1375,1948,2038,1912,1955,2414,3228,
    4044,4422,4098,3156,1986,1077,751,1004,1543,1978,2058,1786,1365,1022,825,639,
    230,-539,-1560,-2484,-2895,-2550,-1543,-288,672,939,443,-535,-1526,-2111,-2112,-1636,
    -981,-458,-250,-361,-661,-978,-1176,-1177,-947,-483,191,994,1775,2337,2501,2183,
    1445,476,-481,-1225,-1661,-1814,-1784,-1688,-1609,-1584,-1616,-1692,-1790,-1877,-1915,-1874,
    -1759,-1614,-1508,-1480,-1497,-1449,-1194,-655,117,936,1562,1834,1772,1579,1532,1822,
    2422,3088,3489,3394,2816,2011,1335,1037,1120,1341,1373,1014,318,-422,-854,-774,
    -255,395,812,783,359,-195,-581,-645,-464,-267,-271,-524,-875,-1076,-964,-583,
    -176,-31,-295,-857,-1390,-1534,-1099,-184,875,1693,2027,1888,1487,1079,797,593,
    309,-178,-837,-1472,-1834,-1776,-1350,-775,-305,-85,-75,-110,-41,138,277,163,
    -303,-1008,-1647,-1886,-1561,-798,46,576,583,165,-332,-527,-225,465,1215,1676,
    1699,1417,1143,1153,1490,1914,2042,1585,545,-752,-1824,-2279,-2022,-1285,-483,23,
    113,-78,-284,-293,-74,230,432,444,333,258,332,513,613,424,-108,-806,
    -1326,-1351,-810,42,734,821,152,-1032,-2214,-2869,-2759,-2050,-1211,-743,-889,-1512,
    -2182,-2438,-2058,-1176,-204,408,419,-82,-749,-1171,-1093,-522,305,1075,1548,1646,
    1436,1050,613,207,-96,-215,-50,456,1269,2219,3056,3545,3576,3216,2678,2205,
    1959,1951,2054,2092,1930,1540,991,407,-102,-472,-688,-759,-700,-528,-263,67,
    438,833,1252,1691,2112,2425,2508,2261,1677,883,108,-411,-541,-324,33,270,
    199,-191,-739,-1203,-1398,-1297,-1048,-890,-1036,-1568,-2403,-3345,-4165,-4690,-4843,-4644,
    -4189,-3615,-3078,-2715,-2603,-2722,-2942,-3062,-2892,-2353,-1526,-635,62,400,382,179,
    19,63,319,660,918,1005,970,965,1136,1521,2008,2402,2541,2388,2052,1707,
    1485,1405,1389,1335,1213,1087,1054,1150,1285,1276,969,363,-341,-821,-811,-263,
    601,1402,1809,1723,1323,944,863,1128,1545,1817,1752,1400,1017,896,1150,1626,
    1981,1904,1327,493,-184,-372,-35,524,838,554,-352,-1556,-2573,-3038,-2911,-2475,
    -2141,-2192,-2613,-3121,-3358,-3119,-2469,-1680,-1042,-683,-513,-330,-3,405,658,515,
    -72,-869,-1445,-1409,-641,601,1802,2437,2241,1324,95,-961,-1517,-1518,-1136,-622,
    -151,232,574,907,1191,1326,1232,928,549,274,223,379,604,718,608,291,
    -116,-473,-699,-793,-796,-727,-545,-179,396,1095,1730,2084,2033,1615,1019,483,
    170,95,148,193,167,119,148,308,526,627,439,-82,-793,-1412,-1677,-1495,
    -998,-466,-154,-136,-254,-227,158,897,1731,2282,2263,1646,686,-215,-727,-759,
    -492,-250,-293,-663,-1155,-1447,-1293,-677,158,831,1001,541,-407,-1504,-2367,-2732,
    -2548,-1971,-1276,-731,-496,-575,-840,-1100,-1185,-1017,-636,-177,185,313,158,-219,
    -680,-1055,-1217,-1111,-770,-291,197,571,742,673,395,10,-335,-491,-368,18,
    537,987,1191,1079,732,343,120,181,500,931,1301,1512,1589,1648,1803,2084,
    2409,2640,2681,2548,2373,2313,2446,2703,2891,2806,2355,1624,840,258,30,137,
    420,674,750,599,247,-259,-890,-1620,-2375,-3013,-3359,-3304,-2903,-2395,-2111,-2296,
    -2942,-3756,-4287,-4169,-3335,-2077,-905,-259,-267,-659,-923,-604,424,1865,3150,3744,
    3428,2409,1189,288,-25,165,520,684,494,61,-330,-426,-165,273,583,512,
    6,-757,-1470,-1859,-1819,-1458,-1028,-801,-944,-1445,-2119,-2680,-2846,-2447,-1497,-218,
    1026,1860,2041,1581,752,-20,-362,-124,531,1231,1582,1398,797,131,-219,-70,
    459,1028,1274,1033,430,-212,-584,-579,-358,-227,-425,-950,-1536,-1806,-1500,-636,
    488,1463,1986,2013,1742,1470,1400,1550,1785,1961,2046,2144,2395,2831,3291,3469,
    3089,2082,668,-725,-1678,-1974,-1700,-1167,-725,-581,-728,-1013,-1277,-1470,-1662,-1941,
    -2302,-2596,-2598,-2148,-1286,-257,590,990,893,483,57,-145,-59,196,436,533,
    498,443,479,609,718,646,307,-227,-755,-1051,-1001,-670,-264,-13,-36,-290,
    -606,-795,-754,-503,-152,170,378,432,327,62,-342,-821,-1234,-1403,-1193,-604,
    187,898,1267,1200,820,388,144,148,250,200,-163,-765,-1295,-1386,-852,145,
    1134,1558,1085,-185,-1747,-2932,-3246,-2618,-1416,-227,450,455,0,-489,-623,-248,
    515,1391,2116,2560,2738,2733,2606,2370,2035,1673,1429,1457,1803,2328,2733,2700,
    2074,974,-242,-1156,-1501,-1297,-832,-489,-535,-994,-1660,-2246,-2556,-2585,-2479,-2412,
    -2458,-2546,-2530,-2313,-1937,-1576,-1424,-1561,-1877,-2117,-2013,-1445,-508,524,1345,1757,
    1751,1483,1167,959,899,927,953,925,856,797,798,869,983,1097,1173,1191,
    1139,1010,805,559,347,261,363,624,910,1032,845,346,-293,-789,-889,-506,
    218,982,1469,1515,1183,710,370,317,522,811,995,990,852,720,703,792,
    864,776,474,52,-292,-383,-187,149,375,284,-160,-799,-1369,-1662,-1643,-1453,
    -1302,-1309,-1414,-1408,-1092,-434,351,888,836,100,-1082,-2237,-2885,-2783,-2049,-1084,
    -356,-150,-443,-950,-1315,-1323,-1011,-617,-406,-498,-787,-1017,-954,-539,63,566,
    732,522,121,-179,-166,154,556,727,467,-170,-883,-1275,-1074,-288,793,1745,
    2230,2156,1705,1198,900,876,980,973,694,182,-348,-641,-563,-209,153,241,
    -68,-644,-1168,-1317,-960,-244,481,868,771,337,-79,-135,286,994,1585,1684,
    1169,271,-540,-812,-355,639,1712,2379,2395,1874,1200,785,820,1171,1467,1341,
    665,-352,-1280,-1699,-1448,-712,86,529,434,-56,-582,-802,-606,-183,97,-67,
    -718,-1571,-2159,-2088,-1259,64,1392,2244,2391,1936,1224,634,381,430,572,582,
    366,10,-300,-417,-337,-204,-214,-482,-958,-1450,-1738,-1711,-1436,-1118,-974,-1101,
    -1408,-1674,-1675,-1324,-726,-127,216,180,-167,-610,-902,-893,-605,-196,129,236,
    121,-96,-247,-201,69,481,885,1132,1132,889,492,79,-215,-314,-224,-39,
    96,56,-205,-621,-1030,-1251,-1175,-829,-370,-9,98,-59,-349,-566,-552,-291,
    80,359,398,199,-81,-226,-84,330,843,1213,1264,982,512,66,-199,-251,
    -174,-83,-33,14,155,444,825,1144,1225,994,539,87,-114,61,554,1141,
    1564,1666,1465,1122,833,715,758,862,924,907,847,794,743,617,324,-149,
    -678,-1028,-982,-492,247,860,978,449,-553,-1591,-2180,-2037,-1233,-147,735,1080,
    851,294,-234,-491,-465,-344,-366,-639,-1062,-1387,-1373,-945,-243,456,894,966,
    761,484,328,365,531,685,711,577,338,77,-145,-315,-439,-511,-501,-389,
    -209,-72,-124,-457,-1032,-1669,-2123,-2219,-1956,-1519,-1169,-1088,-1255,-1455,-1404,-940,
    -141,690,1189,1130,571,-176,-707,-748,-295,392,952,1117,856,360,-83,-266,
    -161,89,283,288,106,-150,-358,-467,-523,-621,-813,-1061,-1238,-1211,-930,-464,
    15,329,374,174,-139,-396,-458,-271,132,654,1171,1566,1758,1726,1524,1278,
    1138,1216,1514,1893,2119,1976,1385,480,-431,-1001,-1004,-462,367,1109,1451,1286,
    739,81,-421,-627,-555,-324,-52,212,489,803,1117,1316,1261,884,251,-440,
    -949,-1112,-928,-551,-205,-57,-137,-326,-438,-326,42,567,1070,1380,1397,1121,
    635,64,-465,-851,-1043,-1044,-919,-769,-697,-761,-936,-1128,-1221,-1146,-931,-690,
    -552,-571,-677,-690,-425,188,1038,1857,2340,2301,1771,988,285,-72,-2,373,
    815,1091,1083,816,411,2,-328,-565,-740,-891,-1044,-1220,-1448,-1761,-2176,-2662,
    -3129,-3456,-3547,-3381,-3020,-2571,-2115,-1674,-1210,-694,-171,222,313,0,-645,-1370,
    -1831,-1759,-1102,-73,947,1588,1665,1254,631,115,-88,29,323,609,774,836,
    891,1035,1280,1546,1718,1722,1576,1376,1238,1222,1312,1430,1501,1500,1460,1441,
    1488,1604,1755,1908,2055,2213,2396,2579,2694,2654,2408,1975,1443,932,534,279,
    142,75,52,71,134,207,213,59,-294,-793,-1284,-1590,-1604,-1367,-1056,-899,
    -1052,-1511,-2114,-2621,-2848,-2741,-2391,-1962,-1594,-1352,-1228,-1189,-1223,-1342,-1529,-1706,
    -1728,-1462,-883,-145,465,656,301,-465,-1288,-1762,-1638,-962,-34,753,1137,1114,
    910,817,1000,1396,1766,1858,1580,1061,569,335,413,650,800,698,374,31,
    -97,86,463,768,764,415,-75,-375,-236,334,1051,1501,1382,681,-310,-1158,
    -1522,-1333,-807,-295,-70,-184,-470,-682,-668,-465,-259,-248,-499,-896,-1212,-1261,
    -1016,-632,-354,-361,-664,-1100,-1430,-1477,-1214,-769,-338,-79,-47,-200,-442,-686,
    -877,-974,-933,-712,-303,226,731,1041,1046,776,405,168,237,622,1160,1604,
    1769,1633,1345,1132,1155,1407,1717,1857,1680,1209,631,185,35,189,514,829,
    1017,1080,1109,1199,1373,1559,1636,1521,1232,886,634,579,720,965,1192,1319,
    1335,1277,1171,993,670,136,-599,-1418,-2121,-2514,-2503,-2150,-1650,-1242,-1105,-1285,
    -1686,-2130,-2446,-2538,-2411,-2143,-1839,-1579,-1399,-1292,-1228,-1173,-1092,-953,-732,-415,
    -14,425,829,1115,1224,1150,947,714,562,566,733,992,1220,1295,1147,793,
    334,-96,-392,-529,-575,-649,-851,-1199,-1610,-1939,-2059,-1937,-1660,-1391,-1277,-1368,
    -1580,-1747,-1712,-1427,-981,-548,-289,-249,-328,-336,-104,410,1097,1747,2164,2271,
    2142,1947,1854,1928,2111,2266,2273,2105,1835,1593,1477,1501,1590,1635,1561,1367,
    1109,849,601,323,-49,-539,-1085,-1548,-1776,-1682,-1301,-779,-316,-71,-107,-375,
    -754,-1115,-1363,-1460,-1405,-1219,-929,-576,-214,87,279,354,356,365,446,607,
    785,882,827,632,401,277,361,642,995,1240,1241,989,607,283,164,270,
    479,605,506,171,-271,-628,-753,-627,-368,-150,-95,-198,-337,-357,-182,125,
    382,392,66,-504,-1080,-1391,-1271,-748,-30,605,951,960,742,480,307,235,
    164,-34,-411,-883,-1266,-1377,-1144,-669,-182,60,-83,-581,-1242,-1814,-2116,-2107,
    -1890,-1637,-1488,-1484,-1568,-1638,-1615,-1484,-1289,-1084,-892,-685,-417,-72,307,622,
    769,703,473,207,61,140,455,919,1397,1764,1957,1983,1898,1767,1635,1518,
    1415,1321,1243,1190,1170,1183,1216,1246,1247,1191,1057,835,545,242,5,-89,
    -18,164,334,344,108,-338,-834,-1152,-1109,-664,45,764,1232,1302,1002,492,
    -23,-408,-634,-757,-842,-898,-874,-718,-448,-184,-103,-329,-836,-1423,-1811,-1795,
    -1376,-786,-367,-379,-835,-1473,-1889,-1764,-1054,-29,867,1261,1051,467,-70,-191,
    211,930,1566,1766,1423,734,84,-178,77,702,1373,1778,1780,1461,1041,736,
    634,679,735,696,552,375,252,207,182,81,-153,-485,-799,-974,-965,-842,
    -747,-806,-1047,-1377,-1638,-1706,-1564,-1310,-1083,-973,-960,-934,-777,-456,-56,258,
    353,207,-62,-271,-277,-78,185,317,184,-192,-644,-950,-976,-750,-451,-301,
    -428,-785,-1172,-1354,-1194,-739,-190,209,306,124,-161,-317,-185,243,838,1406,
    1796,1964,1965,1899,1834,1772,1663,1457,1159,839,601,522,609,789,955,1022,
    969,847,738,701,729,755,681,441,34,-466,-946,-1295,-1447,-1402,-1210,-944,
    -676,-460,-326,-289,-345,-478,-653,-818,-917,-905,-765,-512,-192,129,386,523,
    504,327,25,-326,-628,-773,-691,-384,61,494,755,746,480,78,-275,-427,
    -323,-35,275,443,390,157,-113,-265,-210,21,304,492,498,348,152,42,
    86,261,468,608,643,624,644,772,983,1158,1145,856,334,-245,-656,-735,
    -472,-22,373,511,326,-81,-515,-787,-825,-696,-556,-550,-726,-1010,-1261,-1357,
    -1277,-1110,-1005,-1077,-1333,-1656,-1869,-1820,-1469,-913,-339,67,206,106,-98,-242,
    -210,10,335,633,794,790,676,558,535,644,842,1039,1143,1110,967,787,
    647,583,572,559,497,388,283,254,329,459,527,401,20,-557,-1156,-1567,
    -1645,-1391,-958,-568,-397,-483,-711,-888,-865,-632,-327,-157,-264,-629,-1055,-1264,
    -1035,-332,676,1689,2413,2694,2567,2212,1852,1641,1617,1717,1841,1914,1914,1852,
    1742,1580,1353,1072,790,589,541,652,844,973,906,582,58,-520,-986,-1231,
    -1255,-1154,-1069,-1108,-1301,-1591,-1871,-2040,-2049,-1917,-1717,-1547,-1483,-1556,-1734,-1932,
    -2036,-1949,-1636,-1151,-622,-214,-46,-142,-407,-668,-761,-608,-256,151,455,564,
    503,383,336,430,637,857,985,973,858,722,637,611,595,522,369,180,
    44,29,134,278,350,285,117,-39,-56,114,401,648,704,521,193,-104,
    -221,-128,54,141,2,-339,-707,-868,-682,-197,366,735,744,430,13,-238,
    -172,161,541,719,570,172,-250,-466,-386,-112,126,131,-137,-530,-796,-747,
    -376,130,502,548,274,-122,-372,-297,76,542,831,779,417,-44,-344,-318,
    10,459,794,867,684,382,128,22,43,89,56,-77,-245,-329,-250,-22,
    247,420,409,222,-44,-272,-387,-398,-370,-373,-423,-468,-428,-256,13,267,
    372,247,-78,-471,-757,-810,-614,-270,51,204,126,-129,-438,-663,-720,-604,
    -371,-93,184,458,744,1050,1344,1555,1611,1477,1185,832,541,408,461,651,
    882,1060,1136,1118,1047,960,857,693,410,-24,-583,-1179,-1701,-2062,-2242,-2294,
    -2313,-2388,-2555,-2784,-3002,-3130,-3126,-2995,-2778,-2524,-2263,-1995,-1702,-1366,-984,-575,
    -168,204,516,746,882,929,920,919,1009,1256,1674,2195,2687,3000,3034,2790,
    2379,1966,1700,1638,1728,1851,1886,1783,1582,1374,1237,1181,1144,1031,786,436,
    83,-152,-205,-110,12,27,-142,-465,-822,-1075,-1137,-1020,-813,-623,-511,-467,
    -436,-370,-275,-211,-247,-403,-616,-762,-723,-463,-56,334,549,509,255,-74,
    -335,-449,-445,-420,-467,-601,-749,-796,-669,-406,-151,-88,-327,-835,-1428,-1853,
    -1911,-1557,-919,-235,258,440,338,93,-124,-203,-129,37,216,361,470,567,
    658,709,662,487,220,-25,-103,82,517,1049,1450,1510,1140,423,-417,-1112,
    -1463,-1419,-1087,-668,-359,-272,-395,-625,-824,-893,-805,-605,-375,-190,-85,-49,
    -31,27,174,422,739,1059,1297,1381,1287,1055,786,600,584,742,987,1174,
    1172,935,532,117,-147,-177,-17,182,252,93,-256,-643,-879,-846,-565,-185,
    96,145,-48,-363,-629,-723,-633,-452,-306,-272,-323,-355,-252,23,400,733,
    885,813,599,402,370,553,872,1166,1282,1158,856,522,299,255,350,475,
    513,407,180,-91,-324,-471,-532,-538,-516,-484,-449,-433,-481,-645,-949,-1360,
    -1783,-2092,-2192,-2067,-1790,-1489,-1281,-1210,-1238,-1270,-1222,-1073,-876,-722,-678,-738,
    -816,-790,-571,-155,366,847,1157,1245,1155,1003,914,961,1135,1353,1505,1505,
    1333,1035,702,428,272,243,300,382,432,425,369,294,238,222,250,309,
    381,455,529,599,655,677,645,559,453,386,422,589,856,1130,1295,1263,
    1024,657,295,63,15,110,237,279,172,-59,-325,-524,-608,-603,-599,-690,
    -917,-1242,-1564,-1767,-1777,-1591,-1272,-915,-610,-414,-345,-396,-540,-736,-928,-1049,
    -1036,-855,-524,-105,304,620,792,814,717,538,304,38,-228,-442,-540,-474,
    -255,37,278,354,229,-37,-314,-475,-473,-378,-333,-465,-794,-1200,-1466,-1396,
    -925,-172,605,1134,1258,1013,598,269,207,434,820,1174,1346,1311,1162,1038,
    1041,1174,1344,1426,1331,1056,677,299,4,-181,-291,-376,-470,-576,-669,-724,
    -731,-700,-652,-598,-536,-457,-359,-255,-174,-143,-168,-234,-303,-339,-316,-229,
    -87,96,310,536,749,910,981,944,818,662,552,547,657,832,978,1004,
    865,580,228,-92,-303,-381,-362,-324,-350,-499,-787,-1178,-1598,-1951,-2143,-2108,
    -1836,-1377,-845,-380,-106,-84,-291,-625,-948,-1143,-1159,-1020,-804,-593,-431,-304,
    -157,62,368,712,1002,1146,1102,901,646,467,465,672,1030,1417,1698,1774,
    1626,1313,945,636,460,426,485,561,590,542,436,318,240,230,289,391,
    496,568,580,513,362,131,-152,-445,-691,-839,-873,-822,-756,-755,-876,-1114,
    -1408,-1663,-1795,-1776,-1636,-1449,-1288,-1188,-1137,-1092,-1014,-898,-773,-677,-622,-578,
    -486,-296,0,347,654,843,893,856,825,879,1033,1222,1336,1287,1064,742,
    453,310,352,517,685,742,641,429,211,98,139,304,505,651,696,660,
    606,596,647,719,738,644,423,126,-155,-336,-377,-300,-178,-91,-85,-156,
    -248,-299,-269,-174,-78,-64,-184,-431,-730,-967,-1049,-946,-714,-469,-330,-355,
    -506,-668,-702,-525,-158,279,628,773,701,510,348,329,466,659,756,641,
    310,-118,-461,-570,-410,-77,247,401,316,45,-282,-540,-680,-746,-829,-997,
    -1239,-1466,-1564,-1470,-1221,-938,-759,-756,-887,-1014,-976,-682,-168,418,889,1109,
    1060,837,597,470,507,669,871,1040,1157,1255,1381,1550,1717,1790,1678,1342,
    825,242,-263,-581,-673,-587,-429,-317,-336,-510,-798,-1117,-1371,-1487,-1434,-1232,
    -939,-632,-376,-206,-113,-56,21,164,385,664,957,1219,1429,1590,1727,1858,
    1983,2070,2071,1941,1666,1278,847,457,173,15,-48,-85,-163,-325,-569,-853,
    -1122,-1336,-1488,-1603,-1717,-1848,-1975,-2044,-1997,-1801,-1480,-1111,-793,-605,-568,-639,
    -731,-759,-677,-492,-250,-5,215,413,604,786,928,975,882,646,326,20,
    -181,-239,-184,-102,-76,-142,-265,-367,-379,-290,-158,-78,-120,-274,-451,-522,
    -397,-81,321,656,808,763,621,537,640,953,1382,1771,1982,1974,1817,1645,
    1576,1645,1786,1878,1816,1574,1209,825,505,265,53,-207,-557,-964,-1339,-1579,
    -1640,-1559,-1443,-1411,-1531,-1782,-2072,-2292,-2371,-2312,-2174,-2023,-1883,-1718,-1456,-1046,
    -506,61,512,727,679,460,239,187,394,816,1301,1654,1730,1504,1077,627,
    321,245,367,570,712,702,530,263,-8,-223,-378,-520,-695,-908,-1099,-1168,
    -1028,-666,-162,330,658,735,586,333,136,111,283,578,873,1064,1112,1056,
    976,938,958,991,970,851,644,409,225,143,160,220,252,202,62,-132,
    -329,-489,-601,-683,-758,-844,-941,-1041,-1139,-1238,-1345,-1454,-1542,-1572,-1510,-1344,
    -1097,-813,-543,-317,-141,-4,96,152,139,47,-102,-249,-320,-265,-96,114,
    264,280,157,-22,-138,-87,150,504,844,1050,1071,948,779,659,631,665,
    696,673,600,535,553,686,898,1096,1182,1112,927,732,638,695,863,1033,
    1089,970,705,387,120,-38,-110,-172,-304,-537,-835,-1112,-1284,-1312,-1224,-1092,
    -997,-984,-1047,-1141,-1212,-1220,-1157,-1039,-892,-740,-605,-505,-456,-460,-499,-529,
    -490,-333,-48,321,689,963,1081,1044,905,749,642,607,616,612,542,386,
    162,-87,-318,-501,-630,-711,-755,-767,-754,-723,-686,-654,-627,-594,-536,-441,
    -320,-207,-144,-154,-224,-298,-303,-182,66,391,701,913,990,961,903,895,
    977,1122,1253,1277,1138,844,468,117,-111,-172,-82,91,263,364,369,299,
    209,159,188,293,434,544,562,458,255,20,-157,-208,-114,82,293,423,
    416,279,80,-89,-160,-120,-16,68,65,-48,-238,-433,-563,-602,-574,-538,
    -554,-649,-802,-964,-1087,-1152,-1183,-1224,-1310,-1439,-1562,-1606,-1510,-1262,-911,-555,
    -295,-196,-252,-395,-520,-534,-387,-95,278,655,972,1205,1364,1473,1552,1598,
    1593,1521,1391,1241,1126,1092,1144,1235,1284,1212,986,641,278,15,-62,53,
    283,498,569,428,93,-340,-753,-1048,-1190,-1206,-1162,-1123,-1123,-1158,-1198,-1214,
    -1192,-1139,-1072,-1003,-934,-856,-762,-650,-521,-377,-211,-14,212,447,642,746,
    730,611,461,377,439,662,984,1286,1449,1411,1198,911,674,570,602,698,
    752,686,488,213,-53,-245,-341,-372,-387,-417,-454,-465,-420,-326,-229,-198,
    -275,-452,-666,-824,-860,-763,-582,-401,-287,-263,-299,-340,-339,-283,-193,-98,
    -14,67,163,276,371,390,281,37,-281,-565,-709,-661,-461,-219,-69,-97,
    -305,-606,-876,-1010,-970,-790,-546,-313,-127,16,144,280,423,558,673,774,
    887,1039,1236,1451,1633,1736,1745,1685,1607,1558,1552,1559,1529,1418,1219,960,
    691,450,241,40,-187,-453,-732,-973,-1125,-1169,-1134,-1081,-1077,-1158,-1317,-1510,
    -1684,-1802,-1856,-1859,-1826,-1762,-1654,-1485,-1248,-957,-641,-331,-44,216,462,702,
    935,1149,1332,1480,1598,1694,1764,1786,1726,1557,1282,944,613,360,223,190,
    201,179,64,-160,-463,-782,-1055,-1244,-1345,-1383,-1396,-1419,-1468,-1541,-1621,-1678,
    -1676,-1582,-1382,-1087,-737,-397,-132,12,39,-10,-68,-68,22,197,416,632,
    813,951,1059,1148,1216,1240,1193,1063,866,649,474,391,418,535,692,832,
    905,885,773,593,386,203,91,84,186,357,525,605,535,309,-5,-292,
    -431,-351,-73,295,604,722,599,289,-76,-355,-457,-388,-240,-139,-179,-369,
    -628,-828,-859,-684,-364,-26,193,215,52,-204,-426,-509,-419,-199,55,249,
    327,298,229,200,274,463,724,977,1139,1159,1034,808,558,356,245,222,
    241,240,165,3,-215,-433,-600,-696,-749,-816,-944,-1141,-1358,-1512,-1528,-1390,
    -1158,-944,-856,-942,-1159,-1391,-1515,-1467,-1281,-1067,-953,-1003,-1180,-1360,-1400,-1222,
    -854,-423,-81,74,49,-60,-126,-71,92,276,376,339,205,78,65,212,
    472,738,899,908,805,684,639,709,858,1013,1105,1116,1081,1053,1065,1107,
    1134,1103,1014,910,857,892,996,1095,1108,994,785,574,460,492,639,807,
    896,858,725,581,515,557,668,757,747,617,417,241,171,228,369,511,
    579,545,434,303,200,144,123,113,97,75,58,46,22,-40,-160,-332,
    -519,-677,-777,-820,-838,-866,-921,-991,-1045,-1063,-1057,-1065,-1133,-1273,-1449,-1586,
    -1611,-1500,-1296,-1098,-1007,-1076,-1277,-1522,-1704,-1756,-1681,-1537,-1403,-1329,-1312,-1310,
    -1272,-1178,-1048,-924,-848,-827,-837,-839,-803,-727,-631,-535,-444,-339,-195,0,
    228,450,625,739,808,874,971,1103,1242,1340,1362,1314,1235,1182,1195,1273,
    1379,1461,1482,1437,1349,1249,1154,1058,945,811,677,585,580,677,848,1033,
    1165,1203,1155,1068,1000,992,1047,1133,1209,1246,1245,1234,1243,1291,1364,1430,
    1446,1383,1234,1017,767,521,308,141,19,-75,-165,-274,-412,-578,-758,-933,
    -1089,-1225,-1356,-1498,-1655,-1814,-1944,-2009,-1989,-1893,-1756,-1622,-1528,-1481,-1464,-1441,
    -1384,-1279,-1137,-975,-811,-655,-507,-373,-265,-204,-205,-263,-351,-431,-467,-449,
    -398,-357,-365,-438,-560,-692,-793,-840,-835,-799,-751,-697,-625,-524,-389,-242,
    -115,-38,-18,-26,-12,78,273,559,885,1183,1391,1476,1445,1336,1204,1103,
    1071,1120,1232,1366,1468,1492,1411,1230,985,730,510,350,240,150,46,-89,
    -247,-396,-500,-535,-502,-425,-336,-258,-203,-165,-129,-83,-20,59,151,249,
    345,430,493,532,554,574,615,688,780,858,872,784,584,308,18,-216,
    -353,-396,-390,-399,-475,-630,-838,-1047,-1205,-1285,-1291,-1248,-1184,-1114,-1035,-932,
    -791,-611,-410,-215,-55,51,107,128,143,179,252,362,492,615,702,737,
    724,683,645,634,655,690,709,683,602,480,347,234,153,97,42,-32,
    -128,-219,-269,-248,-155,-19,106,174,164,91,-2,-66,-71,-16,69,144,
    175,153,92,23,-21,-22,20,90,155,184,151,45,-123,-327,-529,-692,
    -797,-843,-853,-856,-878,-927,-995,-1059,-1096,-1090,-1035,-935,-794,-618,-418,-213,
    -33,91,142,124,73,43,80,198,371,539,640,639,544,407,290,234,
    235,248,215,96,-101,-328,-518,-624,-646,-632,-648,-741,-910,-1098,-1221,-1211,
    -1049,-777,-482,-250,-130,-109,-128,-108,3,213,482,747,959,1100,1195,1286,
    1411,1578,1766,1933,2044,2084,2067,2023,1981,1954,1936,1907,1848,1748,1604,1423,
    1210,972,721,482,284,155,103,99,88,4,-193,-494,-837,-1126,-1283,-1280,
    -1160,-1017,-948,-1006,-1173,-1370,-1498,-1490,-1348,-1136,-949,-859,-884,-982,-1075,-1093,
    -1006,-833,-623,-421,-252,-112,14,130,218,244,182,37,-150,-318,-413,-415,
    -347,-260,-204,-198,-221,-232,-194,-101,9,82,70,-30,-179,-300,-323,-218,
    -10,230,417,491,438,293,116,-38,-142,-199,-234,-267,-303,-331,-331,-302,
    -262,-247,-292,-413,-592,-788,-951,-1051,-1087,-1083,-1068,-1059,-1048,-1007,-914,-762,
    -578,-404,-274,-194,-136,-49,107,345,631,909,1126,1265,1349,1428,1549,1724,
    1924,2092,2174,2153,2051,1924,1828,1791,1801,1820,1803,1728,1600,1445,1291,1151,
    1017,869,693,492,286,104,-33,-121,-170,-200,-227,-259,-296,-335,-376,-420,
    -473,-534,-600,-661,-709,-738,-742,-722,-680,-625,-568,-529,-522,-550,-597,-634,
    -629,-571,-481,-407,-410,-526,-747,-1017,-1256,-1396,-1419,-1358,-1282,-1255,-1299,-1387,
    -1458,-1454,-1353,-1181,-988,-820,-693,-585,-463,-309,-139,1,73,68,22,7,
    86,274,531,774,920,931,832,693,593,576,634,714,754,713,591,416,
    231,64,-73,-183,-270,-326,-344,-322,-278,-241,-239,-283,-353,-411,-416,-352,
    -233,-96,24,113,185,268,384,534,698,844,952,1026,1084,1146,1210,1247,
    1222,1113,932,729,568,496,513,578,622,585,448,238,11,-172,-277,-302,
    -270,-209,-140,-68,4,72,122,136,108,48,-16,-56,-53,-14,37,71,
    70,36,-7,-37,-38,-17,4,4,-30,-94,-169,-232,-273,-293,-305,-326,
    -363,-415,-474,-525,-562,-581,-585,-581,-577,-577,-580,-579,-561,-511,-414,-270,
    -93,85,229,309,313,252,156,58,-19,-72,-109,-142,-179,-216,-241,-249,
    -243,-243,-271,-339,-444,-562,-661,-716,-722,-693,-652,-620,-601,-586,-558,-505,
    -429,-347,-276,-221,-169,-94,29,214,444,682,885,1022,1089,1106,1110,1130,
    1177,1240,1292,1312,1294,1249,1202,1170,1152,1124,1054,915,704,444,180,-42,
    -200,-295,-355,-418,-510,-638,-785,-925,-1036,-1111,-1161,-1204,-1253,-1306,-1346,-1350,
    -1300,-1197,-1056,-905,-768,-660,-580,-511,-435,-334,-199,-33,148,329,490,613,
    691,725,729,723,730,766,835,930,1031,1117,1171,1183,1154,1092,1009,918,
    832,761,711,680,657,623,556,441,274,71,-139,-326,-465,-549,-587,-600,
    -612,-637,-676,-722,-756,-766,-744,-693,-622,-546,-481,-434,-409,-400,-394,-380,
    -347,-292,-222,-143,-67,1,61,111,150,175,180,164,130,89,51,20,
    -6,-44,-104,-188,-282,-361,-398,-383,-326,-256,-204,-190,-207,-229,-223,-169,
    -69,48,148,207,220,209,203,224,279,357,441,518,588,653,713,754,
    753,690,560,386,210,80,23,34,77,102,68,-37,-200,-385,-557,-695,
    -797,-874,-938,-993,-1036,-1057,-1056,-1037,-1013,-994,-980,-960,-916,-834,-708,-550,
    -379,-216,-75,42,147,250,360,475,588,685,755,793,806,806,811,834,
    880,942,1005,1052,1071,1061,1030,994,965,945,927,898,847,773,689,613,
    565,552,567,590,595,561,478,350,196,42,-83,-158,-177,-147,-96,-60,
    -71,-144,-269,-411,-527,-582,-566,-500,-426,-383,-393,-450,-525,-588,-622,-634,
    -647,-684,-748,-821,-871,-872,-824,-755,-705,-710,-774,-864,-929,-920,-823,-663,
    -495,-383,-363,-434,-554,-664,-714,-682,-579,-445,-324,-246,-218,-226,-243,-242,
    -209,-142,-54,41,133,218,303,393,491,589,675,732,754,749,737,744,
    788,870,972,1063,1114,1112,1067,1000,939,898,874,852,818,767,713,677,
    673,701,737,750,713,623,497,371,274,218,187,153,88,-16,-148,-273,
    -361,-400,-405,-413,-464,-583,-766,-981,-1180,-1322,-1387,-1384,-1344,-1304,-1292,-1311,
    -1345,-1362,-1335,-1251,-1119,-960,-801,-659,-536,-417,-284,-123,66,274,482,674,
    840,981,1102,1209,1304,1386,1454,1509,1554,1589,1607,1595,1536,1419,1241,1017,
    765,506,253,9,-224,-448,-650,-819,-948,-1040,-1114,-1194,-1298,-1422,-1543,-1621,
    -1627,-1547,-1398,-1214,-1033,-876,-740,-604,-444,-246,-15,225,449,631,764,852,
    907,944,977,1013,1053,1087,1100,1072,987,845,664,479,326,222,154,86,
    -30,-222,-477,-743,-954,-1055,-1040,-947,-843,-787,-795,-834,-840,-754,-555,-274,
    25,276,443,536,601,689,832,1023,1227,1401,1510,1546,1518,1445,1341,1215,
    1068,903,728,552,379,208,35,-144,-328,-505,-668,-815,-953,-1096,-1248,-1398,
    -1516,-1571,-1545,-1447,-1311,-1178,-1080,-1018,-962,-874,-725,-515,-274,-44,138,265,
    350,420,497,583,665,723,745,728,681,614,527,415,272,100,-88,-277,
    -453,-614,-766,-916,-1064,-1196,-1290,-1330,-1315,-1257,-1173,-1074,-955,-799,-597,-357,
    -106,119,301,447,595,789,1053,1369,1678,1913,2030,2033,1972,1916,1915,1969,
    2036,2054,1981,1815,1596,1380,1202,1061,926,760,546,305,78,-96,-210,-291,
    -385,-528,-721,-929,-1097,-1181,-1170,-1089,-981,-885,-815,-761,-708,-646,-584,-539,
    -522,-524,-520,-482,-395,-273,-151,-68,-43,-73,-130,-187,-231,-272,-331,-426,
    -553,-688,-798,-860,-876,-868,-865,-887,-934,-984,-1015,-1012,-980,-936,-901,-881,
    -869,-847,-799,-719,-613,-493,-370,-249,-129,-13,91,175,232,265,290,330,
    401,505,628,746,839,899,930,946,957,969,982,997,1018,1054,1111,1183,
    1248,1282,1265,1200,1108,1028,989,995,1027,1045,1013,916,767,600,449,336,
    261,209,162,107,39,-42,-142,-268,-423,-600,-774,-908,-973,-960,-885,-789,
    -709,-666,-650,-632,-582,-490,-374,-272,-218,-222,-264,-304,-301,-240,-135,-23,
    56,84,65,23,-13,-31,-26,-11,2,11,16,16,6,-24,-86,-175,
    -273,-347,-372,-338,-264,-182,-127,-112,-122,-125,-91,-7,106,212,270,263,
    205,130,77,66,89,121,133,108,55,-7,-62,-106,-158,-241,-371,-540,
    -718,-865,-951,-971,-949,-922,-921,-954,-1002,-1030,-1009,-928,-800,-656,-520,-400,
    -280,-137,51,284,535,765,938,1039,1081,1096,1119,1172,1254,1342,1411,1442,
    1431,1389,1329,1259,1176,1072,940,783,617,459,322,206,102,-3,-117,-229,
    -321,-374,-382,-354,-314,-287,-283,-296,-305,-287,-232,-149,-60,9,44,49,
    41,40,55,80,96,84,32,-55,-166,-287,-413,-544,-685,-836,-988,-1123,
    -1225,-1281,-1297,-1284,-1261,-1236,-1212,-1179,-1126,-1046,-935,-794,-625,-428,-203,45,
    306,560,791,991,1164,1331,1511,1715,1936,2146,2313,2405,2414,2346,2227,2083,
    1931,1774,1603,1406,1174,912,630,344,66,-198,-449,-689,-921,-1144,-1351,-1536,
    -1689,-1807,-1892,-1947,-1983,-2005,-2017,-2017,-1995,-1941,-1848,-1717,-1558,-1387,-1219,-1066,
    -930,-808,-693,-580,-469,-363,-265,-178,-102,-41,1,23,20,0,-25,-41,
    -35,-4,36,71,86,84,83,113,195,333,504,673,807,896,955,1021,
    1127,1285,1481,1673,1819,1893,1897,1857,1807,1771,1750,1729,1684,1598,1470,1313,
    1141,968,794,614,423,220,12,-191,-383,-561,-723,-869,-993,-1089,-1154,-1191,
    -1210,-1224,-1238,-1245,-1230,-1176,-1071,-923,-749,-576,-419,-286,-170,-57,59,180,
    296,398,483,551,605,644,663,651,602,518,413,302,199,103,6,-102,
    -228,-361,-483,-578,-640,-682,-725,-788,-877,-977,-1062,-1111,-1114,-1080,-1029,-979,
    -936,-891,-831,-749,-647,-542,-450,-382,-335,-301,-270,-241,-223,-222,-241,-268,
    -281,-262,-206,-127,-47,9,33,33,30,43,80,133,190,240,285,337,
    412,515,638,764,876,969,1051,1136,1233,1339,1434,1498,1515,1489,1437,1381,
    1333,1290,1237,1156,1040,898,749,611,492,385,274,146,-2,-162,-316,-450,
    -556,-635,-692,-730,-751,-755,-748,-737,-730,-732,-735,-723,-682,-605,-502,-394,
    -300,-232,-182,-129,-53,51,169,272,334,341,303,245,190,152,123,87,
    31,-44,-125,-189,-222,-226,-222,-234,-278,-352,-438,-511,-558,-575,-577,-575,
    -574,-569,-545,-493,-414,-326,-250,-206,-194,-204,-216,-217,-205,-189,-183,-198,
    -230,-266,-292,-296,-283,-265,-257,-274,-315,-376,-440,-495,-528,-534,-511,-461,
    -393,-315,-238,-170,-114,-65,-9,66,172,307,460,613,750,860,942,1005,
    1059,1116,1180,1247,1312,1364,1396,1402,1383,1342,1284,1218,1146,1072,992,902,
    796,672,533,387,243,111,-4,-103,-188,-263,-330,-391,-447,-499,-549,-599,
    -647,-691,-724,-737,-727,-693,-642,-586,-534,-499,-482,-481,-487,-491,-486,-469,
    -445,-423,-410,-409,-414,-415,-400,-366,-319,-278,-262,-282,-334,-398,-445,-453,
    -417,-352,-288,-253,-259,-294,-328,-329,-277,-176,-52,63,143,183,196,207,
    237,292,361,425,465,472,453,422,397,388,398,420,444,458,453,421,
    363,281,185,87,0,-67,-116,-154,-194,-244,-308,-377,-441,-490,-518,-526,
    -520,-504,-479,-444,-395,-332,-260,-185,-112,-42,29,109,199,298,395,484,
    558,620,676,731,785,833,869,886,889,885,884,892,905,910,892,842,
    757,649,530,415,310,214,123,32,-60,-154,-246,-333,-416,-494,-568,-634,
    -690,-731,-760,-777,-787,-795,-801,-803,-798,-785,-762,-730,-691,-646,-595,-540,
    -484,-431,-386,-350,-322,-295,-266,-234,-200,-170,-150,-138,-131,-122,-107,-86,
    -67,-59,-69,-95,-128,-156,-168,-161,-138,-111,-86,-69,-56,-40,-14,24,
    76,134,195,255,312,368,424,480,534,585,633,679,726,772,818,857,
    882,888,870,830,774,711,652,603,565,530,486,426,346,255,168,99,
    57,34,13,-22,-85,-168,-251,-309,-325,-303,-261,-229,-226,-257,-305,-345,
    -354,-329,-283,-241,-224,-236,-265,-290,-296,-283,-265,-265,-297,-358,-432,-496,
    -533,-544,-543,-551,-579,-624,-672,-703,-705,-678,-634,-591,-558,-534,-513,-482,
    -438,-382,-318,-249,-173,-87,12,124,234,329,397,438,460,480,511,556,
    609,656,684,686,665,629,586,539,489,434,376,318,267,230,207,195,
    187,177,164,149,137,130,130,136,151,174,209,256,313,373,429,473,
    502,518,526,529,527,517,494,456,406,349,290,232,172,102,15,-92,
    -221,-364,-512,-657,-791,-912,-1018,-1107,-1182,-1242,-1288,-1321,-1338,-1337,-1314,-1264,
    -1188,-1090,-975,-851,-721,-585,-441,-288,-128,36,198,354,501,638,763,877,
    973,1047,1098,1126,1138,1139,1129,1103,1055,978,874,753,630,520,428,347,
    263,164,44,-86,-213,-316,-386,-424,-443,-456,-469,-483,-487,-473,-439,-389,
    -334,-282,-234,-185,-129,-63,7,72,118,140,143,138,136,142,147,137,
    99,30,-61,-159,-246,-314,-365,-412,-467,-535,-609,-676,-721,-739,-731,-709,
    -682,-657,-629,-589,-528,-442,-334,-212,-86,37,161,287,419,558,700,835,
    956,1055,1131,1182,1212,1225,1223,1209,1187,1158,1120,1071,1008,929,834,723,
    603,476,348,220,95,-27,-146,-259,-364,-457,-540,-612,-674,-724,-763,-789,
    -803,-809,-809,-805,-800,-790,-775,-751,-719,-683,-646,-612,-580,-549,-517,-482,
    -444,-408,-375,-346,-319,-289,-253,-212,-169,-127,-90,-58,-26,10,55,106,
    158,207,249,286,324,367,416,465,506,534,547,552,558,574,602,636,
    664,671,653,611,553,493,438,388,340,286,220,142,56,-29,-112,-186,
    -253,-313,-369,-419,-463,-500,-530,-551,-565,-570,-565,-549,-523,-487,-444,-396,
    -345,-291,-235,-175,-113,-51,9,69,128,184,235,279,314,336,349,356,
    362,370,377,380,370,345,306,260,216,179,147,115,74,21,-40,-100,
    -148,-173,-179,-172,-167,-175,-198,-230,-260,-279,-281,-267,-245,-223,-203,-187,
    -169,-147,-120,-89,-59,-33,-11,8,30,58,90,125,158,186,208,223,
    235,245,256,270,286,305,325,341,351,352,344,330,314,301,295,294,
    294,291,279,258,231,202,174,151,131,110,87,59,26,-12,-54,-98,
    -142,-185,-226,-264,-297,-328,-357,-388,-421,-455,-488,-516,-537,-551,-559,-564,
    -568,-572,-575,-574,-568,-558,-546,-536,-527,-519,-510,-496,-476,-448,-415,-381,
    -347,-316,-285,-254,-218,-178,-134,-87,-40,5,48,89,128,167,206,243,
    280,315,349,381,414,445,474,501,523,541,557,573,590,611,634,656,
    673,684,686,683,678,676,677,681,686,687,683,674,663,652,642,632,
    618,599,572,538,500,459,419,377,332,282,225,162,97,31,-33,-100,
    -171,-248,-331,-417,-500,-576,-642,-701,-754,-807,-861,-915,-964,-1004,-1030,-1042,
    -1042,-1035,-1023,-1007,-988,-961,-924,-878,-823,-763,-700,-637,-574,-511,-447,-381,
    -313,-245,-177,-113,-51,4,54,98,135,166,193,215,236,254,270,280,
    285,285,281,276,271,268,266,263,259,254,248,244,243,245,250,255,
    261,266,272,281,291,303,314,322,327,328,326,324,321,318,313,304,
    292,278,261,243,225,206,185,161,136,110,87,67,51,38,28,21,
    17,17,21,30,41,55,69,83,97,113,129,147,164,180,193,203,
    211,216,220,220,214,203,186,164,140,113,85,54,21,-14,-53,-93,
    -133,-171,-205,-236,-264,-290,-313,-333,-349,-361,-369,-372,-373,-370,-365,-358,
    -347,-334,-319,-304,-290,-278,-269,-262,-257,-254,-253,-253,-256,-263,-272,-284,
    -297,-310,-323,-333,-342,-348,-352,-353,-351,-345,-334,-316,-290,-258,-219,-176,
    -127,-74,-16,44,109,176,243,310,374,435,491,541,585,620,647,664,
    671,667,652,627,591,545,489,424,352,273,190,104,16,-70,-155,-236,
    -312,-380,-440,-489,-526,-552,-564,-562,-546,-517,-474,-418,-350,-271,-183,-87,
    14,121,229,338,444,546,642,730,807,873,926,964,987,994,985,959,
    918,861,790,705,608,501,385,263,136,7,-121,-248,-371,-487,-596,-694,
    -781,-854,-914,-959,-988,-1002,-1000,-983,-950,-904,-845,-774,-693,-604,-507,-406,
    -301,-196,-90,11,109,202,287,363,429,485,529,561,580,587,582,565,
    536,497,448,390,324,252,175,94,11,-73,-157,-239,-318,-393,-463,-527,
    -584,-632,-672,-703,-725,-737,-739,-732,-714,-688,-653,-609,-557,-499,-433,-363,
    -287,-207,-125,-41,44,129,213,295,374,449,520,585,643,695,739,775,
    802,820,830,830,822,804,778,744,702,653,598,537,472,403,332,259,
    186,115,45,-21,-84,-142,-194,-239,-277,-307,-329,-342,-347,-344,-333,-314,
    -288,-256,-219,-177,-132,-85,-37,10,57,100,141,176,206,229,245,253,
    253,244,228,203,171,132,86,34,-21,-80,-142,-205,-268,-329,-387,-442,
    -492,-536,-573,-602,-624,-636,-640,-635,-622,-600,-570,-533,-489,-440,-387,-330,
    -270,-209,-148,-88,-30,24,76,123,166,203,234,260,280,294,304,308,
    309,305,299,291,281,271,260,251,243,236,232,230,231,234,240,248,
    258,269,281,292,304,313,321,325,326,323,315,301,282,258,227,191,
    150,104,54,1,-54,-111,-169,-226,-280,-332,-379,-421,-457,-485,-505,-516,
    -519,-512,-496,-472,-438,-397,-349,-295,-236,-174,-109,-44,20,82,141,195,
    243,284,316,340,354,359,354,340,317,285,247,202,152,99,44,-11,
    -66,-117,-165,-207,-242,-269,-286,-294,-292,-280,-257,-224,-182,-132,-74,-10,
    58,130,202,275,344,410,470,521,564,596,617,626,621,603,572,528,
    471,403,325,237,143,42,-61,-167,-272,-375,-474,-566,-651,-726,-789,-841,
    -879,-904,-914,-910,-892,-861,-816,-760,-694,-619,-536,-447,-354,-259,-163,-69,
    22,109,191,266,332,391,440,480,510,531,543,546,542,532,515,494,
    469,441,413,383,355,328,303,281,262,246,234,226,221,218,218,220,
    223,226,228,229,228,224,217,206,190,170,144,115,80,41,0,-45,
    -93,-142,-191,-240,-288,-332,-373,-409,-440,-465,-483,-494,-498,-494,-483,-464,
    -439,-408,-372,-332,-288,-242,-195,-868,-80,187,-888,-1420,1097,5157,5546,154,
    -5695,-4965,1690,6027,2842,-3146,-3977,555,3121,-349,-5056,-4566,288,3554,2935,1664,
    1882,1174,-2236,-4844,-2338,3297,5537,2013,-2531,-3173,-1081,-407,-1570,-1295,1615,4329,
    4329,2611,1134,-258,-2182,-2945,-537,3280,4073,571,-3207,-3075,115,2291,1680,76,
    -775,-1262,-1884,-1665,-110,997,-209,-2548,-3007,-955,922,461,-1121,-1407,-397,-124,
    -1261,-2121,-1358,20,318,-264,-37,1586,3181,3168,1678,118,-549,-527,-479,-593,
    -408,610,2301,3562,3194,1250,-673,-939,341,1395,773,-1086,-2442,-2109,-481,1082,
    1496,657,-694,-1651,-1834,-1571,-1345,-1111,-397,840,1751,1346,-295,-1852,-1957,-539,
    1124,1649,831,-261,-415,561,1788,2338,2113,1646,1284,920,453,76,-91,-305,
    -742,-965,-340,976,1921,1647,444,-719,-1329,-1596,-1809,-1909,-1788,-1575,-1403,-1214,
    -1017,-1075,-1501,-1882,-1711,-1109,-675,-640,-640,-490,-625,-1320,-1879,-1290,326,1580,
    1388,218,-587,-407,222,588,636,726,1006,1317,1494,1477,1234,814,445,370,
    592,896,1078,1032,696,155,-230,-103,413,768,644,322,181,123,-123,-353,
    -79,574,749,-37,-1099,-1392,-849,-351,-399,-492,-47,646,878,582,340,425,
    443,101,-226,-47,473,739,563,322,320,450,591,909,1458,1824,1563,885,
    469,582,765,545,107,-15,255,433,118,-523,-1027,-1121,-854,-423,-80,-112,
    -640,-1411,-1952,-2015,-1778,-1584,-1584,-1720,-1918,-2149,-2298,-2165,-1669,-996,-467,-285,
    -433,-758,-1060,-1138,-869,-334,194,478,540,601,788,978,1002,920,978,1269,
    1566,1597,1388,1204,1161,1087,848,628,714,1054,1262,1092,720,445,267,-28,
    -441,-676,-540,-243,-137,-280,-424,-381,-223,-121,-156,-325,-594,-842,-869,-609,
    -276,-147,-229,-277,-162,-19,14,45,215,394,302,-41,-249,-48,331,420,
    101,-262,-290,4,304,377,243,67,-5,75,248,368,356,307,378,546,
    603,454,301,400,688,832,684,512,647,1007,1171,920,530,423,639,826,
    702,368,107,10,-61,-206,-334,-350,-343,-495,-817,-1111,-1207,-1159,-1143,-1223,
    -1300,-1286,-1228,-1232,-1316,-1402,-1415,-1344,-1211,-1041,-872,-745,-656,-548,-376,-167,
    28,209,401,572,642,589,503,490,568,681,789,875,901,838,748,748,
    856,917,766,439,144,18,6,-17,-80,-128,-151,-194,-265,-320,-351,-410,
    -510,-566,-506,-389,-343,-397,-448,-414,-325,-249,-183,-89,0,23,0,28,
    137,232,233,210,285,446,543,491,385,371,459,543,561,557,584,618,
    613,587,594,633,651,626,600,607,623,604,557,521,509,491,440,360,
    263,146,25,-59,-84,-95,-165,-316,-500,-656,-778,-882,-970,-1030,-1081,-1151,
    -1229,-1266,-1248,-1231,-1272,-1344,-1358,-1270,-1134,-1021,-929,-810,-657,-517,-413,-299,
    -128,82,262,382,480,603,748,876,976,1062,1143,1197,1210,1192,1163,1129,
    1088,1037,975,894,788,673,569,474,364,235,114,30,-36,-128,-257,-378,
    -438,-433,-400,-378,-374,-376,-364,-327,-266,-203,-156,-123,-76,-3,72,123,
    154,192,248,291,294,266,241,229,213,173,110,37,-41,-132,-232,-331,
    -426,-513,-585,-633,-664,-706,-773,-848,-894,-896,-883,-885,-900,-895,-839,-746,
    -651,-578,-522,-460,-382,-296,-204,-104,1,97,167,215,269,343,421,475,
    500,519,547,576,585,574,563,569,589,609,618,606,574,535,516,531,
    562,577,566,548,542,544,543,541,550,564,560,529,489,463,452,433,
    392,339,286,234,174,106,36,-31,-101,-174,-241,-297,-347,-398,-452,-501,
    -537,-559,-568,-570,-569,-561,-540,-499,-445,-392,-347,-305,-258,-202,-141,-79,
    -18,34,72,93,106,120,133,134,117,80,33,-19,-77,-139,-208,-281,
    -357,-431,-500,-566,-628,-683,-725,-756,-783,-804,-810,-789,-744,-686,-624,-554,
    -469,-368,-259,-146,-29,94,219,340,451,553,648,734,811,877,931,967,
    983,976,951,910,856,786,705,616,522,420,307,189,76,-24,-119,-217,
    -315,-402,-470,-518,-554,-579,-591,-585,-559,-519,-470,-414,-351,-278,-195,-106,
    -17,64,143,222,299,368,421,462,497,526,541,538,521,498,469,430,
    381,325,269,213,153,90,28,-28,-79,-119,-150,-172,-188,-197,-195,-182,
    -159,-132,-100,-63,-20,25,72,117,160,199,233,260,280,291,291,283,
    266,240,201,149,89,25,-41,-111,-187,-262,-336,-409,-481,-550,-607,-650,
    -682,-705,-719,-721,-709,-685,-649,-602,-545,-481,-410,-330,-242,-152,-67,13,
    92,170,242,303,349,387,418,438,443,433,411,381,341,290,227,158,
    86,13,-59,-132,-205,-274,-338,-392,-436,-470,-496,-512,-514,-502,-479,-447,
    -406,-353,-288,-215,-139,-63,14,93,175,256,333,403,465,518,564,601,
    630,647,654,650,637,617,589,555,515,471,423,374,324,274,227,182,
    141,104,73,47,27,13,5,2,4,11,21,34,50,66,83,99,
    113,125,134,139,140,136,128,114,96,73,46,16,-17,-53,-90,-128,
    -166,-203,-237,-270,-298,-323,-344,-359,-369,-375,-375,-370,-360,-347,-330,-310,
    -288,-265,-242,-219,-197,-177,-161,-148,-139,-135,-135,-141,-151,-166,-186,-209,
    -235,-264,-295,-326,-357,-387,-414,-437,-456,-469,-476,-476,-467,-451,-426,-393,
    -351,-301,-242,-177,-105,-28,53,138,225,313,400,486,568,645,717,782,
    839,887,926,954,973,980,977,963,939,905,861,809,750,683,610,532,
    450,365,279,191,104,18,-66,-148,-226,-301,-371,-437,-497,-551,-600,-643,
    -681,-712,-737,-756,-769,-776,-777,-773,-762,-746,-725,-697,-664,-626,-582,-533,
    -479,-421,-357,-290,-218,-143,-66,13,95,177,259,340,419,496,568,636,
    698,753,800,838,868,887,896,894,881,857,822,777,721,656,582,500,
    412,318,221,121,19,-80,-179,-274,-365,-449,-526,-594,-653,-702,-740,-767,
    -782,-786,-779,-762,-734,-698,-653,-601,-543,-481,-415,-347,-279,-211,-145,-83,
    -24,28,76,117,151,178,198,211,218,218,212,201,186,167,146,124,
    101,79,58,39,23,11,3,0,0,4,14,28,45,66,89,115,
    141,168,194,218,240,258,273,283,287,286,278,264,244,218,186,149,
    107,61,12,-38,-90,-142,-193,-242,-287,-328,-364,-394,-416,-431,-438,-436,
    -426,-407,-380,-345,-302,-253,-198,-138,-74,-7,61,129,197,262,324,382,
    434,479,517,547,569,582,585,580,565,543,511,473,428,377,321,261,
    199,135,71,7,-53,-112,-166,-216,-260,-297,-328,-352,-368,-376,-377,-371,
    -357,-338,-312,-281,-245,-206,-164,-120,-76,-32,10,50,88,122,151,175,
    193,205,210,209,201,186,165,138,106,68,25,-20,-69,-120,-172,-224,
    -276,-326,-373,-417,-456,-490,-519,-541,-556,-564,-564,-556,-541,-518,-488,-450,
    -406,-355,-300,-239,-175,-107,-38,31,101,170,237,301,361,416,465,508,
    543,571,590,602,604,598,584,561,531,493,448,397,342,282,218,153,
    86,20,-45,-108,-168,-224,-275,-319,-357,-387,-408,-422,-426,-422,-408,-386,
    -355,-315,-268,-215,-155,-89,-20,52,127,203,279,354,426,495,558,617,
    668,712,748,774,792,799,796,783,760,727,684,632,571,502,425,343,
    254,161,65,-32,-132,-231,-329,-425,-517,-604,-686,-761,-829,-888,-938,-979,
    -1009,-1029,-1039,-1038,-1027,-1005,-973,-932,-882,-823,-758,-685,-607,-524,-437,-348,
    -258,-168,-79,7,91,171,246,314,375,429,475,512,540,559,569,570,
    562,546,522,491,453,410,362,310,255,199,143,87,32,-18,-66,-109,
    -147,-179,-204,-221,-232,-234,-229,-216,-195,-168,-134,-94,-49,0,52,106,
    163,219,275,328,379,426,468,505,536,559,576,584,585,579,564,542,
    513,477,435,387,335,279,221,160,99,37,-23,-82,-138,-191,-240,-285,
    -324,-358,-386,-408,-424,-434,-438,-437,-431,-420,-404,-385,-363,-338,-312,-284,
    -255,-227,-199,-172,-146,-122,-101,-81,-64,-50,-39,-30,-23,-19,-18,-18,
    -20,-23,-28,-33,-39,-45,-51,-57,-63,-68,-72,-75,-77,-79,-79,-79,
    -77,-75,-72,-69,-65,-61,-56,-52,-47,-43,-38,-33,-29,-24,-20,-15,
    -11,-6,0,5,11,18,26,35,45,56,68,81,94,109,124,139,
    155,170,186,200,214,227,239,248,256,261,264,264,261,255,247,235,
    220,203,182,160,135,108,80,51,22,-7,-36,-64,-91,-116,-139,-159,
    -176,-190,-201,-207,-210,-209,-204,-196,-183,-168,-149,-128,-105,-80,-53,-26,
    0,28,54,79,102,123,141,157,169,177,182,183,180,173,163,149,
    132,113,90,66,41,14,-12,-39,-65,-91,-114,-136,-156,-172,-186,-196,
    -202,-205,-203,-199,-190,-178,-163,-144,-123,-100,-76,-49,-23,3,30,56,
    81,103,123,141,155,166,173,176,175,170,161,147,130,109,85,58,
    29,-2,-36,-70,-105,-139,-174,-206,-237,-266,-292,-315,-334,-350,-361,-367,
    -370,-367,-360,-349,-333,-314,-290,-263,-233,-200,-165,-128,-91,-52,-13,24,
    62,98,133,166,197,225,250,272,291,307,320,330,336,340,342,340,
    337,332,325,316,307,297,286,275,264,253,242,232,222,213,205,197,
    190,183,177,171,165,160,154,148,142,135,127,118,108,98,86,73,
    58,43,26,8,-11,-31,-52,-74,-97,-120,-143,-167,-190,-214,-237,-259,
    -280,-301,-320,-338,-354,-369,-381,-392,-400,-406,-410,-411,-410,-405,-398,-388,
    -375,-360,-341,-319,-295,-268,-238,-206,-172,-136,-98,-59,-20,20,61,101,
    140,178,214,248,278,306,329,348,362,371,374,372,364,351,332,307,
    276,241,201,157,110,60,9,-43,-95,-147,-196,-243,-286,-324,-357,-383,
    -403,-414,-418,-413,-399,-377,-346,-307,-261,-207,-146,-80,-9,64,141,218,
    296,371,444,513,576,632,680,720,751,771,780,778,766,742,707,662,
    607,543,471,392,308,219,127,34,-59,-151,-240,-325,-404,-477,-542,-599,
    -646,-683,-709,-725,-730,-724,-708,-682,-647,-604,-553,-496,-433,-366,-296,-224,
    -151,-80,-10,56,118,176,228,274,313,344,368,383,391,391,384,369,
    348,321,288,250,209,164,117,69,20,-28,-76,-122,-165,-206,-243,-275,
    -303,-326,-344,-356,-363,-364,-360,-350,-335,-315,-291,-262,-229,-192,-153,-111,
    -67,-22,23,70,115,160,204,245,284,319,351,379,402,421,435,443,
    446,444,436,422,403,379,351,317,280,239,195,148,100,50,0,-49,
    -99,-146,-192,-235,-274,-309,-340,-367,-388,-403,-413,-418,-417,-411,-399,-383,
    -362,-338,-310,-279,-245,-211,-175,-138,-102,-67,-33,-1,28,55,79,100,
    118,133,145,154,160,164,165,165,164,162,160,157,156,155,156,159,
    163,169,178,189,201,216,232,249,268,286,305,322,338,353,364,373,
    378,379,375,367,353,335,310,281,246,207,163,115,63,8,-47,-105,
    -164,-223,-281,-337,-390,-441,-487,-529,-565,-596,-621,-640,-652,-658,-657,-651,
    -637,-619,-594,-565,-532,-494,-453,-410,-364,-317,-269,-221,-173,-125,-79,-34,
    8,49,87,123,157,187,215,240,263,282,300,314,327,337,345,350,
    354,356,356,354,350,344,336,327,316,303,289,273,255,237,217,196,
    174,151,128,105,82,60,38,18,0,-18,-34,-48,-59,-68,-74,-78,
    -80,-79,-75,-69,-62,-52,-41,-29,-17,-4,8,20,32,42,51,57,
    62,65,65,63,58,51,42,31,18,3,-11,-27,-43,-59,-75,-90,
    -103,-115,-124,-132,-137,-140,-140,-138,-134,-127,-119,-109,-98,-86,-73,-61,
    -49,-37,-27,-19,-13,-8,-7,-7,-10,-16,-24,-34,-45,-58,-73,-87,
    -101,-115,-128,-139,-147,-153,-156,-156,-151,-143,-130,-114,-94,-70,-42,-12,
    19,53,88,123,157,190,221,249,273,292,307,316,319,316,307,292,
    271,244,211,174,133,89,42,-5,-54,-102,-148,-192,-233,-269,-299,-324,
    -342,-353,-358,-354,-344,-326,-302,-271,-235,-193,-148,-100,-49,2,53,104,
    153,198,240,277,308,333,352,364,369,366,357,342,320,292,260,223,
    182,139,93,47,0,-44,-88,-130,-169,-205,-236,-263,-286,-303,-316,-323,
    -326,-324,-318,-307,-293,-276,-256,-233,-208,-182,-155,-127,-99,-71,-42,-14,
    12,39,66,92,117,141,165,188,211,233,255,276,296,316,334,351,
    367,381,393,402,409,413,413,410,403,391,375,355,330,300,266,228,
    186,141,92,41,-11,-65,-120,-174,-228,-280,-329,-375,-418,-456,-488,-516,
    -537,-553,-562,-565,-562,-553,-538,-518,-494,-465,-433,-398,-360,-322,-282,-243,
    -204,-166,-129,-95,-64,-35,-8,14,34,52,66,79,89,98,105,112,
    118,124,130,137,145,153,163,175,187,201,215,230,245,260,275,288,
    299,309,316,319,320,316,309,297,281,261,236,209,177,143,107,68,
    30,-8,-47,-83,-117,-148,-175,-198,-215,-226,-232,-231,-224,-211,-192,-168,
    -139,-105,-68,-29,12,53,95,134,171,205,234,257,275,286,289,286,
    275,257,231,200,162,120,73,23,-27,-80,-132,-182,-229,-272,-309,-340,
    -365,-381,-389,-389,-379,-361,-335,-301,-260,-212,-159,-102,-43,18,79,139,
    196,250,298,339,373,399,415,422,420,407,385,353,313,265,211,150,
    85,17,-52,-122,-191,-257,-319,-375,-426,-468,-502,-527,-543,-549,-545,-531,
    -508,-476,-437,-391,-338,-281,-221,-159,-95,-33,26,84,136,184,224,258,
    284,302,311,312,305,290,268,239,205,166,123,78,31,-15,-60,-104,
    -144,-179,-209,-233,-250,-260,-263,-257,-244,-223,-194,-159,-118,-71,-19,35,
    94,153,214,273,332,387,439,487,529,565,594,616,631,638,637,628,
    612,588,558,520,477,429,375,318,258,195,131,66,1,-62,-124,-185,
    -243,-297,-348,-395,-437,-474,-506,-534,-555,-572,-583,-589,-590,-586,-577,-564,
    -546,-524,-498,-469,-436,-401,-363,-323,-281,-237,-192,-146,-100,-54,-7,37,
    82,125,167,207,245,280,312,342,368,390,409,424,436,443,446,445,
    439,430,417,401,380,356,330,300,267,233,196,158,118,78,37,-4,
    -45,-86,-127,-166,-204,-241,-276,-309,-340,-369,-396,-420,-442,-461,-477,-491,
    -501,-509,-514,-517,-516,-512,-506,-496,-484,-469,-451,-429,-405,-378,-348,-315,
    -279,-240,-199,-155,-109,-60,-9,42,96,152,208,265,322,378,434,488,
    540,590,637,681,721,756,786,811,830,842,848,848,840,825,804,775,
    739,697,649,594,535,470,402,330,255,179,102,25,-50,-124,-196,-264,
    -327,-385,-438,-484,-523,-555,-579,-595,-604,-604,-597,-583,-563,-535,-503,-465,
    -424,-379,-333,-285,-237,-190,-145,-102,-63,-28,0,25,43,54,60,58,
    50,36,16,-9,-39,-74,-111,-151,-193,-235,-276,-316,-353,-387,-416,-441,
    -459,-471,-476,-473,-464,-447,-423,-392,-354,-310,-262,-208,-151,-92,-30,31,
    93,153,211,265,316,362,402,436,463,484,499,506,507,502,491,474,
    453,429,401,371,339,307,276,246,217,191,168,149,134,122,115,113,
    114,119,127,139,152,167,183,199,214,228,240,249,254,255,252,244,
    231,212,189,160,127,89,47,2,-45,-94,-144,-194,-244,-292,-337,-379,
    -417,-450,-477,-499,-515,-524,-526,-522,-512,-495,-472,-444,-412,-375,-334,-291,
    -246,-199,-153,-106,-61,-18,22,60,95,125,152,174,193,206,216,221,
    223,221,215,208,197,185,171,157,141,126,110,95,81,68,55,44,
    35,26,19,13,9,5,2,0,0,-1,-1,-1,-1,-1,-1,-1,
    -1,0,0,0,0,0,0,1,2,4,5,7,9,11,12,14,
    15,15,15,14,11,8,2,-4,-13,-24,-37,-51,-68,-86,-106,-127,
    -148,-170,-193,-214,-235,-254,-271,-285,-296,-303,-307,-305,-299,-287,-271,-249,
    -221,-189,-152,-110,-65,-16,34,87,141,194,247,298,346,391,431,465,
    494,516,531,539,539,532,517,495,467,432,392,347,298,247,193,139,
    86,33,-16,-63,-105,-143,-174,-200,-220,-232,-238,-237,-230,-217,-198,-175,
    -147,-117,-84,-50,-16,16,48,77,103,124,141,152,157,157,150,137,
    119,96,67,34,-1,-40,-80,-122,-163,-204,-243,-279,-311,-339,-363,-381,
    -393,-400,-400,-395,-383,-367,-345,-319,-290,-257,-221,-185,-147,-110,-73,-38,
    -6,23,49,71,89,103,113,118,119,117,110,101,89,76,60,45,
    29,14,0,-12,-23,-30,-35,-37,-36,-32,-24,-14,-1,13,31,49,
    69,89,108,127,145,161,174,185,193,198,200,198,192,184,173,158,
    142,124,104,83,62,41,21,3,-13,-28,-40,-48,-54,-56,-55,-51,
    -43,-32,-18,-2,15,35,56,77,98,119,139,157,172,185,196,203,
    207,207,204,198,188,175,160,142,122,100,78,55,32,10,-11,-31,
    -50,-66,-80,-91,-100,-106,-109,-110,-108,-105,-99,-92,-84,-75,-66,-58,
    -50,-44,-39,-36,-36,-37,-42,-50,-60,-73,-88,-106,-126,-148,-171,-195,
    -219,-244,-267,-289,-310,-328,-343,-356,-364,-369,-370,-366,-359,-347,-330,-310,
    -286,-258,-227,-194,-158,-121,-83,-44,-6,31,68,103,135,165,192,216,
    236,253,265,274,279,280,278,273,265,254,242,227,212,195,178,161,
    145,130,115,102,91,82,74,69,66,65,66,69,73,79,86,94,
    102,111,120,128,135,142,147,150,152,153,151,147,142,134,125,114,
    102,88,74,59,43,28,12,-2,-16,-28,-40,-50,-58,-64,-68,-70,
    -70,-68,-64,-58,-51,-42,-33,-22,-12,-1,8,18,26,34,39,43,
    44,43,39,33,25,13,0,-16,-34,-54,-76,-99,-123,-147,-172,-196,
    -219,-241,-262,-280,-297,-310,-321,-329,-333,-335,-333,-327,-319,-308,-294,-277,
    -259,-238,-216,-193,-170,-145,-121,-97,-74,-51,-30,-10,7,24,39,53,
    65,76,86,94,102,109,115,121,128,134,141,149,157,167,176,187,
    198,210,222,234,246,258,269,278,286,292,295,296,294,289,281,269,
    254,235,213,188,160,129,97,63,27,-7,-43,-78,-111,-142,-170,-195,
    -215,-232,-243,-250,-251,-246,-237,-221,-201,-176,-147,-114,-77,-39,1,42,
    83,123,162,198,231,260,284,304,317,325,326,321,310,293,270,242,
    208,171,129,85,39,-8,-56,-104,-151,-195,-237,-276,-311,-341,-367,-387,
    -402,-412,-416,-415,-409,-398,-382,-363,-340,-314,-286,-256,-224,-192,-160,-128,
    -96,-66,-38,-11,13,36,56,75,91,104,116,125,133,139,143,146,
    147,147,147,145,142,139,134,129,123,115,107,98,87,76,63,49,
    35,19,2,-14,-31,-49,-67,-83,-99,-114,-127,-137,-145,-150,-151,-149,
    -143,-132,-117,-98,-75,-48,-17,17,55,94,136,179,221,263,304,342,
    376,407,432,452,466,472,472,463,447,423,392,353,307,256,198,136,
    70,2,-67,-136,-205,-272,-336,-395,-448,-495,-535,-566,-589,-603,-608,-603,
    -589,-566,-535,-496,-449,-397,-339,-276,-211,-144,-75,-7,58,123,183,240,
    291,337,376,409,435,453,465,470,468,460,447,428,404,377,346,312,
    277,240,203,165,128,91,56,22,-10,-41,-70,-97,-122,-146,-168,-189,
    -208,-226,-243,-259,-274,-288,-301,-313,-323,-333,-340,-346,-350,-351,-350,-345,
    -338,-327,-312,-294,-272,-246,-217,-184,-148,-110,-69,-26,17,62,106,149,
    190,229,265,296,323,345,361,371,374,371,362,346,324,297,264,227,
    186,143,98,52,6,-37,-79,-119,-153,-183,-208,-226,-237,-241,-239,-229,
    -212,-189,-159,-125,-86,-43,2,49,97,144,190,232,271,305,334,356,
    372,380,381,374,360,338,310,275,235,190,141,90,36,-17,-71,-123,
    -173,-220,-263,-300,-332,-358,-377,-389,-395,-394,-386,-373,-353,-329,-300,-267,
    -231,-193,-154,-115,-75,-37,-1,32,64,92,116,137,154,167,176,182,
    184,183,180,174,167,158,149,139,129,119,110,101,93,87,81,77,
    73,69,67,64,61,58,53,48,41,33,23,11,-2,-19,-37,-57,
    -79,-103,-127,-152,-177,-202,-227,-249,-270,-289,-305,-317,-326,-331,-331,-327,
    -318,-305,-288,-266,-241,-212,-179,-144,-108,-69,-30,8,47,85,121,155,
    186,214,239,260,277,289,298,303,304,301,295,286,275,261,246,230,
    213,196,179,163,147,133,121,110,101,94,88,85,83,83,84,85,
    88,90,93,95,97,98,97,96,92,87,80,71,60,47,33,17,
    0,-18,-37,-56,-76,-96,-115,-134,-151,-168,-183,-196,-208,-217,-225,-230,
    -234,-235,-235,-232,-228,-223,-216,-208,-199,-189,-179,-168,-157,-146,-135,-124,
    -113,-103,-93,-84,-75,-66,-58,-50,-43,-36,-30,-23,-17,-11,-6,0,
    5,10,16,21,26,32,37,42,48,53,58,63,68,73,78,83,
    88,93,98,104,109,115,120,126,132,138,144,149,155,160,165,169,
    173,176,177,178,177,174,170,164,156,146,134,120,104,86,66,45,
    23,0,-24,-48,-73,-97,-121,-143,-164,-183,-200,-214,-225,-233,-238,-239,
    -237,-232,-223,-211,-196,-178,-158,-136,-112,-87,-62,-36,-11,12,36,57,
    76,93,108,119,128,134,136,137,134,129,122,114,104,94,83,72,
    62,53,45,39,35,32,32,35,40,46,55,66,77,90,103,116,
    129,141,150,158,163,165,164,159,149,136,118,97,71,42,9,-25,
    -63,-102,-143,-183,-224,-263,-300,-334,-365,-392,-414,-431,-443,-449,-449,-443,
    -432,-414,-391,-363,-331,-295,-255,-213,-168,-123,-78,-33,10,52,92,128,
    161,190,215,235,251,263,270,273,272,268,260,251,239,225,211,196,
    181,166,152,140,129,120,113,108,104,103,103,105,108,113,118,123,
    128,133,137,140,142,142,140,137,132,124,115,104,92,78,63,47,
    31,15,-1,-16,-31,-44,-56,-66,-74,-81,-85,-87,-87,-85,-81,-76,
    -69,-61,-53,-45,-36,-28,-20,-14,-9,-6,-5,-6,-9,-14,-21,-31,
    -43,-57,-73,-90,-108,-127,-147,-167,-186,-205,-223,-240,-255,-268,-279,-288,
    -294,-297,-297,-295,-290,-282,-271,-258,-242,-224,-204,-181,-157,-132,-105,-77,
    -49,-20,9,38,68,98,126,155,182,208,233,257,278,298,316,331,
    344,353,360,364,364,361,354,343,329,311,290,265,237,206,173,137,
    100,62,22,-16,-55,-92,-127,-160,-190,-216,-238,-255,-266,-272,-273,-267,
    -256,-239,-216,-188,-156,-119,-79,-36,7,52,98,142,184,223,259,289,
    315,334,347,353,352,343,327,305,276,241,200,156,107,56,3,-49,
    -102,-152,-200,-245,-284,-318,-346,-367,-381,-387,-386,-378,-363,-341,-314,-281,
    -244,-203,-161,-117,-73,-29,10,48,82,111,135,152,163,167,165,156,
    140,119,93,62,28,-8,-47,-86,-125,-162,-196,-227,-253,-274,-289,-297,
    -299,-294,-282,-264,-239,-208,-172,-132,-89,-43,3,51,98,143,186,225,
    259,288,312,329,340,344,342,333,319,299,274,246,214,180,145,109,
    75,42,11,-15,-39,-57,-71,-80,-83,-81,-73,-61,-44,-23,0,27,
    55,84,112,140,166,189,209,224,235,241,242,237,227,211,190,165,
    136,103,68,30,-8,-46,-85,-121,-156,-188,-216,-240,-260,-274,-284,-289,
    -288,-283,-273,-260,-243,-223,-201,-177,-153,-128,-105,-83,-63,-46,-32,-22,
    -15,-12,-13,-18,-27,-39,-54,-71,-90,-110,-130,-150,-168,-185,-199,-210,
    -217,-220,-219,-212,-200,-183,-161,-134,-103,-67,-28,13,58,104,151,198,
    244,288,330,369,404,435,460,480,494,502,504,499,489,472,450,422,
    390,353,312,268,221,172,122,72,21,-28,-77,-124,-169,-212,-251,-287,
    -319,-348,-372,-392,-408,-419,-427,-430,-429,-425,-416,-404,-389,-370,-349,-324,
    -298,-270,-239,-208,-175,-142,-108,-74,-40,-7,24,55,85,112,137,160,
    181,198,212,224,232,237,239,238,234,227,218,206,193,179,163,147,
    131,115,99,85,72,61,52,46,42,41,42,46,52,60,71,83,
    96,110,124,138,151,163,172,180,184,185,183,176,166,151,132,109,
    83,53,19,-15,-53,-92,-132,-171,-210,-247,-282,-313,-341,-365,-384,-397,
    -405,-407,-404,-394,-379,-358,-333,-303,-269,-232,-192,-151,-109,-66,-25,14,
    52,87,118,146,169,187,200,208,212,210,204,194,181,164,145,124,
    102,79,57,35,15,-2,-17,-30,-39,-45,-47,-46,-42,-34,-24,-11,
    3,19,36,54,71,88,103,116,127,135,140,142,140,135,126,114,
    99,82,61,39,16,-7,-32,-56,-79,-101,-121,-138,-152,-164,-172,-176,
    -177,-174,-167,-157,-144,-128,-109,-89,-67,-44,-21,1,24,46,66,85,
    102,116,128,137,143,147,148,147,144,139,132,125,116,107,99,90,
    82,75,69,64,61,59,59,60,62,66,70,76,81,87,92,97,
    101,104,105,104,101,96,88,78,66,51,34,15,-5,-28,-52,-77,
    -103,-129,-155,-180,-205,-228,-250,-269,-287,-302,-315,-325,-332,-337,-338,-337,
    -332,-326,-316,-304,-290,-274,-256,-237,-216,-194,-170,-146,-121,-95,-69,-43,
    -16,10,36,63,89,114,139,163,187,209,230,249,267,283,297,308,
    317,323,326,326,323,317,307,294,278,259,237,212,185,157,126,94,
    62,29,-2,-33,-64,-92,-117,-140,-160,-176,-188,-196,-199,-199,-194,-184,
    -171,-154,-134,-111,-85,-57,-28,1,31,61,90,117,142,165,185,202,
    215,224,230,232,230,224,215,203,189,171,152,131,109,87,64,41,
    18,-2,-23,-43,-60,-77,-92,-105,-117,-128,-137,-146,-153,-160,-167,-174,
    -180,-187,-194,-201,-209,-217,-225,-233,-241,-248,-255,-260,-264,-266,-266,-264,
    -258,-250,-238,-222,-203,-180,-153,-123,-90,-54,-16,22,63,104,145,185,
    223,258,290,317,340,357,367,372,370,360,344,322,292,257,216,170,
    121,68,13,-41,-97,-152,-204,-253,-297,-336,-369,-394,-413,-423,-424,-417,
    -402,-378,-347,-308,-262,-211,-154,-94,-31,33,98,163,226,286,341,392,
    437,475,506,530,545,552,552,543,527,503,473,437,395,350,301,249,
    196,142,89,37,-13,-60,-105,-145,-182,-213,-240,-262,-278,-290,-297,-300,
    -298,-292,-283,-271,-257,-240,-222,-203,-183,-163,-143,-124,-105,-87,-71,-56,
    -42,-29,-18,-8,0,7,13,18,22,25,28,29,31,31,31,30,
    29,27,25,22,19,15,10,5,0,-7,-14,-21,-29,-38,-46,-55,
    -63,-71,-79,-86,-93,-99,-104,-108,-111,-113,-113,-113,-111,-109,-105,-101,
    -96,-90,-84,-78,-73,-67,-61,-57,-52,-49,-46,-44,-43,-42,-42,-42,
    -42,-43,-42,-41,-40,-36,-32,-25,-17,-6,6,22,41,62,85,111,
    139,168,199,231,263,296,327,357,386,412,434,453,468,478,483,483,
    477,465,448,425,397,364,326,283,237,188,137,83,30,-23,-76,-128,
    -177,-224,-267,-306,-340,-370,-394,-413,-427,-435,-438,-436,-429,-418,-404,-385,
    -365,-341,-316,-290,-264,-237,-210,-185,-160,-137,-115,-96,-78,-62,-48,-36,
    -26,-18,-11,-5,0,3,7,10,13,15,18,20,23,26,28,31,
    33,35,36,36,36,35,32,29,24,18,11,3,-5,-15,-25,-35,
    -45,-54,-63,-70,-75,-77,-78,-75,-69,-60,-47,-30,-10,12,40,70,
    102,137,174,212,250,287,324,358,390,419,443,463,477,486,489,485,
    475,458,435,406,370,330,284,234,181,126,68,10,-48,-105,-161,-214,
    -263,-309,-350,-386,-416,-440,-459,-472,-478,-479,-475,-466,-451,-433,-412,-387,
    -360,-331,-301,-271,-240,-210,-181,-152,-125,-100,-77,-55,-35,-17,-1,13,
    27,40,52,64,75,85,96,107,117,128,139,150,160,170,179,187,
    194,200,203,205,204,201,196,187,176,162,146,128,107,85,62,38,
    14,-9,-32,-54,-74,-91,-105,-116,-123,-126,-124,-119,-109,-95,-78,-57,
    -33,-6,21,50,79,108,136,161,184,204,219,230,236,237,232,222,
    207,187,161,132,99,63,25,-14,-53,-93,-130,-166,-198,-227,-250,-269,
    -282,-290,-291,-286,-276,-259,-238,-212,-182,-149,-114,-77,-40,-3,31,64,
    93,119,140,157,168,173,172,166,154,137,116,90,62,30,-1,-35,
    -69,-101,-131,-159,-183,-203,-218,-228,-233,-232,-226,-214,-197,-176,-151,-122,
    -90,-57,-23,11,45,78,108,136,160,180,196,207,213,215,212,204,
    193,178,160,139,117,94,71,49,27,7,-9,-24,-35,-43,-47,-48,
    -45,-39,-30,-19,-5,10,26,43,59,75,89,101,111,118,121,122,
    119,112,103,90,75,58,39,19,0,-20,-39,-57,-73,-85,-95,-101,
    -104,-103,-97,-88,-76,-60,-41,-20,1,24,47,69,90,108,123,134,
    141,143,140,131,117,97,72,42,7,-30,-70,-113,-157,-201,-244,-285,
    -322,-356,-384,-407,-423,-432,-433,-427,-413,-391,-362,-325,-283,-235,-183,-127,
    -69,-10,48,107,163,215,263,306,343,373,396,411,419,419,413,399,
    379,353,322,288,251,211,171,131,92,55,21,-9,-36,-58,-75,-88,
    -96,-98,-97,-91,-82,-71,-57,-42,-26,-11,2,14,24,31,34,33,
    29,20,8,-8,-28,-50,-75,-101,-129,-156,-182,-207,-229,-247,-262,-272,
    -276,-275,-268,-256,-237,-213,-184,-150,-112,-71,-28,16,61,106,149,190,
    227,259,287,309,325,334,337,333,323,307,285,258,227,193,156,117,
    79,41,4,-29,-60,-86,-108,-124,-135,-140,-140,-134,-122,-105,-85,-60,
    -34,-5,24,53,81,108,131,150,165,174,178,176,168,154,134,108,
    77,42,4,-37,-80,-124,-168,-210,-250,-287,-319,-346,-368,-383,-391,-392,
    -386,-373,-353,-328,-297,-261,-221,-178,-134,-88,-42,2,45,85,121,153,
    180,201,217,226,230,228,220,207,189,168,143,115,86,57,27,-1,
    -28,-53,-74,-92,-106,-116,-121,-122,-118,-110,-98,-82,-63,-41,-18,6,
    31,56,80,102,123,141,156,167,175,179,179,176,169,158,145,129,
    111,91,71,50,30,10,-7,-23,-37,-48,-56,-61,-62,-60,-55,-46,
    -34,-20,-3,15,35,56,77,98,118,136,153,168,180,189,194,196,
    194,189,180,168,152,133,111,87,61,34,5,-23,-52,-81,-109,-136,
    -161,-185,-205,-224,-239,-252,-261,-268,-271,-271,-269,-263,-256,-245,-233,-219,
    -203,-186,-168,-150,-131,-112,-93,-74,-57,-40,-24,-9,3,15,26,35,
    42,48,52,54,55,55,53,50,46,41,36,30,23,16,10,3,
    -2,-7,-12,-16,-18,-20,-20,-19,-17,-13,-7,0,7,17,27,39,
    51,64,77,90,103,115,127,137,146,154,160,163,165,164,162,156,
    149,139,128,114,99,83,66,48,29,11,-6,-23,-39,-53,-66,-76,
    -84,-90,-93,-94,-92,-87,-80,-70,-59,-45,-31,-15,0,16,32,47,
    61,74,85,94,100,104,105,103,99,91,82,70,56,41,24,6,
    -11,-29,-46,-62,-77,-91,-102,-110,-116,-119,-119,-117,-111,-102,-92,-78,
    -63,-47,-29,-11,6,24,40,55,69,80,88,93,95,93,88,79,
    67,52,34,13,-9,-34,-60,-87,-114,-140,-166,-190,-212,-231,-247,-260,
    -270,-276,-277,-275,-268,-258,-244,-226,-205,-182,-156,-128,-99,-69,-39,-9,
    20,48,75,100,123,144,162,178,190,200,208,213,215,216,214,211,
    207,201,195,189,182,176,170,164,158,154,149,146,143,140,138,136,
    134,132,129,126,122,117,110,103,94,84,72,59,44,28,11,-6,
    -24,-43,-62,-81,-99,-117,-133,-149,-162,-174,-184,-191,-196,-199,-200,-197,
    -193,-186,-178,-167,-155,-141,-126,-110,-94,-77,-61,-45,-29,-14,-1,11,
    22,31,39,46,50,54,55,55,54,52,49,45,40,35,29,24,
    18,12,7,2,-1,-5,-8,-11,-13,-15,-16,-16,-16,-16,-16,-15,
    -14,-13,-13,-12,-11,-10,-9,-8,-8,-7,-6,-5,-5,-4,-2,-1,
    0,1,4,6,9,12,15,19,23,26,30,34,37,41,44,46,
    48,49,50,50,49,47,45,42,38,34,29,23,18,11,5,0,
    -6,-12,-18,-23,-27,-31,-34,-36,-37,-37,-37,-35,-33,-30,-27,-23,
    -18,-13,-8,-2,2,7,12,16,20,23,26,28,29,30,29,29,
    27,25,22,19,15,12,8,4,0,-3,-7,-10,-13,-16,-18,-19,
    -21,-21,-21,-21,-20,-19,-18,-16,-14,-12,-10,-8,-6,-4,-2,-1,
    0,1,2,2,3,3,3,3,2,2,2,1,1,0,0,0,
    0,0,0,1,1,2,2,3,4,5,5,6,6,6,7,7,
    6,6,5,4,3,2,1,0,-1,-2,-4,-5,-7,-8,-9,-10,
    -10,-11,-11,-11,-10,-10,-9,-8,-7,-6,-5,-4,-3,-2,-1,0,
    0,0,0,0,0,
};

static void EngineStopSound()
{
    if (SoundReady()) Play(lockQueue, STOP_SOUND, sizeof(STOP_SOUND));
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
    float mid = w * 0.295f - h * 0.145f;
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
        hasSignals = !IsCar || Is(IsCar, model) || Is(IsMonster, model);
        bare = Is(IsPlane, model) || Is(IsHeli, model) || Is(IsBoat, model) || Is(IsBmx, model) || model == 432;   // 432 = танк Rhino
        // багги и самоделки: панель как у мотоцикла
        // 424 BF Injection, 568 Bandito, 571 Kart, 539 Vortex
        // открытый и аэропортовый: 457 Caddy, 485 Baggage, 530 Forklift, 531 Tractor,
        // 532 Combine, 572 Mower, 583 Tug
        static const int OPEN[] = {424, 568, 571, 539, 457, 485, 530, 531, 532, 572, 583};
        for (int id : OPEN) if (model == id) hasLock = hasSignals = false;
        if (bare) hasSignals = false;
        if (!hasSignals) sigMode = 0;
    }          // к этому моменту все моды уже загружены
    Lamps(veh);
    if (!veh)
    {
        double t = Now();
        // удар прямо перед вылетом: число досвечивается. Просто спрыгнул - ничего
        if (t < hitUntil && seenR > 0.0f)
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

    // запоминаем настройки графики, чтобы вернуть их другим модам
    void* oldTexture = nullptr;
    void* oldAlpha = nullptr;
    RenderStateGet(1, &oldTexture);
    RenderStateGet(12, &oldAlpha);
    RenderState(1, nullptr);      // без текстуры
    RenderState(12, (void*)1);    // прозрачность

    // круг: чёрная обводка, серое кольцо, красная зона
    float cx = w * 0.295f - h * 0.02f;    // ровно над средней кнопкой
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
        btnX[i] = w * 0.295f - h * 0.145f + i * btnR * 2.5f;   // в 1 мм от стрелок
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
    static float lastV[3], lastHp = 0.0f;
    static double hitTime = 0.0;
    float hdt = fminf((float)(now - hitTime), 0.05f);
    float dx = v[0]-lastV[0], dy = v[1]-lastV[1], dz = v[2]-lastV[2];
    float jerk = sqrtf(dx*dx + dy*dy + dz*dz) * 180.0f;     // км/ч за один кадр
    if (veh != hitCar || now - hitTime > 0.3) { hitCar = veh; hitUntil = 0.0; }
    else
    {
        float less = bike ? 1.05f : 1.0f;    // на мотоцикле чувствительность на 5% ниже
        // рывок без касания (воздух, прыжок, вилли) ударом не считается
        static double touchTime = 0.0;
        if (AT(float, 0xDC) > 0.0f && AT(void*, 0xE0)) touchTime = now;
        bool touch = now - touchTime < 0.15;
        int vm = *(int16_t*)((uintptr_t)veh + 0x26);
        bool air = Is(IsPlane, vm) || Is(IsHeli, vm);
        float ground = sqrtf(v[0]*v[0] + v[1]*v[1]) * 180.0f;
        bool slammed = Slammed(veh, ground, now);
        float before = sqrtf(lastV[0]*lastV[0] + lastV[1]*lastV[1]) * 180.0f;
        if (slammed || health < lastHp - 0.5f*less || (touch && jerk > fmaxf(2.5f, 90.0f * hdt) * less))
        {
            hitUntil = now + 0.8;
            hitKind = 0;
        }
        // пешеходы и предметы почти не толкают машину: берём то, что игра записала при касании
        static void* lastEnt = nullptr;
        static double entTime = 0.0;
        void* ent = AT(void*, 0xE0);
        uint8_t type = 0;
        if (fmaxf(kmh, before) > 12.0f * less && AT(float, 0xDC) > 0.0f && ent &&
            (ent != lastEnt || now - entTime > 1.0) &&
            SafeRead((uintptr_t)ent + 0x3A, &type, 1) && ((type & 7) == 3 || (type & 7) == 4 || (type & 7) == 5 || (air && (type & 7) == 2)))   // 5 = ещё не сломанный столб
        {
            lastEnt = ent;
            entTime = now;
            hitKind = (type & 7) == 3 ? 1 : 0;     // пешеход розовый, столб оранжевый
            double until = now + (hitKind == 1 ? 0.55 : 0.65);   // эффект полегче, чем об стену
            if (until > hitUntil) hitUntil = until;
        }
    }
    lastV[0] = v[0]; lastV[1] = v[1]; lastV[2] = v[2];
    lastHp = health;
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

static void Touch_hook(int type, int finger, int x, int y)
{
    Touch_orig(type, finger, x, y);
    // 2 = нажатие; в паузе и меню спидометр не рисуется, и кнопки молчат
    if (type != 2 || Now() - drawnAt > 0.5) return;
    if (x < btnX[hasLock ? 0 : 1] - btnR * (y > btnY - btnR*1.5f ? 1.15f : 1.7f)) return;   // левее уже стрелки управления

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
            if (engineOff == veh) { engineOff = nullptr; AT(uint8_t, V_FLAGS) |= 0x10; if (SoundReady()) (*lockQueue)->Clear(lockQueue); }
            else
            {
                float* v = (float*)((uintptr_t)veh + V_SPEED);
                engineOff = veh;
                EngineStopSound();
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
    Log("load: старт v96", "w");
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
    Log("load: готово");
}
